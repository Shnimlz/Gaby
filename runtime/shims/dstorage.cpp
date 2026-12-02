// Xbox DirectStorage for a mapped title: DStorageGetFactory and the IDStorageFactoryX2 / IDStorageQueueX2 /
// IDStorageFileX / IDStorageStatusArrayX objects of the console API (dstorage_xs_abi.h).
//
// Served as dstorage_xs.dll, xcrdapi.dll and dstorage.dll!DStorageGetFactory; docs/directstorage.md has the evidence
// for those names, the console ABI and what each method does here. In short:
//   - OpenFile resolves kernel32.dll!CreateFileW through the shim registry, so a GAME: path goes through the
//     runtime's console path mapping and write overlay (file_system.cpp) exactly as the title's own CreateFileW.
//   - File reads can run ahead into staging on a shared pool. Each queue's worker writes the destinations and
//     reports results in order. A status entry, fence signal or event runs after all preceding requests complete.
//   - A zlib request (ZlibDecompress alone) reads its source into a staging buffer, inflates it on the worker with
//     the runtime's RFC 1950 inflater (gabriela::zlib_inflate, src/shader_library.h) and copies the result to the
//     destination only when it is exactly DestinationSize bytes; a stream that fails leaves the destination as it was.
//   - A DestinationIsPhysicalPages request resolves its 64 KiB DestinationPageArray entries through xmem.cpp
//     (xmem.h) starting at DestinationPageOffset, writing direct, memory-sourced, and zlib-inflated payloads.
//   - BC1 and BC5 decode after the optional inflate and before the destination write.
// The optional live probe delegates a bounded sample to a local GPU worker. No path uses the network.
#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "../src/bcpack.h"
#include "../src/shader_library.h"  // gabriela::zlib_inflate
#include "dstorage_xs_abi.h"
#include "shims.h"
#include "startup_trace.h"
#include "xmem.h"

using namespace dsx;
static_assert(sizeof(ULONG_PTR) == sizeof(uint64_t));

#ifdef GABRIELA_BCPACK_REFERENCE
extern "C" bool gabriela_reference_bcpack_decode(uint8_t mode, const uint8_t* source, size_t source_size,
                                                uint8_t* destination, size_t destination_size);
#endif

namespace {

// ---- Logging ------------------------------------------------------------------------------------------------------

// Process-lifetime state is allocated once and never freed: a worker thread may still run while statics are destroyed
// at exit.
std::mutex& log_mutex() {
    static auto* m = new std::mutex;
    return *m;
}

void log_once(const std::string& key, const std::string& line) {
    static auto* seen = new std::set<std::string>;
    std::lock_guard lock(log_mutex());
    if (!seen->insert(key).second) return;
    std::fprintf(stderr, "[rt] dstorage: %s\n", line.c_str());
}

// Bounded live GPU probe. The offline host worker publishes a whole, verified result before
// the queue retires a request. The normal inflater handles every miss and all error semantics.
bool try_gpu_zlib_probe(std::span<const uint8_t> source, size_t requested, std::vector<uint8_t>& output) {
    static const char* directory = std::getenv("GABRIELA_GPU_ZLIB_PROBE");
    constexpr size_t max_bytes = 256 * 1024;
    if (!directory || !*directory || !requested || requested > max_bytes ||
        source.size() < 6 || source.size() > max_bytes) return false;

    static std::atomic<unsigned> attempts{0};
    const unsigned id = attempts.fetch_add(1, std::memory_order_relaxed);
    if (id >= 32) return false;

    try {
        const auto base = std::filesystem::path(directory) / std::to_string(id);
        auto temporary = base; temporary += ".tmp";
        auto request = base; request += ".req";
        auto result = base; result += ".out";
        const uint32_t expected = static_cast<uint32_t>(requested);
        {
            std::ofstream f(temporary, std::ios::binary);
            f.write(reinterpret_cast<const char*>(&expected), sizeof(expected));
            f.write(reinterpret_cast<const char*>(source.data()), static_cast<std::streamsize>(source.size()));
            f.close();
            if (!f) return false;
        }
        std::filesystem::rename(temporary, request);
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < std::chrono::seconds(2)) {
            if (std::ifstream f(result, std::ios::binary); f) {
                output.resize(requested);
                if (f.read(reinterpret_cast<char*>(output.data()), static_cast<std::streamsize>(requested)) &&
                    f.peek() == std::char_traits<char>::eof()) {
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start).count();
                    std::fprintf(stderr, "[rt] dstorage: GPU zlib probe completed bytes=%zu elapsed_ms=%lld\n",
                                 requested, static_cast<long long>(ms));
                    return true;
                }
                break;
            }
            Sleep(1);
        }
    } catch (const std::filesystem::filesystem_error&) {
    } catch (const std::bad_alloc&) {
    }
    output.clear();
    log_once("gpu_zlib_probe_miss", "GPU zlib probe did not return a full result; using the CPU inflater");
    return false;
}

bool trace_requests() {
    static const bool enabled = [] {
        const char* setting = std::getenv("GABRIELA_DSTORAGE_TRACE");
        return setting && setting[0] == '1';
    }();
    return enabled;
}

std::optional<gabriela::bcpack::Bc5History> read_bc5_history(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::string text(64 * 1024, '\0');
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (!file.eof() || file.bad()) return std::nullopt;
    text.resize(static_cast<size_t>(file.gcount()));
    std::string_view json(text);
    if (json.starts_with("\xEF\xBB\xBF")) json.remove_prefix(3);

    using gabriela::Json;
    Json root;
    if (!gabriela::JsonReader(json).parse(root) || root.kind != Json::Kind::object) return std::nullopt;
    const Json* section = root.find("bc5");
    if (!section) section = &root;
    const Json* codec = section->find("codec");
    if (codec && (codec->kind != Json::Kind::string || codec->string != "bc5")) return std::nullopt;
    const Json* confirmed = section->find("confirmed");
    if (!confirmed || confirmed->kind != Json::Kind::object) return std::nullopt;

    gabriela::bcpack::Bc5History history{};
    for (const auto& [key, row] : confirmed->object) {
        size_t slot = 0;
        const auto end = key.data() + key.size();
        const auto [parsed, error] = std::from_chars(key.data(), end, slot);
        if (error != std::errc{} || parsed != end || slot >= history.size() || history[slot] ||
            row.kind != Json::Kind::array || row.array.size() != 4) return std::nullopt;
        std::array<uint8_t, 4> endpoints{};
        for (size_t i = 0; i < endpoints.size(); ++i) {
            const Json& v = row.array[i];
            if (v.kind != Json::Kind::number || v.number < 0 || v.number > 255) return std::nullopt;
            endpoints[i] = static_cast<uint8_t>(v.number);
            if (endpoints[i] != v.number) return std::nullopt;
        }
        history[slot] = endpoints;
    }
    return history;
}

const gabriela::bcpack::Bc5History* bc5_history() {
    static const auto history = []() -> std::optional<gabriela::bcpack::Bc5History> {
        constexpr wchar_t name[] = L"GABRIELA_BCPACK_HISTORY";
        const DWORD bytes = GetEnvironmentVariableW(name, nullptr, 0);
        if (!bytes) return std::nullopt;
        std::wstring path(bytes, L'\0');
        const DWORD length = GetEnvironmentVariableW(name, path.data(), bytes);
        if (!length || length >= bytes) return std::nullopt;
        path.resize(length);
        auto result = read_bc5_history(path);
        if (result) log_once("bc5_history", "Loaded local BC5 endpoint history");
        else log_once("bc5_history", "Cannot read local BC5 endpoint history");
        return result;
    }();
    return history ? &*history : nullptr;
}

bool reference_bcpack_mode(uint64_t mode) {
#ifdef GABRIELA_BCPACK_REFERENCE
    return mode >= DSTORAGE_BCPACK_MODE_BC3 && mode <= DSTORAGE_BCPACK_MODE_BC7;
#else
    (void)mode;
    return false;
#endif
}

bool decode_bcpack(uint64_t mode, const uint8_t* source, size_t source_size, std::vector<uint8_t>& out) {
    const auto* history = mode == DSTORAGE_BCPACK_MODE_BC5 ? bc5_history() : nullptr;
#ifdef GABRIELA_BCPACK_REFERENCE
    if (reference_bcpack_mode(mode) && !history) {
        log_once("bcpack_reference", "BCPack modes 3–7 use the local VIctory decoder");
        return gabriela_reference_bcpack_decode(static_cast<uint8_t>(mode), source, source_size, out.data(), out.size());
    }
#endif
    return gabriela::bcpack::decode(mode, source, source_size, out.data(), out.size(), history);
}

std::string guid_text(const GUID& g) {
    char b[48];
    std::snprintf(b, sizeof b, "{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.Data1, g.Data2, g.Data3,
                  g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return b;
}

bool same_guid(const GUID& a, const GUID& b) { return std::memcmp(&a, &b, sizeof(GUID)) == 0; }

std::string hr_text(HRESULT hr) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08lx", static_cast<unsigned long>(hr));
    return b;
}

// ---- Interface ids ------------------------------------------------------------------------------------------------
//
// The X interfaces' ids are not public. A creating call (DStorageGetFactory, CreateQueue*, OpenFile,
// CreateStatusArray) accepts an id it has not seen for the kind of object it hands out and logs it the first time, so
// the first boot records the console's ids. It refuses an id seen for another kind, a PC DirectStorage id of another
// shape, and the system COM interfaces (IMarshal, IAgileObject, ...), which a DirectStorage object never implements.
// QueryInterface is stricter (docs/d3d12_vulkan.md: an unknown id is E_NOINTERFACE): it accepts IUnknown, the
// declared ids (dstorage_xs_abi.h) and the ids a creating call accepted for that kind, and logs anything else. This is
// a policy, not a fact; it lives here so a measured id list can replace it.

