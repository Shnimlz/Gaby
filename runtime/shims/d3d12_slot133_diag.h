// Zero-dependency thread-local diagnostic context for Xbox device slot 133 (CreatePlacedResourceX) ->
// CreateAtHostAddress -> Resource::QueryInterface / hand_out, shared safely with startup_trace.h without pulling
// shims/registry.cpp into standalone D3D12/COM targets.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rt::d3d12_xs {

struct Slot133DiagContext {
    bool active = false;
    std::uint8_t arg_mode = 0;  // 5 = 5-arg CreatePlacedResourceX, 6 = 6-arg fallback, 1 = direct create_at_host_address
    const char* stage = nullptr;  // static literal only
    std::uint64_t va = 0;
    std::uint32_t dimension = 0;
    std::uint64_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t format = 0;
    std::uint32_t layout = 0;
    std::uint32_t xbox_flags = 0;
    std::uint32_t pc_flags = 0;
    std::uint32_t state = 0;
    const void* riid = nullptr;
    void** out = nullptr;
    void* resource = nullptr;
};

inline thread_local Slot133DiagContext g_slot133_diag{};

class Slot133DiagScope {
public:
    explicit Slot133DiagScope(const Slot133DiagContext& next) noexcept : prev_(g_slot133_diag) {
        g_slot133_diag = next;
        g_slot133_diag.active = true;
    }

    ~Slot133DiagScope() noexcept { g_slot133_diag = prev_; }

    Slot133DiagScope(const Slot133DiagScope&) = delete;
    Slot133DiagScope& operator=(const Slot133DiagScope&) = delete;

private:
    Slot133DiagContext prev_;
};

using Slot133TraceFn = void (*)(const char* kind, const char* json_fields);
inline std::atomic<Slot133TraceFn> g_slot133_trace_fn{nullptr};

}  // namespace rt::d3d12_xs
