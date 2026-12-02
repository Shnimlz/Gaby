// CPU-only replay contract test for IndirectArgumentClamp & IndirectMeshPreparer integration:
//   - dropped compute pipelines must not prepare a clamp or touch list budget,
//   - require_indirect_clamp enforces failure when prepare_indirect_clamp returns false,
//   - shared indirect_list_budget propagates across mixed Draw + ExecuteIndirect commands,
//   - statistics queries split cleanly around helper dispatches (exactly one end/begin pair per helper),
//   - conditional rendering is temporarily disabled around helper passes and re-enabled before draw/dispatch,
//   - Draw::indirect clamps before vkCmdBeginRendering (never inside render pass scope).
#include "../src/vulkan_replay.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#define EXPECT(x)                                                     \
    do {                                                              \
        if (!(x)) {                                                   \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); \
            return 1;                                                 \
        }                                                             \
    } while (0)

namespace {

VkBuffer fake_buffer(std::uintptr_t v) { return reinterpret_cast<VkBuffer>(v); }
VkPipeline fake_pipe(std::uintptr_t v) { return reinterpret_cast<VkPipeline>(v); }
VkPipelineLayout fake_layout(std::uintptr_t v) { return reinterpret_cast<VkPipelineLayout>(v); }
VkQueryPool fake_pool(std::uintptr_t v) { return reinterpret_cast<VkQueryPool>(v); }
VkCommandBuffer fake_cb(std::uintptr_t v) { return reinterpret_cast<VkCommandBuffer>(v); }

VKAPI_ATTR void VKAPI_CALL noop_bind_pipe(VkCommandBuffer, VkPipelineBindPoint, VkPipeline) {}
VKAPI_ATTR void VKAPI_CALL noop_push(VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, std::uint32_t, std::uint32_t,
                                     const void*) {}
VKAPI_ATTR void VKAPI_CALL noop_bind_sets(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, std::uint32_t,
                                          std::uint32_t, const VkDescriptorSet*, std::uint32_t, const std::uint32_t*) {}
VKAPI_ATTR void VKAPI_CALL noop_bind_idx(VkCommandBuffer, VkBuffer, VkDeviceSize, VkIndexType) {}
VKAPI_ATTR void VKAPI_CALL noop_bind_vb2(VkCommandBuffer, std::uint32_t, std::uint32_t, const VkBuffer*,
                                         const VkDeviceSize*, const VkDeviceSize*, const VkDeviceSize*) {}
VKAPI_ATTR void VKAPI_CALL noop_viewport(VkCommandBuffer, std::uint32_t, std::uint32_t, const VkViewport*) {}
VKAPI_ATTR void VKAPI_CALL noop_scissor(VkCommandBuffer, std::uint32_t, std::uint32_t, const VkRect2D*) {}
VKAPI_ATTR void VKAPI_CALL noop_topo(VkCommandBuffer, VkPrimitiveTopology) {}
VKAPI_ATTR void VKAPI_CALL noop_restart(VkCommandBuffer, VkBool32) {}
VKAPI_ATTR void VKAPI_CALL noop_stencil(VkCommandBuffer, VkStencilFaceFlags, std::uint32_t) {}
VKAPI_ATTR void VKAPI_CALL noop_blend(VkCommandBuffer, const float[4]) {}
VKAPI_ATTR void VKAPI_CALL noop_fill(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, std::uint32_t) {}
VKAPI_ATTR void VKAPI_CALL noop_barrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
                                        VkDependencyFlags, std::uint32_t, const VkMemoryBarrier*, std::uint32_t,
                                        const VkBufferMemoryBarrier*, std::uint32_t, const VkImageMemoryBarrier*) {}
VKAPI_ATTR void VKAPI_CALL noop_copy_query(VkCommandBuffer, VkQueryPool, std::uint32_t, std::uint32_t, VkBuffer,
                                           VkDeviceSize, VkDeviceSize, VkQueryResultFlags) {}
VKAPI_ATTR void VKAPI_CALL noop_ts(VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool, std::uint32_t) {}

struct Trace {
    std::vector<std::string> events;
    bool in_rendering = false;
    bool in_conditional = false;
    bool bad_clamp_state = false;
    int open_stats = 0;
};

Trace* g_trace = nullptr;

