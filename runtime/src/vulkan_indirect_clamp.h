#pragma once

// GPU-side clamping of D3D12 ExecuteIndirect arguments (vulkan_replay.h), adapted from Mandy's
// vulkan_indirect_clamp.h for Gabriela.
//
// Just before an indirect draw, draw_indexed, or dispatch runs, a small compute pass copies
// active records into submission-scoped device-local scratch with values bounded:
//   - 2^24 vertices or indices per draw (records >= 2^23 run empty and free as unfilled slots),
//   - 2^26 vertex * instance product,
//   - maxComputeWorkGroupCount per axis and 2^20 groups per compute dispatch,
//   - 2^27 total work units per command list across all indirect clamps,
//   - count buffer clamped to max_command_count (and trailing dispatch records zeroed).
//
// Set GABRIELA_INDIRECT_CLAMP=0 to disable clamping.

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "indirect_clamp_spv.h"
#include "vulkan_memory.h"
#include "vulkan_scratch.h"

namespace gabriela {

inline constexpr std::uint32_t kIndirectClampDraw = 0;
inline constexpr std::uint32_t kIndirectClampDrawIndexed = 1;
inline constexpr std::uint32_t kIndirectClampDispatch = 2;
inline constexpr std::uint32_t kIndirectClampMesh = 3;

inline constexpr std::uint32_t kIndirectClampMaxVertices = 1u << 24;
inline constexpr std::uint32_t kIndirectClampUnfilledDraw = 1u << 23;
inline constexpr std::uint32_t kIndirectClampMaxVertexInstances = 1u << 26;
inline constexpr std::uint32_t kIndirectClampMaxGroupDimension = 65535u;
inline constexpr std::uint32_t kIndirectClampMaxGroups = 1u << 20;
inline constexpr std::uint32_t kIndirectClampNarrowGroups = 65535u;
inline constexpr std::uint32_t kIndirectClampBudget = 1u << 27;
inline constexpr std::uint64_t kIndirectClampMaxScratchBytes = std::uint64_t(64) << 20;

inline bool indirect_clamp_enabled() {
    static const bool enabled = [] {
#ifdef _WIN32
        char value[8]{};
        std::size_t length = 0;
        if (getenv_s(&length, value, sizeof(value), "GABRIELA_INDIRECT_CLAMP") != 0 || !length) return true;
        return !(length >= 2 && value[0] == '0' && value[1] == '\0');
#else
        const char* value = std::getenv("GABRIELA_INDIRECT_CLAMP");
        return !value || value[0] != '0' || value[1] != '\0';
#endif
    }();
    return enabled;
}

inline std::uint32_t indirect_group_budget() {
    static const std::uint32_t budget = [] {
#ifdef _WIN32
        char value[24]{};
        std::size_t length = 0;
        if (getenv_s(&length, value, sizeof(value), "GABRIELA_INDIRECT_GROUP_BUDGET") != 0 || !length) return 0u;
#else
        const char* value = std::getenv("GABRIELA_INDIRECT_GROUP_BUDGET");
        if (!value || !*value) return 0u;
#endif
        const unsigned long parsed = std::strtoul(value, nullptr, 10);
        return std::uint32_t(std::min<unsigned long>(parsed, 0xFFFFu));
    }();
    return budget;
}

inline std::uint32_t indirect_clamp_dispatch_limit(const VkPhysicalDeviceLimits& limits, int axis) noexcept {
    const std::uint32_t limit = limits.maxComputeWorkGroupCount[axis];
    return limit ? limit : kIndirectClampMaxGroupDimension;
}

inline constexpr std::uint32_t indirect_clamp_record_size(std::uint32_t kind) noexcept {
    return kind == kIndirectClampDraw ? 4u * 4u : kind == kIndirectClampDrawIndexed ? 5u * 4u : 3u * 4u;
}

struct ClampedIndirect {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkBuffer count_buffer = VK_NULL_HANDLE;
    VkDeviceSize count_offset = 0;
    std::uint32_t stride = 0;
    std::uint32_t records = 0;
    bool counted = false;

