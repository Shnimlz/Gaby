// xmem.dll: the GDK's tracked allocator. Mapped onto the CRT's aligned heap and VirtualQueryEx.
//
// The measured ABI (docs from the clean-room spec) shows four imports:
//   XMemAlloc(size, attributes)
//   XMemFree(ptr, attributes)
//   XMemVirtualQuery(process, address, out64)
//   XMemGetWorkingSetStatistics(kind, out)   (kind 0x20000001 at all seven FSR call sites)
//
// ASSUMPTION: the attribute word is not decoded by the measured call sites (one passes 0x5e50000). Until a call
// site shows the alignment/type fields, every block is 64-byte aligned (covers cache lines and SIMD) and a size of
// zero is rounded up to one byte so the result is a stable, non-null pointer that XMemFree can release.
//
// The default allocators, the physical-page functions and XMemIsToolsMemAvailable follow argument shapes measured
// locally at a title's call sites (each function says which). The page functions are built on the Windows placeholder
// APIs (VirtualAlloc2, MapViewOfFile3), whose flags the title's own XMemVirtualAlloc calls already use.
#include <windows.h>
#include <intrin.h>
#include <malloc.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "shims.h"
#include "xmem.h"
#include "startup_trace.h"
#include "../src/title_va_alias.h"
#include "../src/title_page_watch.h"

namespace {

constexpr size_t kAlign = 64;
constexpr size_t kNoSize = static_cast<size_t>(-1);  // XMemFree has no size field

std::string caller_field(const void* caller) {
    return ",\"caller\":" + rt::startup_trace::quote(rt::startup_trace::where(reinterpret_cast<uint64_t>(caller)));
}

// gta6rt --trace FILE: the first XMemAlloc, XMemFree, XMemAllocDefault, XMemFreeDefault and XMemVirtualAlloc call for
// each distinct raw attribute word go to the startup trace as an "xmem_attributes" event (api, the word, the size for an
// allocation, the caller as module+RVA). The bits of the attribute word are not known yet; this records them from a
// real run without logging every allocation, which would fill the file. Off: one relaxed load per call.
void note_attributes(const char* api, uint64_t attributes, size_t size, const void* caller) {
    if (!rt::startup_trace::enabled()) return;
    static std::mutex mutex;
    static std::set<std::pair<std::string, uint64_t>> seen;
    {
        const std::lock_guard lock(mutex);
        if (!seen.insert({api, attributes}).second) return;
    }
    std::string fields = std::string("\"api\":\"") + api +
                         "\",\"attributes\":" + rt::startup_trace::quote(rt::startup_trace::hex(attributes));
    if (size != kNoSize) fields += ",\"size\":" + std::to_string(size);
    fields += caller_field(caller);
    rt::startup_trace::event("xmem_attributes", fields);
}

struct GuardAlloc {
    void* base = nullptr;
    size_t total_bytes = 0;
    size_t req_size = 0;
};

bool xmem_guard_enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("GABRIELA_XMEM_GUARD");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    return enabled;
}

std::mutex g_guard_mutex;
std::unordered_map<void*, GuardAlloc> g_guard_allocs;

void* allocate_block(size_t size) {
    const size_t n = size ? size : 1;
    if (!xmem_guard_enabled()) return _aligned_malloc(n, kAlign);
    constexpr size_t kPage = 4096;
    const size_t aligned_n = (n + kAlign - 1) & ~(kAlign - 1);
    const size_t data_pages = (aligned_n + kPage - 1) / kPage;
    const size_t total_bytes = (data_pages + 1) * kPage;
    auto* base = static_cast<uint8_t*>(VirtualAlloc(nullptr, total_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!base) return nullptr;
    DWORD old_prot = 0;
    VirtualProtect(base + data_pages * kPage, kPage, PAGE_NOACCESS, &old_prot);
    void* user = base + data_pages * kPage - aligned_n;
    {
        const std::lock_guard lock(g_guard_mutex);
        g_guard_allocs.emplace(user, GuardAlloc{base, total_bytes, n});
    }
    return user;
}

// Every block and range the title gets here is recorded as the title's memory (src/title_va_alias.h): a shader
// address into it can be given a GPU copy, and an address anywhere else cannot.
void* title_block(size_t size) {
    void* p = allocate_block(size);
    gabriela::title_va_aliases().add_title_memory(reinterpret_cast<uintptr_t>(p), size ? size : 1);
    return p;
}

void free_title_block(void* p) {
    if (p) gabriela::title_va_aliases().remove_title_memory(reinterpret_cast<uintptr_t>(p));
    if (p && xmem_guard_enabled()) {
        GuardAlloc ga{};
        bool found = false;
        {
            const std::lock_guard lock(g_guard_mutex);
            if (auto it = g_guard_allocs.find(p); it != g_guard_allocs.end()) {
                ga = it->second;
                g_guard_allocs.erase(it);
                found = true;
            }
        }
        if (found) {
            DWORD old_prot = 0;
            VirtualProtect(ga.base, ga.total_bytes, PAGE_NOACCESS, &old_prot);
            return;
        }
    }
    _aligned_free(p);
}

void* __stdcall XMemAlloc(size_t size, uint64_t attributes) {
    note_attributes("XMemAlloc", attributes, size, _ReturnAddress());
    return title_block(size);
}

void __stdcall XMemFree(void* p, uint64_t attributes) {
    note_attributes("XMemFree", attributes, kNoSize, _ReturnAddress());
    free_title_block(p);
}

// XMemAllocDefault / XMemFreeDefault: the GDK's own allocator behind XMemAlloc and XMemFree, which a title that hooks
// XMemAlloc forwards to. The measured title reaches each through one wrapper that is a bare tail jump to the import,
// so they take exactly XMemAlloc's and XMemFree's arguments. They share the heap: a block from either allocator may be
// released by either free.
void* __stdcall XMemAllocDefault(size_t size, uint64_t attributes) {
    note_attributes("XMemAllocDefault", attributes, size, _ReturnAddress());
    return title_block(size);
}

void __stdcall XMemFreeDefault(void* p, uint64_t attributes) {
    note_attributes("XMemFreeDefault", attributes, kNoSize, _ReturnAddress());
    free_title_block(p);
}

// BOOL XMemIsToolsMemAvailable(void). The measured title calls it from one helper, which six out-of-memory paths reach
// only after an allocation has failed; the helper breaks into the debugger when the result is zero. Tools memory is
// the extra memory of a development kit. A PC has none, so the answer is FALSE, and the title's own breakpoint marks
// where it ran out of memory.
BOOL WINAPI XMemIsToolsMemAvailable() {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr, "[rt] xmem: XMemIsToolsMemAvailable -> FALSE (no devkit tools memory; logged once)\n");
    }
    return FALSE;
}

// Scarlett XMEM_BASIC_INFORMATION (GDKX 261000 xmem.h). Windows' PartitionId is not part of this ABI.
struct XMemBasicInformation {
    void* base;
    void* allocation_base;
    DWORD allocation_protect;
    SIZE_T region_size;
    DWORD state;
    DWORD protect;
    DWORD type;
    uint64_t flags;
    DWORD tag_code;
    char tag_fourcc[4];
};
static_assert(sizeof(XMemBasicInformation) == 64 && offsetof(XMemBasicInformation, region_size) == 0x18 &&
              offsetof(XMemBasicInformation, flags) == 0x30 && offsetof(XMemBasicInformation, tag_code) == 0x38);