VKAPI_ATTR void VKAPI_CALL trace_begin_query(VkCommandBuffer, VkQueryPool, std::uint32_t, VkQueryControlFlags) {
    ++g_trace->open_stats;
    g_trace->events.push_back("begin_query");
}
VKAPI_ATTR void VKAPI_CALL trace_end_query(VkCommandBuffer, VkQueryPool, std::uint32_t) {
    --g_trace->open_stats;
    g_trace->events.push_back("end_query");
}
VKAPI_ATTR void VKAPI_CALL trace_reset_query(VkCommandBuffer, VkQueryPool, std::uint32_t, std::uint32_t) {
    g_trace->events.push_back("reset_query");
}
VKAPI_ATTR void VKAPI_CALL trace_begin_cond(VkCommandBuffer, const VkConditionalRenderingBeginInfoEXT*) {
    g_trace->in_conditional = true;
    g_trace->events.push_back("begin_cond");
}
VKAPI_ATTR void VKAPI_CALL trace_end_cond(VkCommandBuffer) {
    g_trace->in_conditional = false;
    g_trace->events.push_back("end_cond");
}
VKAPI_ATTR void VKAPI_CALL trace_begin_rendering(VkCommandBuffer, const VkRenderingInfo*) {
    g_trace->in_rendering = true;
    g_trace->events.push_back("begin_rendering");
}
VKAPI_ATTR void VKAPI_CALL trace_end_rendering(VkCommandBuffer) {
    g_trace->in_rendering = false;
    g_trace->events.push_back("end_rendering");
}
VKAPI_ATTR void VKAPI_CALL trace_draw_indexed_indirect(VkCommandBuffer, VkBuffer buf, VkDeviceSize offset,
                                                       std::uint32_t count, std::uint32_t stride) {
    g_trace->events.push_back(buf == fake_buffer(0x900) ? "draw_indexed_clamped" : "draw_indexed_raw");
    (void)offset;
    (void)count;
    (void)stride;
}
VKAPI_ATTR void VKAPI_CALL trace_dispatch_indirect(VkCommandBuffer, VkBuffer buf, VkDeviceSize) {
    g_trace->events.push_back(buf == fake_buffer(0x900) ? "dispatch_clamped" : "dispatch_raw");
}
VKAPI_ATTR void VKAPI_CALL trace_draw_indirect(VkCommandBuffer, VkBuffer, VkDeviceSize, std::uint32_t, std::uint32_t) {}
VKAPI_ATTR void VKAPI_CALL trace_draw_indirect_count(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize,
                                                     std::uint32_t, std::uint32_t) {}
VKAPI_ATTR void VKAPI_CALL trace_draw_idx_indirect_count(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer,
                                                         VkDeviceSize, std::uint32_t, std::uint32_t) {}
VKAPI_ATTR void VKAPI_CALL noop_draw(VkCommandBuffer, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {}
VKAPI_ATTR void VKAPI_CALL noop_draw_indexed(VkCommandBuffer, std::uint32_t, std::uint32_t, std::uint32_t,
                                             std::int32_t, std::uint32_t) {}

gabriela::ReplayFunctions make_mock_vk() {
    gabriela::ReplayFunctions vk{};
    vk.bind_pipeline = noop_bind_pipe;
    vk.push_constants = noop_push;
    vk.bind_descriptor_sets = noop_bind_sets;
    vk.bind_index_buffer = noop_bind_idx;
    vk.bind_vertex_buffers2 = noop_bind_vb2;
    vk.set_viewport = noop_viewport;
    vk.set_scissor = noop_scissor;
    vk.set_primitive_topology = noop_topo;
    vk.set_primitive_restart_enable = noop_restart;
    vk.set_stencil_reference = noop_stencil;
    vk.set_blend_constants = noop_blend;
    vk.fill_buffer = noop_fill;
    vk.pipeline_barrier = noop_barrier;
    vk.copy_query_pool_results = noop_copy_query;
    vk.write_timestamp = noop_ts;
    vk.begin_query = trace_begin_query;
    vk.end_query = trace_end_query;
    vk.reset_query_pool = trace_reset_query;
    vk.begin_conditional_rendering = trace_begin_cond;
    vk.end_conditional_rendering = trace_end_cond;
    vk.begin_rendering = trace_begin_rendering;
    vk.end_rendering = trace_end_rendering;
    vk.draw = noop_draw;
    vk.draw_indexed = noop_draw_indexed;
    vk.draw_indirect = trace_draw_indirect;
    vk.draw_indexed_indirect = trace_draw_indexed_indirect;
    vk.draw_indirect_count = trace_draw_indirect_count;
    vk.draw_indexed_indirect_count = trace_draw_idx_indirect_count;
    vk.dispatch_indirect = trace_dispatch_indirect;
    vk.buffer_at = [](std::uint64_t, std::uint64_t&, VkBuffer& buf, VkDeviceSize& off) {
        buf = fake_buffer(0x100);
        off = 0;
        return true;
    };
    vk.image_view = [](const gabriela::ResourceBinding&, const VkImageSubresourceRange&) -> VkImageView {
        return VK_NULL_HANDLE;
    };
    vk.query_pool = [](gabriela::QueryHeapId) -> gabriela::QueryPool* { return nullptr; };
    return vk;
}

}  // namespace

