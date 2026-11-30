// xg_xs.dll: console texture layout library (XGCreateTextureComputer, XGSuggestSwizzleMode).
// Implements GFX10.3 (RDNA2) linear and tiled mip layouts with packed mip tails, swizzle addressing,
// and TextureComputer slots: AddRef (0), Release (1), GetResourceLayout (2),
// GetTexelElementOffsetBytes (6), CopyIntoSubresource (8), CopyFromSubresource (9),
// and GetResourceTiling (10).
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "../src/gfx10_layout.h"
#include "shims.h"

namespace {

using gabriela::gfx10::CopyStatus;
using gabriela::gfx10::MipLayout;
using gabriela::gfx10::PlaneLayout;
using gabriela::gfx10::build_plane_layout;
using gabriela::gfx10::kDim1D;
using gabriela::gfx10::kDim2D;
using gabriela::gfx10::kDim3D;
using gabriela::gfx10::kMaxExtent;
using gabriela::gfx10::kMaxMips;
using gabriela::gfx10::tail_swizzle;

constexpr HRESULT kNotImpl = static_cast<HRESULT>(rt::shims::kENotImpl);
constexpr size_t kSlots = 32;
constexpr uint32_t kSwizzled = 0x100;
constexpr uint32_t kRowMajor = 1;
constexpr uint32_t kAllowRenderTarget = 1;
constexpr uint32_t kAllowDepthStencil = 2;
constexpr uint64_t kTile64K = 64ull << 10;

struct ResourceDesc {
    uint32_t dimension;
    uint64_t alignment;
    uint64_t width;
    uint32_t height;
    uint16_t depth_or_array;
    uint16_t mips;
    uint32_t format;
    uint32_t samples;
    uint32_t quality;
    uint32_t layout;
    uint32_t flags;
};
static_assert(sizeof(ResourceDesc) == 0x38, "ResourceDesc must match D3D12_RESOURCE_DESC");

struct MipOut {
    uint64_t size;
    uint64_t offset;
    uint64_t slice_size;
    uint32_t pitch_texels;
    uint32_t pitch_bytes;
    uint32_t alignment;
    uint32_t padded[3];
    uint32_t elements[2];
    uint32_t texels[2];
    uint32_t depth_or_array;
    uint32_t samples;
    uint32_t swizzle;
    uint64_t bank_rotation[2];
    uint32_t slice_depth;
    uint32_t in_tail;
    uint32_t tail_position;
};
static_assert(sizeof(MipOut) == 0x70, "MipOut must be 0x70 bytes");

struct PlaneOut {
    uint32_t usage;
    uint64_t size;
    uint64_t slice_size;
    uint64_t offset;
    uint64_t alignment;
    uint32_t element_bytes;
    uint32_t standard_mips;
    uint32_t tail_mips;
    MipOut mips[kMaxMips];
};
static_assert(sizeof(PlaneOut) == 0x6c8, "PlaneOut must be 0x6c8 bytes");

struct LayoutOut {
    uint64_t size;
    uint64_t alignment;
    uint32_t mips;
    uint32_t planes;
    PlaneOut plane[4];
    uint32_t dimension;
};
static_assert(sizeof(LayoutOut) == 0x1b40, "LayoutOut must be 0x1b40 bytes");

struct PackedMips {
    uint8_t standard;
    uint8_t packed;
    uint32_t tiles;
    uint32_t start;
};

struct SubresourceTiling {
    uint32_t width;
    uint16_t height;
    uint16_t depth;
    uint32_t start;
};

struct FormatLayoutInfo {
    uint32_t block;
    uint32_t element_bytes;
    bool has_stencil;
};

bool format_info(uint32_t f, FormatLayoutInfo& out) {
    if (f >= 1 && f <= 4) { out = {1, 16, false}; return true; }         // R32G32B32A32
    if (f >= 9 && f <= 18) { out = {1, 8, false}; return true; }         // R16G16B16A16, R32G32
    if (f >= 19 && f <= 22) { out = {1, 4, true}; return true; }         // R32G8X24 (depth 4B + stencil 1B)
    if (f >= 23 && f <= 43) { out = {1, 4, false}; return true; }        // R10G10B10A2..R32
    if (f >= 44 && f <= 47) { out = {1, 4, true}; return true; }         // R24G8 (depth 4B + stencil 1B)
    if (f >= 48 && f <= 59) { out = {1, 2, false}; return true; }        // R8G8, R16
    if (f >= 60 && f <= 65) { out = {1, 1, false}; return true; }        // R8, A8
    if (f == 67) { out = {1, 4, false}; return true; }                   // R9G9B9E5
    if (f >= 70 && f <= 72) { out = {4, 8, false}; return true; }        // BC1
    if (f >= 73 && f <= 78) { out = {4, 16, false}; return true; }       // BC2, BC3
    if (f >= 79 && f <= 81) { out = {4, 8, false}; return true; }        // BC4
    if (f >= 82 && f <= 84) { out = {4, 16, false}; return true; }       // BC5
    if (f == 85 || f == 86 || f == 115) { out = {1, 2, false}; return true; }
    if (f >= 87 && f <= 93) { out = {1, 4, false}; return true; }        // B8G8R8A8/X8
    if (f >= 94 && f <= 99) { out = {4, 16, false}; return true; }       // BC6H, BC7
    if (f == 116 || f == 117) { out = {1, 4, false}; return true; }      // R10G10B10_7E3/6E4_A2
    if (f >= 118 && f <= 120) { out = {1, 2, true}; return true; }       // D16_UNORM_S8_UINT
    return false;
}

uint32_t suggested_swizzle(const ResourceDesc& d) {
    if (d.dimension == kDim1D) return 0;              // LINEAR
    if (d.flags & kAllowDepthStencil) return 0x18;    // SW_64KB_Z_X
    if (d.flags & kAllowRenderTarget) return 0x1B;    // SW_64KB_R_X
    return 0x05;                                      // SW_4KB_S
}

uint64_t next_multiple_u64(uint64_t v, uint64_t m) {
    return m ? (((v + m - 1ull) / m) * m) : v;
}

struct Computer {
    const void* const* vtable;
    std::atomic<uint32_t> refs{1};
    ResourceDesc desc{};
    uint32_t swizzle = 0;
    uint32_t mips = 1;
    std::vector<PlaneLayout> planes;
    LayoutOut layout{};
};

MipOut make_mip_out(const ResourceDesc& d, const PlaneLayout& l, size_t i) {
    const MipLayout& m = l.mips[i];
    const uint64_t bpe = l.element_bytes;
    const uint32_t block = l.block_texels;
    const bool three_d = (d.dimension == kDim3D);
    const uint32_t array = std::max<uint32_t>(1u, d.depth_or_array);

    MipOut out{};
    out.pitch_texels = m.pitch * block;
    out.pitch_bytes = m.pitch * l.element_bytes;
    out.padded[0] = m.pitch;
    out.padded[1] = m.rows;
    out.padded[2] = three_d ? m.depth_pitch : array;
    out.elements[0] = m.width;
    out.elements[1] = m.height;
    out.texels[0] = std::max<uint32_t>(1u, static_cast<uint32_t>(d.width >> i));
    out.texels[1] = std::max<uint32_t>(1u, d.height >> i);
    out.depth_or_array = three_d ? m.depth : array;
    out.samples = l.samples;
    out.slice_depth = l.block[2];

    const uint64_t slice = uint64_t(m.pitch) * m.rows * bpe;
    const uint64_t depth = three_d ? uint64_t(m.depth_pitch) : 1ull;
    if (!m.in_tail) {
        out.offset = m.offset;
        out.slice_size = slice * l.samples;
        out.size = out.slice_size * depth;
        out.alignment = static_cast<uint32_t>(l.alignment);
        out.swizzle = l.swizzle;
    } else {
        out.in_tail = 1;
        out.alignment = 256;
        out.swizzle = tail_swizzle(l.swizzle);
        if (l.thick) {
            out.slice_size = l.alignment / l.block[2];
            out.tail_position = m.tail_x | (m.tail_y << 11u);
        } else {
            out.offset = m.tail_offset;
            out.slice_size = slice;
        }
        out.size = out.slice_size * depth;
    }
    return out;
}

bool build_computer(Computer& c) {
    std::memset(&c.layout, 0, sizeof(c.layout));
    c.planes.clear();
    const ResourceDesc& d = c.desc;
    FormatLayoutInfo fi{};
    if (!format_info(d.format, fi)) return false;
    if (d.width == 0 || d.width > kMaxExtent) return false;

    const uint32_t w0 = static_cast<uint32_t>(d.width);
    const uint32_t h0 = d.height;
    const uint32_t d0 = d.depth_or_array;
    const bool three_d = (d.dimension == kDim3D);
    const uint32_t depth3d = three_d ? d0 : 1u;
    const uint32_t samples = std::max<uint32_t>(1u, d.samples);

    uint32_t mips = d.mips;
    if (mips == 0) {
        const uint32_t max_dim = std::max<uint32_t>({w0, h0, depth3d, 1u});
        mips = 32u - static_cast<uint32_t>(std::countl_zero(max_dim));
    }
    if (mips == 0 || mips > kMaxMips) return false;

    PlaneLayout p0{};
    if (!build_plane_layout(d.dimension, w0, h0, d0, mips, fi.element_bytes, fi.block, samples, c.swizzle, p0)) {
        return false;
    }
    p0.plane_offset = 0;
    p0.is_stencil = false;
    c.planes.push_back(std::move(p0));

    if (fi.has_stencil) {
        PlaneLayout p1{};
        if (!build_plane_layout(d.dimension, w0, h0, d0, mips, 1u, fi.block, samples, c.swizzle, p1)) {
            return false;
        }
        p1.plane_offset = next_multiple_u64(c.planes[0].size, p1.alignment);
        p1.is_stencil = true;
        c.planes.push_back(std::move(p1));
    }

    c.mips = mips;
    const PlaneLayout& last = c.planes.back();
    uint64_t max_align = 1;
    for (const auto& p : c.planes) max_align = std::max(max_align, p.alignment);

    c.layout.size = last.plane_offset + last.size;
    c.layout.alignment = max_align;
    c.layout.mips = c.mips;
    c.layout.planes = static_cast<uint32_t>(c.planes.size());
    c.layout.dimension = d.dimension;

    const bool is_depth = (d.flags & kAllowDepthStencil) != 0 && (c.planes.size() > 1 || c.mips == 1);
    for (size_t pi = 0; pi < c.planes.size(); ++pi) {
        const PlaneLayout& pl = c.planes[pi];
        PlaneOut& po = c.layout.plane[pi];
        po.usage = pl.is_stencil ? 8u : (is_depth ? 7u : 1u);
        po.size = pl.size;
        po.slice_size = pl.slice_size;
        po.offset = pl.plane_offset;
        po.alignment = pl.alignment;
        po.element_bytes = pl.element_bytes;
        po.standard_mips = pl.first_tail_mip;
        po.tail_mips = c.mips - pl.first_tail_mip;
        for (size_t mi = 0; mi < pl.mips.size(); ++mi) {
            po.mips[mi] = make_mip_out(d, pl, mi);
        }
    }
    return true;
}

void warn_once(std::atomic<bool>& warned, const char* what, int slot, const void* caller) {
    if (warned.exchange(true, std::memory_order_relaxed)) return;
    char name[64];
    if (slot < 0) std::snprintf(name, sizeof(name), "%s", what);
    else std::snprintf(name, sizeof(name), "%s%d", what, slot);
    std::fprintf(stderr, "[rt] xg_xs: %s: unimplemented (caller %s, logged once)\n",
                 name, rt::shims::module_offset(reinterpret_cast<uint64_t>(caller)).c_str());
}

ULONG __stdcall computer_add_ref(Computer* self) {
    return self ? self->refs.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
}

ULONG __stdcall computer_release(Computer* self) {
    if (!self) return 0;
    const uint32_t left = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (left == 0) delete self;
    return left;
}

HRESULT __stdcall computer_get_layout(Computer* self, LayoutOut* out) {
    if (!self || !out) return E_INVALIDARG;
    *out = self->layout;
    return S_OK;
}

uint64_t __stdcall computer_element_offset(Computer* self, uint32_t plane, uint32_t mip, uint64_t x, uint32_t y,
                                           uint32_t z, uint32_t /*sample*/, uint32_t* bit) {
    if (bit) *bit = 0;
    if (!self || plane >= self->planes.size() || x > UINT32_MAX) return 0;
    const PlaneLayout& pl = self->planes[plane];
    uint64_t rel = 0;
    if (!pl.element_offset(mip, static_cast<uint32_t>(x), y, z, rel)) return 0;
    return pl.plane_offset + rel;
}

HRESULT copy_status_to_hr(CopyStatus st) {
    if (st == CopyStatus::ok) return S_OK;
    if (st == CopyStatus::unsupported) return kNotImpl;
    return E_INVALIDARG;
}

HRESULT __stdcall computer_copy_into(Computer* self, uint8_t* tiled, uint32_t plane, uint32_t subresource,
                                     const uint8_t* linear, uint32_t row_pitch, uint32_t depth_pitch) {
    if (!self || !tiled || !linear || plane >= self->planes.size()) return E_INVALIDARG;
    const PlaneLayout& pl = self->planes[plane];
    const uint32_t mip = subresource % self->mips;
    const uint32_t slice = subresource / self->mips;
    return copy_status_to_hr(pl.copy_subresource(false, linear, tiled + pl.plane_offset, mip, slice, row_pitch, depth_pitch));
}

HRESULT __stdcall computer_copy_from(Computer* self, uint8_t* linear, uint32_t plane, uint32_t subresource,
                                     uint32_t /*sample*/, const uint8_t* tiled, uint32_t row_pitch,
                                     uint32_t depth_pitch) {
    if (!self || !tiled || !linear || plane >= self->planes.size()) return E_INVALIDARG;
    const PlaneLayout& pl = self->planes[plane];
    const uint32_t mip = subresource % self->mips;
    const uint32_t slice = subresource / self->mips;
    return copy_status_to_hr(pl.copy_subresource(true, tiled + pl.plane_offset, linear, mip, slice, row_pitch, depth_pitch));
}

HRESULT __stdcall computer_get_tiling(Computer* self, uint32_t* tiles, PackedMips* packed, uint32_t (*shape)[3],
                                      uint32_t* count, uint32_t first, SubresourceTiling* out) {
    if (!self || self->planes.empty()) return E_INVALIDARG;
    const PlaneLayout& l = self->planes[0];
    if (l.alignment != kTile64K) return E_FAIL;
    if (l.thick) return kNotImpl;

    const uint32_t standard = l.first_tail_mip;
    const bool has_tail = standard < self->mips;
    uint64_t tail_tiles = 0;
    if (standard == 0) tail_tiles = l.slice_size / kTile64K;
    else if (has_tail) tail_tiles = l.mips[standard - 1u].offset / kTile64K;

    if (tiles) *tiles = static_cast<uint32_t>(l.size / kTile64K);
    if (packed) {
        packed->standard = static_cast<uint8_t>(standard);
        packed->packed = static_cast<uint8_t>(self->mips - standard);
        packed->tiles = static_cast<uint32_t>(tail_tiles);
        packed->start = 0;
    }
    if (shape) {
        (*shape)[0] = l.block[0] * l.block_texels;
        (*shape)[1] = l.block[1] * l.block_texels;
        (*shape)[2] = l.block[2];
    }
    if (count) {
        const uint32_t listed_slices = has_tail ? std::min<uint32_t>(l.slices, 2u) : l.slices;
        const uint32_t total_subs = standard * listed_slices;
        const uint32_t avail = total_subs > first ? (total_subs - first) : 0u;
        const uint32_t wanted = std::min<uint32_t>(avail, *count);
        for (uint32_t i = 0; i < wanted && out; ++i) {
            const uint32_t idx = first + i;
            const uint32_t slice = idx / standard;
            const uint32_t mip = idx % standard;
            if (has_tail && slice > 0) {
                out[i] = {0, 0, 0, 0};
            } else {
                const MipLayout& m = l.mips[mip];
                out[i].width = m.pitch / l.block[0];
                out[i].height = static_cast<uint16_t>(m.rows / l.block[1]);
                out[i].depth = 1;
                out[i].start = static_cast<uint32_t>((uint64_t(slice) * l.slice_size + m.offset) / kTile64K);
            }
        }
        *count = wanted;
    }
    return S_OK;
}

template <size_t Slot>
HRESULT __stdcall computer_slot(void*) {
    static std::atomic<bool> warned{false};
    warn_once(warned, "texture computer slot ", static_cast<int>(Slot), _ReturnAddress());
    return kNotImpl;
}

template <size_t... Slot>
constexpr auto make_vtable(std::index_sequence<Slot...>) {
    return std::array<void*, sizeof...(Slot)>{
        (Slot == 0    ? reinterpret_cast<void*>(&computer_add_ref)
         : Slot == 1  ? reinterpret_cast<void*>(&computer_release)
         : Slot == 2  ? reinterpret_cast<void*>(&computer_get_layout)
         : Slot == 6  ? reinterpret_cast<void*>(&computer_element_offset)
         : Slot == 8  ? reinterpret_cast<void*>(&computer_copy_into)
         : Slot == 9  ? reinterpret_cast<void*>(&computer_copy_from)
         : Slot == 10 ? reinterpret_cast<void*>(&computer_get_tiling)
                      : reinterpret_cast<void*>(&computer_slot<Slot>))...};
}

const auto kVtable = make_vtable(std::make_index_sequence<kSlots>{});

HRESULT __stdcall XGCreateTextureComputer(const ResourceDesc* desc, void** out) {
    if (!desc || !out) return E_INVALIDARG;
    *out = nullptr;
    if (desc->dimension != kDim1D && desc->dimension != kDim2D && desc->dimension != kDim3D)
        return E_INVALIDARG;
    uint32_t sw = 0;
    if (desc->layout == 0) sw = suggested_swizzle(*desc);
    else if (desc->layout == kRowMajor) sw = 0;
    else if ((desc->layout & ~0xffu) == kSwizzled) sw = desc->layout & 0xffu;
    else return E_INVALIDARG;

    auto* c = new Computer{kVtable.data(), {1}, *desc, sw, 1, {}, {}};
    if (!build_computer(*c)) {
        delete c;
        return E_INVALIDARG;
    }
    *out = c;
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr, "[rt] xg_xs: XGCreateTextureComputer active (first: %llux%u fmt=%u sw=0x%x size=%llu std=%u tail=%u)\n",
                     static_cast<unsigned long long>(desc->width), desc->height, desc->format, sw,
                     static_cast<unsigned long long>(c->layout.size),
                     c->layout.plane[0].standard_mips, c->layout.plane[0].tail_mips);
    }
    return S_OK;
}

HRESULT __stdcall XGSuggestSwizzleMode(const ResourceDesc* desc, uint32_t /*flags*/, uint32_t* mode) {
    if (!desc || !mode) return E_INVALIDARG;
    *mode = kSwizzled | suggested_swizzle(*desc);
    return S_OK;
}

}  // namespace

SHIM_TABLE(xg_xs,
    {"xg_xs.dll", "XGCreateTextureComputer", reinterpret_cast<void*>(&XGCreateTextureComputer)},
    {"xg_xs.dll", "XGSuggestSwizzleMode", reinterpret_cast<void*>(&XGSuggestSwizzleMode)},
);
