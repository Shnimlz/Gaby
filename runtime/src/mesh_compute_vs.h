#pragma once

// Vertex-shader SPIR-V generator for `--mesh-compute` mesh shaders (tools/mesh_compute_vs.py).
//
// On GPUs without VK_EXT_mesh_shader (RDNA1, or drivers using --mesh-compute), each mesh shader is translated as
// a GLCompute module that writes its workgroup vertex and primitive counts, vertices, and primitives into a slot of
// a scratch output buffer whose 64-bit device address is passed in push-constant dwords 36..37 (152-byte block).
// This vertex shader reads that slot via PhysicalStorageBuffer64 and emits the non-culled primitives with a
// non-indexed `vkCmdDraw(groups * max_primitives * 3, 1, 0, 0)` call, matching tools/mesh_compute_vs.py.
//
// Pure C++20 stdlib, no Vulkan or Windows headers required.

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace gabriela {

struct MeshComputeLayout {
    std::uint32_t slot_bytes = 0;
    std::uint32_t vertices = 0;
    std::uint32_t vertex_stride = 0;
    std::uint32_t primitives = 0;
    std::uint32_t primitive_stride = 0;
    std::uint32_t max_vertices = 0;
    std::uint32_t max_primitives = 0;
    std::uint32_t clip_count = 0;
    std::uint32_t clip_offset = 0;
    std::uint32_t cull_count = 0;
    std::uint32_t cull_offset = 0;
    std::uint32_t push_constant_bytes = 0;
    std::array<std::uint32_t, 2> address_dwords{36, 37};
    std::map<std::uint32_t, std::uint32_t> params;  // location -> byte offset inside vertex
    std::map<std::uint32_t, std::array<std::uint32_t, 2>> f16_halves;

    bool valid() const {
        return slot_bytes > 0 && max_vertices > 0 && max_primitives > 0 && vertex_stride > 0 &&
               primitive_stride >= 16 && address_dwords[0] >= 32 && address_dwords[1] >= 32 &&
               address_dwords[0] != address_dwords[1] && address_dwords[0] < 64 && address_dwords[1] < 64;
    }
};

// Generates a Vulkan 1.2 SPIR-V vertex shader module for `layout` (matching tools/mesh_compute_vs.py).
// Returns empty vector and sets `*error` on an invalid layout.
inline std::vector<std::uint32_t> mesh_compute_vs_spirv(const MeshComputeLayout& layout,
                                                        std::string* error = nullptr) {
    const auto fail = [&](const std::string& msg) -> std::vector<std::uint32_t> {
        if (error) *error = msg;
        return {};
    };
    if (!layout.valid()) return fail("mesh_compute_vs: invalid mesh_compute layout");
    if (std::uint64_t(layout.max_primitives) > UINT32_MAX / 3u)
        return fail("mesh_compute_vs: max_primitives overflows vertex count");

    // Validate f16_halves against params and each other.
    std::set<std::uint32_t> used_locs;
    for (const auto& [loc, off] : layout.params) {
        (void)off;
        used_locs.insert(loc);
    }
    for (const auto& [loc, hlocs] : layout.f16_halves) {
        if (!layout.params.count(loc))
            return fail("mesh_compute_vs: f16_halves param " + std::to_string(loc) + " is not in layout params");
        if (hlocs[0] == hlocs[1])
            return fail("mesh_compute_vs: duplicate f16_halves locations for param " + std::to_string(loc));
        for (std::uint32_t hloc : hlocs) {
            if (!used_locs.insert(hloc).second)
                return fail("mesh_compute_vs: f16_halves location " + std::to_string(hloc) + " collides");
        }
    }

    enum : std::uint32_t {
        kSpirvMagic = 0x07230203u,
        kSpirvVersion15 = 0x00010500u,

        kOpExtension = 10,
        kOpExtInstImport = 11,
        kOpExtInst = 12,
        kOpMemoryModel = 14,
        kOpEntryPoint = 15,
        kOpCapability = 17,
        kOpTypeVoid = 19,
        kOpTypeBool = 20,
        kOpTypeInt = 21,
        kOpTypeFloat = 22,
        kOpTypeVector = 23,
        kOpTypeArray = 28,
        kOpTypeRuntimeArray = 29,
        kOpTypeStruct = 30,
        kOpTypePointer = 32,
        kOpTypeFunction = 33,
        kOpConstant = 43,
        kOpConstantComposite = 44,
        kOpFunction = 54,
        kOpFunctionEnd = 56,
        kOpVariable = 59,
        kOpLoad = 61,
        kOpStore = 62,
        kOpAccessChain = 65,
        kOpDecorate = 71,
        kOpMemberDecorate = 72,
        kOpCompositeConstruct = 80,
        kOpCompositeExtract = 81,
        kOpCopyObject = 83,
        kOpUConvert = 113,
        kOpConvertUToPtr = 120,
        kOpBitcast = 124,
        kOpIAdd = 128,
        kOpIMul = 132,
        kOpUDiv = 134,
        kOpUMod = 137,
        kOpLogicalAnd = 167,
        kOpLogicalNot = 168,
        kOpSelect = 169,
        kOpINotEqual = 171,
        kOpULessThan = 176,
        kOpShiftLeftLogical = 196,
        kOpBitwiseOr = 197,
        kOpLabel = 248,
        kOpReturn = 253,

        kCapShader = 1,
        kCapInt64 = 11,
        kCapClipDistance = 32,
        kCapCullDistance = 33,
        kCapPhysicalStorageBufferAddresses = 5347,

        kAddrPhysicalStorageBuffer64 = 5348,
        kMemGLSL450 = 1,
        kExecVertex = 0,

        kStorageInput = 1,
        kStorageOutput = 3,
        kStoragePushConstant = 9,
        kStoragePhysicalStorageBuffer = 5349,

        kDecoBlock = 2,
        kDecoArrayStride = 6,
        kDecoBuiltIn = 11,
        kDecoLocation = 30,
        kDecoOffset = 35,

        kBuiltInPosition = 0,
        kBuiltInClipDistance = 3,
        kBuiltInCullDistance = 4,
        kBuiltInVertexIndex = 42,

        kMemAligned = 2,
        kGlslUMin = 38,
        kGlslUnpackHalf2x16 = 62,
    };

    std::uint32_t next_id = 1;
    const auto id = [&] { return next_id++; };
    const auto emit = [](std::vector<std::uint32_t>& to, std::uint32_t op, std::initializer_list<std::uint32_t> args) {
        to.push_back(((std::uint32_t(args.size()) + 1u) << 16) | op);
        to.insert(to.end(), args.begin(), args.end());
    };
    const auto emit_vec = [](std::vector<std::uint32_t>& to, std::uint32_t op, const std::vector<std::uint32_t>& args) {
        to.push_back(((std::uint32_t(args.size()) + 1u) << 16) | op);
        to.insert(to.end(), args.begin(), args.end());
    };
    const auto append_str = [](std::vector<std::uint32_t>& to, std::string_view s) {
        const std::size_t n = s.size() + 1;
        for (std::size_t i = 0; i < n; i += 4) {
            std::uint32_t w = 0;
            for (std::size_t b = 0; b < 4 && i + b < s.size(); ++b)
                w |= std::uint32_t(static_cast<std::uint8_t>(s[i + b])) << (8u * b);
            to.push_back(w);
        }
    };

    const std::uint32_t glsl_id = id();
    const std::uint32_t main_fn = id();
    const std::uint32_t var_vidx = id();
    const std::uint32_t var_pc = id();
    const std::uint32_t var_pos = id();
    const std::uint32_t var_clip = layout.clip_count ? id() : 0;
    const std::uint32_t var_cull = layout.cull_count ? id() : 0;

    std::vector<std::pair<std::uint32_t, std::uint32_t>> param_vars;  // (loc, var_id)
    for (const auto& [loc, off] : layout.params) {
        (void)off;
        param_vars.emplace_back(loc, id());
    }
    struct HalfOut {
        std::uint32_t param_loc;
        std::uint32_t param_off;
        std::array<std::uint32_t, 2> hlocs;
        std::array<std::uint32_t, 2> hvars;
    };
    std::vector<HalfOut> half_outs;
    for (const auto& [loc, hlocs] : layout.f16_halves) {
        half_outs.push_back({loc, layout.params.at(loc), hlocs, {id(), id()}});
    }

    const std::uint32_t t_arr_ud = id();
    const std::uint32_t t_pc = id();
    const std::uint32_t t_rt_uint = id();
    const std::uint32_t t_void = id(), t_fn = id(), t_bool = id();
    const std::uint32_t t_uint = id(), t_int = id(), t_ulong = id();
    const std::uint32_t t_float = id(), t_v4float = id(), t_v2float = id();
    const std::uint32_t t_ptr_pc = id(), t_ptr_pc_uint = id(), t_ptr_psb_uint = id();
    const std::uint32_t t_ptr_in_int = id(), t_ptr_out_v4 = id();
    const std::uint32_t t_arr_clip = layout.clip_count ? id() : 0;
    const std::uint32_t t_ptr_out_clip = layout.clip_count ? id() : 0;
    const std::uint32_t t_arr_cull = layout.cull_count ? id() : 0;
    const std::uint32_t t_ptr_out_cull = layout.cull_count ? id() : 0;
    const std::uint32_t f1_id = id(), f2_id = id(), outside_id = id();

    std::map<std::uint32_t, std::uint32_t> u32_consts;
    std::map<std::uint64_t, std::uint32_t> u64_consts;
    const auto c32 = [&](std::uint32_t v) -> std::uint32_t {
        auto [it, inserted] = u32_consts.emplace(v, 0);
        if (inserted) it->second = id();
        return it->second;
    };
    const auto c64 = [&](std::uint64_t v) -> std::uint32_t {
        auto [it, inserted] = u64_consts.emplace(v, 0);
        if (inserted) it->second = id();
        return it->second;
    };

    constexpr std::uint32_t kUserSgprs = 32;
    const std::uint32_t extra_dwords =
        std::max<std::uint32_t>(6u, std::max(layout.address_dwords[0], layout.address_dwords[1]) - kUserSgprs + 1u);
    const std::uint32_t alo_member = 1u + (layout.address_dwords[0] - kUserSgprs);
    const std::uint32_t ahi_member = 1u + (layout.address_dwords[1] - kUserSgprs);
    const std::uint32_t n_ud = c32(kUserSgprs);
    const std::uint32_t c_clip = layout.clip_count ? c32(layout.clip_count) : 0;
    const std::uint32_t c_cull = layout.cull_count ? c32(layout.cull_count) : 0;

    // Build function body first so all u32/u64 constants are registered before types/constants are emitted.
    std::vector<std::uint32_t> body;
    emit(body, kOpFunction, {t_void, main_fn, 0, t_fn});
    emit(body, kOpLabel, {id()});

    const auto load_word = [&](std::uint32_t base64, std::uint64_t off) -> std::uint32_t {
        std::uint32_t addr = base64;
        if (off != 0) {
            addr = id();
            emit(body, kOpIAdd, {t_ulong, addr, base64, c64(off)});
        }
        const std::uint32_t ptr = id();
        const std::uint32_t val = id();
        emit(body, kOpConvertUToPtr, {t_ptr_psb_uint, ptr, addr});
        emit(body, kOpLoad, {t_uint, val, ptr, kMemAligned, 4});
        return val;
    };
    const auto load_floats = [&](std::uint32_t base64, std::uint64_t off, std::uint32_t count) {
        std::vector<std::uint32_t> out;
        out.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t w = load_word(base64, off + 4ull * i);
            const std::uint32_t f = id();
            emit(body, kOpBitcast, {t_float, f, w});
            out.push_back(f);
        }
        return out;
    };

    const std::uint32_t vid = id(), vidu = id(), per = id(), wg = id(), rem = id(), prim = id(), corner = id();
    emit(body, kOpLoad, {t_int, vid, var_vidx});
    emit(body, kOpBitcast, {t_uint, vidu, vid});
    emit(body, kOpCopyObject, {t_uint, per, c32(3u * layout.max_primitives)});
    emit(body, kOpUDiv, {t_uint, wg, vidu, per});
    emit(body, kOpUMod, {t_uint, rem, vidu, per});
    emit(body, kOpUDiv, {t_uint, prim, rem, c32(3u)});
    emit(body, kOpUMod, {t_uint, corner, rem, c32(3u)});

    const std::uint32_t alo_p = id(), ahi_p = id(), alo = id(), ahi = id();
    const std::uint32_t alo64 = id(), ahi64 = id(), ahis = id(), addr = id();
    const std::uint32_t wg64 = id(), soff = id(), slot = id();
    emit(body, kOpAccessChain, {t_ptr_pc_uint, alo_p, var_pc, c32(alo_member)});
    emit(body, kOpAccessChain, {t_ptr_pc_uint, ahi_p, var_pc, c32(ahi_member)});
    emit(body, kOpLoad, {t_uint, alo, alo_p});
    emit(body, kOpLoad, {t_uint, ahi, ahi_p});
    emit(body, kOpUConvert, {t_ulong, alo64, alo});
    emit(body, kOpUConvert, {t_ulong, ahi64, ahi});
    emit(body, kOpShiftLeftLogical, {t_ulong, ahis, ahi64, c64(32)});
    emit(body, kOpBitwiseOr, {t_ulong, addr, ahis, alo64});
    emit(body, kOpUConvert, {t_ulong, wg64, wg});
    emit(body, kOpIMul, {t_ulong, soff, wg64, c64(layout.slot_bytes)});
    emit(body, kOpIAdd, {t_ulong, slot, addr, soff});

    const std::uint32_t pcount = load_word(slot, 4);
    const std::uint32_t inrange = id(), pofs = id(), pofs64 = id(), pbase0 = id(), pbase = id();
    const std::uint32_t cofs = id(), cofs64 = id(), iaddr = id(), iptr = id(), idx0 = id(), idx = id();
    emit(body, kOpULessThan, {t_bool, inrange, prim, pcount});
    emit(body, kOpIMul, {t_uint, pofs, prim, c32(layout.primitive_stride)});
    emit(body, kOpUConvert, {t_ulong, pofs64, pofs});
    emit(body, kOpIAdd, {t_ulong, pbase0, slot, c64(layout.primitives)});
    emit(body, kOpIAdd, {t_ulong, pbase, pbase0, pofs64});
    emit(body, kOpIMul, {t_uint, cofs, corner, c32(4u)});
    emit(body, kOpUConvert, {t_ulong, cofs64, cofs});
    emit(body, kOpIAdd, {t_ulong, iaddr, pbase, cofs64});
    emit(body, kOpConvertUToPtr, {t_ptr_psb_uint, iptr, iaddr});
    emit(body, kOpLoad, {t_uint, idx0, iptr, kMemAligned, 4});
    emit(body, kOpExtInst, {t_uint, idx, glsl_id, kGlslUMin, idx0, c32(layout.max_vertices - 1u)});

    const std::uint32_t culled_w = load_word(pbase, 12);
    const std::uint32_t culled = id(), notculled = id(), valid = id();
    const std::uint32_t vofs = id(), vofs64 = id(), vbase0 = id(), vbase = id();
    emit(body, kOpINotEqual, {t_bool, culled, culled_w, c32(0u)});
    emit(body, kOpLogicalNot, {t_bool, notculled, culled});
    emit(body, kOpLogicalAnd, {t_bool, valid, inrange, notculled});
    emit(body, kOpIMul, {t_uint, vofs, idx, c32(layout.vertex_stride)});
    emit(body, kOpUConvert, {t_ulong, vofs64, vofs});
    emit(body, kOpIAdd, {t_ulong, vbase0, slot, c64(layout.vertices)});
    emit(body, kOpIAdd, {t_ulong, vbase, vbase0, vofs64});

    const auto pos_vals = load_floats(vbase, 0, 4);
    const std::uint32_t pos = id(), pos_out = id();
    emit_vec(body, kOpCompositeConstruct, {t_v4float, pos, pos_vals[0], pos_vals[1], pos_vals[2], pos_vals[3]});
    emit(body, kOpSelect, {t_v4float, pos_out, valid, pos, outside_id});
    emit(body, kOpStore, {var_pos, pos_out});

    if (layout.clip_count) {
        auto vals = load_floats(vbase, layout.clip_offset, layout.clip_count);
        const std::uint32_t clipv = id();
        std::vector<std::uint32_t> args{t_arr_clip, clipv};
        args.insert(args.end(), vals.begin(), vals.end());
        emit_vec(body, kOpCompositeConstruct, args);
        emit(body, kOpStore, {var_clip, clipv});
    }
    if (layout.cull_count) {
        auto vals = load_floats(vbase, layout.cull_offset, layout.cull_count);
        const std::uint32_t cullv = id();
        std::vector<std::uint32_t> args{t_arr_cull, cullv};
        args.insert(args.end(), vals.begin(), vals.end());
        emit_vec(body, kOpCompositeConstruct, args);
        emit(body, kOpStore, {var_cull, cullv});
    }
    for (std::size_t i = 0; i < param_vars.size(); ++i) {
        const auto [loc, var_id] = param_vars[i];
        const std::uint32_t off = layout.params.at(loc);
        const auto vals = load_floats(vbase, off, 4);
        const std::uint32_t par = id();
        emit_vec(body, kOpCompositeConstruct, {t_v4float, par, vals[0], vals[1], vals[2], vals[3]});
        emit(body, kOpStore, {var_id, par});
    }
    for (const HalfOut& ho : half_outs) {
        std::array<std::vector<std::uint32_t>, 2> parts;
        for (std::uint32_t i = 0; i < 4; ++i) {
            const std::uint32_t w = load_word(vbase, ho.param_off + 4ull * i);
            const std::uint32_t h2 = id();
            emit(body, kOpExtInst, {t_v2float, h2, glsl_id, kGlslUnpackHalf2x16, w});
            for (std::uint32_t half = 0; half < 2; ++half) {
                const std::uint32_t e = id();
                emit(body, kOpCompositeExtract, {t_float, e, h2, half});
                parts[half].push_back(e);
            }
        }
        for (std::uint32_t half = 0; half < 2; ++half) {
            const std::uint32_t hv = id();
            emit_vec(body, kOpCompositeConstruct,
                     {t_v4float, hv, parts[half][0], parts[half][1], parts[half][2], parts[half][3]});
            emit(body, kOpStore, {ho.hvars[half], hv});
        }
    }
    emit(body, kOpReturn, {});
    emit(body, kOpFunctionEnd, {});

    // Preamble, annotations, types, constants, and globals.
    std::vector<std::uint32_t> words{kSpirvMagic, kSpirvVersion15, 0, next_id, 0};
    emit(words, kOpCapability, {kCapShader});
    emit(words, kOpCapability, {kCapInt64});
    emit(words, kOpCapability, {kCapPhysicalStorageBufferAddresses});
    if (layout.clip_count) emit(words, kOpCapability, {kCapClipDistance});
    if (layout.cull_count) emit(words, kOpCapability, {kCapCullDistance});
    {
        std::vector<std::uint32_t> ext;
        append_str(ext, "SPV_KHR_physical_storage_buffer");
        emit_vec(words, kOpExtension, ext);
    }
    {
        std::vector<std::uint32_t> imp{glsl_id};
        append_str(imp, "GLSL.std.450");
        emit_vec(words, kOpExtInstImport, imp);
    }
    emit(words, kOpMemoryModel, {kAddrPhysicalStorageBuffer64, kMemGLSL450});
    {
        std::vector<std::uint32_t> ep{kExecVertex, main_fn};
        append_str(ep, "main");
        ep.push_back(var_vidx);
        ep.push_back(var_pc);
        ep.push_back(var_pos);
        if (var_clip) ep.push_back(var_clip);
        if (var_cull) ep.push_back(var_cull);
        for (const auto& [loc, var_id] : param_vars) {
            (void)loc;
            ep.push_back(var_id);
        }
        for (const HalfOut& ho : half_outs) {
            ep.push_back(ho.hvars[0]);
            ep.push_back(ho.hvars[1]);
        }
        emit_vec(words, kOpEntryPoint, ep);
    }

    // Decorations
    emit(words, kOpDecorate, {var_vidx, kDecoBuiltIn, kBuiltInVertexIndex});
    emit(words, kOpDecorate, {var_pos, kDecoBuiltIn, kBuiltInPosition});
    if (var_clip) emit(words, kOpDecorate, {var_clip, kDecoBuiltIn, kBuiltInClipDistance});
    if (var_cull) emit(words, kOpDecorate, {var_cull, kDecoBuiltIn, kBuiltInCullDistance});
    for (const auto& [loc, var_id] : param_vars) emit(words, kOpDecorate, {var_id, kDecoLocation, loc});
    for (const HalfOut& ho : half_outs) {
        emit(words, kOpDecorate, {ho.hvars[0], kDecoLocation, ho.hlocs[0]});
        emit(words, kOpDecorate, {ho.hvars[1], kDecoLocation, ho.hlocs[1]});
    }
    emit(words, kOpDecorate, {t_arr_ud, kDecoArrayStride, 4});
    emit(words, kOpDecorate, {t_pc, kDecoBlock});
    emit(words, kOpMemberDecorate, {t_pc, 0, kDecoOffset, 0});
    for (std::uint32_t k = 1; k <= extra_dwords; ++k)
        emit(words, kOpMemberDecorate, {t_pc, k, kDecoOffset, 4u * kUserSgprs + 4u * (k - 1u)});
    emit(words, kOpDecorate, {t_rt_uint, kDecoArrayStride, 4});

    // Scalar types first, then constants, then composite/pointer types and variables.
    emit(words, kOpTypeVoid, {t_void});
    emit(words, kOpTypeFunction, {t_fn, t_void});
    emit(words, kOpTypeBool, {t_bool});
    emit(words, kOpTypeInt, {t_uint, 32, 0});
    emit(words, kOpTypeInt, {t_int, 32, 1});
    emit(words, kOpTypeInt, {t_ulong, 64, 0});
    emit(words, kOpTypeFloat, {t_float, 32});
    emit(words, kOpTypeVector, {t_v4float, t_float, 4});
    emit(words, kOpTypeVector, {t_v2float, t_float, 2});
    for (const auto& [val, cid] : u32_consts) emit(words, kOpConstant, {t_uint, cid, val});
    for (const auto& [val, cid] : u64_consts)
        emit(words, kOpConstant, {t_ulong, cid, std::uint32_t(val), std::uint32_t(val >> 32)});
    emit(words, kOpConstant, {t_float, f1_id, 0x3f800000u});
    emit(words, kOpConstant, {t_float, f2_id, 0x40000000u});
    emit(words, kOpConstantComposite, {t_v4float, outside_id, f2_id, f2_id, f2_id, f1_id});

    emit(words, kOpTypeArray, {t_arr_ud, t_uint, n_ud});
    {
        std::vector<std::uint32_t> pc_fields{t_pc, t_arr_ud};
        for (std::uint32_t k = 0; k < extra_dwords; ++k) pc_fields.push_back(t_uint);
        emit_vec(words, kOpTypeStruct, pc_fields);
    }
    emit(words, kOpTypePointer, {t_ptr_pc, kStoragePushConstant, t_pc});
    emit(words, kOpTypePointer, {t_ptr_pc_uint, kStoragePushConstant, t_uint});
    emit(words, kOpTypeRuntimeArray, {t_rt_uint, t_uint});
    emit(words, kOpTypePointer, {t_ptr_psb_uint, kStoragePhysicalStorageBuffer, t_uint});
    emit(words, kOpTypePointer, {t_ptr_in_int, kStorageInput, t_int});
    emit(words, kOpTypePointer, {t_ptr_out_v4, kStorageOutput, t_v4float});
    if (layout.clip_count) {
        emit(words, kOpTypeArray, {t_arr_clip, t_float, c_clip});
        emit(words, kOpTypePointer, {t_ptr_out_clip, kStorageOutput, t_arr_clip});
    }
    if (layout.cull_count) {
        emit(words, kOpTypeArray, {t_arr_cull, t_float, c_cull});
        emit(words, kOpTypePointer, {t_ptr_out_cull, kStorageOutput, t_arr_cull});
    }

    emit(words, kOpVariable, {t_ptr_in_int, var_vidx, kStorageInput});
    emit(words, kOpVariable, {t_ptr_pc, var_pc, kStoragePushConstant});
    emit(words, kOpVariable, {t_ptr_out_v4, var_pos, kStorageOutput});
    if (var_clip) emit(words, kOpVariable, {t_ptr_out_clip, var_clip, kStorageOutput});
    if (var_cull) emit(words, kOpVariable, {t_ptr_out_cull, var_cull, kStorageOutput});
    for (const auto& [loc, var_id] : param_vars) {
        (void)loc;
        emit(words, kOpVariable, {t_ptr_out_v4, var_id, kStorageOutput});
    }
    for (const HalfOut& ho : half_outs) {
        emit(words, kOpVariable, {t_ptr_out_v4, ho.hvars[0], kStorageOutput});
        emit(words, kOpVariable, {t_ptr_out_v4, ho.hvars[1], kStorageOutput});
    }

    words.insert(words.end(), body.begin(), body.end());
    return words;
}

}  // namespace gabriela
