#pragma once
// GFX10.3 (RDNA2) linear and tiled texture layout, packed mip tail, swizzle addressing, and CPU
// tile/detile copies. Equations and 256-byte RB+ micro-tile patterns follow AMD addrlib
// (Mesa src/amd/addrlib, MIT license).

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace gabriela::gfx10 {

inline constexpr uint32_t kDim1D = 2;
inline constexpr uint32_t kDim2D = 3;
inline constexpr uint32_t kDim3D = 4;
inline constexpr uint32_t kMaxMips = 15;
inline constexpr uint32_t kMaxExtent = 1u << 14;

inline bool swizzle_block_log2(uint32_t sw, uint32_t& out) {
    switch (sw) {
        case 0:
            out = 0;
            return true;
        case 1:
        case 2:
            out = 8;
            return true;
        case 5:
        case 6:
        case 21:
        case 22:
        case 23:
            out = 12;
            return true;
        case 9:
        case 10:
        case 17:
        case 18:
        case 24:
        case 25:
        case 26:
        case 27:
            out = 16;
            return true;
        default:
            return false;
    }
}

inline bool swizzle_is_standard(uint32_t sw) {
    return sw == 1 || sw == 5 || sw == 9 || sw == 17 || sw == 21 || sw == 25;
}

inline bool swizzle_is_display(uint32_t sw) {
    return sw == 2 || sw == 6 || sw == 10 || sw == 18 || sw == 22 || sw == 26;
}

inline bool swizzle_is_z_order(uint32_t sw) {
    return sw == 24;
}

inline bool swizzle_is_xor(uint32_t sw) {
    return sw >= 16;
}

inline bool swizzle_valid_for_3d(uint32_t sw) {
    return sw == 0 || sw == 5 || sw == 9 || sw == 17 || sw == 21 || (sw >= 24 && sw <= 27);
}

inline uint32_t tail_swizzle(uint32_t sw) {
    switch (sw) {
        case 2:
        case 6:
        case 10:
        case 18:
        case 22:
        case 26:
            return 2;  // SW_256B_D
        case 23:
        case 27:
            return 3;  // render kind
        case 24:
            return sw;
        default:
            return 1;  // SW_256B_S
    }
}

namespace layout_detail {

inline uint32_t div_ceil_u32(uint32_t a, uint32_t b) {
    return (a + b - 1u) / b;
}

inline uint32_t next_multiple_u32(uint32_t v, uint32_t m) {
    return div_ceil_u32(v, m) * m;
}

inline uint32_t dim_elems(uint32_t texels, uint32_t mip, uint32_t block) {
    return div_ceil_u32(std::max<uint32_t>(1u, texels >> mip), block);
}

inline uint32_t padded_dim_elems(uint32_t texels, uint32_t mip, uint32_t block) {
    return div_ceil_u32(div_ceil_u32(std::max<uint32_t>(1u, texels), block), 1u << mip);
}

inline constexpr const char* kMicroPatterns[3][5] = {
    {
        "x0x1x2x3y0y1y2y3",
        "--x0x1x2y0y1y2x3",
        "----x0x1y0y1y2x2",
        "------x0y0y1x1x2",
        "--------y0y1x0x1",
    },
    {
        "x0x1x2y1y0y2x3y3",
        "--x0x1x2y0y1y2x3",
        "----x0x1y0y1x2y2",
        "------x0y0x1x2y1",
        "--------x0y0x1y1",
    },
    {
        "x0x1z0y0z1y1x2z2",
        "--x0z0y0z1y1x1z2",
        "----x0y0z0y1x1z1",
        "------x0z0y0x1z1",
        "--------z0y0x0z1",
    },
};

inline constexpr uint32_t kBlock256_2d[5][2] = {{16, 16}, {16, 8}, {8, 8}, {8, 4}, {4, 4}};
inline constexpr uint32_t kBlock256_3d[5][3] = {{8, 4, 8}, {4, 4, 8}, {4, 4, 4}, {4, 2, 4}, {2, 2, 4}};
inline constexpr uint32_t kBlock1k_3d[5][3] = {{16, 8, 8}, {8, 8, 8}, {8, 8, 4}, {8, 4, 4}, {4, 4, 4}};

inline std::vector<uint32_t> spread_bits(const std::vector<uint32_t>& bits) {
    const uint32_t count = 1u << bits.size();
    std::vector<uint32_t> out(count, 0);
    for (uint32_t c = 0; c < count; ++c) {
        uint32_t v = 0;
        for (size_t i = 0; i < bits.size(); ++i) {
            v |= ((c >> i) & 1u) << bits[i];
        }
        out[c] = v;
    }
    return out;
}

}  // namespace layout_detail

struct SwizzlePattern {
    std::vector<uint32_t> axes[3];
};

inline const SwizzlePattern* shared_pattern(size_t kind, uint32_t element_log2, uint32_t block_log2) {
    static std::once_flag flags[3][3][5];
    static SwizzlePattern table[3][3][5];
    const size_t block_index = static_cast<size_t>((block_log2 - 8u) / 4u);
    std::call_once(flags[kind][block_index][element_log2], [&]() {
        std::vector<uint32_t> bit_pos[3];
        const char* micro = layout_detail::kMicroPatterns[kind][element_log2];
        for (uint32_t bit = 0; bit < 8u; ++bit) {
            const char axis_ch = micro[2 * bit];
            const char idx_ch = micro[2 * bit + 1];
            size_t axis = 3;
            if (axis_ch == 'x') axis = 0;
            else if (axis_ch == 'y') axis = 1;
            else if (axis_ch == 'z') axis = 2;
            else continue;
            const size_t idx = static_cast<size_t>(idx_ch - '0');
            if (bit_pos[axis].size() <= idx) bit_pos[axis].resize(idx + 1, 0);
            bit_pos[axis][idx] = bit;
        }
        const size_t order_thin[2] = {1, 0};
        const size_t order_thick[3] = {1, 0, 2};
        const size_t* order = (kind == 2) ? order_thick : order_thin;
        const size_t order_len = (kind == 2) ? 3 : 2;
        for (uint32_t bit = 8u; bit < block_log2; ++bit) {
            bit_pos[order[(bit - 8u) % order_len]].push_back(bit);
        }
        SwizzlePattern pat;
        for (size_t a = 0; a < 3; ++a) pat.axes[a] = layout_detail::spread_bits(bit_pos[a]);
        table[kind][block_index][element_log2] = std::move(pat);
    });
    return &table[kind][block_index][element_log2];
}

struct MipLayout {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 1;
    uint32_t pitch = 0;
    uint32_t rows = 0;
    uint32_t depth_pitch = 1;
    uint64_t offset = 0;
    bool in_tail = false;
    uint32_t tail_offset = 0;
    uint32_t tail_x = 0;
    uint32_t tail_y = 0;
};

enum class CopyStatus { ok, invalid, unsupported };

struct PlaneLayout {
    uint32_t dimension = kDim2D;
    uint32_t width_texels = 1;
    uint32_t height_texels = 1;
    uint32_t depth_or_array = 1;
    uint32_t mips_count = 1;
    uint32_t element_bytes = 4;
    uint32_t block_texels = 1;
    uint32_t samples = 1;
    uint32_t swizzle = 0;

    uint32_t block[3] = {1, 1, 1};
    bool thick = false;
    uint32_t slices = 1;
    uint64_t slice_size = 0;
    uint64_t size = 0;
    uint64_t alignment = 256;
    uint32_t first_tail_mip = 1;
    uint64_t plane_offset = 0;
    bool is_stencil = false;
    std::vector<MipLayout> mips;
    const SwizzlePattern* pattern = nullptr;

    bool addressable() const { return swizzle == 0 || pattern != nullptr; }

    void split_z(uint32_t z, uint32_t& slice_out, uint32_t& inner_out) const {
        if (thick) {
            slice_out = z / block[2];
            inner_out = z % block[2];
        } else {
            slice_out = z;
            inner_out = 0;
        }
    }

    uint64_t row_offset(const MipLayout& m, uint32_t y, uint32_t z_inner) const {
        const uint32_t bw = block[0];
        const uint32_t bh = block[1];
        const uint32_t log2 = static_cast<uint32_t>(std::countr_zero(alignment));
        const uint32_t yy = y + (m.in_tail ? m.tail_y : 0u);
        const uint64_t blocks = uint64_t(yy / bh) * uint64_t(m.pitch / bw);
        return (blocks << log2) +
               uint64_t(pattern->axes[1][yy % bh] | pattern->axes[2][z_inner]);
    }

    uint64_t col_offset(const MipLayout& m, uint32_t x) const {
        const uint32_t bw = block[0];
        const uint32_t log2 = static_cast<uint32_t>(std::countr_zero(alignment));
        const uint32_t xx = x + (m.in_tail ? m.tail_x : 0u);
        return (uint64_t(xx / bw) << log2) + uint64_t(pattern->axes[0][xx % bw]);
    }

    // Minimum bytes from the texture start needed to read `mip` (and smaller mips) on a single-slice 2D texture.
    uint64_t bytes_from(uint32_t first_mip) const {
        if (first_mip == 0 || slices != 1 || thick || dimension == kDim3D || samples != 1 || first_mip >= mips.size()) {
            return size;
        }
        uint64_t best = 0;
        for (size_t i = first_mip; i < mips.size(); ++i) {
            const MipLayout& m = mips[i];
            const uint64_t end = m.in_tail
                                     ? alignment
                                     : (m.offset + uint64_t(m.pitch) * m.rows * element_bytes);
            if (end > best) best = end;
        }
        return best ? std::min(best, size) : size;
    }

    bool element_offset(uint32_t mip, uint32_t x, uint32_t y, uint32_t z, uint64_t& out) const {
        if (mip >= mips.size()) return false;
        const MipLayout& m = mips[mip];
        const uint32_t depth_limit = (dimension == kDim3D) ? m.depth : slices;
        if (x >= m.width || y >= m.height || z >= depth_limit) return false;
        if (!addressable()) return false;
        uint32_t slice = 0, inner = 0;
        split_z(z, slice, inner);
        const uint64_t base = uint64_t(slice) * slice_size + m.offset;
        if (swizzle == 0) {
            out = base + (uint64_t(y) * m.pitch + x) * element_bytes;
            return true;
        }
        out = base + row_offset(m, y, inner) + col_offset(m, x);
        return true;
    }

    CopyStatus copy_subresource(bool detile, const uint8_t* src, uint8_t* dst,
                                uint32_t mip, uint32_t slice, uint32_t row_pitch, uint32_t depth_pitch,
                                uint64_t tiled_origin = 0) const {
        if (mip >= mips.size()) return CopyStatus::invalid;
        const MipLayout& m = mips[mip];
        const uint32_t depth = m.depth;
        uint32_t first = slice;
        if (dimension == kDim3D) {
            if (slice != 0) return CopyStatus::invalid;
            first = 0;
        }
        if (first >= slices) return CopyStatus::invalid;
        if (!addressable()) return CopyStatus::unsupported;

        const size_t n = element_bytes;
        const size_t row_bytes = size_t(m.width) * n;
        if (row_pitch < row_bytes) return CopyStatus::invalid;
        const size_t slice_bytes = size_t(m.height - 1u) * row_pitch + row_bytes;
        if (depth > 1u && depth_pitch < slice_bytes) return CopyStatus::invalid;

        const bool is_linear = (swizzle == 0);
        struct Run { size_t tiled; size_t linear; size_t len; };
        std::vector<Run> runs;
        if (!is_linear) {
            size_t first_lin = 0;
            size_t first_tld = static_cast<size_t>(col_offset(m, 0));
            for (uint32_t x = 1; x < m.width; ++x) {
                const size_t off = static_cast<size_t>(col_offset(m, x));
                const size_t at = size_t(x) * n;
                if (off != first_tld + (at - first_lin)) {
                    runs.push_back({first_tld, first_lin, at - first_lin});
                    first_tld = off;
                    first_lin = at;
                }
            }
            runs.push_back({first_tld, first_lin, row_bytes - first_lin});
        }

        for (uint32_t z = 0; z < depth; ++z) {
            uint32_t s = 0, inner = 0;
            split_z(first + z, s, inner);
            const uint64_t offset = uint64_t(s) * slice_size + m.offset;
            if (offset < tiled_origin) return CopyStatus::invalid;
            const uint64_t base = offset - tiled_origin;
            for (uint32_t y = 0; y < m.height; ++y) {
                const size_t lin_row = size_t(z) * depth_pitch + size_t(y) * row_pitch;
                if (is_linear) {
                    const size_t tld_row = static_cast<size_t>(base + uint64_t(y) * m.pitch * n);
                    if (detile) std::memcpy(dst + lin_row, src + tld_row, row_bytes);
                    else std::memcpy(dst + tld_row, src + lin_row, row_bytes);
                } else {
                    const size_t tld_row = static_cast<size_t>(base + row_offset(m, y, inner));
                    for (const Run& r : runs) {
                        if (detile) std::memcpy(dst + lin_row + r.linear, src + tld_row + r.tiled, r.len);
                        else std::memcpy(dst + tld_row + r.tiled, src + lin_row + r.linear, r.len);
                    }
                }
            }
        }
        return CopyStatus::ok;
    }
};

inline bool build_plane_layout(uint32_t dimension, uint32_t width, uint32_t height, uint32_t depth,
                               uint32_t mips, uint32_t element_bytes, uint32_t block_texels,
                               uint32_t samples, uint32_t swizzle, PlaneLayout& out) {
    using namespace layout_detail;
    uint32_t block_log2 = 0;
    if (!swizzle_block_log2(swizzle, block_log2)) return false;
    if (width == 0 || width > kMaxExtent || height == 0 || height > kMaxExtent ||
        depth == 0 || depth > kMaxExtent || mips == 0 || mips > kMaxMips) return false;
    if (!std::has_single_bit(element_bytes) || element_bytes > 16u) return false;
    if (block_texels != 1u && block_texels != 4u) return false;
    if (!std::has_single_bit(samples) || samples > 8u) return false;
    if (samples != 1u && (dimension != kDim2D || mips != 1u || swizzle == 0)) return false;
    if (dimension == kDim1D && height != 1u) return false;
    if (dimension == kDim3D && !swizzle_valid_for_3d(swizzle)) return false;

    out = PlaneLayout{};
    out.dimension = dimension;
    out.width_texels = width;
    out.height_texels = height;
    out.depth_or_array = depth;
    out.mips_count = mips;
    out.element_bytes = element_bytes;
    out.block_texels = block_texels;
    out.samples = samples;
    out.swizzle = swizzle;

    const bool three_d = (dimension == kDim3D);
    const uint64_t bpe = element_bytes;

    if (block_log2 == 0) {
        const uint32_t align = 256u / element_bytes;
        out.mips.resize(mips);
        uint64_t off = 0;
        for (int i = static_cast<int>(mips) - 1; i >= 0; --i) {
            const uint32_t m = static_cast<uint32_t>(i);
            const uint32_t h = padded_dim_elems(height, m, block_texels);
            const uint32_t pitch = next_multiple_u32(padded_dim_elems(width, m, block_texels), align);
            MipLayout& ml = out.mips[m];
            ml.width = dim_elems(width, m, block_texels);
            ml.height = dim_elems(height, m, block_texels);
            ml.depth = three_d ? dim_elems(depth, m, 1u) : 1u;
            ml.pitch = pitch;
            ml.rows = h;
            ml.depth_pitch = three_d ? depth : 1u;
            ml.offset = off;
            ml.in_tail = false;
            off += uint64_t(pitch) * h * bpe;
        }
        out.block[0] = align;
        out.block[1] = 1u;
        out.block[2] = 1u;
        out.thick = false;
        out.slices = depth;
        out.slice_size = off;
        out.size = off * depth;
        out.alignment = 256;
        out.first_tail_mip = mips;
        out.pattern = nullptr;
        return true;
    }

    const uint32_t element_log2 = static_cast<uint32_t>(std::countr_zero(element_bytes));
    const uint64_t block_bytes = 1ull << block_log2;
    const bool thick = three_d && (swizzle_is_standard(swizzle) || swizzle_is_display(swizzle));

    uint32_t blk[3] = {1, 1, 1};
    if (thick) {
        const uint32_t amp = (block_log2 - 10u) / 3u;
        const uint32_t rest = (block_log2 - 10u) % 3u;
        const auto& b = kBlock1k_3d[element_log2];
        blk[0] = b[0] << amp;
        blk[1] = b[1] << (amp + rest / 2u);
        blk[2] = b[2] << (amp + (rest != 0u ? 1u : 0u));
    } else {
        const uint32_t samples_log2 = static_cast<uint32_t>(std::countr_zero(samples));
        const uint32_t elements_log2 = block_log2 - element_log2 - samples_log2;
        const bool wide = ((samples_log2 & 1u) == 0u) || ((block_log2 & 1u) != 0u);
        const uint32_t w = (elements_log2 + (wide ? 1u : 0u)) / 2u;
        blk[0] = 1u << w;
        blk[1] = 1u << (elements_log2 - w);
        blk[2] = 1u;
    }

    const uint32_t slices_padded = next_multiple_u32(depth, blk[2]);
    out.mips.clear();
    out.mips.reserve(mips);
    uint32_t first_tail_mip = mips;
    uint64_t slice_size = 0;

    if (mips == 1u) {
        MipLayout ml{};
        ml.width = dim_elems(width, 0, block_texels);
        ml.height = dim_elems(height, 0, block_texels);
        ml.depth = three_d ? dim_elems(depth, 0, 1u) : 1u;
        ml.pitch = next_multiple_u32(ml.width, blk[0]);
        ml.rows = next_multiple_u32(ml.height, blk[1]);
        ml.depth_pitch = three_d ? slices_padded : 1u;
        ml.offset = 0;
        ml.in_tail = false;
        out.mips.push_back(ml);
        slice_size = uint64_t(ml.pitch) * ml.rows * bpe * samples;
    } else {
        uint32_t tail_max[3] = {blk[0], blk[1], blk[2]};
        if (thick) {
            if (block_log2 % 3u == 0u) tail_max[1] >>= 1;
            else if (block_log2 % 3u == 1u) tail_max[0] >>= 1;
            else tail_max[2] >>= 1;
        } else {
            tail_max[0] >>= 1;
        }

        const uint32_t effective = thick ? (block_log2 - (block_log2 - 8u) / 3u) : block_log2;
        uint32_t max_in_tail = 0;
        if (effective == 8u) max_in_tail = 0;
        else if (effective <= 11u) max_in_tail = 1u + (1u << (effective - 9u));
        else max_in_tail = effective - 4u;

        uint32_t fixed[3] = {tail_max[0], tail_max[1], tail_max[2]};
        if (swizzle_is_z_order(swizzle) && element_log2 <= 1u) {
            const auto& b = kBlock256_2d[element_log2];
            fixed[0] /= (b[0] / kBlock256_2d[2][0]);
            fixed[1] /= (b[1] / kBlock256_2d[2][1]);
        }

        std::vector<uint64_t> std_sizes;
        std_sizes.reserve(mips);
        for (uint32_t i = 0; i < mips; ++i) {
            const uint32_t w = padded_dim_elems(width, i, block_texels);
            const uint32_t h = padded_dim_elems(height, i, block_texels);
            if (w <= fixed[0] && h <= fixed[1] && (mips - i) <= max_in_tail) {
                first_tail_mip = i;
                slice_size += block_bytes / blk[2];
                break;
            }
            const uint32_t pitch = next_multiple_u32(w, blk[0]);
            const uint32_t rows = next_multiple_u32(h, blk[1]);
            const uint32_t m_depth = thick ? padded_dim_elems(depth, i, 1u) : 1u;
            const uint32_t d_pad = next_multiple_u32(m_depth, blk[2]);
            const uint64_t one = uint64_t(pitch) * rows * bpe;
            slice_size += one;
            std_sizes.push_back(one * blk[2]);
            MipLayout ml{};
            ml.width = dim_elems(width, i, block_texels);
            ml.height = dim_elems(height, i, block_texels);
            ml.depth = three_d ? dim_elems(depth, i, 1u) : 1u;
            ml.pitch = pitch;
            ml.rows = rows;
            ml.depth_pitch = three_d ? d_pad : 1u;
            ml.offset = 0;
            ml.in_tail = false;
            out.mips.push_back(ml);
        }

        uint64_t off = (first_tail_mip < mips) ? block_bytes : 0ull;
        for (int i = static_cast<int>(first_tail_mip) - 1; i >= 0; --i) {
            out.mips[static_cast<size_t>(i)].offset = off;
            off += std_sizes[static_cast<size_t>(i)];
        }

        const uint32_t micro_w = thick ? kBlock256_3d[element_log2][0] : kBlock256_2d[element_log2][0];
        const uint32_t micro_h = thick ? kBlock256_3d[element_log2][1] : kBlock256_2d[element_log2][1];
        uint32_t pitch = tail_max[0];
        uint32_t rows = tail_max[1];
        for (uint32_t i = first_tail_mip; i < mips; ++i) {
            const uint32_t m_idx = max_in_tail - 1u - (i - first_tail_mip);
            const uint32_t t_off = (m_idx > 6u) ? (16u << m_idx) : (m_idx << 8u);
            uint32_t x = 0, y = 0;
            for (uint32_t b = 0; b < 6u; ++b) {
                x |= ((t_off >> (9u + 2u * b)) & 1u) << b;
                y |= ((t_off >> (8u + 2u * b)) & 1u) << b;
            }
            if (block_log2 & 1u) {
                std::swap(x, y);
                if (element_log2 & 1u) {
                    y = (y << 1u) | (x & 1u);
                    x >>= 1u;
                }
            }
            MipLayout ml{};
            ml.width = dim_elems(width, i, block_texels);
            ml.height = dim_elems(height, i, block_texels);
            ml.depth = three_d ? dim_elems(depth, i, 1u) : 1u;
            ml.pitch = pitch;
            ml.rows = rows;
            ml.depth_pitch = thick ? next_multiple_u32(padded_dim_elems(depth, i, 1u), kBlock256_3d[element_log2][2]) : 1u;
            ml.offset = 0;
            ml.in_tail = true;
            ml.tail_offset = t_off;
            ml.tail_x = x * micro_w;
            ml.tail_y = y * micro_h;
            out.mips.push_back(ml);
            pitch = std::max(pitch >> 1u, micro_w);
            rows = std::max(rows >> 1u, micro_h);
        }
    }

    const uint64_t slab = thick ? uint64_t(blk[2]) : 1ull;
    out.block[0] = blk[0];
    out.block[1] = blk[1];
    out.block[2] = blk[2];
    out.thick = thick;
    out.slice_size = slice_size * slab;
    out.slices = slices_padded / blk[2];
    out.size = out.slice_size * out.slices;
    out.alignment = block_bytes;
    out.first_tail_mip = first_tail_mip;

    if (!swizzle_is_xor(swizzle) && samples == 1u) {
        const size_t kind = thick ? 2u : (swizzle_is_display(swizzle) ? 1u : 0u);
        out.pattern = shared_pattern(kind, element_log2, block_log2);
    } else {
        out.pattern = nullptr;
    }
    return true;
}

}  // namespace gabriela::gfx10