BOOL WINAPI XMemVirtualQuery(HANDLE process, const void* address, XMemBasicInformation* out) {
    if (!out) return FALSE;
    std::memset(out, 0, sizeof(*out));

    // A null handle means the current process; GetCurrentProcess() is the (HANDLE)-1 pseudo handle.
    HANDLE target = process ? process : GetCurrentProcess();
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQueryEx(target, address, &info, sizeof(info))) return FALSE;

    out->base = info.BaseAddress;
    out->allocation_base = info.AllocationBase;
    out->allocation_protect = info.State == MEM_FREE ? 0 : info.AllocationProtect;
    out->region_size = info.RegionSize;
    out->state = info.State;
    if (info.State != MEM_FREE) {
        out->protect = info.Protect;
        out->type = info.Type;
    }
    if (info.State == MEM_COMMIT) {
        out->flags = 3;  // XMEM_GRAPHICS, the fallback expected by XboxBvhBuilder.dll for host allocations.
    }
    return TRUE;
}

// BOOL XMemGetWorkingSetStatistics(UINT32 kind, XMEM_WORKING_SET_STATISTICS* stats). Measured at all seven call sites
// in amd_fidelityfx_upscaler_xbox.dll (1.0.2.1; calls at RVAs 0x26b3, 0x2ea1, 0x39a9, 0x7452, 0x74d2, 0x7568,
// 0x75b1): ECX is the constant 0x20000001 (its meaning is not known) and RDX points at a stack buffer (0x80 bytes
// where the frame shows it). The caller reads a 64-bit size at +8 and treats a zero return as "no data". Taking the
// pointer from the first argument wrote to address 0x20000001.
// The measured FSR sites establish argument shape, kind and the 64-bit working-set read at +8; +0's title-total memory
// limit interpretation is inferred from other Series implementations (xcl, xbox-emulator) and title engine telemetry
// sizing memory pools (RT-220). Note that if GlobalMemoryStatusEx reports 0 physical memory, XMem falls back to the
// 12 GiB title limit, whereas XSystemGetAppMemoryUsageLimit remains 0.
BOOL __stdcall XMemGetWorkingSetStatistics(uint32_t /*kind*/, void* stats) {
    if (!stats) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true, std::memory_order_relaxed)) {
            std::fprintf(stderr, "[rt] xmem: XMemGetWorkingSetStatistics(nullptr) -> FALSE\n");
        }
        return FALSE;
    }

    PROCESS_MEMORY_COUNTERS pmc{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return FALSE;

    MEMORYSTATUSEX ms{sizeof(ms)};
    uint64_t total_memory = 12ULL * 1024 * 1024 * 1024;
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys != 0) {
        total_memory = ms.ullTotalPhys;
    }

    uint8_t* bytes = static_cast<uint8_t*>(stats);
    std::memset(bytes, 0, 16);
    std::memcpy(bytes + 0, &total_memory, sizeof(total_memory));
    uint64_t working_set = pmc.WorkingSetSize;
    std::memcpy(bytes + 8, &working_set, sizeof(working_set));
    return TRUE;
}

// The placeholder APIs (Windows 10 1803 and later) come from kernelbase.dll at run time, so neither gta6rt nor the
// tests link onecore.lib. A host without them fails the calls that need them with ERROR_NOT_SUPPORTED.
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*,
                                        ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

struct PlaceholderApi {
    VirtualAlloc2Fn virtual_alloc2 = nullptr;
    MapViewOfFile3Fn map_view3 = nullptr;
    UnmapViewOfFile2Fn unmap_view2 = nullptr;
    bool available() const { return virtual_alloc2 && map_view3 && unmap_view2; }
};

const PlaceholderApi& placeholder_api() {
    static const PlaceholderApi api = [] {
        PlaceholderApi resolved;
        if (const HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll")) {
            resolved.virtual_alloc2 = reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kernelbase, "VirtualAlloc2"));
            resolved.map_view3 = reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kernelbase, "MapViewOfFile3"));
            resolved.unmap_view2 =
                reinterpret_cast<UnmapViewOfFile2Fn>(GetProcAddress(kernelbase, "UnmapViewOfFile2"));
        }
        return resolved;
    }();
    return api;
}

// XMem allocation-type page bits select the guest page granularity and must not be forwarded as Win32 flags.
constexpr DWORD kXmemLargePages = 0x20000000;  // 2 MiB pages
constexpr DWORD kXmem64kPages = 0x20400000;    // 64 KiB pages
constexpr DWORD kXmemPageModeMask = kXmem64kPages;
constexpr SIZE_T kXmemPageSize64k = 0x10000;
constexpr SIZE_T kXmemPageSize2m = 0x200000;
constexpr DWORD kXmemHostAllocationTypeMask = MEM_COMMIT | MEM_RESERVE | MEM_REPLACE_PLACEHOLDER |
                                              MEM_RESERVE_PLACEHOLDER | MEM_RESET | MEM_TOP_DOWN | MEM_WRITE_WATCH |
                                              MEM_RESET_UNDO;

bool round_up_size(SIZE_T value, SIZE_T alignment, SIZE_T& rounded) {
    const SIZE_T max = (std::numeric_limits<SIZE_T>::max)();
    if (alignment == 0 || (alignment & (alignment - 1)) != 0 || value > max - (alignment - 1)) return false;
    rounded = (value + alignment - 1) & ~(alignment - 1);
    return true;
}

// The console's PAGE_GRAPHICS_* protection bits (winnt.h: PAGE_GRAPHICS_NOACCESS 0x800 .. PAGE_GRAPHICS_NOCACHE
// 0x40000). The host refuses them with ERROR_INVALID_PARAMETER, and the D3D12 layer reads guest memory through the
// CPU mapping, so only the CPU protection is applied. The retail executable passes 0x801 and 0x22004.
constexpr DWORD kPageGraphicsMask = 0x0007F800;

DWORD host_protect(DWORD p) {
    const DWORD cpu = p & ~kPageGraphicsMask;
    return cpu ? cpu : PAGE_NOACCESS;
}

// Physical pages and the windows they are mapped into. One mutex covers both tables and every map and unmap.
//
// A physical-page window is a reserve-only XMemVirtualAlloc in a guest page mode, or a reserve-only replacement of
// part of a placeholder. On the host it is a placeholder, the only kind of reservation a section view can later
// replace, and its protection is kept here: the map calls take none, so a mapped page gets its window's protection, as
// AWE's MapUserPhysicalPages does.
//
// ASSUMPTION: a title does not commit memory inside such a window with kernel32!VirtualAlloc. A placeholder refuses a
// plain commit; the measured windows are only ever passed to the map calls.
struct Window {
    SIZE_T size;
    DWORD protect;
};

struct Section {
    HANDLE handle;
    explicit Section(HANDLE h) : handle(h) {}
    Section(const Section&) = delete;
    Section& operator=(const Section&) = delete;
    ~Section() { CloseHandle(handle); }
};

struct PhysicalPage {
    std::shared_ptr<Section> section;  // a mapped view holds its own reference to the section
    uint64_t offset;
};

using rt::xmem::kPhysicalPageSize;
// Page numbers are 4 KiB frame numbers of 64 KiB pages: the measured title stores them packed and assumes each is a
// non-zero multiple of 16 below 2^25, with 0 for an entry it unmaps. So a page number is slot * 16 with slot in
// [1, 2^21), and freed slots are reused so a long run never runs out.
constexpr uint64_t kFramesPerPage = kPhysicalPageSize / 0x1000;
constexpr uint64_t kPageSlotLimit = uint64_t{1} << 21;

