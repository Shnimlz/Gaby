// CPU-only unit tests for HangDiagnostics (runtime/src/vulkan_hang_diag.h): synthetic device callbacks exercise
// buffer marker ring allocation, wrap-around beyond kRingSize, identifying in-flight (started && !finished) ops
// vs unstarted or retired slots, one-shot VK_EXT_device_fault reporting, and clean destruction.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "../src/vulkan_hang_diag.h"
#include "../src/vulkan_address_binding.h"
#include "../src/arena_allocation_history.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

std::array<std::uint32_t, gabriela::HangDiagnostics::kRingSize * 2> fake_ring{};
unsigned buffer_created, buffer_destroyed, mem_allocated, mem_freed, mem_bound, mem_mapped, mem_unmapped;
unsigned marker_writes, fault_queries;

VKAPI_ATTR VkResult VKAPI_CALL fake_create_buffer(VkDevice, const VkBufferCreateInfo* info,
                                                  const VkAllocationCallbacks*, VkBuffer* out) {
    if (!info || info->size != gabriela::HangDiagnostics::kBufferBytes) return VK_ERROR_INITIALIZATION_FAILED;
    *out = reinterpret_cast<VkBuffer>(std::uintptr_t(0x101));
    ++buffer_created;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL fake_destroy_buffer(VkDevice, VkBuffer, const VkAllocationCallbacks*) {
    ++buffer_destroyed;
}
VKAPI_ATTR void VKAPI_CALL fake_get_reqs(VkDevice, VkBuffer, VkMemoryRequirements* req) {
    req->size = gabriela::HangDiagnostics::kBufferBytes;
    req->alignment = 64;
    req->memoryTypeBits = 2;  // match memory index 1
}
VKAPI_ATTR VkResult VKAPI_CALL fake_alloc_mem(VkDevice, const VkMemoryAllocateInfo* info,
                                              const VkAllocationCallbacks*, VkDeviceMemory* out) {
    if (!info || info->memoryTypeIndex != 1) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *out = reinterpret_cast<VkDeviceMemory>(std::uintptr_t(0x202));
    ++mem_allocated;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL fake_free_mem(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) { ++mem_freed; }
VKAPI_ATTR VkResult VKAPI_CALL fake_bind_mem(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) {
    ++mem_bound;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL fake_map_mem(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags,
                                            void** out) {
    *out = fake_ring.data();
    ++mem_mapped;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL fake_unmap_mem(VkDevice, VkDeviceMemory) { ++mem_unmapped; }

VKAPI_ATTR void VKAPI_CALL fake_write_marker(VkCommandBuffer, VkPipelineStageFlagBits, VkBuffer, VkDeviceSize offset,
                                             std::uint32_t marker) {
    const std::size_t idx = std::size_t(offset / sizeof(std::uint32_t));
    if (idx < fake_ring.size()) fake_ring[idx] = marker;
    ++marker_writes;
}

VKAPI_ATTR VkResult VKAPI_CALL fake_get_fault(VkDevice, VkDeviceFaultCountsEXT* counts, VkDeviceFaultInfoEXT* info) {
    ++fault_queries;
    counts->addressInfoCount = 1;
    counts->vendorInfoCount = 1;
    if (!info) return VK_SUCCESS;
    std::snprintf(info->description, VK_MAX_DESCRIPTION_SIZE, "synthetic fault");
    if (info->pAddressInfos) {
        info->pAddressInfos[0].addressType = VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT;
        info->pAddressInfos[0].reportedAddress = 0x12345678ULL;
        info->pAddressInfos[0].addressPrecision = 4096;
    }
    if (info->pVendorInfos) {
        std::snprintf(info->pVendorInfos[0].description, VK_MAX_DESCRIPTION_SIZE, "gfx_0");
        info->pVendorInfos[0].vendorFaultCode = 0xDEAD;
        info->pVendorInfos[0].vendorFaultData = 0xBEEF;
    }
    return VK_SUCCESS;
}

struct RecordedFaultHook {
    int calls = 0;
    bool saw_last_completed = false;
    bool saw_in_flight = false;
    std::uint32_t in_flight_s10 = 0;
    std::uint32_t last_s4 = 0;
    std::size_t addr_count = 0;
    std::uint64_t addr0 = 0;
};

void fake_fault_hook(void* context, const char* kind, const gabriela::HangDiagnostics::Entry& entry,
                     const gabriela::HangDiagnostics::FaultAddressRecord* fault_addrs, std::size_t fault_addr_count) {
    auto* rec = static_cast<RecordedFaultHook*>(context);
    ++rec->calls;
    if (fault_addr_count) {
        rec->addr_count = fault_addr_count;
        rec->addr0 = fault_addrs[0].address;
    }
    if (std::strcmp(kind, "last_completed") == 0) {
        rec->saw_last_completed = true;
        if (entry.user_data_count > 4) rec->last_s4 = entry.user_data[4];
    } else if (std::strcmp(kind, "in_flight") == 0) {
        rec->saw_in_flight = true;
        if (entry.user_data_count > 10) rec->in_flight_s10 = entry.user_data[10];
    }
}

struct RecordedAddressHook {
    int calls = 0;
    std::size_t count = 0;
    std::uint64_t addr0 = 0;
};

void fake_addr_hook(void* context, const gabriela::HangDiagnostics::FaultAddressRecord* addrs, std::size_t count) {
    auto* rec = static_cast<RecordedAddressHook*>(context);
    ++rec->calls;
    rec->count = count;
    if (count && addrs) rec->addr0 = addrs[0].address;
}

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "failed at line %d: %s\n", __LINE__, #cond);   \
            return 1;                                                            \
        }                                                                        \
    } while (false)

}  // namespace

int main() {
    fake_ring.fill(0x5A5A5A5AU);
    VkPhysicalDeviceMemoryProperties mem{};
    mem.memoryTypeCount = 2;
    mem.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    mem.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    gabriela::HangDiagnostics::Functions fn{
        fake_create_buffer,
        fake_destroy_buffer,
        fake_get_reqs,
        fake_alloc_mem,
        fake_free_mem,
        fake_bind_mem,
        fake_map_mem,
        fake_unmap_mem,
        fake_write_marker,
        fake_get_fault,
    };

    const VkDevice dev = reinterpret_cast<VkDevice>(std::uintptr_t(0x303));
    const VkCommandBuffer cb = reinterpret_cast<VkCommandBuffer>(std::uintptr_t(0x404));
    {
        gabriela::HangDiagnostics diag(dev, fn, mem, true, true);
        CHECK(diag.markers_enabled() && diag.device_fault_enabled());
        CHECK(buffer_created == 1 && mem_allocated == 1 && mem_bound == 1 && mem_mapped == 1);
        RecordedFaultHook hook_state{};
        diag.set_fault_entry_hook(&hook_state, &fake_fault_hook);
        RecordedAddressHook addr_state{};
        diag.set_fault_address_hook(&addr_state, &fake_addr_hook);
        const std::uint32_t submit_seq = diag.allocate_submit_seq();
        CHECK(submit_seq != 0);

        std::array<std::uint32_t, 36> ud{};
        ud[4] = 0x11223344u;
        ud[10] = 0x0c00a000u;

        gabriela::HangDiagnostics::ProgressCursor cur{submit_seq, 0, 2, 0, 4};
        // Fill > kRingSize ops cleanly (simulate completed execution for 1..kRingSize+1).
        for (std::size_t i = 0; i < gabriela::HangDiagnostics::kRingSize + 1; ++i) {
            cur.list_index = 0;
            cur.cmd_index = std::uint32_t(i & 3u);
            const std::uint32_t s = diag.begin_op(cb, "dispatch", "CS_Warmup", 0xABC, std::uint32_t(i), 1, 1, 0,
                                                  ud.data(), std::uint32_t(ud.size()), &cur);
            diag.end_op(cb, s);
        }
        // Op kRingSize + 2 starts on the GPU (TOP_OF_PIPE writes `started`), hangs (no `end_op` write to ring).
        cur.list_index = 1;
        cur.cmd_index = 2;
        cur.cmd_count = 5;
        const std::uint32_t hung = diag.begin_op(cb, "draw", "VS_World + PS_AreaLight", 0xCAFE, 3, 1, 0, 0,
                                                 ud.data(), 16, &cur);
        // Op kRingSize + 3 was recorded later in CPU command buffer, never started on GPU.
        fake_ring[(hung + 1) % gabriela::HangDiagnostics::kRingSize * 2] =
            fake_ring[(hung + 1) % gabriela::HangDiagnostics::kRingSize * 2];  // retain prior slot value from wrap
        cur.cmd_index = 3;
        const std::uint32_t pending = diag.begin_op(cb, "dispatch", "CS_Later", 0xBEEF, 8, 8, 1, 0, nullptr, 0, &cur);
        // Revert fake_ring entry for `pending` so only `started` from an earlier wrap remains, simulating
        // CP never having fetched `pending`.
        const std::size_t pending_slot = pending % gabriela::HangDiagnostics::kRingSize;
        fake_ring[pending_slot * 2] = pending - std::uint32_t(gabriela::HangDiagnostics::kRingSize);

        std::vector<gabriela::HangDiagnostics::Entry> in_flight;
        std::optional<gabriela::HangDiagnostics::Entry> last_finished;
        std::vector<gabriela::HangDiagnostics::Entry> recent;
        diag.diagnose_words(diag.mapped_words(), in_flight, last_finished, recent);

        CHECK(last_finished.has_value() && last_finished->seq == hung - 1);
        CHECK(last_finished->user_data_count == 32 && last_finished->user_data[4] == 0x11223344u);
        CHECK(in_flight.size() == 1 && in_flight[0].seq == hung);
        CHECK(in_flight[0].user_data_count == 16 && in_flight[0].user_data[10] == 0x0c00a000u);
        CHECK(std::strcmp(in_flight[0].shader.data(), "VS_World + PS_AreaLight") == 0);
        CHECK(in_flight[0].a == 3 && in_flight[0].pipeline == 0xCAFE);

        // One-shot report() queries vkGetDeviceFaultInfoEXT once and forwards fault records to the entry hook.
        diag.report();
        diag.report();
        CHECK(fault_queries == 2);  // count probe + fetch probe in the single report() call
        CHECK(hook_state.calls == 2 && hook_state.saw_last_completed && hook_state.saw_in_flight);
        CHECK(hook_state.last_s4 == 0x11223344u && hook_state.in_flight_s10 == 0x0c00a000u);
        CHECK(hook_state.addr_count == 1 && hook_state.addr0 == 0x12345678ULL);
        CHECK(addr_state.calls == 1 && addr_state.count == 1 && addr_state.addr0 == 0x12345678ULL);

        std::vector<gabriela::HangDiagnostics::ListBreadcrumb> crumbs;
        diag.summarize_breadcrumbs(diag.mapped_words(), submit_seq, crumbs);
        CHECK(crumbs.size() == 2);
        CHECK(crumbs[0].list_index == 0 && !crumbs[0].has_inflight && crumbs[0].last_finished_cmd == 4);
        CHECK(crumbs[1].list_index == 1 && crumbs[1].has_inflight && crumbs[1].first_inflight_cmd == 2);
    }
    CHECK(mem_unmapped == 1 && buffer_destroyed == 1 && mem_freed == 1);

    // FaultAddressHook also fires even when buffer markers are disabled.
    {
        gabriela::HangDiagnostics fault_only(dev, fn, mem, false, true);
        CHECK(!fault_only.markers_enabled() && fault_only.device_fault_enabled());
        RecordedAddressHook addr_state{};
        fault_only.set_fault_address_hook(&addr_state, &fake_addr_hook);
        fault_only.report();
        CHECK(addr_state.calls == 1 && addr_state.count == 1 && addr_state.addr0 == 0x12345678ULL);
    }

    // AddressBindingTracker live, flanking, and recently-unbound correlation.
    {
        gabriela::address_binding::Record bindings;
        bindings.record({0x800010000000ULL, 0x10000ULL, VK_OBJECT_TYPE_BUFFER, 0x11, false, 0.0, 0.0}, true, 1.0);
        bindings.record({0x800020000000ULL, 0x4000ULL, VK_OBJECT_TYPE_BUFFER, 0x22, false, 0.0, 0.0}, true, 1.5);
        bindings.record({0x800020000000ULL, 0x4000ULL, VK_OBJECT_TYPE_BUFFER, 0x22, false, 0.0, 0.0}, false, 2.0);
        const std::string freed_rep = bindings.report(0x800020001800ULL, 4096);
        CHECK(freed_rep.find("unbound, held it") != std::string::npos);
        CHECK(freed_rep.find("live, nearest below") != std::string::npos);
    }

    // ArenaAllocationHistory live/freed arena sub-allocations, placed buffers, title windows, and non-arena buffers.
    {
        gabriela::ArenaAllocationHistory hist;
        constexpr std::uint64_t kArenaBase = 0x800000000000ULL;
        constexpr std::uint64_t kArenaSize = 0x10000000ULL;
        hist.record_alloc(0x100000ULL, 0x40000ULL, gabriela::ArenaAllocationHistory::Kind::heap, true);
        hist.record_alloc(0x110000ULL, 0x10000ULL, gabriela::ArenaAllocationHistory::Kind::placed_buffer, true);
        hist.record_free(0x110000ULL, 0x10000ULL, gabriela::ArenaAllocationHistory::Kind::placed_buffer, true);
        hist.record_alloc(0x200000ULL, 0x20000ULL, gabriela::ArenaAllocationHistory::Kind::buffer, true);
        hist.annotate(0x200000ULL, gabriela::ArenaAllocationHistory::Kind::buffer, true,
                      gabriela::ArenaAllocationHistory::Kind::title_window, 0x7ff00000ULL);
        hist.record_alloc(0x900010000ULL, 0x2000ULL, gabriela::ArenaAllocationHistory::Kind::non_arena_buffer, false);

        const std::string placed_hit = hist.report(kArenaBase + 0x112345ULL, 4096, kArenaBase, kArenaSize);
        CHECK(placed_hit.find("live, containing: heap") != std::string::npos);
        CHECK(placed_hit.find("freed, held it: placed_buffer") != std::string::npos);

        const std::string win_hit = hist.report(kArenaBase + 0x201000ULL, 4096, kArenaBase, kArenaSize);
        CHECK(win_hit.find("live, containing: title_window title_va=0x7ff00000") != std::string::npos);

        const std::string ext_hit = hist.report(0x900010800ULL, 4096, kArenaBase, kArenaSize);
        CHECK(ext_hit.find("live, containing: non_arena_buffer") != std::string::npos);
    }

    std::printf("hang diag ring wrap, in-flight filter, one-shot fault query, breadcrumbs, and allocation history OK\n");
    return 0;
}
