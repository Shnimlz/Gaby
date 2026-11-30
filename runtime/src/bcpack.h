#pragma once
// Clean-room BCPack bitstream decoder for DirectStorage (DSTORAGE_BCPACK_MODE).
// Port of the lane-array rANS entropy model (tools/bcpack.py, tools/bcpack_calibration/src/model.rs)
// and BC1/BC5 block rebuilders using the clean-room tables in tools/bcpack_tables.py.

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

namespace gabriela::bcpack {

using Bc5History = std::array<std::optional<std::array<uint8_t, 4>>, 256>;

namespace detail {

#include "bcpack_tables.inc"

constexpr int64_t kRansL = 1LL << 24;
constexpr size_t kMaxWidth = 10;
constexpr uint32_t kPrefetchBudget = 8;
constexpr uint32_t kMaxVirtualZeros = 8;
constexpr uint8_t kHdr0 = 0;
constexpr uint8_t kHdr1 = 1;
constexpr uint8_t kHdr2 = 2;
constexpr uint8_t kProc = 3;

struct RansModel {
    bool valid = false;
    size_t w = 0;
    int64_t freq[kMaxWidth + 1]{};
    int64_t base[kMaxWidth + 1]{};
};

inline const std::array<RansModel, (kMaxWidth + 1) * 16>& models() {
    static const std::array<RansModel, (kMaxWidth + 1) * 16> table = [] {
        std::array<RansModel, (kMaxWidth + 1) * 16> out{};
        for (size_t w = 0; w <= kMaxWidth; ++w) {
            for (size_t q = 0; q < 16; ++q) {
                if (kProbTables[w][q][0] < 0) continue;
                RansModel m{};
                m.w = w;
                int64_t acc = 0;
                for (size_t p = 0; p <= w; ++p) {
                    m.freq[p] = kProbTables[w][q][p];
                    m.base[p] = acc;
                    acc += m.freq[p] * (p == 0 ? 1LL : (1LL << (p - 1)));
                }
                if (acc == 65536) {
                    m.valid = true;
                    out[w * 16 + q] = m;
                }
            }
        }
        return out;
    }();
    return table;
}

inline bool lookup(const RansModel& m, int64_t cf, int64_t& sym_out) {
    size_t p = m.w;
    while (p > 0 && cf < m.base[p]) --p;
    if (p == 0) {
        sym_out = 0;
        return true;
    }
    if (m.freq[p] == 0) return false;
    sym_out = (1LL << (p - 1)) + (cf - m.base[p]) / m.freq[p];
    return true;
}

inline int64_t advance(const RansModel& m, int64_t s, int64_t x) {
    const size_t p = (s == 0) ? 0u : static_cast<size_t>(64 - std::countl_zero(static_cast<uint64_t>(s)));
    int64_t f = m.freq[p];
    int64_t c = m.base[p] + f * (s - (p == 0 ? 0LL : (1LL << (p - 1))));
    if (c == 0) {
        f -= 1;
        c = 1;
    }
    return f * (x >> 16) + (x & 0xFFFF) - c;
}

inline bool decode_lanes(const uint8_t* raw, size_t raw_size, const uint8_t* widths, size_t nl, size_t nsym,
                         std::vector<uint16_t>& flat_out) {
    const auto& tbl = models();
    std::vector<uint8_t> ctrl(nl, kHdr0);
    std::vector<size_t> out_rem(nl, nsym);
    std::vector<size_t> w(nl, 0);
    std::vector<size_t> q(nl, 0);
    std::vector<bool> h3(nl, false);
    std::vector<bool> flush(nl, false);
    std::vector<bool> done(nl, nsym == 0);
    std::vector<bool> full(nl, false);
    std::vector<bool> held(nl, false);
    std::vector<uint32_t> vz(nl, 0);
    std::vector<int64_t> inbuf(nl, 0);
    std::vector<int64_t> sym(nl, 0);
    std::vector<int64_t> in_rem(nl, 0);
    std::vector<int64_t> p0(nl, 0);
    std::vector<int64_t> p1(nl, 0);
    std::vector<size_t> model_idx(nl, SIZE_MAX);
    std::vector<bool> slotfull(nl, false);
    std::vector<int64_t> slotval(nl, 0);
    std::vector<bool> stall(nl, false);
    std::vector<std::vector<uint16_t>> out(nl);
    for (auto& lane : out) lane.reserve(nsym);

    size_t pos = 0;
    size_t produced = 0;
    uint32_t idle = 0;

    for (;;) {
        bool all_done = true;
        for (size_t i = 0; i < nl; ++i) {
            if (!(done[i] && !slotfull[i])) {
                all_done = false;
                break;
            }
        }
        if (all_done) {
            for (size_t i = pos; i < raw_size; ++i) {
                if (raw[i] != 0) return false;
            }
            flat_out.clear();
            flat_out.reserve(nl * nsym);
            for (const auto& lane : out) {
                if (lane.size() != nsym) return false;
                flat_out.insert(flat_out.end(), lane.begin(), lane.end());
            }
            return true;
        }

        const size_t before_pos = pos;
        const size_t before_prod = produced;
        bool moved = false;

        uint32_t left = kPrefetchBudget;
        for (size_t i = 0; i < nl; ++i) {
            if (done[i] || (held[i] && slotfull[i])) {
                stall[i] = true;
                continue;
            }
            stall[i] = false;
            if (ctrl[i] == kProc) {
                p0[i] = held[i] ? advance(tbl[model_idx[i]], sym[i], p1[i]) : p1[i];
            }
            if (!full[i] && (ctrl[i] != kProc || in_rem[i] > 0)) {
                if (left == 0) {
                    stall[i] = true;
                    continue;
                }
                if (pos >= raw_size) return false;
                inbuf[i] = raw[pos++];
                full[i] = true;
                --left;
            }
            if (held[i]) {
                slotfull[i] = true;
                slotval[i] = sym[i];
                held[i] = false;
                moved = true;
            }
        }

        for (size_t i = 0; i < nl; ++i) {
            if (done[i] || stall[i]) continue;
            if (ctrl[i] == kHdr0) {
                if (!full[i]) continue;
                const int64_t h = inbuf[i];
                q[i] = static_cast<size_t>(h & 15);
                flush[i] = ((h >> 4) & 1) != 0;
                h3[i] = ((h >> 5) & 1) != 0;
                const int64_t wi = static_cast<int64_t>(widths[i]) - (h >> 6);
                w[i] = (wi >= 1 && wi <= static_cast<int64_t>(kMaxWidth)) ? static_cast<size_t>(wi) : SIZE_MAX;
                full[i] = false;
                ctrl[i] = kHdr1;
                vz[i] = 0;
                moved = true;
            } else if (ctrl[i] == kHdr1) {
                if (!full[i]) continue;
                full[i] = false;
                if (w[i] == SIZE_MAX) return false;
                const size_t midx = w[i] * 16 + q[i];
                if (!tbl[midx].valid) return false;
                model_idx[i] = midx;
                if (h3[i]) {
                    in_rem[i] = inbuf[i];
                    ctrl[i] = kHdr2;
                } else {
                    in_rem[i] = inbuf[i] + 1;
                    ctrl[i] = kProc;
                }
                moved = true;
            } else if (ctrl[i] == kHdr2) {
                if (!full[i]) continue;
                in_rem[i] = ((inbuf[i] << 8) | (in_rem[i] & 0xFF)) + 257;
                ctrl[i] = kProc;
                full[i] = false;
                moved = true;
            } else {
                int64_t st = p0[i];
                if (st < 0) return false;
                if (st < kRansL) {
                    if (in_rem[i] > 0) {
                        if (full[i]) {
                            st = (st << 8) | inbuf[i];
                            --in_rem[i];
                            full[i] = false;
                            if (in_rem[i] == 0 && flush[i]) {
                                while (st < kRansL && st != 0 && vz[i] < kMaxVirtualZeros) {
                                    st <<= 8;
                                    ++vz[i];
                                }
                            }
                        }
                    } else if (flush[i]) {
                        if (st == 0 || vz[i] >= kMaxVirtualZeros) return false;
                        while (st < kRansL && st != 0 && vz[i] < kMaxVirtualZeros) {
                            st <<= 8;
                            ++vz[i];
                        }
                    } else {
                        p1[i] = st;
                        if (out_rem[i] > 0) {
                            ctrl[i] = kHdr0;
                        } else {
                            done[i] = true;
                        }
                        moved = true;
                        continue;
                    }
                }
                const bool nxt = st > kRansL && out_rem[i] > 0;
                if (nxt) {
                    int64_t s = 0;
                    if (!lookup(tbl[model_idx[i]], st & 0xFFFF, s)) return false;
                    sym[i] = s;
                    --out_rem[i];
                    if ((s >> w[i]) != 0) return false;
                }
                if (nxt != held[i] || p1[i] != st) moved = true;
                held[i] = nxt;
                p1[i] = st;
                if (in_rem[i] == 0) {
                    if (flush[i]) {
                        if (st == kRansL) {
                            if (out_rem[i] > 0) {
                                ctrl[i] = kHdr0;
                                p0[i] = 0;
                                p1[i] = 0;
                            } else {
                                done[i] = true;
                            }
                            moved = true;
                        } else if (st > kRansL && !nxt) {
                            return false;
                        }
                    } else if (out_rem[i] == 0 && !nxt) {
                        done[i] = true;
                        moved = true;
                    }
                } else if (st == kRansL || (out_rem[i] == 0 && !nxt && st > kRansL)) {
                    return false;
                }
            }
        }

        bool ready = true;
        bool anyfull = false;
        for (size_t i = 0; i < nl; ++i) {
            if (slotfull[i]) {
                anyfull = true;
            } else if (!(done[i] && !held[i])) {
                ready = false;
                break;
            }
        }
        if (ready && anyfull) {
            for (size_t i = 0; i < nl; ++i) {
                if (slotfull[i]) {
                    out[i].push_back(static_cast<uint16_t>(slotval[i]));
                    slotfull[i] = false;
                    ++produced;
                }
            }
        }
        for (size_t i = 0; i < nl; ++i) {
            if (done[i] && held[i] && !slotfull[i]) {
                slotfull[i] = true;
                slotval[i] = sym[i];
                held[i] = false;
                moved = true;
            }
        }
        if (pos != before_pos || produced != before_prod || moved) {
            idle = 0;
        } else if (++idle > (1u << 16)) {
            return false;
        }
    }
}

inline int unzig(uint16_t v) {
    return (v & 1u) ? -static_cast<int>((v + 1u) >> 1) : static_cast<int>(v >> 1);
}

inline uint8_t pos_mod(int v, int m) {
    int r = v % m;
    if (r < 0) r += m;
    return static_cast<uint8_t>(r);
}

inline bool decode_bc1(const uint8_t* raw, size_t raw_size, uint8_t* out, size_t out_size) {
    if (out_size == 0 || (out_size & 7u) != 0) return false;
    static constexpr uint8_t kWidths[12] = {8, 8, 5, 6, 5, 5, 6, 5, 8, 8, 8, 8};
    const size_t nblocks = out_size / 8;
    std::vector<uint16_t> lanes;
    if (!decode_lanes(raw, raw_size, kWidths, 12, nblocks, lanes)) return false;

    const uint16_t* l0 = lanes.data();
    const uint16_t* l1 = l0 + nblocks;
    for (size_t i = 0; i < nblocks; ++i) {
        if (l1[i] != 0) return false;
    }

    std::vector<std::array<uint8_t, 6>> hist(nblocks);
    static constexpr int kMods[6] = {32, 64, 32, 32, 64, 32};

    for (size_t i = 0; i < nblocks; ++i) {
        const uint16_t v = l0[i];
        const size_t d = (v & 1u) ? (256u - ((v + 1u) >> 1)) : (v >> 1);
        std::array<uint8_t, 6> base{};
        if (d == 0) {
            base = {0, 0, 0, 0, 0, 0};
        } else if (i >= d) {
            base = hist[i - d];
        } else {
            const size_t entry = 256u + i - d;
            if (entry >= 256u || !kBc1History[entry].valid) return false;
            for (int k = 0; k < 6; ++k) base[k] = kBc1History[entry].e[k];
        }

        std::array<uint8_t, 6> cur{};
        for (int k = 0; k < 6; ++k) {
            const uint16_t sym = lanes[(2u + k) * nblocks + i];
            cur[k] = pos_mod(static_cast<int>(base[k]) + unzig(sym), kMods[k]);
        }
        hist[i] = cur;

        const uint16_t c0 = static_cast<uint16_t>((cur[0] << 11) | (cur[1] << 5) | cur[2]);
        const uint16_t c1 = static_cast<uint16_t>((cur[3] << 11) | (cur[4] << 5) | cur[5]);
        const uint8_t a = kBc1Quadrant[lanes[8u * nblocks + i] & 0xFFu];
        const uint8_t b = kBc1Quadrant[lanes[9u * nblocks + i] & 0xFFu];
        const uint8_t c = kBc1Quadrant[lanes[10u * nblocks + i] & 0xFFu];
        const uint8_t dd = kBc1Quadrant[lanes[11u * nblocks + i] & 0xFFu];

        uint8_t* dst = out + i * 8;
        dst[0] = static_cast<uint8_t>(c0 & 0xFFu);
        dst[1] = static_cast<uint8_t>(c0 >> 8);
        dst[2] = static_cast<uint8_t>(c1 & 0xFFu);
        dst[3] = static_cast<uint8_t>(c1 >> 8);
        dst[4] = static_cast<uint8_t>((a & 15u) | ((b & 15u) << 4));
        dst[5] = static_cast<uint8_t>((a >> 4) | ((b >> 4) << 4));
        dst[6] = static_cast<uint8_t>((c & 15u) | ((dd & 15u) << 4));
        dst[7] = static_cast<uint8_t>((c >> 4) | ((dd >> 4) << 4));
    }
    return true;
}

inline bool decode_bc5(const uint8_t* raw, size_t raw_size, uint8_t* out, size_t out_size,
                       const Bc5History* history) {
    if (out_size == 0 || out_size % 16 != 0) return false;
    static constexpr std::array<uint8_t, 12> kWidths{4, 4, 8, 8, 6, 6, 6, 6, 6, 6, 6, 6};
    const size_t elements = out_size / 8;
    std::vector<uint16_t> lanes;
    if (!decode_lanes(raw, raw_size, kWidths.data(), kWidths.size(), elements, lanes)) return false;
    const auto symbol = [&](size_t lane, size_t element) { return lanes[lane * elements + element]; };
    for (size_t i = 0; i < elements; i += 2) {
        if (symbol(1, i) || symbol(1, i + 1)) return false;
        uint16_t distance_code = 0;
        for (unsigned bit = 0; bit < 4; ++bit) {
            distance_code |= static_cast<uint16_t>(((symbol(0, i) >> bit) & 1u) << (2 * bit));
            distance_code |= static_cast<uint16_t>(((symbol(0, i + 1) >> bit) & 1u) << (2 * bit + 1));
        }
        const size_t distance = static_cast<uint8_t>(unzig(distance_code));
        const size_t block = i / 2;
        std::array<uint8_t, 4> base{128, 128, 128, 128};
        if (distance && distance <= block) {
            const uint8_t* prior = out + (block - distance) * 16;
            base = {prior[0], prior[1], prior[8], prior[9]};
        } else if (distance) {
            const size_t entry = 256 + block - distance;
            if (history && (*history)[entry]) {
                base = *(*history)[entry];
            } else {
                const std::array<uint8_t, 4>* known = nullptr;
                for (const auto& [index, endpoints] : kBc5History) {
                    if (index == entry) {
                        known = &endpoints;
                        break;
                    }
                }
                if (!known) return false;
                base = *known;
            }
        }
        for (size_t channel = 0; channel < 2; ++channel) {
            uint8_t* dst = out + block * 16 + channel * 8;
            dst[0] = static_cast<uint8_t>(base[2 * channel] + unzig(symbol(2 + channel, i)));
            dst[1] = static_cast<uint8_t>(base[2 * channel + 1] + unzig(symbol(2 + channel, i + 1)));
            uint64_t indices = 0;
            for (size_t row = 0; row < 4; ++row) {
                const size_t lane = 4 + channel * 4 + row;
                const uint64_t left = kBc5Pair[symbol(lane, i)], right = kBc5Pair[symbol(lane, i + 1)];
                indices |= (left | (right << 6)) << (row * 12);
            }
            for (size_t j = 0; j < 6; ++j) dst[2 + j] = static_cast<uint8_t>(indices >> (8 * j));
        }
    }
    return true;
}

}  // namespace detail

inline bool mode_supported(uint64_t mode) { return mode == 1 || mode == 5; }

inline size_t block_bytes(uint64_t mode) {
    switch (mode) {
    case 1:
    case 4:
        return 8;
    case 2:
    case 3:
    case 5:
    case 6:
    case 7:
        return 16;
    default:
        return 0;
    }
}

inline bool decode(uint64_t mode, const uint8_t* raw, size_t raw_size, uint8_t* out, size_t out_size,
                   const Bc5History* history = nullptr) {
    if (mode == 1) return detail::decode_bc1(raw, raw_size, out, out_size);
    if (mode == 5) return detail::decode_bc5(raw, raw_size, out, out_size, history);
    return false;
}

}  // namespace gabriela::bcpack
