// Shared IUnknown/ID3D12Object/ID3D12DeviceChild implementation for the Vulkan-backed D3D12 COM objects
// (d3d12_com.cpp, d3d12_vulkan_device.cpp). Private to the runtime; include after the generated d3d12_stubs.h.
#pragma once

#include <windows.h>
#include <d3d12.h>

#include "d3d12_slot133_diag.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <utility>
#include <vector>

namespace rt::d3d12 {

void stub(const char* method);

namespace detail {

inline constexpr std::uint64_t kObjectLiveMagic = 0x4C454F4E49444131ull;
inline constexpr std::uint64_t kObjectDeadMagic = 0xDEAD4C454F4E4944ull;

inline bool is_canonical_user_ptr(std::uintptr_t p, bool aligned = true) noexcept {
    return p >= 0x10000ull && p < 0x0000800000000000ull && (!aligned || (p & 7ull) == 0);
}

inline std::uint64_t read_u64_volatile(const void* addr) noexcept {
    std::uint8_t buf[8]{};
    const volatile unsigned char* p = static_cast<const volatile unsigned char*>(addr);
    for (std::size_t i = 0; i < 8; ++i) buf[i] = p[i];
    std::uint64_t val = 0;
    std::memcpy(&val, buf, sizeof(val));
    return val;
}

inline bool is_readable_protection(DWORD protect) noexcept {
    if (!protect || (protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    switch (protect & 0xffu) {
        case PAGE_READONLY:
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
        case PAGE_EXECUTE_READ:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            return true;
        default:
            return false;
    }
}

inline bool is_readable_committed_span(const void* addr, std::size_t len) noexcept {
    const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(addr);
    constexpr std::uintptr_t kMax = 0x00007FFFFFFFFFFFull;
    if (len == 0 || start < 0x10000ull || start > kMax || (len - 1) > (kMax - start)) return false;
    std::size_t got = 0;
    while (got < len) {
        const std::uintptr_t cur = start + got;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
        if (mbi.State != MEM_COMMIT || !is_readable_protection(mbi.Protect)) return false;
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const std::uintptr_t rsize = static_cast<std::uintptr_t>(mbi.RegionSize);
        if (cur < base || rsize == 0 || cur - base >= rsize) return false;
        const std::uintptr_t avail = rsize - (cur - base);
        const std::size_t step = avail >= (len - got) ? (len - got) : static_cast<std::size_t>(avail);
        if (step == 0) return false;
        got += step;
    }
    return true;
}

inline bool try_read_u64_guarded(const void* addr, std::uint64_t& out) noexcept {
    if (!is_readable_committed_span(addr, 8)) return false;
    std::uint8_t buf[8]{};
#ifdef _MSC_VER
    __try {
        const volatile unsigned char* p = static_cast<const volatile unsigned char*>(addr);
        for (std::size_t i = 0; i < 8; ++i) buf[i] = p[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#else
    const volatile unsigned char* p = static_cast<const volatile unsigned char*>(addr);
    for (std::size_t i = 0; i < 8; ++i) buf[i] = p[i];
#endif
    std::memcpy(&out, buf, sizeof(out));
    return true;
}

inline void format_guid(const GUID* g, char* buf, std::size_t cap) noexcept {
    if (!g) {
        std::snprintf(buf, cap, "<null>");
        return;
    }
    std::snprintf(buf, cap, "{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
                  static_cast<unsigned long>(g->Data1), g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2],
                  g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

inline const char* diagnostic_hint(std::uintptr_t self_addr, std::uintptr_t vptr, std::uintptr_t expected,
                                   std::uint64_t magic, ULONG refs) noexcept {
    if (!is_canonical_user_ptr(self_addr)) return "non-canonical/unaligned this pointer";
    if (magic == kObjectDeadMagic) return "use-after-free (kDeadMagic)";
    if (vptr == 0x3f8000003f800000ull) return "heap/float-pair overwrite (0x3f8000003f800000)";
    if (!is_canonical_user_ptr(vptr)) return "non-canonical/invalid vptr (#GP / AV)";
    if (expected != 0 && vptr != expected) return "vptr mismatch against expected vtable";
    if (magic != kObjectLiveMagic) return "corrupt object magic canary";
    if (refs == 0 || refs >= 0x10000000u) return "corrupt or zero refcount";
    return "corrupt object header";
}

#ifdef _MSC_VER
__declspec(noinline)
#else
__attribute__((noinline))
#endif
inline void report_corrupt_object_impl(const char* site, const void* obj, std::uintptr_t vptr, std::uintptr_t expected,
                                       std::uint64_t magic, ULONG refs, const GUID& ktag, const GUID* riid, void** out,
                                       const void* device_ptr) noexcept {
    static thread_local bool in_report = false;
    if (in_report) return;
    struct Guard {
        bool& flag;
        ~Guard() { flag = false; }
    } guard{in_report};
    in_report = true;

    const std::uintptr_t self_addr = reinterpret_cast<std::uintptr_t>(obj);
    const char* hint = diagnostic_hint(self_addr, vptr, expected, magic, refs);
    char ktag_str[48]{};
    char riid_str[48]{};
    format_guid(&ktag, ktag_str, sizeof(ktag_str));
    format_guid(riid, riid_str, sizeof(riid_str));

    std::fprintf(stderr,
                 "[rt] diag: CORRUPT COM OBJECT at %s tid=%lu obj=%p vptr=0x%016llx expected=0x%016llx "
                 "magic=0x%016llx refs=%lu device=%p kTag=%s riid=%s out=%p hint=\"%s\"\n",
                 site ? site : "<unknown>", static_cast<unsigned long>(GetCurrentThreadId()), obj,
                 static_cast<unsigned long long>(vptr), static_cast<unsigned long long>(expected),
                 static_cast<unsigned long long>(magic), static_cast<unsigned long>(refs), device_ptr, ktag_str,
                 riid_str, static_cast<const void*>(out), hint);

    // Dump 64 bytes (8 qwords) of `this` and 24 bytes (3 qwords) of `vptr` if committed and readable.
    std::uint64_t obj_qw[8]{};
    bool obj_ok[8]{};
    for (int i = 0; i < 8; ++i) {
        const void* p = reinterpret_cast<const std::uint8_t*>(obj) + static_cast<std::size_t>(i) * 8;
        obj_ok[i] = try_read_u64_guarded(p, obj_qw[i]);
    }
    std::fprintf(stderr, "[rt] diag:   obj[0..63]:");
    for (int i = 0; i < 8; ++i) {
        if (obj_ok[i]) std::fprintf(stderr, " [%d]=0x%016llx", i * 8, static_cast<unsigned long long>(obj_qw[i]));
        else std::fprintf(stderr, " [%d]=<unreadable>", i * 8);
    }
    std::fprintf(stderr, "\n");

    std::uint64_t vt_qw[3]{};
    bool vt_ok[3]{};
    for (int i = 0; i < 3; ++i) {
        const void* p = reinterpret_cast<const void*>(vptr + static_cast<std::uintptr_t>(i) * 8);
        vt_ok[i] = is_canonical_user_ptr(vptr) && try_read_u64_guarded(p, vt_qw[i]);
    }
    std::fprintf(stderr, "[rt] diag:   vptr[0..23]:");
    for (int i = 0; i < 3; ++i) {
        if (vt_ok[i]) std::fprintf(stderr, " [%d]=0x%016llx", i * 8, static_cast<unsigned long long>(vt_qw[i]));
        else std::fprintf(stderr, " [%d]=<unreadable>", i * 8);
    }
    std::fprintf(stderr, "\n");

    const auto& s = rt::d3d12_xs::g_slot133_diag;
    if (s.active) {
        std::fprintf(stderr,
                     "[rt] diag:   slot133 mode=%u stage=%s va=0x%llx dim=%u width=%llu height=%u fmt=%u "
                     "layout=%u xbox_flags=0x%x pc_flags=0x%x state=0x%x riid=%p out=%p res=%p\n",
                     static_cast<unsigned>(s.arg_mode), s.stage ? s.stage : "",
                     static_cast<unsigned long long>(s.va), static_cast<unsigned>(s.dimension),
                     static_cast<unsigned long long>(s.width), static_cast<unsigned>(s.height),
                     static_cast<unsigned>(s.format), static_cast<unsigned>(s.layout),
                     static_cast<unsigned>(s.xbox_flags), static_cast<unsigned>(s.pc_flags),
                     static_cast<unsigned>(s.state), s.riid, static_cast<const void*>(s.out), s.resource);
    }
    std::fflush(stderr);

    if (const auto trace_fn = rt::d3d12_xs::g_slot133_trace_fn.load(std::memory_order_acquire)) {
        char json[1024]{};
        std::snprintf(json, sizeof(json),
                      "\"tid\":%lu,\"site\":\"%s\",\"obj\":\"0x%llx\",\"vptr\":\"0x%llx\","
                      "\"expected\":\"0x%llx\",\"magic\":\"0x%llx\",\"refs\":%lu,\"ktag\":\"%s\","
                      "\"riid\":\"%s\",\"hint\":\"%s\",\"slot133_active\":%s,\"va\":\"0x%llx\","
                      "\"stage\":\"%s\"",
                      static_cast<unsigned long>(GetCurrentThreadId()), site ? site : "",
                      static_cast<unsigned long long>(self_addr), static_cast<unsigned long long>(vptr),
                      static_cast<unsigned long long>(expected), static_cast<unsigned long long>(magic),
                      static_cast<unsigned long>(refs), ktag_str, riid_str, hint, s.active ? "true" : "false",
                      static_cast<unsigned long long>(s.va), (s.active && s.stage) ? s.stage : "");
        trace_fn("slot133_object_corrupt", json);
    }
}

}  // namespace detail

// IUnknown and ID3D12Object for one implementation class. QueryInterface answers the listed public interfaces
// and the class's private Derived::kTag (which returns the implementation itself); anything else is logged with
// its IID and refused, as docs/d3d12_vulkan.md section 3.1 asks.
template<class Derived, class Stubs, class... Interfaces>
class Object : public Stubs {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    // Adds a reference unless the count already reached zero (the object is being destroyed). For a caller that found
    // the object through a registry it does not own a reference to; the registry entry must still be locked then.
    bool try_add_ref() {
        ULONG count = refs_.load();
        while (count) {
            if (refs_.compare_exchange_weak(count, count + 1)) return true;
        }
        return false;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --refs_;
        if (!left) delete static_cast<Derived*>(this);
        return left;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (riid == Derived::kTag) {
            *out = static_cast<Derived*>(this);
        } else if (riid == __uuidof(IUnknown) || ((riid == __uuidof(Interfaces)) || ...)) {
            *out = static_cast<Stubs*>(this);  // one inheritance chain: every interface shares this pointer
        } else {
            const auto& s = rt::d3d12_xs::g_slot133_diag;
            if (s.active) {
                std::fprintf(stderr,
                             "[rt] d3d12: QueryInterface: unknown IID "
                             "{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x} "
                             "(slot133 mode=%u stage=%s va=0x%llx dim=%u width=%llu height=%u "
                             "flags=0x%x/0x%x state=0x%x obj=%p out=%p)\n",
                             static_cast<unsigned long>(riid.Data1), riid.Data2, riid.Data3, riid.Data4[0],
                             riid.Data4[1], riid.Data4[2], riid.Data4[3], riid.Data4[4], riid.Data4[5], riid.Data4[6],
                             riid.Data4[7], static_cast<unsigned>(s.arg_mode), s.stage ? s.stage : "",
                             static_cast<unsigned long long>(s.va), static_cast<unsigned>(s.dimension),
                             static_cast<unsigned long long>(s.width), static_cast<unsigned>(s.height),
                             static_cast<unsigned>(s.xbox_flags), static_cast<unsigned>(s.pc_flags),
                             static_cast<unsigned>(s.state), static_cast<const void*>(this),
                             static_cast<const void*>(out));
            } else {
                std::fprintf(stderr,
                             "[rt] d3d12: QueryInterface: unknown IID "
                             "{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}\n",
                             static_cast<unsigned long>(riid.Data1), riid.Data2, riid.Data3, riid.Data4[0],
                             riid.Data4[1], riid.Data4[2], riid.Data4[3], riid.Data4[4], riid.Data4[5], riid.Data4[6],
                             riid.Data4[7]);
            }
            return E_NOINTERFACE;
        }
        verify_live_state("Object::QueryInterface(before AddRef)", &riid, out);
        AddRef();
        return S_OK;
    }

    static constexpr std::uint64_t kLiveMagic = detail::kObjectLiveMagic;
    static constexpr std::uint64_t kDeadMagic = detail::kObjectDeadMagic;

    void seal_expected_vptr() const noexcept {
        const std::uintptr_t vptr = static_cast<std::uintptr_t>(detail::read_u64_volatile(this));
        if (!detail::is_canonical_user_ptr(vptr)) return;
        std::uintptr_t expected = expected_vptr_.load(std::memory_order_acquire);
        if (expected == 0) {
            expected_vptr_.compare_exchange_strong(expected, vptr, std::memory_order_acq_rel,
                                                   std::memory_order_acquire);
        } else if (vptr != expected) [[unlikely]] {
            const std::uint64_t magic = detail::read_u64_volatile(&magic_);
            const ULONG refs = refs_.load(std::memory_order_relaxed);
            report_corrupt_object("seal_expected_vptr", vptr, expected, magic, refs, nullptr, nullptr, nullptr);
        }
    }

    bool verify_live_state(const char* site, const GUID* riid = nullptr, void** out = nullptr,
                           const void* device_ptr = nullptr) const noexcept {
        const std::uintptr_t self_addr = reinterpret_cast<std::uintptr_t>(this);
        if (!detail::is_canonical_user_ptr(self_addr)) [[unlikely]] {
            report_corrupt_object(site, 0, expected_vptr_.load(std::memory_order_relaxed), 0, 0, riid, out,
                                  device_ptr);
            return false;
        }
        const std::uintptr_t vptr = static_cast<std::uintptr_t>(detail::read_u64_volatile(this));
        const std::uint64_t magic = detail::read_u64_volatile(&magic_);
        const ULONG refs = refs_.load(std::memory_order_relaxed);
        const std::uintptr_t expected = expected_vptr_.load(std::memory_order_acquire);
        const bool ok = detail::is_canonical_user_ptr(vptr) && (expected == 0 || vptr == expected) &&
                        magic == kLiveMagic && refs != 0 && refs < 0x10000000u;
        if (!ok) [[unlikely]] {
            report_corrupt_object(site, vptr, expected, magic, refs, riid, out, device_ptr);
            return false;
        }
        if (expected == 0) [[unlikely]] {
            latch_expected_vptr_once(vptr);
        }
        return true;
    }

    // Private data (ID3D12Object): bytes, or with SetPrivateDataInterface an interface the object holds a reference
    // to until the entry is replaced, removed or the object dies. GetPrivateData hands such an interface back with a
    // reference added, as D3D12 does. The answers are the host runtime's (d3d12_private_data_test, RTX 3060 /
    // 610.88, on the device and four child objects): a buffer too small for the entry gets DXGI_ERROR_MORE_DATA and
    // the size it needs; SetPrivateData with null data removes the entry whatever the size, S_OK when there was one
    // and S_FALSE when there wasn't; zero bytes with data keep an empty entry; SetPrivateDataInterface with null
    // keeps a pointer-sized entry that reads back as null.
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override {
        if (!size) return E_INVALIDARG;
        std::lock_guard lock(data_mutex_);
        for (const auto& entry : data_) {
            if (entry.key != guid) continue;
            const UINT bytes = entry.is_interface ? UINT(sizeof(IUnknown*)) : UINT(entry.bytes.size());
            if (data && *size < bytes) {
                *size = bytes;  // the size to retry with
                return DXGI_ERROR_MORE_DATA;
            }
            if (data) {
                if (entry.is_interface) {
                    if (entry.object) entry.object->AddRef();
                    std::memcpy(data, &entry.object, sizeof(IUnknown*));
                } else if (bytes) {
                    std::memcpy(data, entry.bytes.data(), bytes);
                }
            }
            *size = bytes;
            return S_OK;
        }
        *size = 0;
        return DXGI_ERROR_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override {
        if (!data) return remove(guid) ? S_OK : S_FALSE;
        PrivateData entry{guid, {}, nullptr, false};
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        entry.bytes.assign(bytes, bytes + size);
        store(std::move(entry));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* object) override {
        IUnknown* held = const_cast<IUnknown*>(object);
        if (held) held->AddRef();
        store(PrivateData{guid, {}, held, true});
        return S_OK;
    }

    // SetName is SetPrivateData with WKPDID_D3DDebugObjectNameW and the name with its terminator, as D3D12 documents
    // and the host runtime does: GetPrivateData reads it back (an empty name is a 2-byte entry), and the narrow
    // WKPDID_D3DDebugObjectName is not touched. A null name, which the host runtime faults on, changes nothing.
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override {
        if (!name) return E_INVALIDARG;
        return SetPrivateData(kDebugObjectNameW, UINT((std::wcslen(name) + 1) * sizeof(wchar_t)), name);
    }

    // WKPDID_D3DDebugObjectNameW (d3dcommon.h), spelled out so nothing needs dxguid.lib.
    static constexpr GUID kDebugObjectNameW{0x4cca5fd8, 0x921f, 0x42c8,
                                            {0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41}};

    // The implementation behind a public interface pointer, or null when it is not a T. No reference is added.
    template<class T>
    static T* from(IUnknown* object) {
        if (!object) return nullptr;
        void* implementation = nullptr;
        if (FAILED(object->QueryInterface(T::kTag, &implementation))) return nullptr;
        static_cast<T*>(implementation)->Release();  // the caller holds its own reference
        return static_cast<T*>(implementation);
    }

protected:
    virtual ~Object() {
        const std::uint64_t dead = kDeadMagic;
        auto* dst = reinterpret_cast<volatile unsigned char*>(&magic_);
        const auto* src = reinterpret_cast<const unsigned char*>(&dead);
        for (std::size_t i = 0; i < sizeof(dead); ++i) dst[i] = src[i];
        for (auto& entry : data_)
            if (entry.object) entry.object->Release();
    }

private:
    struct PrivateData {
        GUID key;
        std::vector<std::uint8_t> bytes;
        IUnknown* object;  // SetPrivateDataInterface: one reference held (null for a null interface)
        bool is_interface;  // set by SetPrivateDataInterface, even with null: reads back as a pointer
    };

    // Takes the entry for `key` out; true when there was one. The interface it held is released after the lock is
    // dropped, since its Release may run arbitrary code.
    bool remove(REFGUID key) { return replace(key, nullptr); }
    void store(PrivateData entry) {
        const GUID key = entry.key;
        replace(key, &entry);
    }
    bool replace(REFGUID key, PrivateData* entry) {
        IUnknown* released = nullptr;
        bool found = false;
        {
            std::lock_guard lock(data_mutex_);
            for (auto it = data_.begin(); it != data_.end(); ++it) {
                if (it->key != key) continue;
                released = it->object;
                data_.erase(it);
                found = true;
                break;
            }
            if (entry) data_.push_back(std::move(*entry));
        }
        if (released) released->Release();
        return found;
    }

#ifdef _MSC_VER
    __declspec(noinline)
#else
    __attribute__((noinline))
#endif
    static void latch_expected_vptr_once(std::uintptr_t vptr) noexcept {
        if (!detail::is_readable_committed_span(reinterpret_cast<const void*>(vptr), 24)) return;
        std::uintptr_t zero = 0;
        expected_vptr_.compare_exchange_strong(zero, vptr, std::memory_order_acq_rel, std::memory_order_acquire);
    }

#ifdef _MSC_VER
    __declspec(noinline)
#else
    __attribute__((noinline))
#endif
    void report_corrupt_object(const char* site, std::uintptr_t vptr, std::uintptr_t expected, std::uint64_t magic,
                               ULONG refs, const GUID* riid, void** out, const void* device_ptr) const noexcept {
        detail::report_corrupt_object_impl(site, this, vptr, expected, magic, refs, Derived::kTag, riid, out,
                                             device_ptr);
    }

    std::uint64_t magic_{kLiveMagic};
    std::atomic<ULONG> refs_{1};
    std::mutex data_mutex_;
    std::vector<PrivateData> data_;
    static inline std::atomic<std::uintptr_t> expected_vptr_{0};
};

// An ID3D12DeviceChild: holds a reference to its device, as D3D12 children do, and GetDevice returns it. When the
// device sits behind the Xbox-ABI proxy, the reference is to the proxy, so the game never sees the inner device.
template<class Derived, class Stubs, class... Interfaces>
class Child : public Object<Derived, Stubs, Interfaces...> {
public:
    void attach_device(IUnknown* device) {
        if (device) device->AddRef();
        if (device_) device_->Release();
        device_ = device;
    }

    IUnknown* attached_device() const { return device_; }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return device_ ? device_->QueryInterface(riid, out) : E_NOINTERFACE;
    }

protected:
    ~Child() override {
        if (device_) device_->Release();
    }

private:
    IUnknown* device_ = nullptr;
};

template<class T>
HRESULT hand_out(T* object, REFIID riid, void** out) {
    if (!object) {
        if (out) *out = nullptr;
        return E_POINTER;
    }
    const void* dev = nullptr;
    if constexpr (requires(const T* t) { t->attached_device(); }) {
        if (detail::is_canonical_user_ptr(reinterpret_cast<std::uintptr_t>(object))) {
            dev = object->attached_device();
        }
    }
    object->verify_live_state("hand_out(entry)", &riid, out, dev);
    const HRESULT hr = object->QueryInterface(riid, out);
    object->Release();
    return hr;
}

}  // namespace rt::d3d12
