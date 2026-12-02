// GPU prepass and per-draw clear helpers for ExecuteIndirect(DISPATCH_MESH) when mesh shaders run via --mesh-compute.
// Reads D3D12_DISPATCH_MESH_ARGUMENTS (and an optional count buffer), validates grid limits against the bounded
// scratch budget, and emits {VkDispatchIndirectCommand, VkDrawIndirectCommand, clear dispatch} records into
// submission-scoped device-local scratch.
#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "indirect_mesh_args_spv.h"
#include "indirect_mesh_clear_spv.h"

namespace gabriela {

inline VkDeviceSize indirect_mesh_storage_bytes(VkDeviceSize default_bytes) {
    static const std::uint64_t override_mb = []() -> std::uint64_t {
#ifdef _WIN32
        char value[24]{};
        std::size_t length = 0;
        if (getenv_s(&length, value, sizeof(value), "GABRIELA_INDIRECT_MESH_MB") != 0 || !length) return 0ull;
#else
        const char* value = std::getenv("GABRIELA_INDIRECT_MESH_MB");
        if (!value || !*value) return 0ull;
#endif
        const unsigned long parsed = std::strtoul(value, nullptr, 10);
        return std::uint64_t(std::min<unsigned long>(parsed, 2048ul));
    }();
    const VkDeviceSize target = override_mb ? (VkDeviceSize(override_mb) << 20) : default_bytes;
    return std::max<VkDeviceSize>(4u << 20, target);
}

struct IndirectMeshDispatch {
    VkBuffer args = VK_NULL_HANDLE;
    VkDeviceSize args_offset = 0;
    VkBuffer count = VK_NULL_HANDLE;
    VkDeviceSize count_offset = 0;
    VkBuffer cmds = VK_NULL_HANDLE;
    VkDeviceSize cmds_offset = 0;
    VkDeviceSize stats_offset = 0;
    VkBuffer host_stats_buffer = VK_NULL_HANDLE;
    VkDeviceSize host_stats_offset = 0;
    VkBuffer scratch = VK_NULL_HANDLE;
    VkDeviceSize scratch_offset = 0;
    VkDeviceSize scratch_bytes = 0;
    std::uint32_t stride = 0;
    std::uint32_t max_count = 0;
    std::uint32_t slot_bytes = 0;
    std::uint32_t max_prims = 0;
    std::uint32_t max_groups = 0;
    std::uint32_t args_word_offset = 0;
    std::uint32_t count_word_offset = 0;
    std::uint32_t scratch_word_offset = 0;
    VkDescriptorSet args_set = VK_NULL_HANDLE;
    VkDescriptorSet clear_set = VK_NULL_HANDLE;
    bool prepared = false;
};

class IndirectMeshPreparer {
    struct Chunk {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        VkDeviceSize used = 0;
    };
    struct StatsSlot {
        std::uint32_t area = 0;
        std::uint32_t index = 0;
    };
    struct StatsArea {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        std::uint8_t* host = nullptr;
        std::uint32_t slots = 0;
        static constexpr std::uint32_t kSlotBytes = 32;
    };
    static constexpr std::uint32_t kStatsBytes = StatsArea::kSlotBytes;
    static constexpr std::uint32_t kSlotsPerArea = 64;
    static constexpr std::uint32_t kMaxStatsAreas = 64;
    static constexpr std::uint32_t kNoSlot = UINT32_MAX;

public:
    struct Counters {
        std::uint64_t calls = 0;
        std::uint64_t records_active = 0;
        std::uint64_t records_dispatched = 0;
        std::uint64_t records_dropped_budget = 0;
        std::uint64_t records_dropped_dim = 0;
        std::uint64_t records_zero = 0;
        std::uint32_t max_groups_asked = 0;
        std::uint32_t min_groups_limit = 0;
    };

    class Batch {
    public:
        Batch(IndirectMeshPreparer& owner) : owner_(owner) {}
        ~Batch() { owner_.release(std::move(chunks_), std::move(pools_), std::move(stat_slots_), true); }
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;