std::mutex g_phys_mutex;
std::map<uintptr_t, Window> g_windows;              // base -> window
std::unordered_map<uint64_t, PhysicalPage> g_pages;  // page number -> backing
std::vector<uint64_t> g_free_slots;
uint64_t g_next_slot = 1;
// A mapped run: `count` pages of one section at consecutive offsets, mapped as one view at its base. One view per run
// rather than per page: under Wine each view costs a placeholder split and a section map whose time grows with the
// number of views, and the retail title maps about 100,000 pages in one call.
struct View {
    uint64_t count;
    std::shared_ptr<Section> section;  // kept for remapping part of the run after its pages are freed
    uint64_t offset;                   // section offset of the first page
    DWORD protect;
    bool mirrored = false;            // a queue remap populated the paired CPU view
};
std::map<uintptr_t, View> g_views;  // view base -> view

// With g_phys_mutex held. A window replaces every window it overlaps: the title released those regions (with
// kernel32!VirtualFree, which the shim does not see) before the host could hand the addresses out again.
void record_window(void* base, SIZE_T size, DWORD protect) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(base);
    const uintptr_t end = start + size;
    auto it = g_windows.lower_bound(start);
    if (it != g_windows.begin()) {
        const auto prev = std::prev(it);
        if (prev->first + prev->second.size > start) it = prev;
    }
    while (it != g_windows.end() && it->first < end) it = g_windows.erase(it);
    g_windows[start] = Window{size, protect};
}

// With g_phys_mutex held: the window holding [address, address + bytes), if one does.
const Window* find_window(uintptr_t address, uint64_t bytes) {
    auto it = g_windows.upper_bound(address);
    if (it == g_windows.begin()) return nullptr;
    --it;
    const uint64_t offset = address - it->first;
    if (offset >= it->second.size || bytes > it->second.size - offset) return nullptr;
    return &it->second;
}

// [address, address + size) as one placeholder of its own: split it out of the placeholder that holds it. Fails when
// the range is not inside one placeholder.
bool isolate_placeholder(void* address, SIZE_T size) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_RESERVE) {
        SetLastError(ERROR_INVALID_ADDRESS);
        return false;
    }
    if (info.AllocationBase == address && info.RegionSize == size) return true;
    return VirtualFree(address, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE;
}

constexpr ULONGLONG kXmemAddress32Bit = 0x4;

// Xbox Series XMemVirtualAlloc address bounds: bit 2 requests 32-bit (< 4 GiB) VA;
// otherwise [4 GiB, 2^bits) where bits is 40 by default or (47 - ((attributes >> 12) & 7)).
void xmem_address_range(ULONGLONG attributes, uintptr_t& lowest, uintptr_t& highest) {
    if (attributes & kXmemAddress32Bit) {
        lowest = 0;
        highest = 0xFFFFFFFFull;
        return;
    }
    const unsigned field = static_cast<unsigned>((attributes >> 12) & 7u);
    const unsigned bits = (field == 0u) ? 40u : (47u - field);
    lowest = 1ull << 32;
    highest = (1ull << bits) - 1ull;
}

PVOID alloc_with_requirements(void* address, SIZE_T size, DWORD host_type, DWORD host_prot, SIZE_T alignment,
                              ULONGLONG attributes) {
    if (!address && placeholder_api().available()) {
        uintptr_t lowest = 0, highest = 0;
        xmem_address_range(attributes, lowest, highest);
        MEM_ADDRESS_REQUIREMENTS requirements{};
        requirements.LowestStartingAddress = reinterpret_cast<PVOID>(lowest);
        requirements.HighestEndingAddress = reinterpret_cast<PVOID>(highest);
        if (alignment > kXmemPageSize64k) requirements.Alignment = alignment;
        MEM_EXTENDED_PARAMETER parameter{};
        parameter.Type = MemExtendedParameterAddressRequirements;
        parameter.Pointer = &requirements;
        return placeholder_api().virtual_alloc2(GetCurrentProcess(), nullptr, size, host_type | MEM_RESERVE, host_prot,
                                                &parameter, 1);
    }
    return placeholder_api().virtual_alloc2(GetCurrentProcess(), address, size, host_type, host_prot, nullptr, 0);
}

PVOID reserve_placeholder(void* address, SIZE_T size, SIZE_T alignment, ULONGLONG attributes) {
    return alloc_with_requirements(address, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, alignment,
                                   attributes);
}

// PVOID XMemVirtualAlloc(address, size, allocationType, attributes, protect). All 23 calls of the measured title pass a
// nonzero attribute word; its bits are not decoded and nothing on the host depends on them, so it is accepted and only
// recorded (xmem_attributes). Its types cover committed 2 MiB and 64 KiB pages, reserve-only 64 KiB windows for physical pages, one
// MEM_RESERVE_PLACEHOLDER reservation and five MEM_REPLACE_PLACEHOLDER windows carved out of it, each then filled with
// XMemMapPhysicalPages. The guest page size sets the alignment and rounding of the region; the host's own pages stay
// 4 KiB (host large pages need SeLockMemoryPrivilege). A 2 MiB region the host places is reserved 2 MiB-aligned through
// VirtualAlloc2.
void* xmem_virtual_alloc(void* address, SIZE_T size, DWORD allocation_type, ULONGLONG attributes, DWORD protect);

void* WINAPI XMemVirtualAlloc(void* address, SIZE_T size, DWORD allocation_type, ULONGLONG attributes, DWORD protect) {
    note_attributes("XMemVirtualAlloc", attributes, size, _ReturnAddress());
    void* result = xmem_virtual_alloc(address, size, allocation_type, attributes, protect);
    // The title's memory (src/title_va_alias.h). Never forgotten: a released range is no longer committed, which
    // the copy also checks.
    if (result) gabriela::title_va_aliases().add_title_memory(reinterpret_cast<uintptr_t>(result), size);
    if (result && !address)
        gabriela::title_texture_views::reserve(reinterpret_cast<uintptr_t>(result), size, allocation_type, protect);
    return result;
}