enum class Kind { Factory, Queue, File, StatusArray };

const char* kind_name(Kind k) {
    switch (k) {
        case Kind::Factory: return "factory";
        case Kind::Queue: return "queue";
        case Kind::File: return "file";
        case Kind::StatusArray: return "status array";
    }
    return "?";
}

// System interfaces: the COM base range {xxxxxxxx-0000-0000-C000-000000000046} (IClassFactory, IMarshal,
// IStdMarshalInfo, IExternalConnection, IMultiQI, IClientSecurity, IServerSecurity, IRpcOptions, IMarshal2,
// IWeakReferenceSource, IDispatch, IPersist, ...) and these others.
constexpr GUID kSystemInterfaceIds[] = {
    {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}},  // IAgileObject
    {0xecc8691b, 0xc1db, 0x4dc0, {0x85, 0x5e, 0x65, 0xf6, 0xc5, 0x51, 0xaf, 0x49}},  // INoMarshal
    {0x1c733a30, 0x2a1c, 0x11ce, {0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d}},  // ICallFactory
    {0xaf86e2e0, 0xb12d, 0x4c6a, {0x9c, 0x5a, 0xd7, 0xaa, 0x65, 0x10, 0x1e, 0x90}},  // IInspectable
    {0xdf0b3d60, 0x548f, 0x101b, {0x8e, 0x65, 0x08, 0x00, 0x2b, 0x2b, 0xd1, 0x19}},  // ISupportErrorInfo
    {0xb196b283, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}},  // IProvideClassInfo
    {0xb196b284, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}},  // IConnectionPointContainer
    {0xfc4801a3, 0x2ba9, 0x11cf, {0xa2, 0x29, 0x00, 0xaa, 0x00, 0x3d, 0x73, 0x52}},  // IObjectWithSite
};

bool system_interface(const GUID& g) {
    static const uint8_t kComBase[8] = {0xc0, 0, 0, 0, 0, 0, 0, 0x46};
    if (g.Data2 == 0 && g.Data3 == 0 && std::memcmp(g.Data4, kComBase, 8) == 0) return true;
    for (const GUID& s : kSystemInterfaceIds)
        if (same_guid(g, s)) return true;
    return false;
}

// The ids declared for a kind: the PC IDStorageStatusArray id, whose interface has the console one's shape (console
// D3D12 binaries reuse the PC SDK's ids). No other X interface id is known.
bool declared(const GUID& g, Kind kind) {
    for (const GUID& id : kStatusArrayIds)
        if (same_guid(g, id)) return kind == Kind::StatusArray;
    return false;
}

bool declared_for_any(const GUID& g) {
    for (const GUID& id : kStatusArrayIds)
        if (same_guid(g, id)) return true;
    return false;
}

class IidPolicy {
public:
    bool accept_creating(REFIID riid, Kind kind, const char* caller) {
        if (same_guid(riid, __uuidof(IUnknown)) || declared(riid, kind)) return true;
        if (system_interface(riid)) return refuse(riid, caller, "a system COM interface");
        if (declared_for_any(riid)) return refuse(riid, caller, "an id declared for another kind of object");
        for (const GUID& pc : kPcInterfaceIds)
            if (same_guid(riid, pc))
                return refuse(riid, caller, "a PC DirectStorage interface; only the console ABI is served");
        std::lock_guard lock(mutex_);
        for (const auto& [id, k] : learned_)
            if (same_guid(id, riid)) {
                if (k == kind) return true;
                return refuse(riid, caller, std::string("seen before as a ") + kind_name(k) + " interface");
            }
        learned_.push_back({riid, kind});
        log_once("learn" + guid_text(riid), std::string(caller) + " asked for " + guid_text(riid) + ": serving the " +
                                                kind_name(kind) + " interface");
        return true;
    }

    bool accept_query(REFIID riid, Kind kind, const char* caller) {
        if (same_guid(riid, __uuidof(IUnknown)) || declared(riid, kind)) return true;
        {
            std::lock_guard lock(mutex_);
            for (const auto& [id, k] : learned_)
                if (same_guid(id, riid) && k == kind) return true;
        }
        return refuse(riid, caller, std::string("not an id a ") + kind_name(kind) + " was created with");
    }

private:
    static bool refuse(REFIID riid, const char* caller, const std::string& why) {
        log_once(std::string("refuse") + caller + guid_text(riid),
                 std::string(caller) + " asked for " + guid_text(riid) + ": " + why + " (E_NOINTERFACE)");
        return false;
    }

    std::mutex mutex_;
    std::vector<std::pair<GUID, Kind>> learned_;
};

IidPolicy& iid_policy() {
    static auto* p = new IidPolicy;
    return *p;
}

// A bad argument to a factory or queue method, logged once per method and kind: a wrong vtable guess for the console
// interfaces would show up here first, as arguments that make no sense for the method.
HRESULT bad_call(const char* method, HRESULT hr, const char* what) {
    log_once(std::string("bad") + method + what,
             std::string(method) + ": " + what + " (" + hr_text(hr) +
                 "; logged once; a wrong vtable slot guess would show up like this)");
    return hr;
}

// ---- Statistics (IDStorageFactoryX1::GetStats) --------------------------------------------------------------------

struct Stats {
    std::mutex mutex;
    DSTORAGE_STATS s{};
    uint32_t live_queues = 0;  // all priorities; SetStagingBufferSize is refused while queues or files exist
};

Stats& stats() {
    static auto* s = new Stats;
    return *s;
}

DSTORAGE_PRIORITY_STATS& priority_stats(DSTORAGE_STATS& s, DSTORAGE_PRIORITY p) {
    switch (p) {
        case DSTORAGE_PRIORITY_LOW: return s.LowPriorityStats;
        case DSTORAGE_PRIORITY_HIGH: return s.HighPriorityStats;
        case DSTORAGE_PRIORITY_REALTIME: return s.RealtimePriorityStats;
        default: return s.NormalPriorityStats;
    }
}

void count_error() {
    std::lock_guard lock(stats().mutex);
    ++stats().s.ErrorCount;
}

// ---- Live objects ---------------------------------------------------------------------------------------------------
//
// A request names its file and a status entry its array by pointer. Only objects this shim made and that are still
// alive are used; anything else is an error in the request, never a call through a stranger's vtable.

std::mutex& live_mutex() {
    static auto* m = new std::mutex;
    return *m;
}
// One set per kind, so a status array passed as a file (or the other way round) is not found.
std::unordered_set<const void*>& live_files() {
    static auto* s = new std::unordered_set<const void*>;
    return *s;
}
std::unordered_set<const void*>& live_status_arrays() {
    static auto* s = new std::unordered_set<const void*>;
    return *s;
}

// AddRef only if the count has not reached zero (an object being released is not revived).
bool add_ref_if_live(std::atomic<ULONG>& refs) {
    ULONG r = refs.load();
    while (r != 0)
        if (refs.compare_exchange_weak(r, r + 1)) return true;
    return false;
}

// ---- Status arrays ------------------------------------------------------------------------------------------------

class StatusArray final : public IDStorageStatusArrayX {
public:
    StatusArray(uint32_t capacity, std::unique_ptr<std::atomic<HRESULT>[]> entries)
        : capacity_(capacity), entries_(std::move(entries)) {
        for (uint32_t i = 0; i < capacity_; ++i) entries_[i].store(S_OK, std::memory_order_relaxed);
        std::lock_guard lock(live_mutex());
        live_status_arrays().insert(static_cast<IDStorageStatusArrayX*>(this));
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!iid_policy().accept_query(riid, Kind::StatusArray, "IDStorageStatusArrayX::QueryInterface"))
            return E_NOINTERFACE;
        AddRef();
        *ppv = static_cast<IDStorageStatusArrayX*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r;
        {
            std::lock_guard lock(live_mutex());
            r = --refs_;
            if (r == 0) live_status_arrays().erase(static_cast<IDStorageStatusArrayX*>(this));
        }
        if (r == 0) delete this;
        return r;
    }

    // IsComplete is GetHResult(index) != E_PENDING (the reference says so); an index past the array is not pending.
    bool STDMETHODCALLTYPE IsComplete(UINT32 index) override { return GetHResult(index) != E_PENDING; }
    HRESULT STDMETHODCALLTYPE GetHResult(UINT32 index) override {
        if (index >= capacity_) return E_DSTORAGE_INDEX_BOUND;
        return entries_[index].load(std::memory_order_acquire);
    }

    uint32_t capacity() const { return capacity_; }
    void set_pending(uint32_t index) { entries_[index].store(E_PENDING, std::memory_order_release); }
    void complete(uint32_t index, HRESULT hr) { entries_[index].store(hr, std::memory_order_release); }
    std::atomic<ULONG>& refs() { return refs_; }

private:
    std::atomic<ULONG> refs_{1};
    const uint32_t capacity_;
    std::unique_ptr<std::atomic<HRESULT>[]> entries_;
};

// ---- Files --------------------------------------------------------------------------------------------------------

constexpr size_t kMaxParallelReads = 12;
constexpr size_t kParallelReadBytes = 2 * (1u << 20);
constexpr size_t kParallelBatchBytes = 4 * (1u << 20);

