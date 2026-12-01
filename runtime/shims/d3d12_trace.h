#pragma once

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace rt::d3d12_trace {

inline std::atomic<bool> tracing{false};

inline void set_enabled(bool enable) noexcept {
    tracing.store(enable, std::memory_order_relaxed);
}

inline bool enabled() noexcept {
    return tracing.load(std::memory_order_relaxed);
}

// Targeted mesh diagnostics can run independently of the full API trace.
inline bool mesh_enabled() noexcept {
    static const bool enabled = [] {
        char value[2]{};
        size_t length = 0;
        return getenv_s(&length, value, "GABRIELA_TRACE_MESH") == 0 && value[0] == '1';
    }();
    return enabled;
}

inline thread_local void* xbox_pipeline_caller = nullptr;

// Shared monotonic millisecond clock (same epoch across PresentX and mesh trace).
inline const ULONGLONG start_ms = GetTickCount64();

inline unsigned long long elapsed_ms() noexcept {
    return static_cast<unsigned long long>(GetTickCount64() - start_ms);
}

// Callers supply fixed method names and outcomes only. Keep one ordered record per call across threads.
inline void record(const char* method, const char* outcome = "called") noexcept {
    if (!enabled()) return;
    static std::mutex mutex;
    static unsigned long long sequence = 0;
    const std::lock_guard lock(mutex);
    std::fprintf(stderr, "[d3d12-trace] #%llu %s %s\n", ++sequence, method, outcome);
    std::fflush(stderr);
}

inline HRESULT result(const char* method, HRESULT code) noexcept {
    record(method, code == E_NOTIMPL ? "unsupported" : FAILED(code) ? "failed" : "ok");
    return code;
}

}  // namespace rt::d3d12_trace