void* xmem_virtual_alloc(void* address, SIZE_T size, DWORD allocation_type, ULONGLONG attributes, DWORD protect) {
    if (size == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    const DWORD page_mode = allocation_type & kXmemPageModeMask;
    if (page_mode != 0 && page_mode != kXmem64kPages && page_mode != kXmemLargePages) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    const DWORD unsupported = allocation_type & ~(kXmemHostAllocationTypeMask | kXmemPageModeMask);
    if (unsupported != 0) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 5)
            std::fprintf(stderr, "[rt] diag: XMemVirtualAlloc unsupported bits=0x%lx size=%zu\n",
                         static_cast<unsigned long>(unsupported), static_cast<size_t>(size));
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    DWORD host_type = allocation_type & kXmemHostAllocationTypeMask;
    if (host_type == 0) host_type = MEM_RESERVE | MEM_COMMIT;
    const DWORD host_prot = host_protect(protect);

    const bool commit = (host_type & MEM_COMMIT) != 0;
    const bool new_placeholder = (host_type & MEM_RESERVE_PLACEHOLDER) != 0;
    const bool replace = (host_type & MEM_REPLACE_PLACEHOLDER) != 0;
    const bool window = page_mode != 0 && !commit && !new_placeholder;
    if ((new_placeholder || replace || window || page_mode == kXmemLargePages) && !placeholder_api().available()) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }

    SYSTEM_INFO system_info{};
    GetSystemInfo(&system_info);
    SIZE_T page_granularity = system_info.dwPageSize;
    SIZE_T base_granularity = (host_type & MEM_RESERVE) ? system_info.dwAllocationGranularity : system_info.dwPageSize;
    if (page_mode == kXmem64kPages) page_granularity = base_granularity = kXmemPageSize64k;
    if (page_mode == kXmemLargePages) page_granularity = base_granularity = kXmemPageSize2m;
    if (new_placeholder || replace) {
        // Placeholders are split and replaced on allocation-granularity boundaries only.
        if (page_granularity < system_info.dwAllocationGranularity) page_granularity = system_info.dwAllocationGranularity;
        if (base_granularity < system_info.dwAllocationGranularity) base_granularity = system_info.dwAllocationGranularity;
    }
    if (page_granularity == 0 || (page_granularity & (page_granularity - 1)) != 0 || base_granularity == 0 ||
        (base_granularity & (base_granularity - 1)) != 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    if (address != nullptr) {
        const uintptr_t requested = reinterpret_cast<uintptr_t>(address);
        const uintptr_t max = (std::numeric_limits<uintptr_t>::max)();
        if (size > max - requested) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        const uintptr_t requested_end = requested + size;
        const uintptr_t base = requested & ~(static_cast<uintptr_t>(base_granularity) - 1);
        if (requested_end > max - (static_cast<uintptr_t>(page_granularity) - 1)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        const uintptr_t end = (requested_end + static_cast<uintptr_t>(page_granularity) - 1) &
                              ~(static_cast<uintptr_t>(page_granularity) - 1);
        address = reinterpret_cast<void*>(base);
        size = static_cast<SIZE_T>(end - base);
    } else if (replace) {
        SetLastError(ERROR_INVALID_PARAMETER);  // a replacement names the placeholder it replaces
        return nullptr;
    } else if (page_granularity > system_info.dwPageSize && !round_up_size(size, page_granularity, size)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    if (replace) {
        const std::lock_guard lock(g_phys_mutex);
        if (!isolate_placeholder(address, size)) {
            std::fprintf(stderr, "[rt] xmem: XMemVirtualAlloc(replace) isolate_placeholder FAILED addr=%p size=0x%zx type=0x%lx err=%lu\n",
                         address, static_cast<size_t>(size), static_cast<unsigned long>(allocation_type), GetLastError());
            return nullptr;
        }
        if (window) {
            // A reserve-only replacement stays a placeholder: the physical pages are mapped into it.
            record_window(address, size, host_prot);
            return address;
        }
        void* r = placeholder_api().virtual_alloc2(GetCurrentProcess(), address, size, host_type | MEM_RESERVE, host_prot,
                                                   nullptr, 0);
        if (!r) {
            std::fprintf(stderr, "[rt] xmem: XMemVirtualAlloc(replace) VirtualAlloc2 FAILED addr=%p size=0x%zx type=0x%lx err=%lu\n",
                         address, static_cast<size_t>(size), static_cast<unsigned long>(allocation_type), GetLastError());
        }
        return r;
    }
    if (new_placeholder || window) {
        void* const result = reserve_placeholder(address, size, base_granularity, attributes);
        if (result && window) {
            const std::lock_guard lock(g_phys_mutex);
            record_window(result, size, host_prot);
        }
        return result;
    }
    if (address == nullptr && placeholder_api().available()) {
        const SIZE_T align = (page_mode == kXmemLargePages) ? kXmemPageSize2m : 0;
        return alloc_with_requirements(nullptr, size, host_type, host_prot, align, attributes);
    }
    return VirtualAlloc(address, size, host_type, host_prot);
}

// With g_phys_mutex held. Maps `view` at the 64 KiB-aligned `address`, which holds no mapped page. MEM_REPLACE_PLACEHOLDER
// needs the view to fill one placeholder exactly, and earlier partial unmaps can leave several host placeholders in one
// run, so the run is mapped as one view per placeholder it spans. Views are capped at kMaxViewPages so that unmapping a
// page inside a long run only remaps the rest of one capped view, not the whole run.
constexpr uint64_t kMaxViewPages = 1024;  // 64 MiB

bool map_view(uintptr_t address, const View& view) {
    for (uint64_t mapped = 0; mapped < view.count;) {
        const uintptr_t base = address + mapped * kPhysicalPageSize;
        void* const target = reinterpret_cast<void*>(base);
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(target, &info, sizeof(info)) || info.State != MEM_RESERVE ||
            info.RegionSize < kPhysicalPageSize) {
            SetLastError(ERROR_INVALID_ADDRESS);
            return false;
        }
        const uint64_t available = info.RegionSize / kPhysicalPageSize;
        const uint64_t remaining = view.count - mapped;
        const uint64_t count = (std::min)({available, remaining, kMaxViewPages});
        const SIZE_T size = static_cast<SIZE_T>(count * kPhysicalPageSize);
        const uint64_t offset = view.offset + mapped * kPhysicalPageSize;
        if (!isolate_placeholder(target, size)) return false;
        if (!placeholder_api().map_view3(view.section->handle, GetCurrentProcess(), target, offset, size,
                                         MEM_REPLACE_PLACEHOLDER, view.protect, nullptr, 0)) {
            return false;
        }
        g_views.emplace(base, View{count, view.section, offset, view.protect, view.mirrored});
        using namespace gabriela::physical_texture_pages;
        changed(base, base + size, Change::map);
        mapped += count;
    }
    return true;
}

// With g_phys_mutex held. Unmaps every page in [start, end); the addresses become placeholders again. A view that
// reaches outside the range is unmapped whole, and its pages outside the range are mapped again, so neighbours keep
// their pages.
bool unmap_range(uintptr_t start, uintptr_t end) {
    auto it = g_views.upper_bound(start);
    if (it != g_views.begin()) {
        const auto prev = std::prev(it);
        if (prev->first + prev->second.count * kPhysicalPageSize > start) it = prev;
    }
    while (it != g_views.end() && it->first < end) {
        const uintptr_t base = it->first;
        const View view = it->second;
        const uintptr_t view_end = base + view.count * kPhysicalPageSize;
        if (!placeholder_api().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(base),
                                           MEM_PRESERVE_PLACEHOLDER)) {
            return false;
        }
        it = g_views.erase(it);
        using namespace gabriela::physical_texture_pages;
        changed(base, view_end, Change::unmap);
        if (base < start) {
            View left = view;
            left.count = (start - base) / kPhysicalPageSize;
            if (!map_view(base, left)) return false;
        }
        if (view_end > end) {
            const uint64_t skipped = (end - base) / kPhysicalPageSize;
            View right = view;
            right.count = view.count - skipped;
            right.offset += skipped * kPhysicalPageSize;
            return map_view(end, right);  // the last view the range touches
        }
    }
    return true;
}

bool unmap_page(uintptr_t address) { return unmap_range(address, address + kPhysicalPageSize); }

// With g_phys_mutex held. Maps physical page `page` (0: unmap) at the 64 KiB-aligned `address`, replacing what was
// mapped there. The caller has found the window.
bool map_page(uintptr_t address, uint64_t page, DWORD protect) {
    if (!unmap_page(address)) return false;
    if (page == 0) return true;
    const auto it = g_pages.find(page);
    if (it == g_pages.end()) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    return map_view(address, View{1, it->second.section, it->second.offset, protect});
}