class File final : public IDStorageFileX {
public:
    File(HANDLE handle, std::wstring path) : handle_(handle), path_(std::move(path)) {
        {
            std::lock_guard lock(live_mutex());
            live_files().insert(static_cast<IDStorageFileX*>(this));
        }
        std::lock_guard lock(stats().mutex);
        auto& s = stats().s;
        ++s.CurrentOpenFileCount;
        ++s.CumulativeOpenFileCount;
        s.MaxOpenFileCount = std::max(s.MaxOpenFileCount, s.CurrentOpenFileCount);
    }
    ~File() {
        Close();
        std::lock_guard lock(stats().mutex);
        --stats().s.CurrentOpenFileCount;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!iid_policy().accept_query(riid, Kind::File, "IDStorageFileX::QueryInterface")) return E_NOINTERFACE;
        AddRef();
        *ppv = static_cast<IDStorageFileX*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r;
        {
            std::lock_guard lock(live_mutex());
            r = --refs_;
            if (r == 0) live_files().erase(static_cast<IDStorageFileX*>(this));
        }
        if (r == 0) delete this;
        return r;
    }

    // Waits for the submitted requests that read this file, then closes the handle. A request submitted later fails
    // with E_DSTORAGE_FILE_NOT_OPEN. Waiting only for submitted requests keeps a Close from blocking forever on a
    // request that sits unsubmitted in a queue with auto-submit disabled.
    void STDMETHODCALLTYPE Close() override {
        std::unique_lock lock(mutex_);
        closed_ = true;
        idle_.wait(lock, [&] { return pending_ == 0; });
        for (HANDLE& reader : readers_) {
            if (reader && reader != INVALID_HANDLE_VALUE) CloseHandle(reader);
            reader = nullptr;
        }
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
    }

    // A new handle the caller closes (GENERIC_READ, FILE_SHARE_READ, as the reference describes it). ReOpenFile,
    // not DuplicateHandle: a duplicate shares the file position with the shim's own reads, so the title's ReadFile
    // through it would start wherever the worker's last read ended.
    HANDLE STDMETHODCALLTYPE GetHandle() override {
        std::lock_guard lock(mutex_);
        if (closed_ || handle_ == INVALID_HANDLE_VALUE) {
            SetLastError(ERROR_INVALID_HANDLE);
            return INVALID_HANDLE_VALUE;
        }
        return ReOpenFile(handle_, GENERIC_READ, FILE_SHARE_READ, 0);
    }

    // Called when a request naming this file is submitted. False once the file is closed.
    bool add_pending() {
        std::lock_guard lock(mutex_);
        if (closed_) return false;
        ++pending_;
        return true;
    }
    void finish_pending() {
        std::lock_guard lock(mutex_);
        if (--pending_ == 0) idle_.notify_all();
    }
    // Valid while the caller holds a pending count: Close does not close the handle before it drops to zero.
    HANDLE handle() const { return handle_; }
    HANDLE reader_handle(size_t lane) {
        if (lane == 0) return handle_;
        std::lock_guard lock(mutex_);
        // A synchronous host handle can serialize reads even when the caller supplies explicit offsets.
        HANDLE& reader = readers_[lane - 1];
        if (!reader) reader = ReOpenFile(handle_, GENERIC_READ, FILE_SHARE_READ, 0);
        return reader == INVALID_HANDLE_VALUE ? handle_ : reader;
    }
    const std::wstring& path() const { return path_; }
    std::atomic<ULONG>& refs() { return refs_; }

private:
    std::atomic<ULONG> refs_{1};
    std::mutex mutex_;
    std::condition_variable idle_;
    HANDLE handle_;
    std::array<HANDLE, kMaxParallelReads - 1> readers_{};
    const std::wstring path_;
    uint32_t pending_ = 0;
    bool closed_ = false;
};

StatusArray* live_status_array(IDStorageStatusArrayX* p) {
    std::lock_guard lock(live_mutex());
    if (!p || !live_status_arrays().count(p)) return nullptr;
    auto* a = static_cast<StatusArray*>(p);
    return add_ref_if_live(a->refs()) ? a : nullptr;
}

File* live_file(IDStorageFileX* p) {
    std::lock_guard lock(live_mutex());
    if (!p || !live_files().count(p)) return nullptr;
    auto* f = static_cast<File*>(p);
    return add_ref_if_live(f->refs()) ? f : nullptr;
}

// ---- Reads --------------------------------------------------------------------------------------------------------

