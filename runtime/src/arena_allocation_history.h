#pragma once

// DRED-style tracking of live and recently freed D3D12 sub-allocations (arena buffers,
// descriptor heaps, shaders, placement heaps, placed buffers, title windows) and non-arena
// standalone BDA buffers. VK_EXT_device_address_binding_report sees only whole Vulkan objects
// (such as the single multi-GiB arena VkBuffer), so this table resolves faults down to the
// owning—or recently released—D3D12 allocation inside the arena.

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <string>

namespace gabriela {

class ArenaAllocationHistory {
public:
    enum class Kind : std::uint8_t {
        buffer,
        descriptor_heap,
        shader,
        heap,
        placed_buffer,
        title_window,
        non_arena_buffer,
    };

    struct Entry {
        std::uint64_t base = 0;      // arena offset when in_arena == true, absolute VA otherwise
        std::uint64_t size = 0;
        std::uint64_t detail_va = 0; // title VA for title_window, 0 otherwise
        Kind kind = Kind::buffer;
        bool in_arena = true;
        std::uint64_t seq = 0;
        double alloc_at_s = 0.0;
        double freed_at_s = 0.0;     // 0 while live
    };

    static constexpr std::size_t kMaxFreed = 8192;

    static const char* kind_name(Kind k) noexcept {
        switch (k) {
        case Kind::buffer: return "buffer";
        case Kind::descriptor_heap: return "descriptor_heap";
        case Kind::shader: return "shader";
        case Kind::heap: return "heap";
        case Kind::placed_buffer: return "placed_buffer";
        case Kind::title_window: return "title_window";
        case Kind::non_arena_buffer: return "non_arena_buffer";
        default: return "unknown";
        }
    }

    void record_alloc(std::uint64_t base, std::uint64_t size, Kind kind, bool in_arena,
                      std::uint64_t detail_va = 0) {
        if (!size) return;
        const double now = now_s();
        std::lock_guard lock(mutex_);
        Entry e{base, size, detail_va, kind, in_arena, ++seq_, now, 0.0};
        auto& live = in_arena ? live_arena_ : live_non_arena_;
        live.emplace(base, e);
    }

    // Updates an existing live arena entry's classification (for instance, promoting an
    // arena_buffer allocation into title_window with its source title VA).
    void annotate(std::uint64_t base, Kind expected_kind, bool in_arena, Kind new_kind, std::uint64_t detail_va) {
        std::lock_guard lock(mutex_);
        auto& live = in_arena ? live_arena_ : live_non_arena_;
        auto [first, last] = live.equal_range(base);
        for (auto it = first; it != last; ++it) {
            if (it->second.kind != expected_kind) continue;
            it->second.kind = new_kind;
            it->second.detail_va = detail_va;
            return;
        }
    }

    void record_free(std::uint64_t base, std::uint64_t size, Kind kind, bool in_arena) {
        if (!size) return;
        const double now = now_s();
        std::lock_guard lock(mutex_);
        auto& live = in_arena ? live_arena_ : live_non_arena_;
        Entry freed{base, size, 0, kind, in_arena, ++seq_, now, now};
        auto [first, last] = live.equal_range(base);
        for (auto it = first; it != last; ++it) {
            // title_window entries originate as buffer allocations, so match title_window when
            // arena_release arrives with Kind::buffer.
            const bool match_kind =
                it->second.kind == kind || (kind == Kind::buffer && it->second.kind == Kind::title_window);
            if (!match_kind || it->second.size != size) continue;
            freed = it->second;
            freed.freed_at_s = now;
            live.erase(it);
            break;
        }
        push_freed_locked(freed);
    }

    void record_free_by_base(std::uint64_t base, Kind kind, bool in_arena) {
        const double now = now_s();
        std::lock_guard lock(mutex_);
        auto& live = in_arena ? live_arena_ : live_non_arena_;
        auto [first, last] = live.equal_range(base);
        for (auto it = first; it != last; ++it) {
            if (it->second.kind != kind) continue;
            Entry freed = it->second;
            freed.freed_at_s = now;
            live.erase(it);
            push_freed_locked(freed);
            return;
        }
    }