// Two of the measured windows are reserved PAGE_NOACCESS for the CPU and the GPU alike; pages mapped there are still
// GPU memory, which the D3D12 layer reads on the CPU.
DWORD view_protect(const Window& window) {
    // A view takes no cache modifier. Three of the measured windows carry PAGE_WRITECOMBINE (0x400) next to
    // PAGE_READWRITE: Wine's MapViewOfFile3 refuses it, and PAGE_NOCACHE, with ERROR_INVALID_PARAMETER, and on Windows
    // the view comes out write-combined, which an import of those pages as a GPU buffer refuses (#7218). PAGE_GUARD
    // is an access alarm, not a cache modifier, so it is left as the window has it.
    const DWORD protect = window.protect & ~static_cast<DWORD>(PAGE_WRITECOMBINE | PAGE_NOCACHE);
    return protect == PAGE_NOACCESS ? PAGE_READWRITE : protect;
}

bool aligned_page_address(uintptr_t address) { return (address & (kPhysicalPageSize - 1)) == 0; }

// gta6rt --trace FILE: the first XMemAllocatePhysicalPages for each distinct attribute word goes to the startup trace
// as an "xmem_physical_pages" event with the page count and the caller.
void note_physical_attributes(uint64_t attributes, uint64_t count, const void* caller) {
    if (!rt::startup_trace::enabled()) return;
    static std::mutex mutex;
    static std::set<uint64_t> seen;
    {
        const std::lock_guard lock(mutex);
        if (!seen.insert(attributes).second) return;
    }
    rt::startup_trace::event("xmem_physical_pages",
                             "\"api\":\"XMemAllocatePhysicalPages\",\"attributes\":" +
                                 rt::startup_trace::quote(rt::startup_trace::hex(attributes)) +
                                 ",\"pages\":" + std::to_string(count) + caller_field(caller));
}

// BOOL XMemAllocatePhysicalPages(attributes, UINT64* pageCount, UINT64* pageArray). Measured at four call sites: RCX is
// a constant attribute word, RDX points at the number of 64 KiB pages (every caller computes it as the byte size
// rounded up and shifted right by 16), R8 at an array that receives one page number per page. The result is tested as
// a 32-bit BOOL. After success every caller compares the count with the one it asked for and frees the pages if they
// differ, so the count is in/out.
//
// Each call is backed by one pagefile-backed section of count * 64 KiB: committed (charged) at once, given physical
// memory as it is touched, zero-filled. Pages keep their contents while unmapped or mapped elsewhere, and one page can
// be mapped at several addresses. ASSUMPTION: the attribute word (memory type, perhaps the page size) is not decoded;
// every page is 64 KiB, which all four callers' arithmetic agrees with.
BOOL WINAPI XMemAllocatePhysicalPages(uint64_t attributes, uint64_t* page_count, uint64_t* page_array) {
    note_physical_attributes(attributes, page_count ? *page_count : 0, _ReturnAddress());
    if (!page_count || (*page_count && !page_array)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const uint64_t count = *page_count;
    if (count == 0) return TRUE;

    const std::lock_guard lock(g_phys_mutex);
    if (count > g_free_slots.size() + (kPageSlotLimit - g_next_slot)) {
        *page_count = 0;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    const uint64_t bytes = count * kPhysicalPageSize;  // below 2^37: count is below 2^21
    const HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                             static_cast<DWORD>(bytes >> 32), static_cast<DWORD>(bytes), nullptr);
    if (!handle) {
        *page_count = 0;
        return FALSE;
    }
    const auto section = std::make_shared<Section>(handle);
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t slot;
        if (!g_free_slots.empty()) {
            slot = g_free_slots.back();
            g_free_slots.pop_back();
        } else {
            slot = g_next_slot++;
        }
        const uint64_t page = slot * kFramesPerPage;
        g_pages[page] = PhysicalPage{section, i * kPhysicalPageSize};
        page_array[i] = page;
    }
    return TRUE;
}

// BOOL XMemFreePhysicalPages(UINT64 pageCount, UINT64* pageArray). Measured at three call sites: RCX is the count (the
// one XMemAllocatePhysicalPages returned, or the sum of several allocations), RDX the array. The callers unmap the
// pages first; a page that is still mapped keeps its memory until it is unmapped. FALSE, with the entries before it
// freed, for a number that is not a live page.
BOOL WINAPI XMemFreePhysicalPages(uint64_t page_count, const uint64_t* page_array) {
    if (page_count && !page_array) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const std::lock_guard lock(g_phys_mutex);
    for (uint64_t i = 0; i < page_count; ++i) {
        const auto it = g_pages.find(page_array[i]);
        if (it == g_pages.end()) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        g_pages.erase(it);
        g_free_slots.push_back(page_array[i] / kFramesPerPage);
    }
    return TRUE;
}

// PVOID XMemMapPhysicalPages(PVOID address, UINT64 pageCount, UINT64* pageArray). Measured at twelve call sites: RCX
// is an address in a window XMemVirtualAlloc reserved, RDX a 64-bit count, R8 the pages to map there one after another,
// or null to unmap that many (four calls at shutdown). Callers test the 64-bit result for zero, so it is the address on
// success. A page number of 0 in the array unmaps that one page.
//
// Consecutive pages of one allocation are mapped as one view (MapViewOfFile3 into a placeholder of their size); a
// page remapped or unmapped later splits its view, and its neighbours stay mapped. The range is unmapped first, so a
// page number that is not a live page fails with the pages before it mapped and the rest of the range unmapped.
void* WINAPI XMemMapPhysicalPages(void* address, uint64_t page_count, const uint64_t* page_array) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(address);
    if (!aligned_page_address(start) || page_count > (std::numeric_limits<uintptr_t>::max)() / kPhysicalPageSize ||
        start > (std::numeric_limits<uintptr_t>::max)() - page_count * kPhysicalPageSize) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if (!placeholder_api().available()) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    const std::lock_guard lock(g_phys_mutex);
    const uintptr_t end = start + page_count * kPhysicalPageSize;
    if (!page_array) return unmap_range(start, end) ? address : nullptr;
    const Window* const window = find_window(start, page_count * kPhysicalPageSize);
    if (!window) {
        std::fprintf(stderr, "[rt] xmem: XMemMapPhysicalPages FAILED find_window addr=%p pages=%llu\n",
                     address, static_cast<unsigned long long>(page_count));
        SetLastError(ERROR_INVALID_ADDRESS);
        return nullptr;
    }
    const DWORD protect = view_protect(*window);
    if (!unmap_range(start, end)) {
        std::fprintf(stderr, "[rt] xmem: XMemMapPhysicalPages FAILED unmap_range addr=%p pages=%llu err=%lu\n",
                     address, static_cast<unsigned long long>(page_count), GetLastError());
        return nullptr;
    }
    for (uint64_t i = 0; i < page_count;) {
        if (page_array[i] == 0) {
            ++i;
            continue;
        }
        const auto it = g_pages.find(page_array[i]);
        if (it == g_pages.end()) {
            std::fprintf(stderr, "[rt] xmem: XMemMapPhysicalPages FAILED bad page_id=0x%llx at i=%llu\n",
                         static_cast<unsigned long long>(page_array[i]), static_cast<unsigned long long>(i));
            SetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        View view{1, it->second.section, it->second.offset, protect};
        while (i + view.count < page_count) {
            const auto next = g_pages.find(page_array[i + view.count]);
            if (next == g_pages.end() || next->second.section != view.section ||
                next->second.offset != view.offset + view.count * kPhysicalPageSize) {
                break;
            }
            ++view.count;
        }
        if (!map_view(start + i * kPhysicalPageSize, view)) {
            std::fprintf(stderr, "[rt] xmem: XMemMapPhysicalPages FAILED map_view addr=%p count=%llu err=%lu\n",
                         reinterpret_cast<void*>(start + i * kPhysicalPageSize),
                         static_cast<unsigned long long>(view.count), GetLastError());
            return nullptr;
        }
        i += view.count;
    }
    return address;
}