// memmove that turns an access violation into an error instead of ending the process. No C++ objects here: a
// function with __try cannot have any that need unwinding.
bool guarded_move(void* destination, const void* source, size_t size) {
    __try {
        std::memmove(destination, source, size);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                  : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

HRESULT read_error(DWORD error) {
    switch (error) {
        case ERROR_NOACCESS:
        case ERROR_INVALID_USER_BUFFER: return E_DSTORAGE_ACCESS_VIOLATION;
        case ERROR_HANDLE_EOF: return E_DSTORAGE_END_OF_FILE;
        default: return HRESULT_FROM_WIN32(error);
    }
}

HRESULT check_file_range(HANDLE handle, uint64_t offset, uint32_t size) {
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(handle, &length)) return HRESULT_FROM_WIN32(GetLastError());
    const uint64_t file_size = static_cast<uint64_t>(length.QuadPart);
    if (offset > file_size || size > file_size - offset) return E_DSTORAGE_END_OF_FILE;
    return S_OK;
}

// Reads exactly "size" bytes at "offset" of a synchronous handle into "destination".
HRESULT read_file_range(HANDLE handle, uint64_t offset, void* destination, uint32_t size) {
    if (const HRESULT hr = check_file_range(handle, offset, size); FAILED(hr)) return hr;
    auto* out = static_cast<uint8_t*>(destination);
    uint32_t done = 0;
    while (done < size) {
        OVERLAPPED at{};
        const uint64_t position = offset + done;
        at.Offset = static_cast<DWORD>(position);
        at.OffsetHigh = static_cast<DWORD>(position >> 32);
        DWORD got = 0;
        if (!ReadFile(handle, out + done, size - done, &got, &at)) return read_error(GetLastError());
        if (got == 0) return E_DSTORAGE_END_OF_FILE;  // the file shrank since the size check
        done += got;
    }
    return S_OK;
}

HRESULT read_page_array(const DSTORAGE_REQUEST& r, std::vector<uint64_t>& page_ids) {
    if (!r.DestinationPageArray) return E_INVALIDARG;
    if (r.DestinationSize == 0) {
        page_ids.clear();
        return S_OK;
    }
    const uint64_t total_end = static_cast<uint64_t>(r.DestinationPageOffset) + r.DestinationSize;
    const size_t count = static_cast<size_t>((total_end - 1) / rt::xmem::kPhysicalPageSize + 1);
    try {
        page_ids.resize(count);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    if (!guarded_move(page_ids.data(), r.DestinationPageArray, count * sizeof(uint64_t)))
        return E_DSTORAGE_ACCESS_VIOLATION;
    return S_OK;
}

HRESULT write_destination(const DSTORAGE_REQUEST& r, const void* source, size_t size, bool source_is_title_memory) {
    if (!(r.Options.AsUINT64 & options::kDestinationPages))
        return guarded_move(r.Destination, source, size) ? S_OK : E_DSTORAGE_ACCESS_VIOLATION;
    if (size == 0) return S_OK;
    const uint8_t* src_bytes = static_cast<const uint8_t*>(source);
    std::vector<uint8_t> staged;
    if (source_is_title_memory) {
        try {
            staged.resize(size);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        if (!guarded_move(staged.data(), source, size)) return E_DSTORAGE_ACCESS_VIOLATION;
        src_bytes = staged.data();
    }
    std::vector<uint64_t> page_ids;
    if (const HRESULT hr = read_page_array(r, page_ids); FAILED(hr)) return hr;
    struct CopyCtx {
        const uint8_t* src;
    } copy_ctx{src_bytes};
    const auto copy_chunk = [](void* raw, void* dst, size_t bytes, size_t done) -> HRESULT {
        auto* ctx = static_cast<CopyCtx*>(raw);
        std::memcpy(dst, ctx->src + done, bytes);
        return S_OK;
    };
    return rt::xmem::access_physical_pages(page_ids.data(), page_ids.size(), r.DestinationPageOffset, size, copy_chunk,
                                           &copy_ctx);
}

// The pool lives for the process, like the shims that can still have work at exit.
struct ReadPool {
    PTP_POOL pool = CreateThreadpool(nullptr);
    TP_CALLBACK_ENVIRON environment{};

    ReadPool() {
        if (!pool) return;
        SetThreadpoolThreadMaximum(pool, static_cast<DWORD>(kMaxParallelReads));
        InitializeThreadpoolEnvironment(&environment);
        SetThreadpoolCallbackPool(&environment, pool);
    }
};

ReadPool& read_pool() {
    static ReadPool pool;
    return pool;
}

size_t parallel_read_width() {
    static const size_t width = [] {
        const char* setting = std::getenv("GABRIELA_DSTORAGE_READERS");
        char* end = nullptr;
        const unsigned long count = setting ? std::strtoul(setting, &end, 10) : 0;
        if (count == 1 && *end == '\0') return size_t{1};
        if (!read_pool().pool) return size_t{1};
        return end && *end == '\0' && count >= 2 && count <= kMaxParallelReads ? size_t(count) : kMaxParallelReads;
    }();
    return width;
}

// ---- Queues -------------------------------------------------------------------------------------------------------

struct Entry {
    enum class Type { Request, Status, Signal, Event } type = Type::Request;
    DSTORAGE_REQUEST request{};
    File* file = nullptr;          // a reference, for a file request naming a live file
    bool file_counted = false;     // the file's pending count was raised at submit
    bool cancelled = false;        // CancelRequestsWithTag matched it before it started
    bool counted = false;          // a request the title passed: counted in the statistics when it is submitted
    HRESULT enqueue_error = S_OK;  // found at enqueue: reported when the entry is reached, in order
    StatusArray* status = nullptr;  // a reference
    IDStorageStatusArrayX* status_as_given = nullptr;
    uint32_t index = 0;
    ID3D12Fence* fence = nullptr;  // a reference
    uint64_t value = 0;
    HANDLE event = nullptr;  // a duplicate the entry owns
    uint64_t trace_seq = 0;
};

class Queue final : public IDStorageQueueX2 {
public:
    explicit Queue(const DSTORAGE_QUEUE_DESC1& desc) : desc_(desc) {
        if (trace_requests()) {
            std::fprintf(stderr, "[rt] dstorage trace: queue q=%p source=%d priority=%d capacity=%u auto_submit=%d\n",
                         static_cast<void*>(this), int(desc_.SourceType), int(desc_.Priority), unsigned(desc_.Capacity),
                         int(auto_submit()));
        }
        error_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        clear_record_locked();
        std::lock_guard lock(stats().mutex);
        auto& p = priority_stats(stats().s, desc_.Priority);
        ++p.CurrentQueueCount;
        ++p.CumulativeQueueCount;
        p.MaxQueueCount = std::max(p.MaxQueueCount, p.CurrentQueueCount);
        ++stats().live_queues;
    }
    // Separate from the constructor so a failure to start the thread can be reported.
    bool start() {
        if (!error_event_) return false;
        try {
            worker_ = std::thread([this] { run(); });
        } catch (...) {
            return false;
        }
        return true;
    }
    ~Queue() {
        Close();
        if (error_event_) CloseHandle(error_event_);
        std::lock_guard lock(stats().mutex);
        --priority_stats(stats().s, desc_.Priority).CurrentQueueCount;
        --stats().live_queues;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!iid_policy().accept_query(riid, Kind::Queue, "IDStorageQueueX::QueryInterface")) return E_NOINTERFACE;
        AddRef();
        *ppv = static_cast<IDStorageQueueX2*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    // The last Release closes the queue, which runs everything enqueued first.
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --refs_;
        if (r == 0) delete this;
        return r;
    }

    void STDMETHODCALLTYPE EnqueueRequest(const DSTORAGE_REQUEST* request) override {
        Entry e;
        e.type = Entry::Type::Request;
        if (!request) {
            e.enqueue_error = bad_call("IDStorageQueueX::EnqueueRequest", E_INVALIDARG, "null request");
        } else {
            e.request = *request;  // the title may reuse its structure as soon as this returns
            const uint64_t o = e.request.Options.AsUINT64;
            if (options::source_type(o) == DSTORAGE_REQUEST_SOURCE_FILE &&
                desc_.SourceType == DSTORAGE_REQUEST_SOURCE_FILE && e.request.File) {
                e.file = live_file(e.request.File);
                if (!e.file) e.enqueue_error = E_DSTORAGE_INVALID_FILE_HANDLE;
            }
            e.counted = true;  // TotalRequestCount is "submitted requests" (DSTORAGE_PRIORITY_STATS): see submit_locked
        }
        enqueue(std::move(e));
    }

    void STDMETHODCALLTYPE EnqueueStatus(IDStorageStatusArrayX* status_array, UINT32 index) override {
        Entry e;
        e.type = Entry::Type::Status;
        e.status_as_given = status_array;
        e.index = index;
        e.status = live_status_array(status_array);
        if (!e.status) {
            e.enqueue_error = E_DSTORAGE_INVALID_STATUS_ARRAY;
        } else if (index >= e.status->capacity()) {
            e.enqueue_error = E_DSTORAGE_INDEX_BOUND;
        } else {
            e.status->set_pending(index);  // polling after this call sees E_PENDING until the entry is reached
        }
        {
            std::lock_guard lock(stats().mutex);
            ++priority_stats(stats().s, desc_.Priority).TotalStatusCount;
        }
        enqueue(std::move(e));
    }

    void STDMETHODCALLTYPE EnqueueSignal(ID3D12Fence* fence, UINT64 value) override {
        Entry e;
        e.type = Entry::Type::Signal;
        e.fence = fence;
        e.value = value;
        if (fence) {
            fence->AddRef();
        } else {
            e.enqueue_error = E_DSTORAGE_INVALID_FENCE;
        }
        {
            std::lock_guard lock(stats().mutex);
            ++priority_stats(stats().s, desc_.Priority).TotalFenceCount;
        }
        enqueue(std::move(e));
    }

    // The handle is duplicated here and the duplicate closed once it has been set (or dropped), so an event the
    // title closes, and whose handle value is then reused for another object, is never the one set.
    void STDMETHODCALLTYPE EnqueueSetEvent(HANDLE handle) override {
        Entry e;
        e.type = Entry::Type::Event;
        if (!handle) {
            e.enqueue_error = bad_call("IDStorageQueueX1::EnqueueSetEvent", HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE),
                                       "null event handle");
        } else if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &e.event, 0, FALSE,
                                    DUPLICATE_SAME_ACCESS)) {
            e.event = nullptr;
            e.enqueue_error = HRESULT_FROM_WIN32(GetLastError());
        }
        enqueue(std::move(e));
    }

    void STDMETHODCALLTYPE Submit() override {
        static std::atomic<uint64_t> sub_n{0};
        const uint64_t n = sub_n.fetch_add(1, std::memory_order_relaxed) + 1;
        std::lock_guard lock(mutex_);
        if (n <= 5 || (n >= 270 && n <= 320) || (n % 250) == 0) {
            std::lock_guard stats_lock(stats().mutex);
            std::fprintf(stderr, "[rt] diag: dstorage Submit #%llu errors=%u pending=%zu\n",
                         static_cast<unsigned long long>(n), stats().s.ErrorCount, entries_.size());
        }
        submit_locked();
    }

    // Marks the requests enqueued before this call that have not started. A cancelled request completes as a success
    // without being read (the overview: the title may no longer use its result).
    void STDMETHODCALLTYPE CancelRequestsWithTag(UINT64 mask, UINT64 value) override {
        std::lock_guard lock(mutex_);
        const auto cancel = [mask, value](Entry& e) {
            if (e.type == Entry::Type::Request && (e.request.CancellationTag & mask) == value) e.cancelled = true;
        };
        for (Entry& e : entries_) cancel(e);
        for (auto& read : reads_)
            if (read.can_cancel) cancel(read.entry);
    }

    // Submits what is enqueued, waits until the worker has run all of it and stops the worker. Later enqueues are
    // dropped and recorded as E_DSTORAGE_QUEUE_CLOSED.
    void STDMETHODCALLTYPE Close() override {
        std::lock_guard close_lock(close_mutex_);
        {
            std::unique_lock lock(mutex_);
            if (closed_) return;
            closing_ = true;
            submit_locked();
            space_.notify_all();  // an enqueue waiting for space gives up (the queue is closing)
            idle_.wait(lock, [&] { return entries_.empty() && !in_flight_; });
            closed_ = true;
            work_.notify_all();
        }
        if (worker_.joinable()) worker_.join();
    }

    HANDLE STDMETHODCALLTYPE GetErrorEvent() override {
        HANDLE dup = nullptr;
        if (!error_event_ || !DuplicateHandle(GetCurrentProcess(), error_event_, GetCurrentProcess(), &dup, 0, FALSE,
                                              DUPLICATE_SAME_ACCESS))
            return nullptr;
        return dup;  // the reference says the title closes it
    }

    void STDMETHODCALLTYPE RetrieveErrorRecord(DSTORAGE_ERROR_RECORD* record) override {
        if (!record) {
            bad_call("IDStorageQueueX::RetrieveErrorRecord", E_POINTER, "null record");
            return;
        }
        std::lock_guard lock(error_mutex_);
        *record = record_;
        clear_record_locked();
        if (error_event_) ResetEvent(error_event_);
    }

    void STDMETHODCALLTYPE Query(DSTORAGE_QUEUE_INFO* info) override {
        if (!info) {
            bad_call("IDStorageQueueX::Query", E_POINTER, "null info");
            return;
        }
        DSTORAGE_QUEUE_INFO1 full{};
        Query1(&full);
        info->Desc.SourceType = full.Desc.SourceType;
        info->Desc.Capacity = full.Desc.Capacity;
        info->Desc.Priority = full.Desc.Priority;
        info->Desc.Name = full.Desc.Name;
        info->EmptySlotCount = full.EmptySlotCount;
        info->RequestCountUntilAutoSubmit = full.RequestCountUntilAutoSubmit;
    }

    // An empty queue has capacity - 1 empty slots (one slot tells empty from full). The automatic submit happens when
    // the entries enqueued since the last submit reach half the capacity; with it disabled the count is 0.
    void STDMETHODCALLTYPE Query1(DSTORAGE_QUEUE_INFO1* info) override {
        if (!info) {
            bad_call("IDStorageQueueX2::Query1", E_POINTER, "null info");
            return;
        }
        std::lock_guard lock(mutex_);
        info->Desc = desc_;
        info->EmptySlotCount = static_cast<UINT16>(usable() - used_locked());
        const size_t unsubmitted = entries_.size() - submitted_;
        info->RequestCountUntilAutoSubmit =
            auto_submit() ? static_cast<UINT16>(half() > unsubmitted ? half() - unsubmitted : 0) : 0;
    }