        bool prepare(VkBuffer args, VkDeviceSize args_offset, VkBuffer count, VkDeviceSize count_offset,
                     VkBuffer scratch, VkDeviceSize scratch_offset, VkDeviceSize scratch_bytes,
                     std::uint32_t stride, std::uint32_t max_count, std::uint32_t slot_bytes,
                     std::uint32_t max_prims, std::uint32_t max_groups, IndirectMeshDispatch& out) {
            out = {};
            if (!args || !scratch || !scratch_bytes || !max_count || stride < 12 || stride % 4 != 0) return false;
            if (!owner_.ensure_pipelines()) return false;

            const VkDeviceSize align = std::max<VkDeviceSize>(4, owner_.min_ssbo_alignment_);
            const VkDeviceSize cmd_align = std::max<VkDeviceSize>(256, align);
            const VkDeviceSize cmd_bytes = VkDeviceSize(max_count) * 48u;
            const VkDeviceSize stats_delta = ((cmd_bytes + align - 1u) / align) * align;
            VkBuffer cmds = VK_NULL_HANDLE;
            VkDeviceSize cmds_offset = 0;
            if (!allocate_cmds(stats_delta + kStatsBytes, cmd_align, cmds, cmds_offset)) return false;

            VkDescriptorSet args_set = VK_NULL_HANDLE;
            VkDescriptorSet clear_set = VK_NULL_HANDLE;
            if (!allocate_set(owner_.args_set_layout_, args_set) ||
                !allocate_set(owner_.clear_set_layout_, clear_set))
                return false;

            StatsSlot slot{kNoSlot, 0};
            VkBuffer host_stats_buffer = VK_NULL_HANDLE;
            const bool has_host_stats = owner_.claim_stats_slot(slot, host_stats_buffer);
            if (has_host_stats) stat_slots_.push_back(slot);
            owner_.note_call(max_groups);

            const VkDeviceSize aligned_args = (args_offset / align) * align;
            const VkDeviceSize args_range =
                (args_offset - aligned_args) + VkDeviceSize(max_count - 1u) * stride + 12u;
            const VkDeviceSize aligned_count = count ? (count_offset / align) * align : aligned_args;
            const VkDeviceSize count_range = count ? ((count_offset - aligned_count) + 4u) : args_range;
            const VkDeviceSize aligned_scratch = (scratch_offset / align) * align;
            const VkDeviceSize scratch_range = (scratch_offset - aligned_scratch) + scratch_bytes;

            const VkDescriptorBufferInfo args_info{args, aligned_args, args_range};
            const VkDescriptorBufferInfo count_info{count ? count : args, aligned_count, count_range};
            const VkDescriptorBufferInfo cmds_info{cmds, cmds_offset, cmd_bytes};
            const VkDescriptorBufferInfo stats_info{cmds, cmds_offset + stats_delta, kStatsBytes};
            const VkDescriptorBufferInfo scratch_info{scratch, aligned_scratch, scratch_range};

            const VkWriteDescriptorSet writes[6] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, args_set, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &args_info, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, args_set, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &count_info, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, args_set, 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &cmds_info, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, args_set, 3, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stats_info, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clear_set, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &cmds_info, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clear_set, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &scratch_info, nullptr},
            };
            owner_.vk_.vkUpdateDescriptorSets(owner_.device_, 6, writes, 0, nullptr);

            out.args = args;
            out.args_offset = args_offset;
            out.count = count;
            out.count_offset = count_offset;
            out.cmds = cmds;
            out.cmds_offset = cmds_offset;
            out.stats_offset = cmds_offset + stats_delta;
            out.host_stats_buffer = has_host_stats ? host_stats_buffer : VK_NULL_HANDLE;
            out.host_stats_offset = has_host_stats ? VkDeviceSize(slot.index) * StatsArea::kSlotBytes : 0;
            out.scratch = scratch;
            out.scratch_offset = scratch_offset;
            out.scratch_bytes = scratch_bytes;
            out.stride = stride;
            out.max_count = max_count;
            out.slot_bytes = slot_bytes;
            out.max_prims = max_prims;
            out.max_groups = max_groups;
            out.args_word_offset = static_cast<std::uint32_t>((args_offset - aligned_args) / 4u);
            out.count_word_offset = count ? static_cast<std::uint32_t>((count_offset - aligned_count) / 4u) : 0u;
            out.scratch_word_offset = static_cast<std::uint32_t>((scratch_offset - aligned_scratch) / 4u);
            out.args_set = args_set;
            out.clear_set = clear_set;
            out.prepared = true;
            return true;
        }

