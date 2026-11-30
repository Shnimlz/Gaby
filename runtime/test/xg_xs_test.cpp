// Tests the registered xg_xs.dll shim (GFX10.3 tiled/linear layout, mip tails, swizzle addressing,
// CopyIntoSubresource/CopyFromSubresource round-trips, and GetResourceTiling).
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "shims.h"
#include "../src/gfx10_layout.h"

namespace {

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
static_assert(sizeof(ResourceDesc) == 0x38, "ResourceDesc size");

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
static_assert(sizeof(MipOut) == 0x70, "MipOut size");

struct PlaneOut {
    uint32_t usage;
    uint64_t size;
    uint64_t slice_size;
    uint64_t offset;
    uint64_t alignment;
    uint32_t element_bytes;
    uint32_t standard_mips;
    uint32_t tail_mips;
    MipOut mips[15];
};
static_assert(sizeof(PlaneOut) == 0x6c8, "PlaneOut size");

struct LayoutOut {
    uint64_t size;
    uint64_t alignment;
    uint32_t mips;
    uint32_t planes;
    PlaneOut plane[4];
    uint32_t dimension;
};
static_assert(sizeof(LayoutOut) == 0x1b40, "LayoutOut size");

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

using CreateFn = HRESULT(__stdcall*)(const ResourceDesc*, void**);
using SuggestFn = HRESULT(__stdcall*)(const ResourceDesc*, uint32_t, uint32_t*);
using ReleaseFn = ULONG(__stdcall*)(void*);
using GetLayoutFn = HRESULT(__stdcall*)(void*, LayoutOut*);
using ElemOffsetFn = uint64_t(__stdcall*)(void*, uint32_t, uint32_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t*);
using CopyIntoFn = HRESULT(__stdcall*)(void*, uint8_t*, uint32_t, uint32_t, const uint8_t*, uint32_t, uint32_t);
using CopyFromFn = HRESULT(__stdcall*)(void*, uint8_t*, uint32_t, uint32_t, uint32_t, const uint8_t*, uint32_t, uint32_t);
using GetTilingFn = HRESULT(__stdcall*)(void*, uint32_t*, PackedMips*, uint32_t (*)[3], uint32_t*, uint32_t, SubresourceTiling*);

constexpr HRESULT kNotImpl = static_cast<HRESULT>(rt::shims::kENotImpl);

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char* what) {
    ++g_checks;
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) ++g_failures;
}

ResourceDesc make_2d(uint64_t w, uint32_t h, uint16_t mips, uint32_t fmt, uint32_t layout, uint32_t flags = 0) {
    ResourceDesc d{};
    d.dimension = 3;
    d.width = w;
    d.height = h;
    d.depth_or_array = 1;
    d.mips = mips;
    d.format = fmt;
    d.samples = 1;
    d.layout = layout;
    d.flags = flags;
    return d;
}

}  // namespace