// BOOL XMemMapPhysicalPagesScatter(PVOID* addresses, ULONG_PTR pageCount, ULONG_PTR* pageArray). At two call sites:
// RCX is an array of addresses, RDX the count, R8 the page for each address (an entry of 0, or a null array,
// unmaps). The result is tested as a 32-bit BOOL. Like MapUserPhysicalPagesScatter: entry i maps pageArray[i] at
// addresses[i].
BOOL WINAPI XMemMapPhysicalPagesScatter(void* const* addresses, uint64_t page_count, const uint64_t* page_array) {
    if ((page_count && !addresses) || page_count > SIZE_MAX / sizeof(*addresses)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!placeholder_api().available()) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    const std::lock_guard lock(g_phys_mutex);
    for (uint64_t i = 0; i < page_count; ++i) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(addresses[i]);
        if (!aligned_page_address(address)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        const uint64_t page = page_array ? page_array[i] : 0;
        if (page == 0) {
            if (!unmap_page(address)) return FALSE;
            continue;
        }
        const Window* const window = find_window(address, kPhysicalPageSize);
        if (!window) {
            SetLastError(ERROR_INVALID_ADDRESS);
            return FALSE;
        }
        if (!map_page(address, page, view_protect(*window))) return FALSE;
    }
    return TRUE;
}

UINT WINAPI XMemGetWriteWatch(DWORD flags, void* base_address, SIZE_T region_size, void** addresses, ULONG_PTR* count,
                              ULONG* granularity) {
    return GetWriteWatch(flags, base_address, region_size, addresses, count, granularity);
}

UINT WINAPI XMemResetWriteWatch(void* base_address, SIZE_T region_size) {
    return ResetWriteWatch(base_address, region_size);
}

// BOOL XMemTransferMemory(XMEM_TRANSFER_TYPE type, SIZE_T size). Its reference page and the XMEM_TRANSFER_TYPE enum
// page (gaming/gdk/docs/reference/system/xmem/{functions/xmemtransfermemory,enums/xmem_transfer_type}) are NDA
// topics on Microsoft Learn, so the shape comes from public code built against the GDK's xmem.h: Microsoft's
// XBOX-MonoGame-NetRumble sample (console/NetRumble.Bootstrap/Main.cpp) and FNA-XNA/NativeAOT-Xbox (Bootstrap/Main.cpp)
// both call `if (!XMemTransferMemory(XMemTransferTitleToSystem, additionalKernelPoolMemory))` with a `const size_t`,
// commented "Transfer additional memory to kernel pool" and "Must be multiples of 2MB sizes". So: two arguments, the
// enum (32 bits) in ECX and the size in RDX, and a zero return is failure. The public XLaunchNewGame page adds that
// "Memory transferred to the system using XMemTransferMemory (NDA topic) is persisted", and the game-save debugging
// page suggests it for E_OUTOFMEMORY "to transfer some memory to the system partition".
//
// On the console it moves budget between the title's partition and the system's. A PC has one pool and no budget
// split, so there is nothing to move: every direction and size returns TRUE and nothing is allocated or reserved. Not
// known (the pages are NDA): the numeric XMEM_TRANSFER_TYPE values, and whether the console refuses or rounds a size
// that is not a multiple of 2 MiB. Refusing would stop a title at startup (both samples return -1), while succeeding
// changes nothing here. TRUE is 1 in EAX, so it also reads as true if the real return type is a one-byte bool.
//
// gta6rt --trace FILE: the first call for each distinct (type, size) pair goes to the startup trace as an
// "xmem_transfer" event with the caller as module+RVA, so a run with the executable records the values it passes.
BOOL WINAPI XMemTransferMemory(uint32_t type, SIZE_T size) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[rt] xmem: XMemTransferMemory(type %u, %zu bytes): a PC has no title/system memory partition; "
                     "returning TRUE without moving anything (logged once)\n",
                     type, static_cast<size_t>(size));
    }
    if (rt::startup_trace::enabled()) {
        static std::mutex mutex;
        static std::set<std::pair<uint32_t, uint64_t>> seen;
        bool first = false;
        {
            const std::lock_guard lock(mutex);
            first = seen.insert({type, static_cast<uint64_t>(size)}).second;
        }
        if (first) {
            rt::startup_trace::event(
                "xmem_transfer",
                "\"api\":\"XMemTransferMemory\",\"type\":" + std::to_string(type) +
                    ",\"size\":" + std::to_string(static_cast<uint64_t>(size)) + ",\"caller\":" +
                    rt::startup_trace::quote(
                        rt::startup_trace::where(reinterpret_cast<uint64_t>(_ReturnAddress()))));
        }
    }
    return TRUE;
}

// kernel32!VirtualAlloc as a title calls it. The console's allocation type has two bits of its own, MEM_GRAPHICS
// (0x10000000, memory the GPU reads) and MEM_TITLE (0x40000000, the title's own heap). On a PC the host rejects both
// with ERROR_INVALID_PARAMETER (measured on Windows 11 26200: VirtualAlloc(NULL, 64 KiB, MEM_COMMIT | MEM_RESERVE |
// 0x10000000, PAGE_READWRITE) returns NULL; so does 0x40000000), so an engine allocating its heaps this way gets
// NULL at boot. Both are hints about where the memory lives; the host has no such split, so they are dropped and
// the rest is passed through. The PAGE_GRAPHICS_* protection bits are dropped (host_protect). Not done: whether
// graphics memory has to come from an arena the D3D12 layer can see (#313).
constexpr DWORD kMemGraphics = 0x10000000;
constexpr DWORD kMemTitle = 0x40000000;

LPVOID WINAPI TitleVirtualAlloc(LPVOID address, SIZE_T size, DWORD allocation_type, DWORD protect) {
    const DWORD cleaned_type = allocation_type & ~(kMemGraphics | kMemTitle | kXmemPageModeMask);
    LPVOID result = VirtualAlloc(address, size, cleaned_type, host_protect(protect));
    if (!result) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
            std::fprintf(stderr, "[rt] diag: TitleVirtualAlloc FAILED addr=%p size=%zu type=0x%lx->0x%lx prot=0x%lx err=%lu\n",
                         address, static_cast<size_t>(size), static_cast<unsigned long>(allocation_type),
                         static_cast<unsigned long>(cleaned_type), static_cast<unsigned long>(protect),
                         static_cast<unsigned long>(GetLastError()));
    }
    if (result) gabriela::title_va_aliases().add_title_memory(reinterpret_cast<uintptr_t>(result), size);
    if (result && !address)
        gabriela::title_texture_views::reserve(reinterpret_cast<uintptr_t>(result), size, allocation_type, protect);
    return result;
}

BOOL WINAPI TitleVirtualFree(LPVOID address, SIZE_T size, DWORD free_type) {
    const BOOL freed = VirtualFree(address, size, free_type);
    if (freed && free_type == MEM_RELEASE) {
        const auto addr = reinterpret_cast<uintptr_t>(address);
        gabriela::title_texture_views::release(addr);
        gabriela::title_va_aliases().remove_title_memory(addr);
    }
    return freed;
}

}  // namespace