    private:
        bool allocate_cmds(VkDeviceSize bytes, VkDeviceSize align, VkBuffer& buffer, VkDeviceSize& offset) {
            for (auto& chunk : chunks_) {
                const VkDeviceSize start = ((chunk.used + align - 1) / align) * align;
                if (start <= chunk.size && bytes <= chunk.size - start) {
                    chunk.used = start + bytes;
                    buffer = chunk.buffer;
                    offset = start;
                    return true;
                }
            }
            Chunk chunk{};
            if (!owner_.acquire_chunk(std::max<VkDeviceSize>(bytes, 65536u), chunk)) return false;
            chunk.used = bytes;
            buffer = chunk.buffer;
            offset = 0;
            chunks_.push_back(chunk);
            return true;
        }

        bool allocate_set(VkDescriptorSetLayout layout, VkDescriptorSet& out) {
            if (!pools_.empty()) {
                VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                info.descriptorPool = pools_.back();
                info.descriptorSetCount = 1;
                info.pSetLayouts = &layout;
                if (owner_.vk_.vkAllocateDescriptorSets(owner_.device_, &info, &out) == VK_SUCCESS) return true;
            }
            VkDescriptorPool pool = owner_.acquire_pool();
            if (!pool) return false;
            pools_.push_back(pool);
            VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            info.descriptorPool = pool;
            info.descriptorSetCount = 1;
            info.pSetLayouts = &layout;
            return owner_.vk_.vkAllocateDescriptorSets(owner_.device_, &info, &out) == VK_SUCCESS;
        }

        IndirectMeshPreparer& owner_;
        std::vector<Chunk> chunks_;
        std::vector<VkDescriptorPool> pools_;
        std::vector<StatsSlot> stat_slots_;
    };

    IndirectMeshPreparer(PFN_vkGetDeviceProcAddr get, VkDevice device,
                         const VkPhysicalDeviceMemoryProperties& memory, const VkPhysicalDeviceLimits& limits)
        : device_(device), memory_(memory), min_ssbo_alignment_(std::max<VkDeviceSize>(4, limits.minStorageBufferOffsetAlignment)) {
        loaded_ = vk_.load(get, device);
    }

    ~IndirectMeshPreparer() {
        if (!loaded_) return;
        for (const auto& chunk : spare_chunks_) destroy_chunk(chunk);
        for (const auto& area : stats_areas_) {
            if (area.host && area.memory) vk_.vkUnmapMemory(device_, area.memory);
            if (area.buffer) vk_.vkDestroyBuffer(device_, area.buffer, nullptr);
            if (area.memory) vk_.vkFreeMemory(device_, area.memory, nullptr);
        }
        for (VkDescriptorPool pool : spare_pools_) vk_.vkDestroyDescriptorPool(device_, pool, nullptr);
        if (args_pipeline_) vk_.vkDestroyPipeline(device_, args_pipeline_, nullptr);
        if (clear_pipeline_) vk_.vkDestroyPipeline(device_, clear_pipeline_, nullptr);
        if (args_pipeline_layout_) vk_.vkDestroyPipelineLayout(device_, args_pipeline_layout_, nullptr);
        if (clear_pipeline_layout_) vk_.vkDestroyPipelineLayout(device_, clear_pipeline_layout_, nullptr);
        if (args_set_layout_) vk_.vkDestroyDescriptorSetLayout(device_, args_set_layout_, nullptr);
        if (clear_set_layout_) vk_.vkDestroyDescriptorSetLayout(device_, clear_set_layout_, nullptr);
    }

    IndirectMeshPreparer(const IndirectMeshPreparer&) = delete;
    IndirectMeshPreparer& operator=(const IndirectMeshPreparer&) = delete;

    bool loaded() const { return loaded_; }
    std::unique_ptr<Batch> batch() { return std::make_unique<Batch>(*this); }

    Counters counters() const {
        std::lock_guard lock(mutex_);
        return counters_;
    }

    void emit_args(VkCommandBuffer cb, const IndirectMeshDispatch& job) const {
        if (!job.prepared || !args_pipeline_) return;
        vk_.vkCmdFillBuffer(cb, job.cmds, job.stats_offset, kStatsBytes, 0);
        VkMemoryBarrier before_stats{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        before_stats.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        before_stats.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vk_.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                                 &before_stats, 0, nullptr, 0, nullptr);
        const std::uint32_t pc[8] = {
            job.max_count,
            job.stride / 4u,
            job.args_word_offset,
            job.count_word_offset,
            job.count ? 1u : 0u,
            job.slot_bytes,
            job.max_prims,
            job.max_groups,
        };
        vk_.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, args_pipeline_);
        vk_.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, args_pipeline_layout_, 0, 1, &job.args_set, 0,
                                    nullptr);
        vk_.vkCmdPushConstants(cb, args_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
        vk_.vkCmdDispatch(cb, (job.max_count + 63u) / 64u, 1u, 1u);
        if (job.host_stats_buffer) {
            VkMemoryBarrier copy_barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            copy_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            copy_barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vk_.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                                     &copy_barrier, 0, nullptr, 0, nullptr);
            const VkBufferCopy copy{job.stats_offset, job.host_stats_offset, kStatsBytes};
            vk_.vkCmdCopyBuffer(cb, job.cmds, job.host_stats_buffer, 1, &copy);
        }
    }

    void emit_clear(VkCommandBuffer cb, const IndirectMeshDispatch& job, std::uint32_t index) const {
        if (!job.prepared || !clear_pipeline_ || index >= job.max_count) return;
        const std::uint32_t pc[2] = {index * 12u + 11u, job.scratch_word_offset};
        vk_.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, clear_pipeline_);
        vk_.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, clear_pipeline_layout_, 0, 1, &job.clear_set, 0,
                                    nullptr);
        vk_.vkCmdPushConstants(cb, clear_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
        vk_.vkCmdDispatchIndirect(cb, job.cmds, job.cmds_offset + VkDeviceSize(index) * 48u + 32u);
    }

