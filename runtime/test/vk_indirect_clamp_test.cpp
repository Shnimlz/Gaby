// GPU regression test for Track 2: IndirectArgumentClamp (draw, draw_indexed, dispatch, counted & shared budget)
// and IndirectMeshPreparer stats/telemetry (binding 3 counters + dropped budget/dim/zero reporting).
#include "vk_test_device.h"
#include "../src/vulkan_indirect_clamp.h"
#include "../src/vulkan_indirect_mesh.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define EXPECT(x)                                                    \
    do {                                                             \
        if (!(x)) {                                                  \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);\
            return 1;                                                \
        }                                                            \
    } while (0)

namespace {

VkDeviceMemory alloc_device_local_bda(const vktest::Device& d, const VkPhysicalDeviceMemoryProperties& memory,
                                      const VkMemoryRequirements& req) {
    for (const VkMemoryPropertyFlags want :
         {VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), VkMemoryPropertyFlags(0)}) {
        for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if (!(req.memoryTypeBits & (1u << i))) continue;
            if ((memory.memoryTypes[i].propertyFlags & want) != want) continue;
            VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
            flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
            VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags};
            info.allocationSize = req.size;
            info.memoryTypeIndex = i;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            if (d.fn<PFN_vkAllocateMemory>("vkAllocateMemory")(d.device, &info, nullptr, &mem) == VK_SUCCESS)
                return mem;
        }
    }
    return VK_NULL_HANDLE;
}

bool copy_back(vktest::Device& d, VkBuffer src, VkDeviceSize src_offset, VkBuffer dst, VkDeviceSize bytes) {
    return d.run([&](VkCommandBuffer cb) {
        const VkBufferCopy copy{src_offset, 0, bytes};
        d.fn<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(cb, src, dst, 1, &copy);
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        d.fn<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                               VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0,
                                                               nullptr);
        return true;
    });
}

}  // namespace