int main() {
    using namespace gabriela;

    ResourceBinding arg_buf{};
    arg_buf.buffer = fake_buffer(0x100);
    arg_buf.size = 4096;

    ResourceBinding pred_buf{};
    pred_buf.buffer = fake_buffer(0x200);
    pred_buf.size = 64;

    const auto resolve = [&](ResourceId id) -> const ResourceBinding* {
        if (id == 1) return &arg_buf;
        if (id == 2) return &pred_buf;
        return nullptr;
    };

    // Case 1: Dropped compute pipeline (pipeline id 42 resolves nullptr) MUST NOT prepare indirect clamp.
    {
        CommandList list;
        ExecuteIndirect ei{};
        ei.kind = IndirectKind::dispatch;
        ei.pipeline = 42;
        ei.argument_buffer = 1;
        ei.max_count = 4;
        ei.stride = 16;
        EXPECT(list.execute_indirect(ei));
        EXPECT(list.close());

        auto vk = make_mock_vk();
        int clamp_calls = 0;
        vk.compute_pipeline = [](std::uint64_t) -> const ComputePipeline* { return nullptr; };
        vk.prepare_indirect_clamp = [&](VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, std::uint32_t, std::uint32_t,
                                        std::uint32_t, ClampedIndirect&) {
            ++clamp_calls;
            return true;
        };
        vk.emit_indirect_clamp = [](VkCommandBuffer, const ClampedIndirect&) {};

        PreparedList prepared;
        EXPECT(prepare(list, resolve, vk, prepared) == ReplayResult::unresolved_resource);
        EXPECT(clamp_calls == 0);
    }

    // Case 2: require_indirect_clamp rejects when prepare_indirect_clamp returns false.
    {
        CommandList list;
        Draw d{};
        d.pipeline = 10;
        d.indexed = true;
        d.topology = 4;
        d.viewport = {0.f, 0.f, 64.f, 64.f, 0.f, 1.f};
        d.scissor = {0, 0, 64, 64};
        d.index = {0x10000, 256, 42};
        ExecuteIndirect ind{};
        ind.kind = IndirectKind::draw_indexed;
        ind.argument_buffer = 1;
        ind.max_count = 2;
        ind.stride = 20;
        d.indirect = std::make_shared<ExecuteIndirect>(ind);
        EXPECT(list.draw(d));
        EXPECT(list.close());

        GraphicsPipeline gp{};
        gp.pipeline = fake_pipe(0x300);
        gp.layout = fake_layout(0x400);

        auto vk = make_mock_vk();
        vk.graphics_pipeline = [&](std::uint64_t) { return &gp; };
        vk.prepare_indirect_clamp = [](VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, std::uint32_t, std::uint32_t,
                                       std::uint32_t, ClampedIndirect&) { return false; };
        vk.emit_indirect_clamp = [](VkCommandBuffer, const ClampedIndirect&) {};
        vk.require_indirect_clamp = true;

        PreparedList prepared;
        EXPECT(prepare(list, resolve, vk, prepared) == ReplayResult::unsupported);
    }

    // Case 3: Combined Draw(indirect_indexed) + ExecuteIndirect(dispatch) under conditional predication and
    // pipeline_statistics query: verify shared list_budget, pre-renderpass clamp, single split per helper.
    {
        QueryPool stats_heap{};
        stats_heap.pool = fake_pool(0x500);
        stats_heap.heap_type = d3d12_query_heap::pipeline_statistics;
        stats_heap.count = 4;
        stats_heap.ended.assign(4, 0);

        CommandList list;
        EXPECT(list.begin_query({99, d3d12_query::pipeline_statistics, 0}));
        EXPECT(list.set_predication({2, 0, d3d12_predication::equal_zero}));
        Draw d{};
        d.pipeline = 10;
        d.indexed = true;
        d.topology = 4;
        d.viewport = {0.f, 0.f, 64.f, 64.f, 0.f, 1.f};
        d.scissor = {0, 0, 64, 64};
        d.index = {0x10000, 256, 42};
        ExecuteIndirect d_ind{};
        d_ind.kind = IndirectKind::draw_indexed;
        d_ind.argument_buffer = 1;
        d_ind.max_count = 3;
        d_ind.stride = 20;
        d.indirect = std::make_shared<ExecuteIndirect>(d_ind);
        EXPECT(list.draw(d));

        ExecuteIndirect ei{};
        ei.kind = IndirectKind::dispatch;
        ei.pipeline = 20;
        ei.argument_buffer = 1;
        ei.max_count = 2;
        ei.stride = 16;
        EXPECT(list.execute_indirect(ei));
        EXPECT(list.end_query({99, d3d12_query::pipeline_statistics, 0}));
        EXPECT(list.close());

        GraphicsPipeline gp{};
        gp.pipeline = fake_pipe(0x300);
        gp.layout = fake_layout(0x400);
        ComputePipeline cp{};
        cp.pipeline = fake_pipe(0x310);
        cp.layout = fake_layout(0x410);

        int clamp_prep_count = 0;
        Trace trace{};
        g_trace = &trace;

        auto vk = make_mock_vk();
        vk.query_pool = [&](QueryHeapId id) -> QueryPool* { return id == 99 ? &stats_heap : nullptr; };
        vk.graphics_pipeline = [&](std::uint64_t) { return &gp; };
        vk.compute_pipeline = [&](std::uint64_t) { return &cp; };
        vk.prepare_predicate = [](VkBuffer buf, VkDeviceSize, PredicateCapture& out) {
            out.scratch = buf;
            out.offset = 0;
            return true;
        };
        vk.capture_predicate = [](VkCommandBuffer, const PredicateCapture&) {
            g_trace->events.push_back("capture_predicate");
        };
        vk.prepare_indirect_clamp = [&](VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, std::uint32_t kind,
                                        std::uint32_t, std::uint32_t records, ClampedIndirect& out) {
            ++clamp_prep_count;
            out = {};
            out.buffer = fake_buffer(0x900);
            out.offset = clamp_prep_count == 1 ? 64 : 256;
            out.kind = kind;
            out.stride = indirect_clamp_record_size(kind);
            out.records = records;
            out.list_budget = clamp_prep_count == 1 ? VkDeviceAddress(0xAAA000) : VkDeviceAddress(0xBBB000);
            return true;
        };
        vk.emit_indirect_clamp = [](VkCommandBuffer, const ClampedIndirect& job) {
            if (g_trace->in_rendering || g_trace->in_conditional || g_trace->open_stats != 0)
                g_trace->bad_clamp_state = true;
            g_trace->events.push_back(job.kind == kIndirectClampDrawIndexed ? "clamp_draw" : "clamp_disp");
        };

        PreparedList prepared;
        const auto prep_res = prepare(list, resolve, vk, prepared, true);
        if (prep_res != ReplayResult::success) {
            std::fprintf(stderr, "Case 3 prepare failed: %d\n", int(prep_res));
            return 1;
        }
        EXPECT(clamp_prep_count == 2);
        // Second clamp command shares the first clamp's list_budget VA.
        EXPECT(prepared.commands[2].indirect_clamp.list_budget == VkDeviceAddress(0xAAA000));
        EXPECT(prepared.commands[3].indirect_clamp.list_budget == VkDeviceAddress(0xAAA000));
        // Emulate QueryReplay assigning statistics pool so statistics segments actually execute in emit().
        prepared.statistics_pool = fake_pool(0x600);
        prepared.statistics_mesh_pool = fake_pool(0x601);
        prepared.statistics_base = 0;

        emit(prepared, fake_cb(0x1), vk);
        EXPECT(!trace.bad_clamp_state);
        EXPECT(trace.open_stats == 0);

        const std::vector<std::string> expected = {
            "reset_query", "begin_query",
            "end_query", "capture_predicate", "reset_query", "begin_query", "begin_cond",
            "end_query", "end_cond", "clamp_draw", "begin_cond", "reset_query", "begin_query",
            "begin_rendering", "draw_indexed_clamped", "end_rendering",
            "end_query", "end_cond", "clamp_disp", "begin_cond", "reset_query", "begin_query",
            "dispatch_clamped", "dispatch_clamped",
            "end_query", "end_cond",
        };
        if (trace.events != expected) {
            std::fprintf(stderr, "Unexpected trace (%zu vs %zu):\n", trace.events.size(), expected.size());
            for (const auto& e : trace.events) std::fprintf(stderr, "  %s\n", e.c_str());
            return 1;
        }
        g_trace = nullptr;
    }

    // Also check indirect_mesh_storage_bytes default clamping behavior.
    EXPECT(gabriela::indirect_mesh_storage_bytes(128u << 20) >= (4u << 20));
    std::puts("replay_indirect_clamp_test: prepare, budget share, statistics & predicate ordering OK");
    return 0;
}