private:
    struct Functions {
#define GABRIELA_IMESH_FUNCS(X)                                                                           \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory)             \
    X(vkBindBufferMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory)                                 \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout)                                        \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateComputePipelines) X(vkDestroyPipeline) X(vkCreateDescriptorPool)                            \
    X(vkDestroyDescriptorPool) X(vkResetDescriptorPool) X(vkAllocateDescriptorSets)                       \
    X(vkUpdateDescriptorSets) X(vkCmdPipelineBarrier) X(vkCmdFillBuffer) X(vkCmdCopyBuffer)             \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch)                \
    X(vkCmdDispatchIndirect)
#define GABRIELA_IMESH_MEMBER(name) PFN_##name name = nullptr;
        GABRIELA_IMESH_FUNCS(GABRIELA_IMESH_MEMBER)
#undef GABRIELA_IMESH_MEMBER
        bool load(PFN_vkGetDeviceProcAddr get, VkDevice device) {
            bool ok = true;
#define GABRIELA_IMESH_LOAD(name)                             \
    name = reinterpret_cast<PFN_##name>(get(device, #name));  \
    ok = ok && name != nullptr;
            GABRIELA_IMESH_FUNCS(GABRIELA_IMESH_LOAD)
#undef GABRIELA_IMESH_LOAD
#undef GABRIELA_IMESH_FUNCS
            return ok;
        }
    };

    bool ensure_pipelines() {
        std::lock_guard lock(mutex_);
        if (args_pipeline_ && clear_pipeline_) return true;
        if (!loaded_) return false;
        if (!create_layout_and_pipeline(4, 32, indirect_mesh_args_spirv, sizeof(indirect_mesh_args_spirv),
                                        args_set_layout_, args_pipeline_layout_, args_pipeline_))
            return false;
        if (!create_layout_and_pipeline(2, 8, indirect_mesh_clear_spirv, sizeof(indirect_mesh_clear_spirv),
                                        clear_set_layout_, clear_pipeline_layout_, clear_pipeline_))
            return false;
        return true;
    }

    bool create_layout_and_pipeline(std::uint32_t bindings_count, std::uint32_t push_bytes,
                                    const std::uint32_t* code, std::size_t code_bytes,
                                    VkDescriptorSetLayout& set_layout, VkPipelineLayout& pipeline_layout,
                                    VkPipeline& pipeline) {
        VkDescriptorSetLayoutBinding bindings[4]{};
        for (std::uint32_t i = 0; i < bindings_count; ++i) {
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        const VkDescriptorSetLayoutCreateInfo set_info{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, bindings_count, bindings};
        if (vk_.vkCreateDescriptorSetLayout(device_, &set_info, nullptr, &set_layout) != VK_SUCCESS) return false;

        const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
        const VkPipelineLayoutCreateInfo layout_info{
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set_layout, 1, &push};
        if (vk_.vkCreatePipelineLayout(device_, &layout_info, nullptr, &pipeline_layout) != VK_SUCCESS) return false;

        const VkShaderModuleCreateInfo mod_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, code_bytes, code};
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vk_.vkCreateShaderModule(device_, &mod_info, nullptr, &mod) != VK_SUCCESS) return false;

        VkComputePipelineCreateInfo pipe_info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipe_info.stage = {
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main",
            nullptr};
        pipe_info.layout = pipeline_layout;
        const VkResult r = vk_.vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &pipe_info, nullptr, &pipeline);
        vk_.vkDestroyShaderModule(device_, mod, nullptr);
        return r == VK_SUCCESS;
    }

    std::uint32_t find_memory_type(std::uint32_t bits, VkMemoryPropertyFlags required,
                                   VkMemoryPropertyFlags preferred = 0) const noexcept {
        for (const VkMemoryPropertyFlags want : {required | preferred, required}) {
            for (std::uint32_t i = 0; i < memory_.memoryTypeCount; ++i) {
                if ((bits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & want) == want) return i;
            }
        }
        if (!required) {
            for (std::uint32_t i = 0; i < memory_.memoryTypeCount; ++i) {
                if (bits & (1u << i)) return i;
            }
        }
        return UINT32_MAX;
    }

    VkDescriptorPool acquire_pool() {
        {
            std::lock_guard lock(mutex_);
            if (!spare_pools_.empty()) {
                VkDescriptorPool p = spare_pools_.back();
                spare_pools_.pop_back();
                return p;
            }
        }
        constexpr std::uint32_t kSetsPerPool = 128;
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSetsPerPool * 4u};
        const VkDescriptorPoolCreateInfo pool_info{
            VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, kSetsPerPool, 1, &size};
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (vk_.vkCreateDescriptorPool(device_, &pool_info, nullptr, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
        return pool;
    }

    bool acquire_chunk(VkDeviceSize bytes, Chunk& out) {
        {
            std::lock_guard lock(mutex_);
            for (std::size_t i = 0; i < spare_chunks_.size(); ++i) {
                if (spare_chunks_[i].size >= bytes) {
                    out = spare_chunks_[i];
                    out.used = 0;
                    spare_chunks_.erase(spare_chunks_.begin() + std::ptrdiff_t(i));
                    return true;
                }
            }
        }
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = bytes;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vk_.vkCreateBuffer(device_, &info, nullptr, &out.buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vk_.vkGetBufferMemoryRequirements(device_, out.buffer, &req);
        const std::uint32_t type = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) {
            destroy_chunk(out);
            return false;
        }
        const VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
        if (vk_.vkAllocateMemory(device_, &alloc, nullptr, &out.memory) != VK_SUCCESS ||
            vk_.vkBindBufferMemory(device_, out.buffer, out.memory, 0) != VK_SUCCESS) {
            destroy_chunk(out);
            return false;
        }
        out.size = bytes;
        out.used = 0;
        return true;
    }

    bool make_stats_area_locked() {
        if (!loaded_ || stats_areas_.size() >= kMaxStatsAreas) return false;
        StatsArea area{};
        area.slots = kSlotsPerArea;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = VkDeviceSize(area.slots) * StatsArea::kSlotBytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        auto cleanup = [&]() {
            if (area.host && area.memory) vk_.vkUnmapMemory(device_, area.memory);
            if (area.buffer) vk_.vkDestroyBuffer(device_, area.buffer, nullptr);
            if (area.memory) vk_.vkFreeMemory(device_, area.memory, nullptr);
            area = {};
        };
        if (vk_.vkCreateBuffer(device_, &info, nullptr, &area.buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vk_.vkGetBufferMemoryRequirements(device_, area.buffer, &req);
        const std::uint32_t type = find_memory_type(
            req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (type == UINT32_MAX) {
            cleanup();
            return false;
        }
        const VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
        if (vk_.vkAllocateMemory(device_, &alloc, nullptr, &area.memory) != VK_SUCCESS ||
            vk_.vkBindBufferMemory(device_, area.buffer, area.memory, 0) != VK_SUCCESS ||
            vk_.vkMapMemory(device_, area.memory, 0, info.size, 0, reinterpret_cast<void**>(&area.host)) != VK_SUCCESS) {
            cleanup();
            return false;
        }
        std::memset(area.host, 0, std::size_t(info.size));
        const auto area_index = std::uint32_t(stats_areas_.size());
        for (std::uint32_t i = 0; i < area.slots; ++i) free_stats_slots_.push_back({area_index, i});
        stats_areas_.push_back(area);
        return true;
    }

    bool claim_stats_slot(StatsSlot& out, VkBuffer& out_buffer) {
        std::lock_guard lock(mutex_);
        if (free_stats_slots_.empty() && !make_stats_area_locked()) return false;
        out = free_stats_slots_.back();
        free_stats_slots_.pop_back();
        out_buffer = stats_areas_[out.area].buffer;
        return true;
    }

    void note_call(std::uint32_t max_groups) {
        std::lock_guard lock(mutex_);
        ++counters_.calls;
        counters_.min_groups_limit =
            counters_.min_groups_limit == 0 ? max_groups : std::min(counters_.min_groups_limit, max_groups);
    }

    void release(std::vector<Chunk> chunks, std::vector<VkDescriptorPool> pools,
                 std::vector<StatsSlot> stat_slots, bool read) {
        std::lock_guard lock(mutex_);
        for (const auto& c : chunks) {
            if (spare_chunks_.size() < 4) spare_chunks_.push_back(c);
            else destroy_chunk(c);
        }
        for (VkDescriptorPool p : pools) {
            vk_.vkResetDescriptorPool(device_, p, 0);
            if (spare_pools_.size() < 4) spare_pools_.push_back(p);
            else vk_.vkDestroyDescriptorPool(device_, p, nullptr);
        }
        std::uint64_t batch_dropped_budget = 0;
        std::uint64_t batch_dropped_dim = 0;
        for (const StatsSlot& slot : stat_slots) {
            if (read && slot.area < stats_areas_.size() && slot.index < stats_areas_[slot.area].slots) {
                auto* words = reinterpret_cast<std::uint32_t*>(
                    stats_areas_[slot.area].host + std::size_t(slot.index) * StatsArea::kSlotBytes);
                counters_.records_active += words[0];
                counters_.records_dispatched += words[1];
                counters_.records_dropped_budget += words[2];
                counters_.records_dropped_dim += words[3];
                counters_.records_zero += words[4];
                counters_.max_groups_asked = std::max(counters_.max_groups_asked, words[5]);
                batch_dropped_budget += words[2];
                batch_dropped_dim += words[3];
                std::memset(words, 0, StatsArea::kSlotBytes);
            }
            free_stats_slots_.push_back(slot);
        }
        const auto now = std::chrono::steady_clock::now();
        if (read && (batch_dropped_budget || batch_dropped_dim) && now >= next_report_) {
            next_report_ = now + std::chrono::seconds(10);
            std::fprintf(stderr,
                         "[rt] indirect mesh: calls=%llu active=%llu dispatched=%llu dropped_budget=%llu "
                         "dropped_dim=%llu max_groups_asked=%u limit=%u\n",
                         static_cast<unsigned long long>(counters_.calls),
                         static_cast<unsigned long long>(counters_.records_active),
                         static_cast<unsigned long long>(counters_.records_dispatched),
                         static_cast<unsigned long long>(counters_.records_dropped_budget),
                         static_cast<unsigned long long>(counters_.records_dropped_dim),
                         counters_.max_groups_asked, counters_.min_groups_limit);
        }
    }

    void destroy_chunk(const Chunk& c) const {
        if (c.buffer) vk_.vkDestroyBuffer(device_, c.buffer, nullptr);
        if (c.memory) vk_.vkFreeMemory(device_, c.memory, nullptr);
    }

    VkDevice device_;
    VkPhysicalDeviceMemoryProperties memory_;
    VkDeviceSize min_ssbo_alignment_;
    Functions vk_;
    bool loaded_ = false;
    mutable std::mutex mutex_;
    VkDescriptorSetLayout args_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout args_pipeline_layout_ = VK_NULL_HANDLE;
    VkPipeline args_pipeline_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout clear_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout clear_pipeline_layout_ = VK_NULL_HANDLE;
    VkPipeline clear_pipeline_ = VK_NULL_HANDLE;
    std::vector<Chunk> spare_chunks_;
    std::vector<VkDescriptorPool> spare_pools_;
    std::vector<StatsArea> stats_areas_;
    std::vector<StatsSlot> free_stats_slots_;
    Counters counters_{};
    std::chrono::steady_clock::time_point next_report_{};
};

}  // namespace gabriela
