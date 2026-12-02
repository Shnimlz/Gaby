// The PC form of a resource description the retail title builds for the console, for the Xbox-ABI device proxy.
//
// The title's D3D12_RESOURCE_DESC carries console values the PC device cannot take: the layout word is 0x101 (tiled)
// or 0x1 (row-major buffer), and the flags have bits above the PC ones set (docs/retail_boot_chain.md, #6982). Slot 76
// replaces the layout word the same way before it forwards to CreateCommittedResource; slot 25 and the slot 127
// stand-in need the same cleaning. The title's own description is never written: a caller gets a copy.
#pragma once

#include <windows.h>
#include <d3d12.h>

#include <cstdint>

namespace rt::d3d12_xs {

// The D3D12_RESOURCE_FLAGS bits the PC runtime defines; every other bit is a console one.
constexpr std::uint32_t kPcResourceFlagsMask =
    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
    D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
    D3D12_RESOURCE_FLAG_VIDEO_DECODE_REFERENCE_ONLY | D3D12_RESOURCE_FLAG_VIDEO_ENCODE_REFERENCE_ONLY |
    D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE;

// Not constexpr: 0x101 is outside the unfixed enum's value range, which clang-cl rejects in a constant expression.
inline const auto kXboxTiledResourceLayout = static_cast<D3D12_TEXTURE_LAYOUT>(0x101);

// The console allows a depth-stencil texture to allow unordered access too (measured locally at a title's call sites:
// a 2D R32G8X24_TYPELESS texture with ALLOW_DEPTH_STENCIL | ALLOW_UNORDERED_ACCESS, sized through slot 25), but the PC
// runtime refuses that pair, and Vulkan has no depth format with storage support to make it with. Stand-in: such a
// texture is a depth-stencil texture without unordered access. Its unordered-access views write no descriptor (the PC
// layer refuses a UAV of a texture without the flag), so what a shader writes through them goes nowhere and their
// reads see whatever the descriptor held.
inline std::uint32_t without_depth_stencil_uav(D3D12_RESOURCE_DIMENSION dimension, std::uint32_t flags) {
    if (dimension != D3D12_RESOURCE_DIMENSION_BUFFER && (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        flags &= ~static_cast<std::uint32_t>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    return flags;
}

inline bool texture_format_allows_uav(DXGI_FORMAT format) {
    const auto f = static_cast<std::uint32_t>(format);
    return (f >= 1 && f <= 4) || (f >= 9 && f <= 18) || (f >= 23 && f <= 28) || (f >= 30 && f <= 39) ||
           (f >= 41 && f <= 43) || (f >= 48 && f <= 54) || (f >= 56 && f <= 64) || f == 87 || f == 90;
}

// The PC flags of a console description: the PC bits only, without unordered access on a depth-stencil texture.
inline std::uint32_t pc_resource_flags(D3D12_RESOURCE_DIMENSION dimension, std::uint32_t xbox_flags) {
    return without_depth_stencil_uav(dimension, xbox_flags & kPcResourceFlagsMask);
}

// Map Xbox-only resource DXGI formats to their PC resource counterparts.
inline DXGI_FORMAT clean_xbox_resource_format(DXGI_FORMAT format, std::uint32_t flags) {
    const auto f = static_cast<std::uint32_t>(format);
    constexpr std::uint32_t kRtv = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    constexpr std::uint32_t kUav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (f >= 118 && f <= 120) return DXGI_FORMAT_R24G8_TYPELESS;
    if (f == 116 || f == 117) return DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (((f == 86 || f == 115) && (flags & (kRtv | kUav))) || (f == 85 && (flags & kUav)))
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (f == 88 && (flags & kUav)) return DXGI_FORMAT_B8G8R8A8_UNORM;
    if (f == 67 && (flags & (kRtv | kUav))) return DXGI_FORMAT_R11G11B10_FLOAT;
    return format;
}

// Strip Xbox-only flags, map console-only texture formats, and translate Xbox tiled layouts (>= 0x100).
inline D3D12_RESOURCE_DESC pc_resource_desc(const D3D12_RESOURCE_DESC& xbox) {
    D3D12_RESOURCE_DESC pc = xbox;
    const auto raw_layout = static_cast<std::uint32_t>(pc.Layout);
    if (pc.Layout == kXboxTiledResourceLayout || raw_layout >= 0x100u) {
        pc.Layout = pc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                                                                   : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }
    std::uint32_t flags = pc_resource_flags(xbox.Dimension, static_cast<std::uint32_t>(xbox.Flags));
    constexpr std::uint32_t kUav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    pc.Format = clean_xbox_resource_format(pc.Format, flags);
    if (pc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && (flags & kUav) &&
        (pc.SampleDesc.Count > 1 || !texture_format_allows_uav(pc.Format))) {
        flags &= ~kUav;
    }
    pc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    return pc;
}

// Map console-only view/target DXGI formats into their PC family counterparts.
inline DXGI_FORMAT clean_xbox_srv_format(DXGI_FORMAT format) {
    switch (static_cast<std::uint32_t>(format)) {
        case 118:
        case 119: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case 120: return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        case 116:
        case 117: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return format;
    }
}

inline DXGI_FORMAT clean_xbox_dsv_format(DXGI_FORMAT format) {
    const auto f = static_cast<std::uint32_t>(format);
    if (f >= 118 && f <= 120) return DXGI_FORMAT_D24_UNORM_S8_UINT;
    return format;
}

inline DXGI_FORMAT clean_xbox_rtv_format(DXGI_FORMAT format) {
    const auto f = static_cast<std::uint32_t>(format);
    if (f == 116 || f == 117) return DXGI_FORMAT_R16G16B16A16_FLOAT;
    return format;
}

inline DXGI_FORMAT clean_xbox_uav_format(DXGI_FORMAT format) { return clean_xbox_rtv_format(format); }

inline const D3D12_CLEAR_VALUE* clean_xbox_clear_value(const D3D12_CLEAR_VALUE* clear_value, DXGI_FORMAT pc_format,
                                                       D3D12_CLEAR_VALUE& storage) {
    if (!clear_value) return nullptr;
    storage = *clear_value;
    const auto cf = static_cast<std::uint32_t>(storage.Format);
    if (cf >= 118 && cf <= 120) storage.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    else if (cf == 116 || cf == 117) storage.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    else if (cf == 67 && pc_format == DXGI_FORMAT_R11G11B10_FLOAT) storage.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    else if ((cf == 85 || cf == 86 || cf == 115) && pc_format == DXGI_FORMAT_R8G8B8A8_UNORM)
        storage.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (cf == 88 && pc_format == DXGI_FORMAT_B8G8R8A8_UNORM)
        storage.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    return &storage;
}

}  // namespace rt::d3d12_xs
