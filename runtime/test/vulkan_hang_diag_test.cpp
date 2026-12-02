// CPU-only unit tests for HangDiagnostics (runtime/src/vulkan_hang_diag.h): synthetic device callbacks exercise
// buffer marker ring allocation, wrap-around beyond kRingSize, identifying in-flight (started && !finished) ops
// vs unstarted or retired slots, one-shot VK_EXT_device_fault reporting, and clean destruction.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "../src/vulkan_hang_diag.h"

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

        // Fill > kRingSize ops cleanly (simulate completed execution for 1..kRingSize+1).
        for (std::size_t i = 0; i < gabriela::HangDiagnostics::kRingSize + 1; ++i) {
            const std::uint32_t s = diag.begin_op(cb, "dispatch", "CS_Warmup", 0xABC, std::uint32_t(i), 1, 1, 0);
            diag.end_op(cb, s);
        }
        // Op kRingSize + 2 starts on the GPU (TOP_OF_PIPE writes `started`), hangs (no `end_op` write to ring).
        const std::uint32_t hung = diag.begin_op(cb, "draw", "VS_World + PS_AreaLight", 0xCAFE, 3, 1, 0, 0);
        // Op kRingSize + 3 was recorded later in CPU command buffer, never started on GPU.
        fake_ring[(hung + 1) % gabriela::HangDiagnostics::kRingSize * 2] =
            fake_ring[(hung + 1) % gabriela::HangDiagnostics::kRingSize * 2];  // retain prior slot value from wrap
        const std::uint32_t pending = diag.begin_op(cb, "dispatch", "CS_Later", 0xBEEF, 8, 8, 1, 0);
        // Revert fake_ring entry for `pending` so only `started` from an earlier wrap remains, simulating
        // CP never having fetched `pending`.
        const std::size_t pending_slot = pending % gabriela::HangDiagnostics::kRingSize;
        fake_ring[pending_slot * 2] = pending - std::uint32_t(gabriela::HangDiagnostics::kRingSize);

        std::vector<gabriela::HangDiagnostics::Entry> in_flight;
        std::optional<gabriela::HangDiagnostics::Entry> last_finished;
        std::vector<gabriela::HangDiagnostics::Entry> recent;
        diag.diagnose_words(diag.mapped_words(), in_flight, last_finished, recent);

        CHECK(last_finished.has_value() && last_finished->seq == hung - 1);
        CHECK(in_flight.size() == 1 && in_flight[0].seq == hung);
        CHECK(std::strcmp(in_flight[0].shader.data(), "VS_World + PS_AreaLight") == 0);
        CHECK(in_flight[0].a == 3 && in_flight[0].pipeline == 0xCAFE);

        // One-shot report() queries vkGetDeviceFaultInfoEXT once.
        diag.report();
        diag.report();
        CHECK(fault_queries == 2);  // count probe + fetch probe in the single report() call
    }
    CHECK(mem_unmapped == 1 && buffer_destroyed == 1 && mem_freed == 1);
    std::printf("hang diag ring wrap, in-flight filter, one-shot fault query, and cleanup OK\n");
    return 0;
}