    VkDeviceAddress arguments = 0;
    VkDeviceAddress count = 0;
    VkDeviceAddress records_out = 0;
    VkDeviceAddress count_out = 0;
    VkDeviceAddress stats = 0;
    VkDeviceAddress list_budget = 0;
    void share_list_budget(VkDeviceAddress& first) noexcept {
        if (!first) first = list_budget;
        list_budget = first;
    }
    VkBuffer stats_buffer = VK_NULL_HANDLE;
    VkDeviceSize stats_offset = 0;
    VkDeviceSize stats_scratch_offset = 0;
    std::uint32_t kind = 0;
    std::uint32_t stride_words = 0;
    std::uint32_t max_records = 0;
};

namespace detail {

struct IndirectClampPush {
    VkDeviceAddress arguments;
    VkDeviceAddress count;
    VkDeviceAddress records_out;
    VkDeviceAddress count_out;
    VkDeviceAddress stats;
    VkDeviceAddress list_budget;
    std::uint32_t kind;
    std::uint32_t stride_words;
    std::uint32_t records;
    std::uint32_t first_record;
    std::uint32_t max_records;
    std::uint32_t flags;
    std::uint32_t max_x;
    std::uint32_t max_y;
    std::uint32_t max_z;
    std::uint32_t reserved;
};
static_assert(sizeof(IndirectClampPush) == 88);

inline constexpr VkBufferUsageFlags kIndirectClampScratchUsage =
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

}  // namespace detail

class IndirectArgumentClamp {
private:
    struct Slot {
        std::uint32_t area = 0;
        std::uint32_t index = 0;
    };
    struct ScratchChunk {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        VkDeviceSize used = 0;
        VkDeviceAddress address = 0;
    };
    static constexpr std::uint32_t kNoSlot = UINT32_MAX;

public:
    using Allocate = ScratchBuffers::Allocate;

    IndirectArgumentClamp(PFN_vkGetDeviceProcAddr get, VkDevice device,
                          const VkPhysicalDeviceMemoryProperties& memory,
                          const VkPhysicalDeviceLimits& limits, Allocate allocate,
                          std::vector<std::uint32_t> families = {})
        : get_(get), device_(device), memory_(memory), limits_(limits), allocate_(std::move(allocate)),
          families_(std::move(families)) {
        load_fns();
    }

    ~IndirectArgumentClamp() {
        for (auto& chunk : spare_chunks_) destroy_scratch_chunk(chunk);
        spare_chunks_.clear();
        if (pipeline_ && vk_.destroy_pipeline) vk_.destroy_pipeline(device_, pipeline_, nullptr);
        if (layout_ && vk_.destroy_pipeline_layout) vk_.destroy_pipeline_layout(device_, layout_, nullptr);
        for (auto& area : areas_) {
            if (area.host && area.memory && vk_.unmap_memory) vk_.unmap_memory(device_, area.memory);
            if (area.buffer && vk_.destroy_buffer) vk_.destroy_buffer(device_, area.buffer, nullptr);
            if (area.memory && vk_.free_memory) vk_.free_memory(device_, area.memory, nullptr);
        }
    }

    IndirectArgumentClamp(const IndirectArgumentClamp&) = delete;
    IndirectArgumentClamp& operator=(const IndirectArgumentClamp&) = delete;

    bool loaded() const noexcept { return scratch_loaded_ && limits_.maxComputeWorkGroupCount[0] != 0; }

    struct Counters {
        std::uint64_t calls = 0;
        std::uint64_t records = 0;
        std::uint64_t records_clamped = 0;
        std::uint64_t counts_clamped = 0;
        std::uint64_t over_budget = 0;
        std::uint64_t zeroed = 0;
        std::uint64_t unclamped_calls = 0;
        std::uint64_t uncounted_calls = 0;
        std::uint64_t mesh_records = 0;
        std::uint64_t mesh_yz_records = 0;
        std::uint32_t mesh_max_y = 0;
        std::uint32_t mesh_max_z = 0;
        std::uint64_t dispatch_records = 0;
        std::uint64_t dispatch_wide = 0;
        std::uint32_t dispatch_widest = 0;
        std::uint64_t dispatch_cut = 0;
    };