private:
    using ProfileClock = std::chrono::steady_clock;
    struct ParallelRead {
        Queue* queue = nullptr;
        Entry entry;
        size_t lane = 0;
        std::vector<uint8_t> bytes;
        HRESULT result = S_OK;
        ProfileClock::duration io_time{};
        ULONGLONG started = 0;
        ULONGLONG read_end = 0;
        bool can_cancel = false;
        bool ready = false;
    };

    size_t usable() const { return desc_.Capacity - 1u; }
    size_t half() const { return desc_.Capacity / 2u; }
    bool auto_submit() const { return !desc_.Options.AutoSubmitDisabled; }
    size_t used_locked() const { return entries_.size() + in_flight_; }

    void enqueue(Entry&& e) {
        {
            std::unique_lock lock(mutex_);
            // A full queue waits for the worker to free a slot. With auto-submit on, half the queue is always
            // submitted by then; with it off, only a Submit from another thread frees one (as the reference warns).
            space_.wait(lock, [&] { return closing_ || used_locked() < usable(); });
            if (!closing_) {
                entries_.push_back(std::move(e));
                if (auto_submit() && entries_.size() - submitted_ >= half()) submit_locked();
                return;
            }
        }
        DSTORAGE_ERROR_FIRST_FAILURE f{};
        f.HResult = E_DSTORAGE_QUEUE_CLOSED;
        describe(e, f);
        record_failure(f);
        log_once("closed", "an entry was enqueued on a closed queue (E_DSTORAGE_QUEUE_CLOSED); it never completes");
        release_references(e);
    }

    void submit_locked() {
        const bool trace_batch = trace_requests() && entries_.size() > submitted_;
        if (trace_batch) {
            std::fprintf(stderr, "[rt] dstorage trace: submit q=%p first=%llu count=%zu pending=%zu t_ms=%llu\n",
                         static_cast<void*>(this), static_cast<unsigned long long>(trace_seq_ + 1),
                         entries_.size() - submitted_, submitted_ + in_flight_, GetTickCount64());
        }
        uint32_t requests = 0;
        uint64_t source_bytes = 0, destination_bytes = 0;
        for (size_t i = submitted_; i < entries_.size(); ++i) {
            Entry& e = entries_[i];
            if (trace_batch) {
                e.trace_seq = ++trace_seq_;
                if (e.type == Entry::Type::Request) {
                    std::fprintf(stderr, "[rt] dstorage trace: request q=%p seq=%llu file=%p off=%llu src=%u "
                                         "dst=%u dest=%p opts=%llx\n",
                                 static_cast<void*>(this), static_cast<unsigned long long>(e.trace_seq),
                                 static_cast<void*>(e.file), static_cast<unsigned long long>(e.file ? e.request.FileOffset : 0),
                                 e.request.SourceSize, e.request.DestinationSize, e.request.Destination,
                                 static_cast<unsigned long long>(e.request.Options.AsUINT64));
                } else {
                    const char* kind = e.type == Entry::Type::Status ? "status" :
                                       e.type == Entry::Type::Signal ? "signal" : "event";
                    std::fprintf(stderr, "[rt] dstorage trace: notify q=%p seq=%llu kind=%s\n", static_cast<void*>(this),
                                 static_cast<unsigned long long>(e.trace_seq), kind);
                }
            }
            if (e.file) e.file_counted = e.file->add_pending();
            if (e.counted) {
                ++requests;
                source_bytes += e.request.SourceSize;
                destination_bytes += e.request.DestinationSize;
            }
        }
        if (requests) {
            std::lock_guard stats_lock(stats().mutex);
            auto& p = priority_stats(stats().s, desc_.Priority);
            p.TotalRequestCount += requests;
            p.TotalRequestSourceByteCount += source_bytes;
            p.TotalRequestDestinationByteCount += destination_bytes;
        }
        if (entries_.size() > submitted_) {
            submitted_ = entries_.size();
            work_.notify_one();
        }
    }

    // Stage compressed input as well as raw input. Decode and publish only when the queue retires the request.
    bool can_read_ahead(const Entry& e) const {
        return e.type == Entry::Type::Request && !e.cancelled && SUCCEEDED(e.enqueue_error) && e.file_counted &&
               e.request.SourceSize != 0 && e.request.SourceSize <= kParallelReadBytes &&
               SUCCEEDED(validate_request(e));
    }

    void take_next(size_t lane) {
        ParallelRead& read = reads_[lane];
        read.entry = std::move(entries_.front());
        read.queue = this;
        read.lane = lane;
        entries_.pop_front();
        --submitted_;
        ++in_flight_;
    }

    static void CALLBACK fetch_callback(PTP_CALLBACK_INSTANCE, void* context) {
        auto& read = *static_cast<ParallelRead*>(context);
        read.queue->fetch_read(read);
    }

    void fetch_read(ParallelRead& read) {
        {
            std::lock_guard lock(mutex_);
            read.can_cancel = false;
        }
        const Entry& e = read.entry;
        if (!e.cancelled) {
            try {
                read.bytes.resize(e.request.SourceSize);
            } catch (const std::bad_alloc&) {
                // An empty staging buffer sends this request through the normal read path at retirement.
            }
            if (!read.bytes.empty()) {
                set_pending(+1);
                read.started = e.trace_seq ? GetTickCount64() : 0;
                const auto start = profile_start();
                read.result = read_file_range(e.file->reader_handle(read.lane), e.request.FileOffset,
                                              read.bytes.data(), e.request.SourceSize);
                if (profile_enabled()) read.io_time = ProfileClock::now() - start;
                if (e.trace_seq) read.read_end = GetTickCount64();
            }
        }
        std::lock_guard lock(mutex_);
        read.ready = true;
        fetched_.notify_one();
    }

    void retire(ParallelRead& read) {
        process(read.entry, read.bytes.empty() ? nullptr : &read);
        release_references(read.entry);
        std::lock_guard lock(mutex_);
        read = {};
        --in_flight_;
        space_.notify_all();
        if (entries_.empty() && in_flight_ == 0) {
            idle_.notify_all();
            if (trace_requests()) {
                static std::atomic<uint64_t> last_idle_logged{0};
                const uint64_t done = diag_done_count_.load(std::memory_order_relaxed);
                if (done >= 8700 && done != last_idle_logged.exchange(done, std::memory_order_relaxed)) {
                    std::lock_guard stats_lock(stats().mutex);
                    std::fprintf(stderr, "[rt] diag: dstorage worker drained idle done=%llu errors=%u\n",
                                 static_cast<unsigned long long>(done), stats().s.ErrorCount);
                }
            }
        }
    }

    void run() {
        const size_t width = desc_.SourceType == DSTORAGE_REQUEST_SOURCE_FILE ? parallel_read_width() : 1;
        for (;;) {
            size_t count = 1;
            {
                std::unique_lock lock(mutex_);
                work_.wait(lock, [&] { return submitted_ > 0 || closed_; });
                if (submitted_ == 0) return;  // closed and drained
                take_next(0);
                if (width > 1 && can_read_ahead(reads_[0].entry)) {
                    size_t bytes = reads_[0].entry.request.SourceSize;
                    while (count < width && submitted_ && can_read_ahead(entries_.front()) &&
                           entries_.front().request.SourceSize <= kParallelBatchBytes - bytes) {
                        bytes += entries_.front().request.SourceSize;
                        take_next(count++);
                    }
                }
                if (count > 1)
                    for (size_t i = 0; i < count; ++i) reads_[i].can_cancel = true;
            }
            if (count > 1) {
                for (size_t i = 0; i < count; ++i)
                    if (!TrySubmitThreadpoolCallback(fetch_callback, &reads_[i], &read_pool().environment))
                        fetch_read(reads_[i]);
            }
            for (size_t i = 0; i < count; ++i) {
                if (count > 1) {
                    std::unique_lock lock(mutex_);
                    fetched_.wait(lock, [&] { return reads_[i].ready; });
                }
                retire(reads_[i]);
            }
        }
    }

    // Runs on the worker. since_notify_ is the first failure since the last status entry or fence signal: the
    // HRESULT a status entry reports.
    void process(Entry& e, ParallelRead* read) {
        const ULONGLONG started = read ? read->started : e.trace_seq ? GetTickCount64() : 0;
        HRESULT hr = e.enqueue_error;
        HRESULT status_result = S_OK;
        switch (e.type) {
            case Entry::Type::Request:
                // A cancelled request is a success whatever else is wrong with it (the GDK: not counted as a failure).
                if (e.cancelled) {
                    hr = S_OK;
                } else if (SUCCEEDED(hr)) {
                    // Pending: processing has started and not completed (DSTORAGE_PRIORITY_STATS).
                    const auto start = profile_start();
                    if (read) {
                        hr = read->result;
                        if (SUCCEEDED(hr)) hr = execute_request(e, std::move(read->bytes));
                    } else {
                        set_pending(+1);
                        hr = execute_request(e);
                    }
                    if (profile_enabled()) {
                        profile_busy_ += ProfileClock::now() - start;
                        if (read) {
                            profile_busy_ += read->io_time;
                            profile_read_ += read->io_time;
                        }
                        if (++profile_requests_ % 1000 == 0) {
                            using Milliseconds = std::chrono::duration<double, std::milli>;
                            std::fprintf(stderr, "[rt] profile: dstorage queue=%p requests=%u work=%.0f ms read=%.0f ms inflate=%.0f ms\n",
                                         static_cast<void*>(this), profile_requests_, Milliseconds(profile_busy_).count(),
                                         Milliseconds(profile_read_).count(), Milliseconds(profile_inflate_).count());
                        }
                    }
                    set_pending(-1);
                }
                if (e.file && e.file_counted) e.file->finish_pending();
                if (FAILED(hr) && SUCCEEDED(since_notify_)) since_notify_ = hr;
                break;
            case Entry::Type::Status:
                if (SUCCEEDED(hr)) {
                    status_result = since_notify_;
                    e.status->complete(e.index, status_result);
                    since_notify_ = S_OK;
                }
                break;
            case Entry::Type::Signal:
                if (SUCCEEDED(hr)) hr = e.fence->Signal(e.value);
                since_notify_ = S_OK;
                break;
            case Entry::Type::Event:
                if (SUCCEEDED(hr) && !SetEvent(e.event)) hr = HRESULT_FROM_WIN32(GetLastError());
                break;
        }
        if (e.trace_seq) {
            std::fprintf(stderr, "[rt] dstorage trace: done q=%p seq=%llu start_ms=%llu read_end_ms=%llu end_ms=%llu "
                                 "hr=%08lx status=%08lx cancelled=%d\n",
                         static_cast<void*>(this), static_cast<unsigned long long>(e.trace_seq), started,
                         read ? read->read_end : 0, GetTickCount64(),
                         static_cast<unsigned long>(hr), static_cast<unsigned long>(status_result), int(e.cancelled));
        }
        if (FAILED(hr)) {
            static std::atomic<uint64_t> fail_n{0};
            const uint64_t fn = fail_n.fetch_add(1, std::memory_order_relaxed) + 1;
            if (fn <= 10) {
                std::fprintf(stderr,
                             "[rt] diag: dstorage FAILED #%llu hr=0x%08lx type=%d opts=0x%llx src=%u dst=%u inter=%u\n",
                             static_cast<unsigned long long>(fn), static_cast<unsigned long>(hr), int(e.type),
                             static_cast<unsigned long long>(e.request.Options.AsUINT64),
                             e.request.SourceSize, e.request.DestinationSize, e.request.IntermediateSize);
            }
            DSTORAGE_ERROR_FIRST_FAILURE f{};
            f.HResult = hr;
            describe(e, f);
            record_failure(f);
        }
        const uint64_t dn = diag_done_count_.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((dn % 200) == 0) {
            std::lock_guard stats_lock(stats().mutex);
            std::fprintf(stderr, "[rt] diag: dstorage completed #%llu errors=%u\n",
                         static_cast<unsigned long long>(dn), stats().s.ErrorCount);
        }
    }

    HRESULT validate_request(const Entry& e) const {
        const DSTORAGE_REQUEST& r = e.request;
        const uint64_t o = r.Options.AsUINT64;
        if (o & options::kReservedMask) return E_DSTORAGE_RESERVED_FIELDS;
        if (options::source_type(o) != desc_.SourceType) return E_DSTORAGE_INVALID_SOURCE_TYPE;
        const uint64_t bcpack_mode = options::bcpack(o);
        if (bcpack_mode > DSTORAGE_BCPACK_MODE_BC7) return E_DSTORAGE_INVALID_BCPACK_MODE;
        if (options::swizzle(o) > DSTORAGE_SWIZZLE_MODE_4K_12K_4K_12K) return E_DSTORAGE_INVALID_SWIZZLE_MODE;
        if (options::swizzle(o) != 0 ||
            (bcpack_mode != 0 && !gabriela::bcpack::mode_supported(bcpack_mode) && !reference_bcpack_mode(bcpack_mode))) {
            log_once("decompress", "Unsupported BCPack mode or swizzle request (E_NOTIMPL)");
            return E_NOTIMPL;
        }
        if (o & options::kSourcePages) {
            log_once("source_pages", "SourceIsPhysicalPages requests are not implemented yet (E_NOTIMPL)");
            return E_NOTIMPL;
        }
        const bool zlib = options::zlib(o);
        // IntermediateSize is the BCPack data's size between the inflate and the BCPack decode (DSTORAGE_REQUEST).
        if (bcpack_mode != 0 && zlib) {
            if (r.IntermediateSize == 0 || r.IntermediateSize <= r.SourceSize ||
                r.IntermediateSize >= r.DestinationSize || r.IntermediateSize > kMaxRequestBytes) {
                return E_DSTORAGE_INVALID_INTERMEDIATE_SIZE;
            }
        } else if (r.IntermediateSize != 0) {
            return E_DSTORAGE_INVALID_INTERMEDIATE_SIZE;
        }
        // E_DSTORAGE_INVALID_DESTINATION_SIZE: without decompression DestinationSize must equal the source's length,
        // with it it must be larger (and a whole number of BC blocks for BCPack).
        if (bcpack_mode != 0) {
            const size_t blk = gabriela::bcpack::block_bytes(bcpack_mode);
            if (r.DestinationSize == 0 || blk == 0 || (r.DestinationSize % blk) != 0 ||
                r.DestinationSize <= r.SourceSize) {
                return E_DSTORAGE_INVALID_DESTINATION_SIZE;
            }
        } else if (zlib ? r.DestinationSize <= r.SourceSize : r.DestinationSize != r.SourceSize) {
            return E_DSTORAGE_INVALID_DESTINATION_SIZE;
        }
        const bool memory = desc_.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY;
        const bool dst_pages = (o & options::kDestinationPages) != 0;
        const uint64_t total = static_cast<uint64_t>(r.DestinationSize) + (memory ? r.SourceSize : 0u);
        if (total > kMaxRequestBytes) return E_DSTORAGE_REQUEST_TOO_LARGE;
        // DSTORAGE_REQUEST: a buffer over 32 MiB is allowed only with 64 KiB or 2 MiB pages. DestinationIsPhysicalPages
        // exempts DestinationSize from the 32 MiB cap (still bounded by kMaxRequestBytes above); SourceIsPhysicalPages
        // is still E_NOTIMPL, so a memory source remains capped at 32 MiB.
        if (!dst_pages && r.DestinationSize > kMax4kPageDestinationSize) return E_DSTORAGE_REQUEST_TOO_LARGE;
        if (memory && r.SourceSize > kMax4kPageDestinationSize) return E_DSTORAGE_REQUEST_TOO_LARGE;
        // DSTORAGE_REQUEST: with ZlibDecompress the file offset must be 16-byte aligned.
        if (zlib && !memory && r.FileOffset % 16 != 0) return E_DSTORAGE_INVALID_FILE_OFFSET;
        if (dst_pages ? !r.DestinationPageArray : !r.Destination) return E_INVALIDARG;
        if (memory) {
            if (!r.Source) return E_INVALIDARG;
        } else {
            if (!r.File) return E_INVALIDARG;
            if (!e.file_counted) return E_DSTORAGE_FILE_NOT_OPEN;
        }
        return S_OK;
    }

    HRESULT execute_request(const Entry& e, std::vector<uint8_t> source = {}) {
        if (source.empty()) {
            if (const HRESULT hr = validate_request(e); FAILED(hr)) return hr;
        }
        const DSTORAGE_REQUEST& r = e.request;
        const uint64_t options_word = r.Options.AsUINT64;
        const uint64_t bcpack_mode = options::bcpack(options_word);
        const bool zlib = options::zlib(options_word);
        const bool memory = desc_.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY;
        if (bcpack_mode != 0) return bcpack_request(e, memory, zlib, bcpack_mode, std::move(source));
        if (zlib) return inflate_request(e, memory, std::move(source));
        if (!source.empty()) return write_destination(r, source.data(), source.size(), false);
        if (r.SourceSize == 0) return S_OK;  // nothing to move; the reference does not say this fails
        if (memory) return write_destination(r, r.Source, r.SourceSize, true);
        if (options_word & options::kDestinationPages) return read_physical_request(e);
        return read_request(e, r.Destination);
    }

    static bool profile_enabled() {
        static const bool enabled = std::getenv("GABRIELA_STARTUP_PROFILE") != nullptr;
        return enabled;
    }
    static ProfileClock::time_point profile_start() {
        return profile_enabled() ? ProfileClock::now() : ProfileClock::time_point{};
    }
    HRESULT read_request(const Entry& e, void* destination) {
        const auto start = profile_start();
        const HRESULT hr = read_file_range(e.file->handle(), e.request.FileOffset, destination, e.request.SourceSize);
        if (profile_enabled()) profile_read_ += ProfileClock::now() - start;
        return hr;
    }

    HRESULT read_physical_request(const Entry& e) {
        const DSTORAGE_REQUEST& r = e.request;
        if (const HRESULT hr = check_file_range(e.file->handle(), r.FileOffset, r.SourceSize); FAILED(hr))
            return hr;
        std::vector<uint64_t> page_ids;
        if (const HRESULT hr = read_page_array(r, page_ids); FAILED(hr)) return hr;
        struct ReadCtx {
            Queue* self;
            HANDLE handle;
            uint64_t file_offset;
        } read_ctx{this, e.file->handle(), r.FileOffset};
        const auto read_chunk = [](void* raw, void* dst, size_t bytes, size_t done) -> HRESULT {
            auto* ctx = static_cast<ReadCtx*>(raw);
            const auto start = profile_start();
            const HRESULT hr =
                read_file_range(ctx->handle, ctx->file_offset + done, dst, static_cast<uint32_t>(bytes));
            if (profile_enabled()) ctx->self->profile_read_ += ProfileClock::now() - start;
            return hr;
        };
        return rt::xmem::access_physical_pages(page_ids.data(), page_ids.size(), r.DestinationPageOffset,
                                               r.DestinationSize, read_chunk, &read_ctx);
    }

    // A zlib request whose checks have passed: the source (SourceSize bytes of the file or of memory) goes into a
    // staging buffer, inflates there, and only a result of exactly DestinationSize bytes is copied to the destination.
    // So a failed stream leaves the destination as it was, and a memory source that overlaps its destination is safe.
    // Non-physical-page destinations and memory sources are at most 32 MiB (execute_request); DestinationIsPhysicalPages
    // may inflate up to 1 GiB. The stream is RFC 1950: the two header bytes, the deflate
    // data, the Adler-32 of the result; bytes after the Adler-32 are not read. A failure is the matching
    // dstorageerr.h code: a bad header (not deflate, a window over 32 KiB, a bad check value or a preset dictionary)
    // E_DSTORAGE_ZLIB_BAD_HEADER, bad or truncated deflate data E_DSTORAGE_ZLIB_BAD_DATA, an Adler-32 mismatch
    // E_DSTORAGE_ZLIB_PARITY_FAIL, and a stream that inflates to more or fewer bytes than DestinationSize
    // E_DSTORAGE_DECOMPRESSION_ERROR (no code names a size mismatch; this is the header's generic one).
    HRESULT inflate_request(const Entry& e, bool memory, std::vector<uint8_t> source) {
        const DSTORAGE_REQUEST& r = e.request;
        const bool needs_read = source.empty() && r.SourceSize != 0;
        if (e.trace_seq)
            std::fprintf(stderr,
                         "[rt] dstorage trace: inflate q=%p seq=%llu tid=%lu tick_ms=%llu data=%p size=%zu "
                         "capacity=%zu src=%u dst=%u needs_read=%u\n",
                         static_cast<void*>(this), static_cast<unsigned long long>(e.trace_seq), GetCurrentThreadId(),
                         GetTickCount64(), static_cast<void*>(source.data()), source.size(), source.capacity(),
                         r.SourceSize, r.DestinationSize, unsigned(needs_read));
        std::vector<uint8_t> result;
        try {
            if (needs_read) {
                if (e.trace_seq) {
                    source.reserve(r.SourceSize);
                    const auto address = reinterpret_cast<std::uint64_t>(source.data());
                    const auto high = address >> 47;
                    std::fprintf(stderr,
                                 "[rt] dstorage trace: inflate reserved q=%p seq=%llu tid=%lu tick_ms=%llu "
                                 "data=%p capacity=%zu canonical48=%u\n",
                                 static_cast<void*>(this), static_cast<unsigned long long>(e.trace_seq),
                                 GetCurrentThreadId(), GetTickCount64(), static_cast<void*>(source.data()),
                                 source.capacity(), unsigned(high == 0 || high == 0x1ffff));
                }
                source.resize(r.SourceSize);
            }
            result.reserve(r.DestinationSize);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        if (needs_read) {
            if (memory) {
                if (!guarded_move(source.data(), r.Source, r.SourceSize)) return E_DSTORAGE_ACCESS_VIOLATION;
            } else if (const HRESULT hr = read_request(e, source.data()); FAILED(hr)) {
                return hr;
            }
        }
        set_decompression_pending(+1);
        gabriela::ZlibError why = gabriela::ZlibError::none;
        const auto start = profile_start();
        bool inflated = try_gpu_zlib_probe(source, r.DestinationSize, result);
        if (!inflated) {
            log_once("zlib", "zlib requests are inflated on the CPU (RFC 1950, gabriela::zlib_inflate)");
            inflated = gabriela::zlib_inflate(source, result, r.DestinationSize, &why);
        }
        if (profile_enabled()) profile_inflate_ += ProfileClock::now() - start;
        set_decompression_pending(-1);
        HRESULT hr = S_OK;
        if (!inflated) {
            switch (why) {
                case gabriela::ZlibError::header: hr = E_DSTORAGE_ZLIB_BAD_HEADER; break;
                case gabriela::ZlibError::checksum: hr = E_DSTORAGE_ZLIB_PARITY_FAIL; break;
                case gabriela::ZlibError::limit: hr = E_DSTORAGE_DECOMPRESSION_ERROR; break;  // longer than the destination
                default: hr = E_DSTORAGE_ZLIB_BAD_DATA; break;
            }
        } else if (result.size() > r.DestinationSize ||
                   (!r.Options.DestinationIsPhysicalPages && result.size() != r.DestinationSize)) {
            hr = E_DSTORAGE_DECOMPRESSION_ERROR;  // wrong length for the destination
        } else if (result.size() < r.DestinationSize) {
            result.resize(r.DestinationSize, 0);
        }
        if (FAILED(hr)) {
            std::lock_guard lock(stats().mutex);
            ++stats().s.DecompressionErrors;
            return hr;
        }
        return write_destination(r, result.data(), result.size(), false);
    }

    HRESULT bcpack_request(const Entry& e, bool memory, bool zlib, uint64_t bcpack_mode, std::vector<uint8_t> source) {
        const DSTORAGE_REQUEST& r = e.request;
        const bool needs_read = source.empty() && r.SourceSize != 0;
        std::vector<uint8_t> inflated, result;
        try {
            if (needs_read) source.resize(r.SourceSize);
            if (zlib) inflated.reserve(r.IntermediateSize);
            result.resize(r.DestinationSize);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        if (needs_read) {
            if (memory) {
                if (!guarded_move(source.data(), r.Source, r.SourceSize)) return E_DSTORAGE_ACCESS_VIOLATION;
            } else if (const HRESULT hr = read_request(e, source.data()); FAILED(hr)) {
                return hr;
            }
        }
        const uint8_t* packed_ptr = source.data();
        size_t packed_size = source.size();
        set_decompression_pending(+1);
        HRESULT hr = S_OK;
        const auto start = profile_start();
        if (zlib) {
            gabriela::ZlibError why = gabriela::ZlibError::none;
            const bool ok = gabriela::zlib_inflate(source, inflated, r.IntermediateSize, &why);
            if (!ok) {
                switch (why) {
                    case gabriela::ZlibError::header: hr = E_DSTORAGE_ZLIB_BAD_HEADER; break;
                    case gabriela::ZlibError::checksum: hr = E_DSTORAGE_ZLIB_PARITY_FAIL; break;
                    case gabriela::ZlibError::limit: hr = E_DSTORAGE_DECOMPRESSION_ERROR; break;
                    default: hr = E_DSTORAGE_ZLIB_BAD_DATA; break;
                }
            } else if (inflated.size() != r.IntermediateSize) {
                hr = E_DSTORAGE_DECOMPRESSION_ERROR;
            } else {
                packed_ptr = inflated.data();
                packed_size = inflated.size();
            }
        }
        if (SUCCEEDED(hr)) {
            log_once("bcpack", "BCPack requests are decoded on the CPU (gabriela::bcpack)");
            try {
                if (!decode_bcpack(bcpack_mode, packed_ptr, packed_size, result))
                    hr = E_DSTORAGE_DECOMPRESSION_ERROR;
            } catch (const std::bad_alloc&) {
                hr = E_OUTOFMEMORY;
            }
        }
        if (profile_enabled()) profile_inflate_ += ProfileClock::now() - start;
        set_decompression_pending(-1);
        if (FAILED(hr)) {
            std::lock_guard lock(stats().mutex);
            ++stats().s.DecompressionErrors;
            return hr;
        }
        return write_destination(r, result.data(), result.size(), false);
    }

    void set_pending(int delta) {
        std::lock_guard lock(stats().mutex);
        priority_stats(stats().s, desc_.Priority).PendingRequestCount += static_cast<uint32_t>(delta);
    }

    // PendingDecompressionRequestCount is the zlib requests being inflated; TotalDecompressionRequestCount counts each
    // one that reached its inflate (its source was read), DecompressionErrors those whose stream then failed.
    static void set_decompression_pending(int delta) {
        std::lock_guard lock(stats().mutex);
        auto& s = stats().s;
        s.PendingDecompressionRequestCount += static_cast<uint32_t>(delta);
        if (delta > 0) ++s.TotalDecompressionRequestCount;
    }

    void describe(const Entry& e, DSTORAGE_ERROR_FIRST_FAILURE& f) const {
        switch (e.type) {
            case Entry::Type::Request: {
                f.CommandType = DSTORAGE_COMMAND_TYPE_REQUEST;
                auto& q = f.Request;
                const DSTORAGE_REQUEST& r = e.request;
                q.Options = r.Options;
                q.Destination = r.Destination;
                q.DestinationSize = r.DestinationSize;
                q.SourceSize = r.SourceSize;
                q.CancellationTag = r.CancellationTag;
                if (options::source_type(r.Options.AsUINT64) == DSTORAGE_REQUEST_SOURCE_MEMORY) {
                    q.Source = r.Source;
                } else {
                    q.FileOffset = r.FileOffset;
                    if (e.file) wcsncpy_s(q.Filename, e.file->path().c_str(), _TRUNCATE);
                }
                // The reference says the name stays readable until the request completes.
                if (r.Name)
                    for (size_t i = 0; i + 1 < kRequestMaxName && r.Name[i]; ++i) q.Name[i] = r.Name[i];
                break;
            }
            case Entry::Type::Status:
                f.CommandType = DSTORAGE_COMMAND_TYPE_STATUS;
                f.Status.StatusArray = e.status_as_given;
                f.Status.Index = e.index;
                break;
            case Entry::Type::Signal:
                f.CommandType = DSTORAGE_COMMAND_TYPE_SIGNAL;
                f.Signal.Fence = e.fence;
                f.Signal.Value = e.value;
                break;
            case Entry::Type::Event:
                f.CommandType = kCommandTypeEvent;
                break;
        }
    }

    void record_failure(const DSTORAGE_ERROR_FIRST_FAILURE& f) {
        count_error();
        {
            std::lock_guard lock(error_mutex_);
            if (record_.FailureCount++ == 0) record_.FirstFailure = f;
            if (error_event_) SetEvent(error_event_);
        }
        log_once("fail" + hr_text(f.HResult) + std::to_string(f.CommandType),
                 "an entry failed with " + hr_text(f.HResult) + " (command type " + std::to_string(f.CommandType) +
                     "; logged once per code)");
    }

    void clear_record_locked() {
        record_ = DSTORAGE_ERROR_RECORD{};
        record_.FirstFailure.CommandType = DSTORAGE_COMMAND_TYPE_NONE;
    }

    static void release_references(Entry& e) {
        if (e.file) e.file->Release();
        if (e.status) e.status->Release();
        if (e.fence) e.fence->Release();
        if (e.event) CloseHandle(e.event);
        e.event = nullptr;
        e.file = nullptr;
        e.status = nullptr;
        e.fence = nullptr;
    }

    std::atomic<ULONG> refs_{1};
    const DSTORAGE_QUEUE_DESC1 desc_;
    // Cumulative worker timings, accessed only by the queue's worker thread.
    ProfileClock::duration profile_busy_{}, profile_read_{}, profile_inflate_{};
    unsigned profile_requests_ = 0;
    uint64_t trace_seq_ = 0;  // assigned in submit_locked
    std::mutex close_mutex_;  // one Close at a time
    std::mutex mutex_;        // entries_, submitted_, in_flight_, closing_, closed_
    std::condition_variable work_, space_, idle_, fetched_;
    std::deque<Entry> entries_;
    std::array<ParallelRead, kMaxParallelReads> reads_;
    size_t submitted_ = 0;  // the first submitted_ entries are submitted
    size_t in_flight_ = 0;
    bool closing_ = false;
    bool closed_ = false;
    std::thread worker_;
    HRESULT since_notify_ = S_OK;  // worker only
    std::mutex error_mutex_;
    DSTORAGE_ERROR_RECORD record_{};
    HANDLE error_event_ = nullptr;
    static inline std::atomic<uint64_t> diag_done_count_{0};
};

// ---- The factory ----------------------------------------------------------------------------------------------------

HRESULT validate_queue_desc(const DSTORAGE_QUEUE_DESC1& d) {
    if (d.SourceType != DSTORAGE_REQUEST_SOURCE_FILE && d.SourceType != DSTORAGE_REQUEST_SOURCE_MEMORY)
        return E_DSTORAGE_INVALID_SOURCE_TYPE;
    if (d.Capacity < kMinQueueCapacity || d.Capacity > kMaxQueueCapacity) return E_DSTORAGE_INVALID_QUEUE_CAPACITY;
    if (d.Priority < DSTORAGE_PRIORITY_FIRST || d.Priority > DSTORAGE_PRIORITY_LAST)
        return E_DSTORAGE_INVALID_QUEUE_PRIORITY;
    if (d.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY && d.Priority != DSTORAGE_PRIORITY_REALTIME)
        return E_DSTORAGE_INVALID_MEMORY_QUEUE_PRIORITY;
    if (d.Options.Reserved) return E_DSTORAGE_RESERVED_FIELDS;
    return S_OK;
}

using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

// The title's own CreateFileW: the GAME: mapping and overlay when file_system.cpp is linked, else the host's.
CreateFileWFn create_file_w() {
    if (void* fn = rt::shims::find("kernel32.dll", "CreateFileW")) return reinterpret_cast<CreateFileWFn>(fn);
    return &::CreateFileW;
}

class Factory final : public IDStorageFactoryX2 {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!iid_policy().accept_query(riid, Kind::Factory, "IDStorageFactoryX::QueryInterface")) return E_NOINTERFACE;
        AddRef();
        *ppv = static_cast<IDStorageFactoryX2*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    // One factory for the process; its count never drops below one, so it is never freed.
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = refs_.load();
        while (r > 1 && !refs_.compare_exchange_weak(r, r - 1)) {}
        return r > 1 ? r - 1 : 1;
    }

    HRESULT STDMETHODCALLTYPE CreateQueue(const DSTORAGE_QUEUE_DESC* desc, REFIID riid, void** ppv) override {
        if (!ppv) return bad_call("IDStorageFactoryX::CreateQueue", E_POINTER, "null ppv");
        *ppv = nullptr;
        if (!desc) return bad_call("IDStorageFactoryX::CreateQueue", E_INVALIDARG, "null desc");
        DSTORAGE_QUEUE_DESC1 d{};
        d.SourceType = desc->SourceType;
        d.Capacity = desc->Capacity;
        d.Priority = desc->Priority;
        d.Name = desc->Name;
        return create_queue(d, riid, ppv, "IDStorageFactoryX::CreateQueue");
    }

    HRESULT STDMETHODCALLTYPE CreateQueue1(const DSTORAGE_QUEUE_DESC1* desc, REFIID riid, void** ppv) override {
        if (!ppv) return bad_call("IDStorageFactoryX2::CreateQueue1", E_POINTER, "null ppv");
        *ppv = nullptr;
        if (!desc) return bad_call("IDStorageFactoryX2::CreateQueue1", E_INVALIDARG, "null desc");
        return create_queue(*desc, riid, ppv, "IDStorageFactoryX2::CreateQueue1");
    }

    HRESULT STDMETHODCALLTYPE OpenFile(const WCHAR* path, REFIID riid, void** ppv) override {
        if (!ppv) return bad_call("IDStorageFactoryX::OpenFile", E_POINTER, "null ppv");
        *ppv = nullptr;
        if (!path || !*path) return bad_call("IDStorageFactoryX::OpenFile", E_INVALIDARG, "null or empty path");
        if (!iid_policy().accept_creating(riid, Kind::File, "IDStorageFactoryX::OpenFile")) return E_NOINTERFACE;
        const HANDLE h = create_file_w()(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            return HRESULT_FROM_WIN32(error ? error : ERROR_FILE_NOT_FOUND);
        }
        File* f = new (std::nothrow) File(h, path);
        if (!f) {
            CloseHandle(h);
            return E_OUTOFMEMORY;
        }
        if (trace_requests()) {
            const std::wstring& wide = f->path();
            const std::string name = rt::startup_trace::detail::utf8_from_wide(wide.data(), static_cast<int>(wide.size()));
            std::fprintf(stderr, "[rt] dstorage trace: open file=%p path=%s\n", static_cast<void*>(f), name.c_str());
        }
        *ppv = static_cast<IDStorageFileX*>(f);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE CreateStatusArray(UINT32 capacity, PCSTR, REFIID riid, void** ppv) override {
        if (!ppv) return bad_call("IDStorageFactoryX::CreateStatusArray", E_POINTER, "null ppv");
        *ppv = nullptr;
        if (capacity == 0) return bad_call("IDStorageFactoryX::CreateStatusArray", E_INVALIDARG, "capacity 0");
        if (!iid_policy().accept_creating(riid, Kind::StatusArray, "IDStorageFactoryX::CreateStatusArray"))
            return E_NOINTERFACE;
        std::unique_ptr<std::atomic<HRESULT>[]> entries(new (std::nothrow) std::atomic<HRESULT>[capacity]);
        if (!entries) return E_OUTOFMEMORY;
        auto* a = new (std::nothrow) StatusArray(capacity, std::move(entries));
        if (!a) return E_OUTOFMEMORY;
        *ppv = static_cast<IDStorageStatusArrayX*>(a);
        return S_OK;
    }

    // DirectStorage's own worker work would be pinned to these cores on the console. The mask names console cores,
    // so it is stored and not applied to the host's.
    HRESULT STDMETHODCALLTYPE SetCpuAffinity(UINT64 affinity) override {
        cpu_affinity_.store(affinity);
        return S_OK;
    }
    void STDMETHODCALLTYPE SetDebugFlags(UINT32 flags) override { debug_flags_.store(flags); }

    HRESULT STDMETHODCALLTYPE SetStagingBufferSize(UINT32 size) override {
        if (std::find(std::begin(kStagingBufferSizes), std::end(kStagingBufferSizes), size) ==
            std::end(kStagingBufferSizes))
            return bad_call("IDStorageFactoryX::SetStagingBufferSize", E_DSTORAGE_INVALID_STAGING_BUFFER_SIZE,
                            "not one of 0, 16, 20, 24, 28 or 32 MiB");
        std::lock_guard lock(stats().mutex);
        if (stats().live_queues || stats().s.CurrentOpenFileCount) return E_DSTORAGE_STAGING_BUFFER_LOCKED;
        staging_size_ = size;  // there is no staging buffer here; the size is only kept
        return S_OK;
    }

    void STDMETHODCALLTYPE GetStats(DSTORAGE_STATS* out) override {
        if (!out) {
            bad_call("IDStorageFactoryX1::GetStats", E_POINTER, "null stats");
            return;
        }
        std::lock_guard lock(stats().mutex);
        *out = stats().s;
    }

private:
    HRESULT create_queue(const DSTORAGE_QUEUE_DESC1& desc, REFIID riid, void** ppv, const char* caller) {
        if (const HRESULT hr = validate_queue_desc(desc); FAILED(hr)) return bad_call(caller, hr, "invalid queue desc");
        if (!iid_policy().accept_creating(riid, Kind::Queue, caller)) return E_NOINTERFACE;
        auto* q = new (std::nothrow) Queue(desc);
        if (!q) return E_OUTOFMEMORY;
        if (!q->start()) {
            q->Release();
            return E_OUTOFMEMORY;
        }
        *ppv = static_cast<IDStorageQueueX2*>(q);
        return S_OK;
    }

    std::atomic<ULONG> refs_{1};
    std::atomic<uint64_t> cpu_affinity_{~0ull};
    std::atomic<uint32_t> debug_flags_{0};
    uint32_t staging_size_ = 32u << 20;  // under stats().mutex
};

Factory& factory() {
    static auto* f = new Factory;
    return *f;
}

HRESULT WINAPI dstorage_get_factory(REFIID riid, void** ppv) {
    if (!ppv) return bad_call("DStorageGetFactory", E_POINTER, "null ppv");
    *ppv = nullptr;
    if (!iid_policy().accept_creating(riid, Kind::Factory, "DStorageGetFactory")) return E_NOINTERFACE;
    Factory& f = factory();
    f.AddRef();
    *ppv = static_cast<IDStorageFactoryX2*>(&f);
    return S_OK;
}

}  // namespace

// The console module names; docs/directstorage.md has the evidence and the confidence for each.
SHIM_TABLE(dstorage,
    {"dstorage_xs.dll", "DStorageGetFactory", reinterpret_cast<void*>(&dstorage_get_factory)},
    {"xcrdapi.dll", "DStorageGetFactory", reinterpret_cast<void*>(&dstorage_get_factory)},
    {"dstorage.dll", "DStorageGetFactory", reinterpret_cast<void*>(&dstorage_get_factory)},
);