namespace rt::xmem {

HRESULT copy_page_mappings(uint32_t count, const PageBatch* batches, uintptr_t pool, uint32_t pool_pages,
                           uint32_t flags) try {
    if (flags || !aligned_page_address(pool) || pool_pages > (UINTPTR_MAX - pool) / kPhysicalPageSize)
        return E_INVALIDARG;
    if (!count) return S_OK;
    if (!batches || !placeholder_api().available()) return batches ? E_NOTIMPL : E_INVALIDARG;

    struct Mapping {
        uintptr_t address;
        View view;
    };
    std::vector<Mapping> pending;
    const std::lock_guard lock(g_phys_mutex);
    const auto process = GetCurrentProcess();
    const auto read = [process](uintptr_t base, uint32_t index, auto& out) {
        const uint64_t offset = uint64_t{index} * sizeof(out);
        return base && offset <= UINTPTR_MAX - base &&
               ReadProcessMemory(process, reinterpret_cast<const void*>(base + offset), &out, sizeof(out), nullptr);
    };
    const auto source_page = [](uintptr_t address, DWORD protect) -> View {
        auto it = g_views.upper_bound(address);
        if (it != g_views.begin()) {
            --it;
            const auto relative = address - it->first;
            if (relative < it->second.count * kPhysicalPageSize)
                return {1, it->second.section, it->second.offset + relative, protect};
        }
        return {1, {}, 0, protect};
    };

    uint64_t missing_source = 0;
    // Snapshot every source before editing any destination, including overlapping copies.
    for (uint32_t i = 0; i < count; ++i) {
        PageBatch batch{};
        if (!read(reinterpret_cast<uintptr_t>(batches), i, batch) || !aligned_page_address(batch.destination))
            return E_INVALIDARG;
        auto destination = batch.destination;
        for (uint32_t j = 0; j < batch.count; ++j) {
            PageRange range{};
            if (!read(reinterpret_cast<uintptr_t>(batch.ranges), j, range) || range.kind > 3 ||
                range.count > (UINTPTR_MAX - destination) / kPhysicalPageSize)
                return E_INVALIDARG;
            if (!range.count) continue;
            const uint64_t bytes = uint64_t{range.count} * kPhysicalPageSize;
            if (range.kind != 3) {
                const auto* window = find_window(destination, bytes);
                if (!window || (range.kind < 2 && !pool) ||
                    (range.kind == 0 && uint64_t{range.start} + range.count > pool_pages) ||
                    (range.kind == 1 && range.start >= pool_pages))
                    return E_INVALIDARG;
                const DWORD protect = view_protect(*window);
                for (uint32_t p = 0; p < range.count; ++p) {
                    const auto address = destination + uint64_t{p} * kPhysicalPageSize;
                    View view{1, {}, 0, protect};
                    if (range.kind < 2) {
                        const auto source = pool + (uint64_t{range.start} + (range.kind == 0 ? p : 0)) * kPhysicalPageSize;
                        view = source_page(source, protect);
                        if (!view.section) {
                            if (const auto cpu = gabriela::title_texture_views::cpu_address(source, kPhysicalPageSize))
                                view = source_page(cpu, protect);
                        }
                        if (!view.section) ++missing_source;
                    }
                    if (!pending.empty()) {
                        auto& last = pending.back();
                        const auto span = last.view.count * kPhysicalPageSize;
                        if (last.address + span == address && last.view.section == view.section &&
                            last.view.protect == view.protect && (!view.section || last.view.offset + span == view.offset)) {
                            ++last.view.count;
                            continue;
                        }
                    }
                    pending.push_back({address, std::move(view)});
                }
            }
            destination += bytes;
        }
    }
    uint64_t mapped = 0, unmapped = 0, paired = 0, mirrored = 0, kept = 0;
    const auto remap = [](uintptr_t address, const View& view) {
        return unmap_range(address, address + view.count * kPhysicalPageSize) &&
               (!view.section || map_view(address, view));
    };
    const auto remap_error = [] {
        const DWORD error = GetLastError();
        return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
    };
    for (const auto& op : pending) {
        if (!remap(op.address, op.view)) return remap_error();
        (op.view.section ? mapped : unmapped) += op.view.count;
    }
    for (const auto& op : pending) {
        const auto bytes = op.view.count * kPhysicalPageSize;
        const auto cpu = gabriela::title_texture_views::cpu_address(op.address, bytes);
        const auto* window = cpu ? find_window(cpu, bytes) : nullptr;
        if (!window) continue;
        paired += op.view.count;
        const auto end = cpu + bytes;
        for (auto address = cpu; address < end;) {
            auto next = g_views.upper_bound(address);
            if (next != g_views.begin()) {
                const auto prev = std::prev(next);
                const auto view_end = prev->first + prev->second.count * kPhysicalPageSize;
                if (address < view_end && !prev->second.mirrored) {
                    kept += ((std::min)(end, view_end) - address) / kPhysicalPageSize;
                    address = view_end;  // The title owns this CPU mapping.
                    continue;
                }
            }
            const auto stop = next != g_views.end() ? (std::min)(end, next->first) : end;
            View mirror{(stop - address) / kPhysicalPageSize, op.view.section,
                        op.view.offset + (address - cpu), view_protect(*window), true};
            if (!remap(address, mirror)) return remap_error();
            if (mirror.section) mirrored += mirror.count;
            address = stop;
        }
    }
    static std::atomic<uint64_t> mappings{0}, holes{0}, missing{0}, cpu_pairs{0}, cpu_mappings{0}, cpu_kept{0}, calls{0};
    const auto m = mappings.fetch_add(mapped, std::memory_order_relaxed) + mapped;
    const auto h = holes.fetch_add(unmapped, std::memory_order_relaxed) + unmapped;
    const auto lost = missing.fetch_add(missing_source, std::memory_order_relaxed) + missing_source;
    const auto p = cpu_pairs.fetch_add(paired, std::memory_order_relaxed) + paired;
    const auto c = cpu_mappings.fetch_add(mirrored, std::memory_order_relaxed) + mirrored;
    const auto k = cpu_kept.fetch_add(kept, std::memory_order_relaxed) + kept;
    const auto n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0)
        std::fprintf(stderr, "[rt] xmem: queue page mappings #%llu mapped=%llu unmapped=%llu "
                             "cpu_paired=%llu cpu_mirrors=%llu cpu_kept=%llu missing_source=%llu\n",
                     static_cast<unsigned long long>(n), static_cast<unsigned long long>(m),
                     static_cast<unsigned long long>(h), static_cast<unsigned long long>(p),
                     static_cast<unsigned long long>(c), static_cast<unsigned long long>(k),
                     static_cast<unsigned long long>(lost));
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}

[[maybe_unused]] const bool registered_queue_page_mappings = (queue_page_mappings = &copy_page_mappings, true);