    class Batch {
    public:
        explicit Batch(IndirectArgumentClamp& owner) : owner_(owner) {}
        ~Batch() {
            owner_.release(slots_, true);
            owner_.return_chunks(chunks_);
        }
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;

        bool prepare(VkBuffer arguments, VkDeviceSize argument_offset, VkBuffer count, VkDeviceSize count_offset,
                     std::uint32_t kind, std::uint32_t stride, std::uint32_t max_count, ClampedIndirect& out) {
            Slot slot{};
            const bool counted = owner_.claim_slot(slot);
            if (!counted) {
                owner_.note_uncounted();
                slot = Slot{kNoSlot, 0};
            }
            if (!owner_.prepare_internal(chunks_, arguments, argument_offset, count, count_offset, kind, stride,
                                         max_count, slot, out)) {
                if (counted) owner_.release_one(slot);
                return false;
            }
            if (counted) slots_.push_back(slot);
            return true;
        }

        std::size_t calls() const noexcept { return slots_.size(); }

    private:
        IndirectArgumentClamp& owner_;
        std::vector<Slot> slots_;
        std::vector<ScratchChunk> chunks_;
    };

    std::unique_ptr<Batch> batch() { return std::make_unique<Batch>(*this); }

    void emit(VkCommandBuffer cb, const ClampedIndirect& job) const {
        vk_.cmd_fill_buffer(cb, job.buffer, job.stats_scratch_offset, job.list_budget == job.stats + 16 ? 20 : 16, 0);
        vk_.cmd_fill_buffer(cb, job.buffer, job.stats_scratch_offset + 32, 32, 0);
        VkMemoryBarrier before{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        before.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        before.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vk_.cmd_pipeline_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                                 &before, 0, nullptr, 0, nullptr);
        vk_.cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
        const VkDeviceSize dispatch_limit = VkDeviceSize(limits_.maxComputeWorkGroupCount[0]) * 64;
        const std::uint32_t index_limit = (UINT32_MAX - 4u) / std::max(std::uint32_t(1u), job.stride_words);
        const VkDeviceSize chunk_limit = std::max(VkDeviceSize(1), std::min(dispatch_limit, VkDeviceSize(index_limit)));
        const std::uint32_t tags =
            job.kind <= kIndirectClampDrawIndexed ? (job.kind == kIndirectClampDraw ? 4u : 5u) : 3u;
        for (VkDeviceSize first = 0; first < job.max_records;) {
            const std::uint32_t records =
                std::uint32_t(std::min(chunk_limit, VkDeviceSize(job.max_records) - first));
            const detail::IndirectClampPush constants{
                job.arguments + first * job.stride_words * 4,
                job.count,
                job.records_out + first * tags * 4,
                job.count_out,
                job.stats,
                job.list_budget,
                job.kind,
                job.stride_words,
                records,
                std::uint32_t(first),
                job.max_records,
                (job.kind == kIndirectClampDispatch ? indirect_group_budget() << 1 : 0u) | (job.counted ? 1u : 0u),
                indirect_clamp_dispatch_limit(limits_, 0),
                indirect_clamp_dispatch_limit(limits_, 1),
                indirect_clamp_dispatch_limit(limits_, 2),
                0u};
            vk_.cmd_push_constants(cb, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), &constants);
            vk_.cmd_dispatch(cb, (records - 1u) / 64u + 1u, 1, 1);
            first += records;
        }
        if (job.stats_buffer) {
            VkMemoryBarrier after_copy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            after_copy.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            after_copy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vk_.cmd_pipeline_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                                     &after_copy, 0, nullptr, 0, nullptr);
            VkBufferCopy copy{job.stats_scratch_offset, job.stats_offset, 16 * sizeof(std::uint32_t)};
            vk_.cmd_copy_buffer(cb, job.buffer, job.stats_buffer, 1, &copy);
        }
        VkMemoryBarrier done{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        done.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        done.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;
        vk_.cmd_pipeline_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &done,
                                 0, nullptr, 0, nullptr);
    }

    Counters counters() const {
        std::lock_guard lock(mutex_);
        return counters_;
    }