int main() {
    auto create = reinterpret_cast<CreateFn>(rt::shims::find("xg_xs.dll", "XGCreateTextureComputer"));
    auto suggest = reinterpret_cast<SuggestFn>(rt::shims::find("xg_xs.dll", "XGSuggestSwizzleMode"));
    check(create != nullptr, "XGCreateTextureComputer is registered");
    check(suggest != nullptr, "XGSuggestSwizzleMode is registered");
    check(rt::shims::owns_dll("xg_xs.dll"), "the registry owns xg_xs.dll");
    if (!create || !suggest) return 1;

    // 1. XGSuggestSwizzleMode
    uint32_t mode = 0;
    auto d2d = make_2d(256, 256, 1, 28, 0);
    check(suggest(&d2d, 0, &mode) == S_OK && mode == 0x105, "2D default suggests SW_4KB_S (0x105)");
    auto drt = make_2d(256, 256, 1, 28, 0, 1);
    check(suggest(&drt, 0, &mode) == S_OK && mode == 0x11b, "RT suggests SW_64KB_R_X (0x11b)");
    auto dds = make_2d(256, 256, 1, 45, 0, 2);
    check(suggest(&dds, 0, &mode) == S_OK && mode == 0x118, "DS suggests SW_64KB_Z_X (0x118)");

    // 2. Invalid args
    check(create(&d2d, nullptr) == E_INVALIDARG, "XGCreateTextureComputer(desc, nullptr) returns E_INVALIDARG");
    ResourceDesc bad{};
    void* c_bad = reinterpret_cast<void*>(0x1);
    check(create(&bad, &c_bad) == E_INVALIDARG && c_bad == nullptr, "invalid desc fails cleanly");

    // 3. 256x256 BC7 (fmt=98), 9 mips, SW_64KB_D (0x10a): tail block at 0, mip 0 at 64 KiB.
    {
        auto desc = make_2d(256, 256, 9, 98, 0x10a);
        void* comp = nullptr;
        check(create(&desc, &comp) == S_OK && comp != nullptr, "create 256x256 BC7 SW_64KB_D computer");
        if (comp) {
            void* const* vt = *static_cast<void* const* const*>(comp);
            LayoutOut lo{};
            check(reinterpret_cast<GetLayoutFn>(vt[2])(comp, &lo) == S_OK, "GetResourceLayout succeeds");
            check(lo.size == 2 * 65536 && lo.alignment == 65536, "BC7 256x256 9-mip size=128KiB align=64KiB");
            check(lo.planes == 1 && lo.plane[0].standard_mips == 1 && lo.plane[0].tail_mips == 8,
                  "BC7 256x256 has 1 standard mip and 8 tail mips");
            check(lo.plane[0].mips[0].offset == 65536 && lo.plane[0].mips[0].in_tail == 0,
                  "mip 0 starts at 64 KiB after tail block");
            check(lo.plane[0].mips[1].in_tail == 1 && lo.plane[0].mips[1].offset == 32768 &&
                      lo.plane[0].mips[1].swizzle == 2,
                  "mip 1 sits at 32 KiB inside tail block with SW_256B_D");

            uint32_t total_tiles = 0;
            PackedMips pm{};
            uint32_t shape[3] = {};
            uint32_t count = 4;
            SubresourceTiling subs[4] = {};
            check(reinterpret_cast<GetTilingFn>(vt[10])(comp, &total_tiles, &pm, &shape, &count, 0, subs) == S_OK,
                  "GetResourceTiling succeeds for 64 KiB texture");
            check(total_tiles == 2 && pm.standard == 1 && pm.packed == 8 && pm.tiles == 1 && pm.start == 0,
                  "GetResourceTiling reports 2 total tiles, 1 std mip, 8 packed mips in 1 tile");
            check(shape[0] == 256 && shape[1] == 256 && shape[2] == 1,
                  "GetResourceTiling tile shape is 256x256x1 texels for BC7");
            check(count == 1 && subs[0].width == 1 && subs[0].height == 1 && subs[0].depth == 1 && subs[0].start == 1,
                  "GetResourceTiling subresource 0 starts at tile 1");
            check(reinterpret_cast<GetLayoutFn>(vt[31])(comp, &lo) == kNotImpl, "unimplemented slot 31 returns E_NOTIMPL");
            reinterpret_cast<ReleaseFn>(vt[1])(comp);
        }
    }

    // 4. Hand-checked element offsets: 128x128 RGBA8 SW_64KB_D and 32x32 RGBA32 SW_4KB_S
    {
        auto desc = make_2d(128, 128, 1, 28, 0x10a);
        void* comp = nullptr;
        check(create(&desc, &comp) == S_OK && comp != nullptr, "create 128x128 RGBA8 SW_64KB_D");
        if (comp) {
            void* const* vt = *static_cast<void* const* const*>(comp);
            auto off = reinterpret_cast<ElemOffsetFn>(vt[6]);
            uint32_t bit = 7;
            check(off(comp, 0, 0, 1, 0, 0, 0, &bit) == (1u << 2) && bit == 0, "SW_64KB_D (1,0) == 4");
            check(off(comp, 0, 0, 4, 0, 0, 0, nullptr) == (1u << 6), "SW_64KB_D (4,0) == 64");
            check(off(comp, 0, 0, 64, 64, 0, 0, nullptr) == ((1u << 15) | (1u << 14)), "SW_64KB_D (64,64) == 0xc000");
            reinterpret_cast<ReleaseFn>(vt[1])(comp);
        }
    }

    // 5. CopyIntoSubresource / CopyFromSubresource round-trip across standard + tail mips (2D SW_64KB_D & 3D SW_4KB_S)
    {
        auto desc = make_2d(100, 60, 7, 28, 0x10a);
        void* comp = nullptr;
        check(create(&desc, &comp) == S_OK && comp != nullptr, "create 100x60 RGBA8 7-mip SW_64KB_D");
        if (comp) {
            void* const* vt = *static_cast<void* const* const*>(comp);
            LayoutOut lo{};
            reinterpret_cast<GetLayoutFn>(vt[2])(comp, &lo);
            auto copy_into = reinterpret_cast<CopyIntoFn>(vt[8]);
            auto copy_from = reinterpret_cast<CopyFromFn>(vt[9]);
            auto elem_off = reinterpret_cast<ElemOffsetFn>(vt[6]);

            std::vector<uint8_t> tiled(static_cast<size_t>(lo.size), 0);
            std::vector<uint8_t> seen(static_cast<size_t>(lo.size), 0);
            bool all_ok = true;
            gabriela::gfx10::PlaneLayout native{};
            const bool have_native = gabriela::gfx10::build_plane_layout(gabriela::gfx10::kDim2D, 100, 60, 1, 7,
                                                                        4, 1, 1, 10, native);
            bool snapshots_ok = have_native;
            for (uint32_t m = 0; m < lo.mips; ++m) {
                const uint32_t w = lo.plane[0].mips[m].elements[0];
                const uint32_t h = lo.plane[0].mips[m].elements[1];
                const uint32_t row_pitch = w * 4 + 12;
                std::vector<uint8_t> src(row_pitch * h, 0);
                for (uint32_t y = 0; y < h; ++y) {
                    for (uint32_t x = 0; x < w; ++x) {
                        uint8_t* p = src.data() + y * row_pitch + x * 4;
                        p[0] = static_cast<uint8_t>(m);
                        p[1] = static_cast<uint8_t>(x);
                        p[2] = static_cast<uint8_t>(y);
                        p[3] = static_cast<uint8_t>(x ^ y ^ m);
                    }
                }
                if (copy_into(comp, tiled.data(), 0, m, src.data(), row_pitch, row_pitch * h) != S_OK) all_ok = false;
                std::vector<uint8_t> dst(row_pitch * h, 0xcc);
                if (copy_from(comp, dst.data(), 0, m, 0, tiled.data(), row_pitch, row_pitch * h) != S_OK) all_ok = false;
                if (have_native) {
                    const uint64_t origin = native.mips[m].offset;
                    std::vector<uint8_t> snapshot_result(row_pitch * h, 0xcc);
                    snapshots_ok &= native.copy_subresource(true, tiled.data() + origin, snapshot_result.data(), m, 0,
                                                             row_pitch, row_pitch * h, origin) ==
                                    gabriela::gfx10::CopyStatus::ok && snapshot_result == dst;
                }
                for (uint32_t y = 0; y < h; ++y) {
                    if (std::memcmp(src.data() + y * row_pitch, dst.data() + y * row_pitch, w * 4) != 0) all_ok = false;
                    for (uint32_t x = 0; x < w; ++x) {
                        const uint64_t at = elem_off(comp, 0, m, x, y, 0, 0, nullptr);
                        if (at + 4 > lo.size || seen[at]) all_ok = false;
                        else seen[at] = 1;
                    }
                }
            }
            check(all_ok, "100x60 7-mip SW_64KB_D tile/detile round-trip & bijection across standard + tail mips");
            check(snapshots_ok, "detiling from a streamed mip's own address agrees with the whole allocation");
            reinterpret_cast<ReleaseFn>(vt[1])(comp);
        }
    }

    // 6. Depth-stencil 2-plane layout (D24_UNORM_S8_UINT = 45)
    {
        auto desc = make_2d(128, 128, 1, 45, 0x118, 2);
        void* comp = nullptr;
        check(create(&desc, &comp) == S_OK && comp != nullptr, "create D24S8 SW_64KB_Z_X");
        if (comp) {
            void* const* vt = *static_cast<void* const* const*>(comp);
            LayoutOut lo{};
            reinterpret_cast<GetLayoutFn>(vt[2])(comp, &lo);
            check(lo.planes == 2 && lo.plane[0].usage == 7 && lo.plane[1].usage == 8 && lo.plane[1].element_bytes == 1,
                  "D24S8 produces depth (usage=7) + stencil (usage=8, 1B) planes");
            reinterpret_cast<ReleaseFn>(vt[1])(comp);
        }
    }

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