HRESULT access_physical_pages(const uint64_t* page_ids, size_t page_count, uint16_t page_offset, size_t size,
                              PhysicalChunkFn fn, void* ctx) {
    if (!fn) return E_INVALIDARG;
    if (size == 0) return S_OK;
    if (!page_ids) return E_INVALIDARG;
    if (size > (std::numeric_limits<uint64_t>::max)() - page_offset) return E_INVALIDARG;

    const uint64_t total_end = static_cast<uint64_t>(page_offset) + size;
    const uint64_t needed_u64 = (total_end - 1) / kPhysicalPageSize + 1;
    if (page_count < needed_u64) return E_INVALIDARG;
    const size_t needed = static_cast<size_t>(needed_u64);

    struct Run {
        std::shared_ptr<Section> section;
        uint64_t offset;
        uint64_t pages;
    };
    std::vector<Run> runs;
    {
        const std::lock_guard lock(g_phys_mutex);
        for (size_t i = 0; i < needed; ++i) {
            const auto it = g_pages.find(page_ids[i]);
            if (it == g_pages.end()) return E_INVALIDARG;
            if (!runs.empty() && runs.back().section == it->second.section &&
                runs.back().offset + runs.back().pages * kPhysicalPageSize == it->second.offset &&
                runs.back().pages < kMaxViewPages) {
                ++runs.back().pages;
            } else {
                runs.push_back(Run{it->second.section, it->second.offset, 1});
            }
        }
    }

    struct WrittenSpan {
        std::shared_ptr<Section> section;
        uint64_t offset;
        size_t bytes;
    };
    std::vector<WrittenSpan> written;
    written.reserve(runs.size());

    HRESULT hr = S_OK;
    uint64_t within = page_offset;
    size_t done = 0;
    for (const Run& run : runs) {
        const SIZE_T map_bytes = static_cast<SIZE_T>(run.pages * kPhysicalPageSize);
        void* const view = MapViewOfFile(run.section->handle, FILE_MAP_WRITE, static_cast<DWORD>(run.offset >> 32),
                                         static_cast<DWORD>(run.offset), map_bytes);
        if (!view) {
            const DWORD err = GetLastError();
            hr = err ? HRESULT_FROM_WIN32(err) : E_OUTOFMEMORY;
            break;
        }
        const uint64_t avail = run.pages * kPhysicalPageSize - within;
        const size_t chunk = static_cast<size_t>((std::min)(avail, static_cast<uint64_t>(size - done)));
        written.push_back(WrittenSpan{run.section, run.offset + within, chunk});
        hr = fn(ctx, static_cast<uint8_t*>(view) + within, chunk, done);
        UnmapViewOfFile(view);
        if (FAILED(hr)) break;
        done += chunk;
        within = 0;
    }

    if (!written.empty()) {
        std::vector<std::pair<uintptr_t, uintptr_t>> reopen_ranges;
        {
            const std::lock_guard lock(g_phys_mutex);
            if (!g_views.empty()) {
                for (const WrittenSpan& span : written) {
                    const uint64_t span_begin = span.offset;
                    const uint64_t span_end = span.offset + span.bytes;
                    for (const auto& [view_va, view] : g_views) {
                        if (view.section != span.section) continue;
                        const uint64_t view_begin = view.offset;
                        const uint64_t view_end = view.offset + view.count * kPhysicalPageSize;
                        const uint64_t ov_begin = (std::max)(span_begin, view_begin);
                        const uint64_t ov_end = (std::min)(span_end, view_end);
                        if (ov_begin < ov_end) {
                            const uintptr_t va_begin = view_va + static_cast<uintptr_t>(ov_begin - view_begin);
                            const uintptr_t va_end = view_va + static_cast<uintptr_t>(ov_end - view_begin);
                            reopen_ranges.emplace_back(va_begin, va_end);
                        }
                    }
                }
            }
        }
        if (!reopen_ranges.empty()) {
            using namespace gabriela::physical_texture_pages;
            std::sort(reopen_ranges.begin(), reopen_ranges.end());
            uintptr_t cur_begin = reopen_ranges[0].first;
            uintptr_t cur_end = reopen_ranges[0].second;
            for (size_t i = 1; i < reopen_ranges.size(); ++i) {
                if (reopen_ranges[i].first <= cur_end) {
                    cur_end = (std::max)(cur_end, reopen_ranges[i].second);
                } else {
                    changed(cur_begin, cur_end, Change::write);
                    gabriela::kernel_writes::reopen(reinterpret_cast<const void*>(cur_begin), cur_end - cur_begin);
                    cur_begin = reopen_ranges[i].first;
                    cur_end = reopen_ranges[i].second;
                }
            }
            changed(cur_begin, cur_end, Change::write);
            gabriela::kernel_writes::reopen(reinterpret_cast<const void*>(cur_begin), cur_end - cur_begin);
        }
    }

    return hr;
}

}  // namespace rt::xmem

#define TITLE_VIRTUAL_MEMORY(dll)                                             \
    {dll, "VirtualAlloc", reinterpret_cast<void*>(&TitleVirtualAlloc)},       \
    {dll, "VirtualFree", reinterpret_cast<void*>(&TitleVirtualFree)}

// The classic libraries and the memory api sets a title's imports name.
SHIM_TABLE(title_memory,
    TITLE_VIRTUAL_MEMORY("kernel32.dll"),
    TITLE_VIRTUAL_MEMORY("kernelbase.dll"),
    TITLE_VIRTUAL_MEMORY("api-ms-win-core-memory-l1-1-0.dll"),
    TITLE_VIRTUAL_MEMORY("api-ms-win-core-memory-l1-1-1.dll"),
    TITLE_VIRTUAL_MEMORY("api-ms-win-core-memory-l1-1-2.dll"),
    TITLE_VIRTUAL_MEMORY("api-ms-win-core-memory-l1-1-3.dll"),
    TITLE_VIRTUAL_MEMORY("api-ms-win-core-memory-l1-1-4.dll"),
    TITLE_VIRTUAL_MEMORY("api-ms-win-core-memory-l1-1-5.dll"),
    TITLE_VIRTUAL_MEMORY("api-ms-win-core-memory-l1-1-6.dll"),
);

SHIM_TABLE(xmem,
    {"xmem.dll", "XMemAlloc", reinterpret_cast<void*>(&XMemAlloc)},
    {"xmem.dll", "XMemFree", reinterpret_cast<void*>(&XMemFree)},
    {"xmem.dll", "XMemVirtualQuery", reinterpret_cast<void*>(&XMemVirtualQuery)},
    {"xmem.dll", "XMemGetWorkingSetStatistics", reinterpret_cast<void*>(&XMemGetWorkingSetStatistics)},
    {"xmem.dll", "XMemVirtualAlloc", reinterpret_cast<void*>(&XMemVirtualAlloc)},
    {"xmem.dll", "XMemGetWriteWatch", reinterpret_cast<void*>(&XMemGetWriteWatch)},
    {"xmem.dll", "XMemResetWriteWatch", reinterpret_cast<void*>(&XMemResetWriteWatch)},
    {"xmem.dll", "XMemTransferMemory", reinterpret_cast<void*>(&XMemTransferMemory)},
    {"xmem.dll", "XMemAllocDefault", reinterpret_cast<void*>(&XMemAllocDefault)},
    {"xmem.dll", "XMemFreeDefault", reinterpret_cast<void*>(&XMemFreeDefault)},
    {"xmem.dll", "XMemIsToolsMemAvailable", reinterpret_cast<void*>(&XMemIsToolsMemAvailable)},
    {"xmem.dll", "XMemAllocatePhysicalPages", reinterpret_cast<void*>(&XMemAllocatePhysicalPages)},
    {"xmem.dll", "XMemFreePhysicalPages", reinterpret_cast<void*>(&XMemFreePhysicalPages)},
    {"xmem.dll", "XMemMapPhysicalPages", reinterpret_cast<void*>(&XMemMapPhysicalPages)},
    {"xmem.dll", "XMemMapPhysicalPagesScatter", reinterpret_cast<void*>(&XMemMapPhysicalPagesScatter)},
);