private:
    struct HostArea {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        std::uint8_t* host = nullptr;
        std::uint32_t slots = 0;
        static constexpr std::uint32_t kSlotBytes = 64;
    };
    struct VkFns {
        PFN_vkCreateBuffer create_buffer = nullptr;
        PFN_vkDestroyBuffer destroy_buffer = nullptr;
        PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements = nullptr;
        PFN_vkAllocateMemory allocate_memory = nullptr;
        PFN_vkFreeMemory free_memory = nullptr;
        PFN_vkBindBufferMemory bind_buffer_memory = nullptr;
        PFN_vkMapMemory map_memory = nullptr;
        PFN_vkUnmapMemory unmap_memory = nullptr;
        PFN_vkGetBufferDeviceAddress get_buffer_device_address = nullptr;
        PFN_vkCreateShaderModule create_shader_module = nullptr;
        PFN_vkDestroyShaderModule destroy_shader_module = nullptr;
        PFN_vkCreatePipelineLayout create_pipeline_layout = nullptr;
        PFN_vkDestroyPipelineLayout destroy_pipeline_layout = nullptr;
        PFN_vkCreateComputePipelines create_compute_pipelines = nullptr;
        PFN_vkDestroyPipeline destroy_pipeline = nullptr;
        PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = nullptr;
        PFN_vkCmdBindPipeline cmd_bind_pipeline = nullptr;
        PFN_vkCmdPushConstants cmd_push_constants = nullptr;
        PFN_vkCmdDispatch cmd_dispatch = nullptr;
        PFN_vkCmdFillBuffer cmd_fill_buffer = nullptr;
        PFN_vkCmdCopyBuffer cmd_copy_buffer = nullptr;
        bool pipeline_fns_loaded = false;
    };
    static constexpr std::uint32_t kSlotsPerArea = 64;
    static constexpr std::uint32_t kMaxAreas = 64;
    static constexpr std::size_t kMaxSpareChunks = 16;

    void share_across_families(VkBufferCreateInfo& info) const {
        if (families_.size() < 2) return;
        info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = std::uint32_t(families_.size());
        info.pQueueFamilyIndices = families_.data();
    }

    void load_fns() {
        if (!get_ || !device_) return;
        auto load = [&]<class T>(T& dst, const char* name) {
            dst = reinterpret_cast<T>(get_(device_, name));
            return dst != nullptr;
        };
        bool scratch_ok = true;
        scratch_ok = load(vk_.create_buffer, "vkCreateBuffer") && scratch_ok;
        scratch_ok = load(vk_.destroy_buffer, "vkDestroyBuffer") && scratch_ok;
        scratch_ok = load(vk_.get_buffer_memory_requirements, "vkGetBufferMemoryRequirements") && scratch_ok;
        scratch_ok = load(vk_.bind_buffer_memory, "vkBindBufferMemory") && scratch_ok;
        scratch_ok = load(vk_.free_memory, "vkFreeMemory") && scratch_ok;
        scratch_ok = load(vk_.get_buffer_device_address, "vkGetBufferDeviceAddress") && scratch_ok;
        scratch_loaded_ = scratch_ok;

        bool pipe_ok = scratch_ok;
        pipe_ok = load(vk_.allocate_memory, "vkAllocateMemory") && pipe_ok;
        pipe_ok = load(vk_.map_memory, "vkMapMemory") && pipe_ok;
        pipe_ok = load(vk_.unmap_memory, "vkUnmapMemory") && pipe_ok;
        pipe_ok = load(vk_.create_shader_module, "vkCreateShaderModule") && pipe_ok;
        pipe_ok = load(vk_.destroy_shader_module, "vkDestroyShaderModule") && pipe_ok;
        pipe_ok = load(vk_.create_pipeline_layout, "vkCreatePipelineLayout") && pipe_ok;
        pipe_ok = load(vk_.destroy_pipeline_layout, "vkDestroyPipelineLayout") && pipe_ok;
        pipe_ok = load(vk_.create_compute_pipelines, "vkCreateComputePipelines") && pipe_ok;
        pipe_ok = load(vk_.destroy_pipeline, "vkDestroyPipeline") && pipe_ok;
        pipe_ok = load(vk_.cmd_pipeline_barrier, "vkCmdPipelineBarrier") && pipe_ok;
        pipe_ok = load(vk_.cmd_bind_pipeline, "vkCmdBindPipeline") && pipe_ok;
        pipe_ok = load(vk_.cmd_push_constants, "vkCmdPushConstants") && pipe_ok;
        pipe_ok = load(vk_.cmd_dispatch, "vkCmdDispatch") && pipe_ok;
        pipe_ok = load(vk_.cmd_fill_buffer, "vkCmdFillBuffer") && pipe_ok;
        pipe_ok = load(vk_.cmd_copy_buffer, "vkCmdCopyBuffer") && pipe_ok;
        vk_.pipeline_fns_loaded = pipe_ok;
    }

    bool make_scratch_chunk(VkDeviceSize size, ScratchChunk& out) {
        if (!scratch_loaded_) return false;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = size;
        info.usage = detail::kIndirectClampScratchUsage;
        share_across_families(info);
        if (vk_.create_buffer(device_, &info, nullptr, &out.buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements requirements{};
        vk_.get_buffer_memory_requirements(device_, out.buffer, &requirements);
        out.memory = allocate_ ? allocate_(requirements) : VK_NULL_HANDLE;
        if (!out.memory || vk_.bind_buffer_memory(device_, out.buffer, out.memory, 0) != VK_SUCCESS) {
            destroy_scratch_chunk(out);
            return false;
        }
        VkBufferDeviceAddressInfo addr_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        addr_info.buffer = out.buffer;
        out.address = vk_.get_buffer_device_address(device_, &addr_info);
        if (!out.address) {
            destroy_scratch_chunk(out);
            return false;
        }
        out.size = size;
        out.used = 0;
        return true;
    }

    void destroy_scratch_chunk(ScratchChunk& chunk) noexcept {
        if (chunk.buffer && vk_.destroy_buffer) vk_.destroy_buffer(device_, chunk.buffer, nullptr);
        if (chunk.memory && vk_.free_memory) vk_.free_memory(device_, chunk.memory, nullptr);
        chunk = {};
    }

    bool claim_scratch(std::vector<ScratchChunk>& batch_chunks, VkDeviceSize bytes, VkBuffer& buffer,
                       VkDeviceSize& offset, VkDeviceAddress& address) {
        constexpr VkDeviceSize alignment = 256;
        constexpr VkDeviceSize minimum = 4u << 20;
        if (!scratch_loaded_ || !bytes) return false;
        for (auto& chunk : batch_chunks) {
            const VkDeviceSize rem = chunk.used % alignment;
            const VkDeviceSize pad = rem ? alignment - rem : 0;
            if (pad > chunk.size - chunk.used) continue;
            const VkDeviceSize start = chunk.used + pad;
            if (bytes <= chunk.size - start) {
                chunk.used = start + bytes;
                buffer = chunk.buffer;
                offset = start;
                address = chunk.address + start;
                return true;
            }
        }
        ScratchChunk chunk{};
        {
            std::lock_guard lock(scratch_mutex_);
            for (std::size_t i = 0; i < spare_chunks_.size(); ++i) {
                if (spare_chunks_[i].size >= bytes) {
                    chunk = spare_chunks_[i];
                    spare_chunks_.erase(spare_chunks_.begin() + std::ptrdiff_t(i));
                    break;
                }
            }
        }
        if (!chunk.buffer && !make_scratch_chunk(std::max(bytes, minimum), chunk)) return false;
        chunk.used = bytes;
        buffer = chunk.buffer;
        offset = 0;
        address = chunk.address;
        batch_chunks.push_back(chunk);
        return true;
    }

    void return_chunks(std::vector<ScratchChunk>& chunks) {
        if (chunks.empty()) return;
        std::vector<ScratchChunk> to_destroy;
        {
            std::lock_guard lock(scratch_mutex_);
            for (auto& chunk : chunks) {
                chunk.used = 0;
                if (spare_chunks_.size() < kMaxSpareChunks) spare_chunks_.push_back(chunk);
                else to_destroy.push_back(chunk);
            }
        }
        chunks.clear();
        for (auto& chunk : to_destroy) destroy_scratch_chunk(chunk);
    }

    bool make_pipeline() {
        if (pipeline_ready_.load(std::memory_order_acquire)) return true;
        std::lock_guard lock(pipeline_mutex_);
        if (pipeline_) return true;
        if (!vk_.pipeline_fns_loaded) return false;
        VkShaderModule module = VK_NULL_HANDLE;
        VkShaderModuleCreateInfo shader{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        shader.codeSize = sizeof(indirect_clamp_spirv);
        shader.pCode = indirect_clamp_spirv;
        bool ok = vk_.create_shader_module(device_, &shader, nullptr, &module) == VK_SUCCESS;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(detail::IndirectClampPush)};
        VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout_info.pushConstantRangeCount = 1;
        layout_info.pPushConstantRanges = &range;
        ok = ok && vk_.create_pipeline_layout(device_, &layout_info, nullptr, &layout) == VK_SUCCESS;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = module;
        info.stage.pName = "main";
        info.layout = layout;
        ok = ok && vk_.create_compute_pipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) == VK_SUCCESS;
        if (module) vk_.destroy_shader_module(device_, module, nullptr);
        if (!ok) {
            if (pipeline) vk_.destroy_pipeline(device_, pipeline, nullptr);
            if (layout) vk_.destroy_pipeline_layout(device_, layout, nullptr);
            return false;
        }
        layout_ = layout;
        pipeline_ = pipeline;
        pipeline_ready_.store(true, std::memory_order_release);
        return true;
    }

    bool make_area() {
        if (areas_.size() >= kMaxAreas || !vk_.pipeline_fns_loaded || !memory_.memoryTypeCount) return false;
        HostArea area{};
        area.slots = kSlotsPerArea;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = VkDeviceSize(area.slots) * HostArea::kSlotBytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        share_across_families(info);
        if (vk_.create_buffer(device_, &info, nullptr, &area.buffer) != VK_SUCCESS) return false;
        const auto cleanup = [&] {
            if (area.buffer) vk_.destroy_buffer(device_, area.buffer, nullptr);
            if (area.memory) vk_.free_memory(device_, area.memory, nullptr);
            area = {};
        };
        VkMemoryRequirements requirements{};
        vk_.get_buffer_memory_requirements(device_, area.buffer, &requirements);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        bool bound = false;
        for (const std::uint32_t type :
             memory_type_order(memory_, requirements.memoryTypeBits,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0,
                               requirements.size)) {
            allocation.memoryTypeIndex = type;
            if (vk_.allocate_memory(device_, &allocation, nullptr, &area.memory) != VK_SUCCESS) {
                area.memory = VK_NULL_HANDLE;
                continue;
            }
            bound = vk_.bind_buffer_memory(device_, area.buffer, area.memory, 0) == VK_SUCCESS;
            if (bound) break;
            vk_.free_memory(device_, area.memory, nullptr);
            area.memory = VK_NULL_HANDLE;
        }
        if (!bound ||
            vk_.map_memory(device_, area.memory, 0, info.size, 0, reinterpret_cast<void**>(&area.host)) != VK_SUCCESS) {
            cleanup();
            return false;
        }
        std::memset(area.host, 0, size_t(info.size));
        const auto area_index = std::uint32_t(areas_.size());
        for (std::uint32_t i = 0; i < area.slots; ++i) free_slots_.push_back({area_index, i});
        areas_.push_back(area);
        return true;
    }

    bool claim_slot(Slot& out) {
        std::lock_guard lock(mutex_);
        if (free_slots_.empty() && !make_area()) return false;
        out = free_slots_.back();
        free_slots_.pop_back();
        return true;
    }

    void release_one(Slot slot) {
        std::lock_guard lock(mutex_);
        free_slots_.push_back(slot);
    }

    void release(std::vector<Slot>& slots, bool read) {
        Counters delta{};
        const std::size_t calls = slots.size();
        {
            std::lock_guard lock(mutex_);
            for (const Slot& slot : slots) {
                if (read && slot.area < areas_.size() && slot.index < areas_[slot.area].slots) {
                    const HostArea& area = areas_[slot.area];
                    auto* words = reinterpret_cast<std::uint32_t*>(
                        area.host + std::size_t(slot.index) * HostArea::kSlotBytes);
                    delta.records_clamped += words[0];
                    delta.counts_clamped += words[1];
                    delta.over_budget += words[2];
                    delta.zeroed += words[3];
                    delta.mesh_records += words[8];
                    delta.mesh_yz_records += words[9];
                    delta.mesh_max_y = std::max(delta.mesh_max_y, words[10]);
                    delta.mesh_max_z = std::max(delta.mesh_max_z, words[11]);
                    delta.dispatch_wide += words[12];
                    delta.dispatch_widest = std::max(delta.dispatch_widest, words[13]);
                    delta.dispatch_cut += words[14];
                    delta.dispatch_records += words[15];
                    std::memset(words, 0, HostArea::kSlotBytes);
                }
                free_slots_.push_back(slot);
            }
            counters_.records_clamped += delta.records_clamped;
            counters_.counts_clamped += delta.counts_clamped;
            counters_.over_budget += delta.over_budget;
            counters_.zeroed += delta.zeroed;
            counters_.mesh_records += delta.mesh_records;
            counters_.mesh_yz_records += delta.mesh_yz_records;
            counters_.mesh_max_y = std::max(counters_.mesh_max_y, delta.mesh_max_y);
            counters_.mesh_max_z = std::max(counters_.mesh_max_z, delta.mesh_max_z);
            counters_.dispatch_records += delta.dispatch_records;
            counters_.dispatch_wide += delta.dispatch_wide;
            counters_.dispatch_widest = std::max(counters_.dispatch_widest, delta.dispatch_widest);
            counters_.dispatch_cut += delta.dispatch_cut;
            const auto now = std::chrono::steady_clock::now();
            if (read && calls && (delta.records_clamped || delta.over_budget || delta.zeroed) && now >= next_report_) {
                next_report_ = now + std::chrono::seconds(10);
                std::fprintf(stderr,
                             "[rt] indirect clamp: calls=%llu records=%llu clamped=%llu zeroed=%llu over_budget=%llu\n",
                             static_cast<unsigned long long>(counters_.calls),
                             static_cast<unsigned long long>(counters_.records),
                             static_cast<unsigned long long>(counters_.records_clamped),
                             static_cast<unsigned long long>(counters_.zeroed),
                             static_cast<unsigned long long>(counters_.over_budget));
            }
        }
        slots.clear();
    }

    void note_uncounted() {
        std::uint64_t total = 0;
        {
            std::lock_guard lock(mutex_);
            total = ++counters_.uncounted_calls;
        }
        if (total & (total - 1)) return;
        std::fprintf(stderr,
                     "[rt] indirect clamp: %llu execute-indirect call(s) clamped without counters (no free slot)\n",
                     static_cast<unsigned long long>(total));
    }

    void fallback(const char* reason) {
        std::uint64_t total = 0;
        {
            std::lock_guard lock(mutex_);
            total = ++counters_.unclamped_calls;
        }
        if (total & (total - 1)) return;
        std::fprintf(stderr, "[rt] indirect clamp: %llu call(s) skipped clamp (%s)\n",
                     static_cast<unsigned long long>(total), reason);
    }

    bool prepare_internal(std::vector<ScratchChunk>& batch_chunks, VkBuffer arguments, VkDeviceSize argument_offset,
                          VkBuffer count, VkDeviceSize count_offset, std::uint32_t kind, std::uint32_t stride,
                          std::uint32_t max_count, Slot slot, ClampedIndirect& out) {
        out = {};
        const std::uint32_t record_size = indirect_clamp_record_size(kind);
        if (kind > kIndirectClampMesh || !arguments || !max_count || stride < record_size || stride % 4 ||
            (argument_offset % 4) != 0 || (count && (count_offset % 4) != 0)) {
            fallback("invalid argument stride or offset");
            return false;
        }
        const VkDeviceSize records_bytes = VkDeviceSize(max_count) * record_size;
        const VkDeviceSize count_scratch = (records_bytes + 63) / 64 * 64;
        const VkDeviceSize stats_scratch = count_scratch + 64;
        if (stats_scratch + 64 > kIndirectClampMaxScratchBytes) {
            fallback("argument batch exceeds scratch cap");
            return false;
        }
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
        VkDeviceAddress address = 0;
        if (!claim_scratch(batch_chunks, stats_scratch + 64, buffer, offset, address)) {
            fallback("no scratch");
            return false;
        }
        if (!make_pipeline()) {
            fallback("no compute pipeline");
            return false;
        }
        const auto buffer_addr = [&](VkBuffer b) {
            VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            info.buffer = b;
            return vk_.get_buffer_device_address(device_, &info);
        };
        const VkDeviceAddress arguments_va = buffer_addr(arguments);
        const VkDeviceAddress count_va = count ? buffer_addr(count) : 0;
        if (!arguments_va || (count && !count_va) || argument_offset > UINT64_MAX - arguments_va ||
            (count && count_offset > UINT64_MAX - count_va)) {
            fallback("argument buffer without device address");
            return false;
        }
        out.kind = kind;
        out.stride_words = stride / 4;
        out.max_records = max_count;
        out.records = max_count;
        out.stride = record_size;
        out.counted = count != VK_NULL_HANDLE;
        out.buffer = buffer;
        out.offset = offset;
        out.count_buffer = count ? buffer : VK_NULL_HANDLE;
        out.count_offset = count ? offset + count_scratch : 0;
        out.arguments = arguments_va + argument_offset;
        out.count = count_va ? count_va + count_offset : 0;
        out.records_out = address;
        out.count_out = address + count_scratch;
        out.stats = address + stats_scratch;
        out.list_budget = out.stats + 4 * sizeof(std::uint32_t);
        out.stats_scratch_offset = offset + stats_scratch;
        out.stats_offset = slot.area == kNoSlot ? 0 : VkDeviceSize(slot.index) * HostArea::kSlotBytes;
        {
            std::lock_guard lock(mutex_);
            out.stats_buffer = slot.area == kNoSlot ? VK_NULL_HANDLE : areas_[slot.area].buffer;
            ++counters_.calls;
            counters_.records += max_count;
        }
        return true;
    }

    PFN_vkGetDeviceProcAddr get_;
    VkDevice device_;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkPhysicalDeviceLimits limits_{};
    Allocate allocate_;
    std::vector<std::uint32_t> families_;
    VkFns vk_{};
    bool scratch_loaded_ = false;
    std::mutex pipeline_mutex_;
    std::atomic<bool> pipeline_ready_{false};
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;

    std::mutex scratch_mutex_;
    std::vector<ScratchChunk> spare_chunks_;

    mutable std::mutex mutex_;
    std::vector<HostArea> areas_;
    std::vector<Slot> free_slots_;
    Counters counters_{};
    std::chrono::steady_clock::time_point next_report_{};
};

}  // namespace gabriela