int main() {
    vktest::Device d;
    d.request_buffer_device_address = true;
    const auto status = d.initialize();
    if (status == vktest::DeviceStatus::unavailable) {
        std::puts("vk_indirect_clamp_test: no Vulkan device, skipped");
        return 77;
    }
    if (status != vktest::DeviceStatus::ready) return 1;
    if (!d.buffer_device_address) {
        std::puts("vk_indirect_clamp_test: bufferDeviceAddress unavailable, skipped");
        return 77;
    }

    VkPhysicalDeviceMemoryProperties memory{};
    d.instance_fn<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(d.physical, &memory);
    VkPhysicalDeviceProperties properties{};
    d.instance_fn<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties")(d.physical, &properties);

    // Part A: IndirectArgumentClamp GPU verification across draw, draw_indexed, dispatch, counted, and shared budget.
    gabriela::IndirectArgumentClamp clamp(
        d.device_proc, d.device, memory, properties.limits,
        [&](const VkMemoryRequirements& req) { return alloc_device_local_bda(d, memory, req); });
    EXPECT(clamp.loaded());

    void* draw_args_map = nullptr;
    void* draw_idx_args_map = nullptr;
    void* draw_cnt_map = nullptr;
    void* disp_args_map = nullptr;
    void* disp_cnt_map = nullptr;
    void* budget_args_map = nullptr;
    void* readback_map = nullptr;
    constexpr VkBufferUsageFlags kArgUsage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer draw_args = d.buffer(256, kArgUsage, &draw_args_map);
    VkBuffer draw_idx_args = d.buffer(256, kArgUsage, &draw_idx_args_map);
    VkBuffer draw_cnt = d.buffer(64, kArgUsage, &draw_cnt_map);
    VkBuffer disp_args = d.buffer(256, kArgUsage, &disp_args_map);
    VkBuffer disp_cnt = d.buffer(64, kArgUsage, &disp_cnt_map);
    VkBuffer budget_args = d.buffer(256, kArgUsage, &budget_args_map);
    VkBuffer readback = d.buffer(512, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &readback_map);
    EXPECT(draw_args && draw_idx_args && draw_cnt && disp_args && disp_cnt && budget_args && readback);

    // 4 DrawIndirect records (stride 20 to test compact output packing to 16 bytes):
    // [0] valid: (1000, 2, 3, 4) -> unchanged
    // [1] >= unfilled (1u << 23): zeroed (0, 0, 3, 4) -> words[0]=0, words[1]=0
    // [2] count > 2^26 vertex*instance: (16, 10'000'000, 1, 2) -> instance clamped to 2^26/16 = 4194304
    // [3] unfilled 0xffffffff sentinel: all 0
    std::memset(draw_args_map, 0, 256);
    auto* draw_w = static_cast<std::uint32_t*>(draw_args_map);
    draw_w[0] = 1000u; draw_w[1] = 2u; draw_w[2] = 3u; draw_w[3] = 4u;
    draw_w[5] = gabriela::kIndirectClampUnfilledDraw; draw_w[6] = 5u; draw_w[7] = 3u; draw_w[8] = 4u;
    draw_w[10] = 16u; draw_w[11] = 10000000u; draw_w[12] = 1u; draw_w[13] = 2u;
    draw_w[15] = 0xffffffffu; draw_w[16] = 0xffffffffu; draw_w[17] = 0xffffffffu; draw_w[18] = 0xffffffffu;

    // 3 DrawIndexedIndirect records with count=10 clamped to max_records=2 (stride 20).
    // [0] (12, 3, 4, 5, 6) -> kept
    // [1] (12, 3, 4, 5, 6)
    // [2] (99, 1, 0, 0, 0) -> past clamped count 2 -> zeroed in output
    std::memset(draw_idx_args_map, 0, 256);
    auto* idx_w = static_cast<std::uint32_t*>(draw_idx_args_map);
    idx_w[0] = 12u; idx_w[1] = 3u; idx_w[2] = 4u; idx_w[3] = 5u; idx_w[4] = 6u;
    idx_w[5] = 24u; idx_w[6] = 1u; idx_w[7] = 0u; idx_w[8] = 0u; idx_w[9] = 0u;
    idx_w[10] = 99u; idx_w[11] = 1u; idx_w[12] = 0u; idx_w[13] = 0u; idx_w[14] = 0u;
    *static_cast<std::uint32_t*>(draw_cnt_map) = 10u;  // > max_records (2) -> clamped to 2

    // 4 DispatchIndirect records (counted count=4 -> no count clamp, or 5 records with count=4):
    // [0] valid (4, 2, 1)
    // [1] total groups > 2^20: (2048, 2048, 1) -> zeroed (0,0,0)
    // [2] x > maxComputeWorkGroupCount[0] -> clamped to max_gx (or zeroed if max_gx > 2^20)
    // [3] y > maxComputeWorkGroupCount[1] -> clamped to max_gy (with x=1, z=1)
    // [4] past count (1, 1, 1) -> zeroed
    std::memset(disp_args_map, 0, 256);
    auto* disp_w = static_cast<std::uint32_t*>(disp_args_map);
    disp_w[0] = 4u; disp_w[1] = 2u; disp_w[2] = 1u;
    disp_w[4] = 2048u; disp_w[5] = 2048u; disp_w[6] = 1u;
    const std::uint32_t max_gx = gabriela::indirect_clamp_dispatch_limit(properties.limits, 0);
    const std::uint32_t max_gy = gabriela::indirect_clamp_dispatch_limit(properties.limits, 1);
    disp_w[8] = max_gx < UINT32_MAX ? max_gx + 5u : max_gx;
    disp_w[9] = 1u; disp_w[10] = 1u;
    disp_w[12] = 1u;
    disp_w[13] = max_gy < UINT32_MAX ? max_gy + 5u : max_gy;
    disp_w[14] = 1u;
    disp_w[16] = 1u; disp_w[17] = 1u; disp_w[18] = 1u;
    *static_cast<std::uint32_t*>(disp_cnt_map) = 4u;

    // Shared list-budget exhaustion test: 3 draws each asking 2^24 * 4 = 2^26 work units; 2 fit in 2^27, 3rd dropped!
    std::memset(budget_args_map, 0, 256);
    auto* bud_w = static_cast<std::uint32_t*>(budget_args_map);
    for (int i = 0; i < 3; ++i) {
        bud_w[i * 4 + 0] = 1u << 22;
        bud_w[i * 4 + 1] = 16u;  // 2^26 work units <= 2^26 vertex_instances limit
        bud_w[i * 4 + 2] = 0u;
        bud_w[i * 4 + 3] = 0u;
    }

    {
        auto batch = clamp.batch();
        EXPECT(batch != nullptr);
        gabriela::ClampedIndirect c_draw{}, c_idx{}, c_disp{}, c_bud1{}, c_bud2{};
        VkDeviceAddress list_budget = 0;

        EXPECT(batch->prepare(draw_args, 0, VK_NULL_HANDLE, 0, gabriela::kIndirectClampDraw, 20, 4, c_draw));
        c_draw.share_list_budget(list_budget);

        EXPECT(batch->prepare(draw_idx_args, 0, draw_cnt, 0, gabriela::kIndirectClampDrawIndexed, 20, 2, c_idx));
        c_idx.share_list_budget(list_budget);

        EXPECT(batch->prepare(disp_args, 0, disp_cnt, 0, gabriela::kIndirectClampDispatch, 16, 5, c_disp));
        c_disp.share_list_budget(list_budget);

        EXPECT(d.run([&](VkCommandBuffer cb) {
            clamp.emit(cb, c_draw);
            clamp.emit(cb, c_idx);
            clamp.emit(cb, c_disp);
            return true;
        }));

        EXPECT(copy_back(d, c_draw.buffer, c_draw.offset, readback, 4 * 16));
        const auto* out_draw = static_cast<const std::uint32_t*>(readback_map);
        EXPECT(out_draw[0] == 1000u && out_draw[1] == 2u && out_draw[2] == 3u && out_draw[3] == 4u);
        EXPECT(out_draw[4] == 0u && out_draw[5] == 0u);
        EXPECT(out_draw[8] == 16u && out_draw[9] == (gabriela::kIndirectClampMaxVertexInstances / 16u));
        EXPECT(out_draw[12] == 0u && out_draw[13] == 0u && out_draw[14] == 0u && out_draw[15] == 0u);

        EXPECT(copy_back(d, c_idx.count_buffer, c_idx.count_offset, readback, 4));
        EXPECT(*static_cast<const std::uint32_t*>(readback_map) == 2u);

        EXPECT(copy_back(d, c_disp.buffer, c_disp.offset, readback, 5 * 12));
        const auto* out_disp = static_cast<const std::uint32_t*>(readback_map);
        EXPECT(out_disp[0] == 4u && out_disp[1] == 2u && out_disp[2] == 1u);
        EXPECT(out_disp[3] == 0u && out_disp[4] == 0u && out_disp[5] == 0u);
        const std::uint32_t clamped_x = std::min(disp_w[8], max_gx);
        const std::uint32_t expected_x = clamped_x > gabriela::kIndirectClampMaxGroups ? 0u : clamped_x;
        EXPECT(out_disp[6] == expected_x);
        const std::uint32_t clamped_y = std::min(disp_w[13], max_gy);
        const std::uint32_t expected_y = clamped_y > gabriela::kIndirectClampMaxGroups ? 0u : clamped_y;
        EXPECT(out_disp[10] == expected_y);
        EXPECT(out_disp[12] == 0u && out_disp[13] == 0u && out_disp[14] == 0u);

        // Shared list budget across two clamp calls totaling 3 * 2^26 > 2^27:
        VkDeviceAddress shared = 0;
        EXPECT(batch->prepare(budget_args, 0, VK_NULL_HANDLE, 0, gabriela::kIndirectClampDraw, 16, 2, c_bud1));
        c_bud1.share_list_budget(shared);
        EXPECT(batch->prepare(budget_args, 32, VK_NULL_HANDLE, 0, gabriela::kIndirectClampDraw, 16, 1, c_bud2));
        c_bud2.share_list_budget(shared);
        EXPECT(c_bud1.list_budget == c_bud2.list_budget && c_bud1.list_budget != 0);
        EXPECT(d.run([&](VkCommandBuffer cb) {
            clamp.emit(cb, c_bud1);
            clamp.emit(cb, c_bud2);
            return true;
        }));
        EXPECT(copy_back(d, c_bud2.buffer, c_bud2.offset, readback, 16));
        const auto* out_b2 = static_cast<const std::uint32_t*>(readback_map);
        EXPECT(out_b2[0] == 0u && out_b2[1] == 0u);  // dropped by shared per-list budget
    }

    const auto clamp_stats = clamp.counters();
    EXPECT(clamp_stats.calls == 5);
    EXPECT(clamp_stats.records == 14);
    EXPECT(clamp_stats.counts_clamped >= 1);
    EXPECT(clamp_stats.over_budget >= 1);
    EXPECT(clamp_stats.zeroed >= 3);

    // Part B: IndirectMeshPreparer stats binding 3 counters & host readback verification.
    gabriela::IndirectMeshPreparer mesh(d.device_proc, d.device, memory, properties.limits);
    EXPECT(mesh.loaded());

    void* mesh_args_map = nullptr;
    void* mesh_cnt_map = nullptr;
    VkBuffer mesh_args = d.buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &mesh_args_map);
    VkBuffer mesh_cnt = d.buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &mesh_cnt_map);
    VkBuffer mesh_scratch = d.buffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr);
    EXPECT(mesh_args && mesh_cnt && mesh_scratch);

    std::memset(mesh_args_map, 0, 256);
    auto* mw = static_cast<std::uint32_t*>(mesh_args_map);
    // [0] (4,2,1) -> 8 groups <= 16 -> dispatched (24 vertices)
    mw[0] = 4u; mw[1] = 2u; mw[2] = 1u;
    // [1] (5,4,1) -> 20 groups > 16 -> dropped_budget
    mw[4] = 5u; mw[5] = 4u; mw[6] = 1u;
    // [2] (70000,1,1) -> > 65535 -> dropped_dim (max_groups_asked = 0xffffffffu)
    mw[8] = 70000u; mw[9] = 1u; mw[10] = 1u;
    // [3] (0,3,1) -> zero
    mw[12] = 0u; mw[13] = 3u; mw[14] = 1u;
    *static_cast<std::uint32_t*>(mesh_cnt_map) = 4u;

    {
        auto mbatch = mesh.batch();
        EXPECT(mbatch != nullptr);
        gabriela::IndirectMeshDispatch mjob{};
        EXPECT(mbatch->prepare(mesh_args, 0, mesh_cnt, 0, mesh_scratch, 0, 4096, 16, 4, 64, 1, 16, mjob));
        EXPECT(d.run([&](VkCommandBuffer cb) {
            mesh.emit_args(cb, mjob);
            return true;
        }));
        EXPECT(copy_back(d, mjob.cmds, mjob.cmds_offset, readback, 4 * 48));
        const auto* m_out = static_cast<const std::uint32_t*>(readback_map);
        // [0]: dispatch (4,2,1,0), draw (24,1,0,0), clear (1,1,1,128)
        EXPECT(m_out[0] == 4u && m_out[1] == 2u && m_out[2] == 1u);
        EXPECT(m_out[4] == 24u && m_out[5] == 1u);
        // [1], [2], [3]: dropped/zero -> empty
        EXPECT(m_out[12] == 0u && m_out[16] == 0u);
        EXPECT(m_out[24] == 0u && m_out[28] == 0u);
        EXPECT(m_out[36] == 0u && m_out[40] == 0u);
    }

    const auto mstats = mesh.counters();
    EXPECT(mstats.calls == 1);
    EXPECT(mstats.records_active == 4);
    EXPECT(mstats.records_dispatched == 1);
    EXPECT(mstats.records_dropped_budget == 1);
    EXPECT(mstats.records_dropped_dim == 1);
    EXPECT(mstats.records_zero == 1);
    EXPECT(mstats.max_groups_asked == 0xffffffffu);
    EXPECT(mstats.min_groups_limit == 16);

    if (d.validation_errors() > 0) {
        std::fprintf(stderr, "validation reported %u error(s)\n", d.validation_errors());
        return 1;
    }
    std::puts("vk_indirect_clamp_test: clamp and indirect mesh counters OK");
    return 0;
}