    // Formats live containing/flanking and recently freed allocations overlapping the reported
    // fault page. Uses try_to_lock so fault dumping never deadlocks if another thread crashed
    // while holding the history lock.
    std::string report(std::uint64_t fault_va, std::uint64_t precision,
                       std::uint64_t arena_base, std::uint64_t arena_size) const {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return "  allocation history busy (lock held during fault)\n";
        std::string out;
        const std::uint64_t align = precision > 1 ? precision : 1;
        const auto align_range = [align](std::uint64_t addr, std::uint64_t& lo, std::uint64_t& hi) {
            lo = (align & (align - 1)) == 0 ? (addr & ~(align - 1)) : (addr - (addr % align));
            hi = (UINT64_MAX - lo < align) ? UINT64_MAX : (lo + align);
        };
        const auto end_of = [](const Entry& e) {
            return (e.size > UINT64_MAX - e.base) ? UINT64_MAX : (e.base + e.size);
        };
        const double now = now_s();

        const bool in_arena_range = arena_base && arena_size && fault_va >= arena_base &&
                                    (fault_va - arena_base) < arena_size;
        if (in_arena_range) {
            const std::uint64_t off = fault_va - arena_base;
            std::uint64_t lo = 0, hi = 0;
            align_range(off, lo, hi);
            char hdr[128];
            std::snprintf(hdr, sizeof(hdr),
                          "  arena offset 0x%" PRIx64 " (base=0x%" PRIx64 ", %zu live, %zu freed tracked):\n",
                          off, arena_base, live_arena_.size(), freed_arena_count_locked());
            out += hdr;
            out += describe_domain_locked(live_arena_, freed_, /*want_arena=*/true, off, lo, hi, end_of, now);
        }
        if (!in_arena_range || !live_non_arena_.empty()) {
            std::uint64_t lo = 0, hi = 0;
            align_range(fault_va, lo, hi);
            std::string non_arena =
                describe_domain_locked(live_non_arena_, freed_, /*want_arena=*/false, fault_va, lo, hi, end_of, now);
            if (!non_arena.empty()) {
                if (!in_arena_range) {
                    char hdr[128];
                    std::snprintf(hdr, sizeof(hdr), "  non-arena VA 0x%" PRIx64 " (%zu live):\n",
                                  fault_va, live_non_arena_.size());
                    out += hdr;
                }
                out += non_arena;
            }
        }
        return out;
    }

private:
    double now_s() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count();
    }

    void push_freed_locked(const Entry& e) {
        freed_.push_back(e);
        if (freed_.size() > kMaxFreed) freed_.pop_front();
    }

    std::size_t freed_arena_count_locked() const noexcept {
        std::size_t count = 0;
        for (const Entry& e : freed_) count += e.in_arena ? 1 : 0;
        return count;
    }

    template<typename EndFn>
    static std::string format_entry(const char* status, const Entry& e, std::uint64_t target,
                                    EndFn&& end_of, double now) {
        const std::uint64_t end = end_of(e);
        const char* rel = "before";
        std::uint64_t dist = 0;
        if (target >= e.base && target < end) {
            rel = "into";
            dist = target - e.base;
        } else if (target >= end) {
            rel = "past end of";
            dist = target - end;
        } else {
            rel = "before";
            dist = e.base - target;
        }
        char detail[64]{};
        if (e.detail_va) std::snprintf(detail, sizeof(detail), " title_va=0x%" PRIx64, e.detail_va);
        char age[64]{};
        if (e.freed_at_s > 0.0) {
            const double ago = std::max(0.0, now - e.freed_at_s);
            std::snprintf(age, sizeof(age), " freed %.2fs ago", ago);
        }
        char line[320];
        std::snprintf(line, sizeof(line),
                      "    %s: %s%s [%s0x%" PRIx64 "..0x%" PRIx64 ") size=0x%" PRIx64 " (0x%" PRIx64 " %s)%s\n",
                      status, kind_name(e.kind), detail, e.in_arena ? "off=" : "va=",
                      e.base, end, e.size, dist, rel, age);
        return line;
    }

    template<typename EndFn>
    static std::string describe_domain_locked(const std::multimap<std::uint64_t, Entry>& live,
                                              const std::deque<Entry>& freed, bool want_arena,
                                              std::uint64_t target, std::uint64_t lo, std::uint64_t hi,
                                              EndFn&& end_of, double now) {
        const auto overlaps = [&](const Entry& e) {
            return e.size > 0 && e.base < hi && end_of(e) > lo;
        };
        const auto inside = [&](const Entry& e) {
            return e.size > 0 && target >= e.base && (target - e.base) < e.size;
        };
        std::string out;
        int containing = 0;
        const Entry* below = nullptr;
        const Entry* above = nullptr;
        for (const auto& [base, e] : live) {
            if (overlaps(e)) {
                if (containing++ < 16) {
                    out += format_entry(inside(e) ? "live, containing" : "live, on page", e, target, end_of, now);
                }
                continue;
            }
            const std::uint64_t end = end_of(e);
            if (end <= lo && (!below || end > end_of(*below))) below = &e;
            if (base >= hi && (!above || base < above->base)) above = &e;
        }
        if (below) out += format_entry("live, nearest below", *below, target, end_of, now);
        if (above) out += format_entry("live, nearest above", *above, target, end_of, now);
        int freed_hits = 0;
        for (auto it = freed.rbegin(); it != freed.rend() && freed_hits < 16; ++it) {
            if (it->in_arena != want_arena || !overlaps(*it)) continue;
            out += format_entry(inside(*it) ? "freed, held it" : "freed, held page", *it, target, end_of, now);
            ++freed_hits;
        }
        if (!containing && !freed_hits && !below && !above && want_arena)
            out += "    no live or recently freed sub-allocations recorded at this offset\n";
        return out;
    }

    mutable std::mutex mutex_;
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    std::multimap<std::uint64_t, Entry> live_arena_;
    std::multimap<std::uint64_t, Entry> live_non_arena_;
    std::deque<Entry> freed_;
    std::uint64_t seq_ = 0;
};

}  // namespace gabriela
