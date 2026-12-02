// A buffer the title places at its own VA (Xbox device slot 133, rt::d3d12::create_buffer_at_host_address) is read
// by a shader written to the translator's address contract (heap_base + console VA, docs/d3d12_vulkan.md section
// 3.3), through the two kinds of address the layer writes for it:
//   - a root view (SetComputeRootUnorderedAccessView with the title's VA): read 256 bytes past its base and written
//     at its base, then copied to a READBACK buffer;
//   - a buffer V# (CreateShaderResourceView of the title's buffer), the way translated vertex shaders fetch their
//     vertices: read and written to an arena buffer.
// The title's VA is a VirtualAlloc address, far past the 4 GiB arena. Both page kinds are covered: read-write pages
// (imported with VK_EXT_external_memory_host where the driver takes them) and write-combined pages (refused by the
// import, so a shadow copy in the arena, the retail case on an RTX 5070 Ti). The data is written after the buffer
// exists, so the shadow's copy before the submission is what the GPU reads.
// Then the title's own memory outside any slot-133 buffer (a constant ring, #8862 section 3.5): a V# the CPU writes
// into a bound table itself, a created CBV and a root view.
// Negative controls: a second title buffer with other data must not be what the first one's V# reads; an arena
// buffer's V# keeps its VA; the title's range is forgotten when the buffer is released; a raw arena V# and a
// T#-shaped slot in a scanned table keep their bytes; a reserved, uncommitted address is left alone. The shader is test/glsl/cs_user_data.comp. No game data. GABRIELA_VK_VALIDATION=1 for the
// Khronos validation layer.
#include "shader_fixture_path.h"
#include "test_temp_dir.h"
#include "vk_test_device.h"
#include "../shims/d3d12_com.h"
#include "../shims/d3d12_com_object.h"
#include "../shims/d3d12_slot133_diag.h"
#include "../shims/d3d12_xs_device.h"
#include "../src/gfx10_descriptors.h"
#include "../src/shader_library.h"
#include "../src/title_va_alias.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <new>
#include <string>
#include <thread>
#include <vector>

#ifndef GABRIELA_TEST_CS_SPV
#error "GABRIELA_TEST_CS_SPV must name the compiled test shader"
#endif

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace {

using XboxHeapHandleFn = std::uint64_t(WINAPI*)(void* heap);  // heap slots 9/10: handle in RAX
using XboxComputePipelineFn = HRESULT(WINAPI*)(void* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, std::uint64_t,
                                               std::uint64_t, const IID*, void**);
using SerializeFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

template<class T>
struct Ref {
    T* p = nullptr;
    ~Ref() { reset(); }
    void reset() {
        if (p) p->Release();
        p = nullptr;
    }
    T* operator->() const { return p; }
};

void* slot(void* object, unsigned index) { return (*reinterpret_cast<void***>(object))[index]; }

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(std::uint8_t(v >> (8 * i)));
}

std::vector<std::uint8_t> zlib_stored(const std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> out = {0x78, 0x01, 0x01};
    const auto length = std::uint16_t(data.size());
    out.insert(out.end(), {std::uint8_t(length), std::uint8_t(length >> 8), std::uint8_t(~length),
                           std::uint8_t(~length >> 8)});
    out.insert(out.end(), data.begin(), data.end());
    std::uint32_t a = 1, b = 0;
    for (const std::uint8_t x : data) {
        a = (a + x) % 65521;
        b = (b + a) % 65521;
    }
    const std::uint32_t adler = (b << 16) | a;
    out.insert(out.end(), {std::uint8_t(adler >> 24), std::uint8_t(adler >> 16), std::uint8_t(adler >> 8),
                           std::uint8_t(adler)});
    return out;
}

// The game's shader container shape (DXBC > DXIL > XDAT 0x0D > XBCH > zlib > FSSM), as d3d12_compute_test builds it.
std::vector<std::uint8_t> shader_container(const std::vector<std::uint8_t>& fssm) {
    const auto stream = zlib_stored(fssm);
    std::vector<std::uint8_t> xbch = {'X', 'B', 'C', 'H'};
    for (const std::uint32_t v : {1u, std::uint32_t(stream.size()), 0u, std::uint32_t(fssm.size()), 0u}) put32(xbch, v);
    xbch.insert(xbch.end(), stream.begin(), stream.end());
    std::vector<std::uint8_t> dxil(16, 0);
    dxil.insert(dxil.end(), {'X', 'D', 'A', 'T'});
    put32(dxil, 1);
    put32(dxil, 12);
    put32(dxil, 0x0d);
    put32(dxil, 16 + 12 + 12);
    put32(dxil, std::uint32_t(xbch.size()));
    dxil.insert(dxil.end(), xbch.begin(), xbch.end());
    std::vector<std::uint8_t> out = {'D', 'X', 'B', 'C'};
    out.resize(28, 0);
    put32(out, 1);
    put32(out, 36);
    out.insert(out.end(), {'D', 'X', 'I', 'L'});
    put32(out, std::uint32_t(dxil.size()));
    out.insert(out.end(), dxil.begin(), dxil.end());
    return out;
}

std::vector<std::uint8_t> serialize(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& desc) {
    const HMODULE d3d12 = LoadLibraryExA("d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto fn = d3d12 ? reinterpret_cast<SerializeFn>(
                                reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature")))
                          : nullptr;
    std::vector<std::uint8_t> out;
    ID3DBlob* blob = nullptr;
    if (fn && SUCCEEDED(fn(&desc, &blob, nullptr)) && blob) {
        const auto* p = static_cast<const std::uint8_t*>(blob->GetBufferPointer());
        out.assign(p, p + blob->GetBufferSize());
        blob->Release();
    }
    return out;
}

D3D12_RESOURCE_DESC buffer_desc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

// The 48-bit base address of the 16-byte GFX10 buffer V# at `cpu` (dword 0, and dword 1 bits 0-15).
std::uint64_t vsharp_base(std::uint64_t cpu) {
    std::uint32_t w[2];
    std::memcpy(w, reinterpret_cast<const void*>(cpu), sizeof(w));
    return std::uint64_t(w[0]) | (std::uint64_t(w[1] & 0xFFFFu) << 32);
}

D3D12_SHADER_RESOURCE_VIEW_DESC raw_srv(UINT first_word, UINT words) {
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.Buffer.FirstElement = first_word;
    desc.Buffer.NumElements = words;
    desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return desc;
}

constexpr UINT kElements = 64, kBytes = kElements * 4;
constexpr UINT64 kPages = 64 * 1024;
constexpr UINT kSrvWord = 256;   // the V# reads title words 256..319
constexpr UINT kRootAdd = 7;     // root view mode: title word i = title word 64 + i + 7

struct Context {
    ID3D12Device* inner = nullptr;  // the Vulkan device (slot 133's backend takes it)
    ID3D12Device* device = nullptr;  // the Xbox-ABI proxy over it
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 fence_value = 0;
    std::uint64_t arena = 0;
};

// One kind of title pages: `protect` is PAGE_READWRITE, or with PAGE_WRITECOMBINE.
int check_kind(Context& c, const char* kind, DWORD protect, int& checks) {
    void* pages = VirtualAlloc(nullptr, kPages, MEM_RESERVE | MEM_COMMIT, protect);
    void* other_pages = VirtualAlloc(nullptr, kPages, MEM_RESERVE | MEM_COMMIT, protect);
    EXPECT(pages && other_pages);
    const auto title_va = reinterpret_cast<std::uint64_t>(pages);
    EXPECT(title_va >= c.arena);  // outside the arena: heap_base + title_va names nothing of the layer's
    const D3D12_RESOURCE_DESC desc = buffer_desc(kPages);
    Ref<ID3D12Resource> title, other;
    EXPECT(SUCCEEDED(rt::d3d12::create_buffer_at_host_address(c.inner, pages, desc, 0xFFFFFFFFu,
                                                              IID_PPV_ARGS(&title.p))));
    EXPECT(SUCCEEDED(rt::d3d12::create_buffer_at_host_address(c.inner, other_pages, desc, 0xFFFFFFFFu,
                                                              IID_PPV_ARGS(&other.p))));
    {
        Ref<IUnknown> unk;
        EXPECT(SUCCEEDED(title->QueryInterface(IID_PPV_ARGS(&unk.p))) && unk.p != nullptr);
        Ref<ID3D12Resource> res_again;
        EXPECT(SUCCEEDED(title->QueryInterface(IID_PPV_ARGS(&res_again.p))) && res_again.p == title.p);
        static constexpr GUID kUnknownIid{0x11111111, 0x2222, 0x3333, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb}};
        void* bogus = reinterpret_cast<void*>(0x1);
        EXPECT(title->QueryInterface(kUnknownIid, &bogus) == E_NOINTERFACE && bogus == nullptr);
        checks += 3;
    }
    EXPECT(title->GetGPUVirtualAddress() == title_va);  // the title keeps its own VA
    const std::uint64_t shader_va = gabriela::title_va_aliases().shader_va(title_va);
    EXPECT(shader_va != title_va);
    const bool arena_copy = shader_va < c.arena;
    const bool vsharp_fits = (shader_va >> 48) == 0;

    // The data, written after the buffers exist.
    auto* words = static_cast<std::uint32_t*>(pages);
    auto* other_words = static_cast<std::uint32_t*>(other_pages);
    for (UINT i = 0; i < kPages / 4; ++i) {
        words[i] = 0xA0000000u + i * 3u;
        other_words[i] = 0xB0000000u + i * 5u;
    }

    // Descriptors: the title buffer's V# (and the other buffer's), and the negative controls.
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8,
                                               D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    Ref<ID3D12DescriptorHeap> heap;
    EXPECT(SUCCEEDED(c.device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap.p))));
    const std::uint64_t cpu = reinterpret_cast<XboxHeapHandleFn>(slot(heap.p, 9))(heap.p);
    const std::uint64_t gpu = reinterpret_cast<XboxHeapHandleFn>(slot(heap.p, 10))(heap.p);
    const UINT inc = c.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_SHADER_RESOURCE_VIEW_DESC srv = raw_srv(kSrvWord, kElements);
    c.device->CreateShaderResourceView(title.p, &srv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu});
    c.device->CreateShaderResourceView(other.p, &srv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu + inc});
    EXPECT(vsharp_base(cpu) == ((shader_va + kSrvWord * 4) & 0xFFFFFFFFFFFFull));

    // An arena buffer for the V# read's result, a READBACK buffer for both results.
    const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT}, readback_heap{D3D12_HEAP_TYPE_READBACK};
    Ref<ID3D12Resource> out, readback;
    const auto uav = buffer_desc(kBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    EXPECT(SUCCEEDED(c.device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &uav,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&out.p))));
    const auto readback_desc = buffer_desc(3 * kBytes);
    EXPECT(SUCCEEDED(c.device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &readback_desc,
                                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&readback.p))));
    // An arena buffer's V# keeps its VA: identity outside title-placed buffers.
    const D3D12_CONSTANT_BUFFER_VIEW_DESC arena_cbv{out->GetGPUVirtualAddress(), 256};
    c.device->CreateConstantBufferView(&arena_cbv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu + 3 * inc});
    EXPECT(vsharp_base(cpu + 3 * inc) == out->GetGPUVirtualAddress());

    Ref<ID3D12CommandAllocator> allocator;
    Ref<ID3D12GraphicsCommandList> list;
    EXPECT(SUCCEEDED(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.p))));
    EXPECT(SUCCEEDED(c.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.p, c.pso,
                                                 IID_PPV_ARGS(&list.p))));
    ID3D12DescriptorHeap* heaps[] = {heap.p};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(c.root);
    // Through the V# (buffer SRV mode, s5 = 0xFFFFFFFF), into the arena buffer. Skipped when the buffer's copy is
    // not within a V#'s 48 bits of heap_base (an import the driver put below the arena), which the layer logs.
    if (vsharp_fits) {
        list->SetComputeRoot32BitConstant(0, 0, 0);
        list->SetComputeRoot32BitConstant(0, 0xFFFFFFFFu, 1);
        list->SetComputeRootUnorderedAccessView(1, out->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu});
        list->Dispatch(1, 1, 1);
    }
    // Through the root view: the title's own VA, read at +256 bytes and written at +0.
    list->SetComputeRoot32BitConstant(0, kRootAdd, 0);
    list->SetComputeRoot32BitConstant(0, 0xFFFFFFFEu, 1);
    list->SetComputeRootUnorderedAccessView(1, title_va);
    list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1, &barrier);
    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Transition.pResource = out.p;
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &to_copy);
    list->CopyBufferRegion(readback.p, 0, out.p, 0, kBytes);
    list->CopyBufferRegion(readback.p, kBytes, title.p, 0, kBytes);
    EXPECT(list->Close() == S_OK);
    ID3D12CommandList* lists[] = {list.p};
    c.queue->ExecuteCommandLists(1, lists);
    EXPECT(rt::d3d12::last_execute_result(c.queue) == gabriela::ReplayResult::success);
    EXPECT(SUCCEEDED(c.queue->Signal(c.fence, ++c.fence_value)));
    EXPECT(SUCCEEDED(c.fence->SetEventOnCompletion(c.fence_value, nullptr)));

    void* mapped = nullptr;
    EXPECT(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
    const auto* got = static_cast<const std::uint32_t*>(mapped);
    UINT srv_ok = 0, srv_other = 0, root_ok = 0;
    for (UINT i = 0; i < kElements; ++i) {
        if (got[i] == words[kSrvWord + i]) ++srv_ok;
        if (got[i] == other_words[kSrvWord + i]) ++srv_other;
        if (got[kElements + i] == words[64 + i] + kRootAdd) ++root_ok;
    }
    readback->Unmap(0, nullptr);
    std::printf("%s pages: GPU copy %s (shader VA %s); V# read %s, %u/%u words matched, %u/%u read the other "
                "buffer's (negative control); root view read+write %u/%u matched\n",
                kind, arena_copy ? "in the arena" : "with its own device address",
                arena_copy ? "an arena offset" : "device address - heap_base",
                vsharp_fits ? "run" : "skipped (out of a V#'s 48 bits)", vsharp_fits ? srv_ok : 0, kElements,
                vsharp_fits ? srv_other : 0, kElements, root_ok, kElements);
    if (vsharp_fits) {
        EXPECT(srv_ok == kElements);
        EXPECT(srv_other == 0);
    }
    EXPECT(root_ok == kElements);

    // After release, the buffer's range is gone from the table: its old copy is not named any more.
    title.reset();
    EXPECT(gabriela::title_va_aliases().shader_va(title_va) == title_va);
    checks += 2;
    other.reset();
    heap.reset();
    VirtualFree(pages, 0, MEM_RELEASE);
    VirtualFree(other_pages, 0, MEM_RELEASE);
    return 0;
}

// The title's own memory outside any slot-133 buffer: a VirtualAlloc range standing for its per-frame constant ring
// (#8862 section 3.5). Three ways a shader is given an address in it, each read back through an arena buffer:
//   - a buffer V# the CPU writes into a shader-visible heap itself, as the title does (rewritten before the submission);
//   - a V# made by CreateConstantBufferView (translated when written);
//   - a root view (translated when set).
// Negative controls: a raw V# whose base is an arena buffer and a T#-shaped slot whose base is the ring keep their
// bytes; committed memory that is not the title's, and a title range with no committed page, are left alone.
int check_title_memory(Context& c, int& checks) {
    constexpr UINT64 ring_bytes = 256 * 1024;
    auto* ring = static_cast<std::uint32_t*>(VirtualAlloc(nullptr, ring_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    EXPECT(ring);
    const auto ring_va = reinterpret_cast<std::uint64_t>(ring);
    EXPECT(ring_va >= c.arena);
    auto& aliases = gabriela::title_va_aliases();
    aliases.add_title_memory(ring_va, ring_bytes);  // as the xmem shims record what they hand the title
    const std::uint64_t table_before = aliases.translated(gabriela::TitleVaAliases::table_view);
    const std::uint64_t created_before = aliases.translated(gabriela::TitleVaAliases::created_view);
    const std::uint64_t root_before = aliases.translated(gabriela::TitleVaAliases::root_view);

    const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT}, readback_heap{D3D12_HEAP_TYPE_READBACK};
    const auto uav = buffer_desc(kBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    Ref<ID3D12Resource> out[3], readback;
    for (auto& o : out)
        EXPECT(SUCCEEDED(c.device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &uav,
                                                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                           IID_PPV_ARGS(&o.p))));
    const auto readback_desc = buffer_desc(3 * kBytes);
    EXPECT(SUCCEEDED(c.device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &readback_desc,
                                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&readback.p))));

    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8,
                                               D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    Ref<ID3D12DescriptorHeap> heap;
    EXPECT(SUCCEEDED(c.device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap.p))));
    const std::uint64_t cpu = reinterpret_cast<XboxHeapHandleFn>(slot(heap.p, 9))(heap.p);
    const std::uint64_t gpu = reinterpret_cast<XboxHeapHandleFn>(slot(heap.p, 10))(heap.p);
    const UINT inc = c.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto raw_vsharp = [](std::uint64_t address) {
        gabriela::gfx10::Buffer b{};
        b.address = address;
        b.num_records = kBytes;
        b.format = gabriela::gfx10::format_from_vulkan(VK_FORMAT_R32_UINT);
        b.oob_select = gabriela::gfx10::OobSelect::raw;
        return gabriela::gfx10::encode(b);
    };
    // Slot 0: a V# the CPU writes itself, its base in the ring. Slot 1: CreateConstantBufferView of the ring.
    // Slot 2: a raw 64-bit VA (out[2]) for the root-view mode. Slots 3 and 4: the negative controls.
    const auto v0 = raw_vsharp(ring_va + 0x1000);
    std::memcpy(reinterpret_cast<void*>(cpu), v0.data(), sizeof(v0));
    const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{ring_va + 0x2000, 256};
    c.device->CreateConstantBufferView(&cbv, D3D12_CPU_DESCRIPTOR_HANDLE{cpu + inc});
    EXPECT(vsharp_base(cpu + inc) < c.arena);  // translated when written
    const std::uint64_t out2 = out[2]->GetGPUVirtualAddress();
    std::memcpy(reinterpret_cast<void*>(cpu + 2 * inc), &out2, sizeof(out2));
    const auto arena_vsharp = raw_vsharp(out[0]->GetGPUVirtualAddress());
    std::memcpy(reinterpret_cast<void*>(cpu + 3 * inc), arena_vsharp.data(), sizeof(arena_vsharp));
    auto image_like = raw_vsharp(ring_va + 0x4000);
    image_like[3] |= 0x8u << 28;  // TYPE: an image
    std::memcpy(reinterpret_cast<void*>(cpu + 4 * inc), image_like.data(), sizeof(image_like));
    std::uint8_t before3[32], before4[32];
    std::memcpy(before3, reinterpret_cast<const void*>(cpu + 3 * inc), 32);
    std::memcpy(before4, reinterpret_cast<const void*>(cpu + 4 * inc), 32);

    // The ring's data, written before the submission (after the descriptors, as a title fills its ring per frame).
    for (UINT i = 0; i < ring_bytes / 4; ++i) ring[i] = 0xC0000000u + i * 7u;

    Ref<ID3D12CommandAllocator> allocator;
    Ref<ID3D12GraphicsCommandList> list;
    EXPECT(SUCCEEDED(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.p))));
    EXPECT(SUCCEEDED(c.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.p, c.pso,
                                                 IID_PPV_ARGS(&list.p))));
    ID3D12DescriptorHeap* heaps[] = {heap.p};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(c.root);
    // The CPU-written V# (buffer SRV mode).
    list->SetComputeRoot32BitConstant(0, 0, 0);
    list->SetComputeRoot32BitConstant(0, 0xFFFFFFFFu, 1);
    list->SetComputeRootUnorderedAccessView(1, out[0]->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu});
    list->Dispatch(1, 1, 1);
    // The created CBV (CBV mode).
    list->SetComputeRoot32BitConstant(0, 0, 1);
    list->SetComputeRootUnorderedAccessView(1, out[1]->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu + inc});
    list->Dispatch(1, 1, 1);
    // A root view into the ring, read 256 bytes past its base, written through slot 2's raw VA.
    list->SetComputeRoot32BitConstant(0, kRootAdd, 0);
    list->SetComputeRoot32BitConstant(0, 0xFFFFFFFDu, 1);
    list->SetComputeRootUnorderedAccessView(1, ring_va + 0x3000);
    list->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu + 2 * inc});
    list->Dispatch(1, 1, 1);
    // The negative-control slots are bound too, so the scan reads them.
    list->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu + 3 * inc});
    list->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu + 4 * inc});
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1, &barrier);
    for (UINT k = 0; k < 3; ++k) {
        D3D12_RESOURCE_BARRIER to_copy{};
        to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy.Transition.pResource = out[k].p;
        to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &to_copy);
        list->CopyBufferRegion(readback.p, k * kBytes, out[k].p, 0, kBytes);
    }
    EXPECT(list->Close() == S_OK);
    ID3D12CommandList* lists[] = {list.p};
    c.queue->ExecuteCommandLists(1, lists);
    EXPECT(rt::d3d12::last_execute_result(c.queue) == gabriela::ReplayResult::success);
    EXPECT(SUCCEEDED(c.queue->Signal(c.fence, ++c.fence_value)));
    EXPECT(SUCCEEDED(c.fence->SetEventOnCompletion(c.fence_value, nullptr)));

    void* mapped = nullptr;
    EXPECT(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
    const auto* got = static_cast<const std::uint32_t*>(mapped);
    UINT raw_ok = 0, cbv_ok = 0, root_ok = 0;
    for (UINT i = 0; i < kElements; ++i) {
        if (got[i] == ring[0x1000 / 4 + i]) ++raw_ok;
        if (got[kElements + i] == ring[0x2000 / 4 + i]) ++cbv_ok;
        if (got[2 * kElements + i] == ring[0x3000 / 4 + 64 + i] + kRootAdd) ++root_ok;
    }
    readback->Unmap(0, nullptr);
    const bool rewritten = vsharp_base(cpu) < c.arena;
    const bool arena_kept = !std::memcmp(before3, reinterpret_cast<const void*>(cpu + 3 * inc), 32);
    const bool image_kept = !std::memcmp(before4, reinterpret_cast<const void*>(cpu + 4 * inc), 32);
    std::printf("title memory (a constant ring): CPU-written table V# %u/%u (rewritten before the submission: %s), "
                "created CBV %u/%u, root view %u/%u; negative controls: arena V# kept %s, T#-shaped slot kept %s; "
                "translated: %llu table V#, %llu created, %llu root\n",
                raw_ok, kElements, rewritten ? "yes" : "no", cbv_ok, kElements, root_ok, kElements,
                arena_kept ? "yes" : "no", image_kept ? "yes" : "no",
                static_cast<unsigned long long>(aliases.translated(gabriela::TitleVaAliases::table_view) - table_before),
                static_cast<unsigned long long>(aliases.translated(gabriela::TitleVaAliases::created_view) -
                                                created_before),
                static_cast<unsigned long long>(aliases.translated(gabriela::TitleVaAliases::root_view) - root_before));
    EXPECT(raw_ok == kElements && cbv_ok == kElements && root_ok == kElements);
    EXPECT(rewritten && arena_kept && image_kept);
    // Left alone and counted: committed memory that is not the title's (the runtime's own, say), and a title range
    // with no committed page.
    const std::uint64_t untranslated_before = aliases.untranslated(gabriela::TitleVaAliases::created_view);
    void* host = VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* gone = VirtualAlloc(nullptr, 65536, MEM_RESERVE, PAGE_READWRITE);
    const auto host_va = reinterpret_cast<std::uint64_t>(host), gone_va = reinterpret_cast<std::uint64_t>(gone);
    aliases.add_title_memory(gone_va, 65536);
    const D3D12_CONSTANT_BUFFER_VIEW_DESC not_title{host_va, 256}, reserved_only{gone_va, 256};
    c.device->CreateConstantBufferView(&not_title, D3D12_CPU_DESCRIPTOR_HANDLE{cpu + 5 * inc});
    c.device->CreateConstantBufferView(&reserved_only, D3D12_CPU_DESCRIPTOR_HANDLE{cpu + 6 * inc});
    EXPECT(vsharp_base(cpu + 5 * inc) == (host_va & 0xFFFFFFFFFFFFull));
    EXPECT(vsharp_base(cpu + 6 * inc) == (gone_va & 0xFFFFFFFFFFFFull));
    EXPECT(aliases.untranslated(gabriela::TitleVaAliases::created_view) - untranslated_before == 2);
    aliases.remove_title_memory(gone_va);
    aliases.remove_title_memory(ring_va);
    VirtualFree(host, 0, MEM_RELEASE);
    VirtualFree(gone, 0, MEM_RELEASE);
    checks += 4;
    return 0;
}

struct MockDiagObject final : public rt::d3d12::Object<MockDiagObject, ID3D12Object, ID3D12Object> {
    static constexpr GUID kTag{0x77777777, 0x6666, 0x5555, {0x44, 0x33, 0x22, 0x11, 0x00, 0xaa, 0xbb, 0xcc}};
};

std::string g_diag_trace_kind;
std::string g_diag_trace_fields;

void capture_slot133_trace(const char* kind, const char* json_fields) {
    g_diag_trace_kind = kind ? kind : "";
    g_diag_trace_fields = json_fields ? json_fields : "";
}

int check_slot133_com_diagnostics(int& checks) {
    // 1. Slot133DiagScope push / nested override / restore
    EXPECT(!rt::d3d12_xs::g_slot133_diag.active);
    {
        rt::d3d12_xs::Slot133DiagContext outer{};
        outer.arg_mode = 5;
        outer.stage = "outer_5arg";
        outer.va = 0x12340000ull;
        const rt::d3d12_xs::Slot133DiagScope outer_scope(outer);
        EXPECT(rt::d3d12_xs::g_slot133_diag.active);
        EXPECT(rt::d3d12_xs::g_slot133_diag.arg_mode == 5);
        EXPECT(rt::d3d12_xs::g_slot133_diag.va == 0x12340000ull);
        {
            rt::d3d12_xs::Slot133DiagContext inner = rt::d3d12_xs::g_slot133_diag;
            inner.arg_mode = 1;
            inner.stage = "inner_host";
            const rt::d3d12_xs::Slot133DiagScope inner_scope(inner);
            EXPECT(rt::d3d12_xs::g_slot133_diag.active);
            EXPECT(rt::d3d12_xs::g_slot133_diag.arg_mode == 1);
            EXPECT(std::strcmp(rt::d3d12_xs::g_slot133_diag.stage, "inner_host") == 0);
        }
        EXPECT(rt::d3d12_xs::g_slot133_diag.active);
        EXPECT(rt::d3d12_xs::g_slot133_diag.arg_mode == 5);
        EXPECT(std::strcmp(rt::d3d12_xs::g_slot133_diag.stage, "outer_5arg") == 0);
    }
    EXPECT(!rt::d3d12_xs::g_slot133_diag.active);

    // 2. Valid COM Object::verify_live_state & QueryInterface
    auto* obj = new MockDiagObject();
    obj->seal_expected_vptr();
    EXPECT(obj->verify_live_state("diag_test_live"));
    void* qi_out = nullptr;
    EXPECT(SUCCEEDED(obj->QueryInterface(__uuidof(IUnknown), &qi_out)) && qi_out == obj);
    static_cast<IUnknown*>(qi_out)->Release();
    static constexpr GUID kBogusIid{0xdeadbeef, 0x1234, 0x5678, {0x9a, 0xbc, 0xde, 0xf0, 0x12, 0x34, 0x56, 0x78}};
    qi_out = reinterpret_cast<void*>(0x1);
    EXPECT(obj->QueryInterface(kBogusIid, &qi_out) == E_NOINTERFACE && qi_out == nullptr);

    // 3. Corrupted vptr (0x3f8000003f800000) detection without crashing
    const auto prev_fn = rt::d3d12_xs::g_slot133_trace_fn.exchange(&capture_slot133_trace, std::memory_order_acq_rel);
    std::uint64_t orig_vptr = 0;
    std::memcpy(&orig_vptr, static_cast<const void*>(obj), sizeof(orig_vptr));
    const std::uint64_t bad_vptr = 0x3f8000003f800000ull;
    std::memcpy(static_cast<void*>(obj), &bad_vptr, sizeof(bad_vptr));
    g_diag_trace_kind.clear();
    g_diag_trace_fields.clear();
    EXPECT(!obj->verify_live_state("diag_test_bad_vptr", &kBogusIid, &qi_out, nullptr));
    EXPECT(g_diag_trace_kind == "slot133_object_corrupt");
    EXPECT(g_diag_trace_fields.find("0x3f8000003f800000") != std::string::npos);
    std::memcpy(static_cast<void*>(obj), &orig_vptr, sizeof(orig_vptr));
    obj->Release();

    // 4. UAF kDeadMagic detection without crashing
    alignas(MockDiagObject) unsigned char raw_storage[sizeof(MockDiagObject)]{};
    auto* dead_obj = new (raw_storage) MockDiagObject();
    dead_obj->seal_expected_vptr();
    EXPECT(dead_obj->verify_live_state("diag_test_before_dtor"));
    dead_obj->~MockDiagObject();
    g_diag_trace_kind.clear();
    g_diag_trace_fields.clear();
    EXPECT(!dead_obj->verify_live_state("diag_test_dead_magic", &kBogusIid, &qi_out, nullptr));
    EXPECT(g_diag_trace_kind == "slot133_object_corrupt");
    EXPECT(g_diag_trace_fields.find("kDeadMagic") != std::string::npos);

    rt::d3d12_xs::g_slot133_trace_fn.store(prev_fn, std::memory_order_release);
    checks += 4;
    return 0;
}

int check_direct_heap_and_va_guards(Context& c, int& checks) {
    namespace g = gabriela::gfx10;
    auto& aliases = gabriela::title_va_aliases();

    void* block = VirtualAlloc(nullptr, kPages, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* removed_block = VirtualAlloc(nullptr, kPages, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    EXPECT(block && removed_block);
    const std::uint64_t block_va = reinterpret_cast<std::uintptr_t>(block);
    const std::uint64_t removed_va = reinterpret_cast<std::uintptr_t>(removed_block);
    std::memset(block, 0x33, kPages);
    aliases.add_title_memory(block_va, kPages);
    aliases.add_title_memory(removed_va, kPages);
    aliases.remove_title_memory(removed_va);

    D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_HEAP_PROPERTIES upload_heap{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC buf_desc{};
    buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf_desc.Width = 4096;
    buf_desc.Height = 1;
    buf_desc.DepthOrArraySize = 1;
    buf_desc.MipLevels = 1;
    buf_desc.SampleDesc = {1, 0};
    buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    Ref<ID3D12Resource> upload;
    Ref<ID3D12Resource> uav_buf;
    D3D12_RESOURCE_DESC uav_desc = buf_desc;
    uav_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    EXPECT(SUCCEEDED(c.device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buf_desc,
                                                       D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                       IID_PPV_ARGS(&upload.p))));
    EXPECT(SUCCEEDED(c.device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &uav_desc,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&uav_buf.p))));

    const std::uint64_t upload_va = upload->GetGPUVirtualAddress();
    const std::uint64_t uav_va = uav_buf->GetGPUVirtualAddress();
    const std::uint64_t foreign_va = c.arena + 0x12340000ull;
    const std::uint64_t foreign_va2 = foreign_va + 0x20000ull;

    // 1. resolve_shader_root_va: translates title memory, keeps valid arena + non-arena GPU VAs, refuses foreign/freed VAs.
    std::uint64_t test_va = block_va;
    EXPECT(rt::d3d12::resolve_shader_root_va(c.device, test_va, 256) && test_va < c.arena);
    std::uint64_t keep_upload = upload_va;
    EXPECT(rt::d3d12::resolve_shader_root_va(c.device, keep_upload, 256) && keep_upload == upload_va);
    std::uint64_t keep_uav = uav_va;
    EXPECT(rt::d3d12::resolve_shader_root_va(c.device, keep_uav, 256) && keep_uav == uav_va);
    std::uint64_t reject_foreign = foreign_va;
    EXPECT(!rt::d3d12::resolve_shader_root_va(c.device, reject_foreign, 256) && reject_foreign == 0);
    std::uint64_t reject_removed = removed_va;
    EXPECT(!rt::d3d12::resolve_shader_root_va(c.device, reject_removed, 256) && reject_removed == 0);

    // 2. scan_direct_descriptor_heap: resolves w[0..3] and structured counter w[4..7], nullifies bad V#s, spares T#s and inline constants.
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 5;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Ref<ID3D12DescriptorHeap> heap;
    EXPECT(SUCCEEDED(c.device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap.p))));
    const UINT inc = c.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const std::uint64_t cpu = reinterpret_cast<XboxHeapHandleFn>(slot(heap.p, 9))(heap.p);
    const std::uint64_t gpu = reinterpret_cast<XboxHeapHandleFn>(slot(heap.p, 10))(heap.p);

    auto write_words = [](std::uint64_t at, const g::BufferWords& w) {
        std::memcpy(reinterpret_cast<void*>(at), w.data(), sizeof(w));
    };

    // Slot 0: structured buffer V# in title memory + structured UAV counter V# at +16 in title memory.
    g::Buffer s0{};
    s0.address = block_va + 0x2000;
    s0.stride = 16;
    s0.num_records = 4;
    s0.oob_select = g::OobSelect::structured_with_offset;
    write_words(cpu, g::encode(s0));
    g::Buffer c0{};
    c0.address = block_va + 0x3000;
    c0.num_records = 4;
    c0.oob_select = g::OobSelect::raw;
    write_words(cpu + 16, g::encode(c0));

    // Slot 1: valid non-arena/upload structured V# + unresolvable foreign counter V# at +16.
    g::Buffer s1{};
    s1.address = upload_va;
    s1.stride = 32;
    s1.num_records = 8;
    s1.oob_select = g::OobSelect::structured_with_offset;
    write_words(cpu + inc, g::encode(s1));
    g::Buffer c1{};
    c1.address = foreign_va;
    c1.num_records = 4;
    c1.oob_select = g::OobSelect::raw;
    write_words(cpu + inc + 16, g::encode(c1));

    // Slot 2: unresolvable foreign raw V#.
    g::Buffer s2{};
    s2.address = foreign_va2;
    s2.num_records = 64;
    s2.oob_select = g::OobSelect::raw;
    write_words(cpu + 2 * inc, g::encode(s2));

    // Slot 3: T#-shaped image slot (TYPE bits 28..31 = 0x8) with high upper words untouched.
    const std::uint32_t img[8] = {0x11110000u, 0x00000001u, 0x00000020u, 0x8u << 28,
                                  0x99990000u, 0x00007fffu, 0x12345678u, 0u};
    std::memcpy(reinterpret_cast<void*>(cpu + 3 * inc), img, sizeof(img));

    // Slot 4: inline float constant data embedded in the descriptor heap (must never be mistaken for a V#).
    const std::uint32_t floats[8] = {0x347e0000u, 0x347e0000u, 0x347e0000u, 0u,
                                     0x3f79f9feu, 0x3f79f9feu, 0x3f79f9feu, 0x3f800000u};
    std::memcpy(reinterpret_cast<void*>(cpu + 4 * inc), floats, sizeof(floats));

    rt::d3d12::scan_direct_descriptor_heap(c.device, gpu);

    EXPECT(vsharp_base(cpu) < c.arena);
    EXPECT(vsharp_base(cpu + 16) < c.arena);
    EXPECT(vsharp_base(cpu + inc) == (upload_va & 0xFFFFFFFFFFFFull));
    std::uint32_t words4[4]{};
    std::memcpy(words4, reinterpret_cast<const void*>(cpu + inc + 16), sizeof(words4));
    EXPECT((words4[0] | words4[1] | words4[2] | words4[3]) == 0);
    std::memcpy(words4, reinterpret_cast<const void*>(cpu + 2 * inc), sizeof(words4));
    EXPECT((words4[0] | words4[1] | words4[2] | words4[3]) == 0);
    std::uint32_t img_after[8]{};
    std::memcpy(img_after, reinterpret_cast<const void*>(cpu + 3 * inc), sizeof(img_after));
    EXPECT(std::memcmp(img_after, img, sizeof(img)) == 0);
    std::uint32_t floats_after[8]{};
    std::memcpy(floats_after, reinterpret_cast<const void*>(cpu + 4 * inc), sizeof(floats_after));
    EXPECT(std::memcmp(floats_after, floats, sizeof(floats)) == 0);

    // 3. A dispatch armed with an unresolvable root view VA must be skipped safely without failing Close or ExecuteCommandLists.
    Ref<ID3D12CommandAllocator> allocator;
    Ref<ID3D12GraphicsCommandList> list;
    EXPECT(SUCCEEDED(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.p))));
    EXPECT(SUCCEEDED(c.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.p, c.pso,
                                                 IID_PPV_ARGS(&list.p))));
    ID3D12DescriptorHeap* heaps[] = {heap.p};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(c.root);
    list->SetComputeRoot32BitConstant(0, 0, 0);
    list->SetComputeRootUnorderedAccessView(1, foreign_va);
    list->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu});
    list->Dispatch(1, 1, 1);
    EXPECT(list->Close() == S_OK);
    ID3D12CommandList* submit_lists[] = {list.p};
    c.queue->ExecuteCommandLists(1, submit_lists);
    EXPECT(rt::d3d12::last_execute_result(c.queue) == gabriela::ReplayResult::success);
    EXPECT(SUCCEEDED(c.queue->Signal(c.fence, ++c.fence_value)));
    EXPECT(SUCCEEDED(c.fence->SetEventOnCompletion(c.fence_value, nullptr)));

    aliases.remove_title_memory(block_va);
    VirtualFree(block, 0, MEM_RELEASE);
    VirtualFree(removed_block, 0, MEM_RELEASE);
    checks += 14;
    return 0;
}

void* g_mirrored_heap_backing = nullptr;
std::vector<void*> g_extra_heap_backings;

void* mirrored_heap_alloc(std::size_t bytes, std::uint64_t) {
    void* p = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_mirrored_heap_backing)
        g_mirrored_heap_backing = p;
    else if (p)
        g_extra_heap_backings.push_back(p);
    return p;
}

void mirrored_heap_free(void*, std::uint64_t) {
    // Keep pages mapped until the device's ShadowPages teardowns finish; main() calls VirtualFree afterward.
}

int check_mirrored_descriptor_heap_va_guards(Context& c, int& checks) {
    namespace g = gabriela::gfx10;
    auto& aliases = gabriela::title_va_aliases();

    void* block = VirtualAlloc(nullptr, kPages, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* untracked = VirtualAlloc(nullptr, kPages, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    constexpr std::size_t kBigBytes = 36ull << 20;  // > 32 MiB old heuristic cap, <= 64 MiB kTitleWindowMax
    constexpr std::size_t kOversizeBytes = (64ull << 20) + 4096u;
    void* big_buf = VirtualAlloc(nullptr, kBigBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* oversize_buf = VirtualAlloc(nullptr, kOversizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* reserved_only = VirtualAlloc(nullptr, kPages, MEM_RESERVE, PAGE_READWRITE);
    EXPECT(block && untracked && big_buf && oversize_buf && reserved_only);

    const std::uint64_t block_va = reinterpret_cast<std::uintptr_t>(block);
    const std::uint64_t untracked_va = reinterpret_cast<std::uintptr_t>(untracked);
    const std::uint64_t big_va = reinterpret_cast<std::uintptr_t>(big_buf);
    const std::uint64_t oversize_va = reinterpret_cast<std::uintptr_t>(oversize_buf);
    const std::uint64_t reserved_va = reinterpret_cast<std::uintptr_t>(reserved_only);
    std::memset(block, 0x41, kPages);
    std::memset(untracked, 0x42, kPages);
    aliases.add_title_memory(block_va, kPages);
    aliases.add_title_memory(reserved_va, kPages);  // simulates 24 GiB MEM_RESERVE placeholder

    rt::d3d12_xs::set_descriptor_heap_allocator(mirrored_heap_alloc, mirrored_heap_free);
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 128;  // 4096 B: one 4 KiB page for ShadowPages
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Ref<ID3D12DescriptorHeap> mirrored_heap;
    const HRESULT heap_hr = c.device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&mirrored_heap.p));
    rt::d3d12_xs::set_descriptor_heap_allocator(nullptr, nullptr);
    EXPECT(SUCCEEDED(heap_hr) && mirrored_heap.p);

    const UINT inc = c.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const std::uint64_t shadow_cpu = reinterpret_cast<XboxHeapHandleFn>(slot(mirrored_heap.p, 9))(mirrored_heap.p);
    const std::uint64_t mirror_gpu = reinterpret_cast<XboxHeapHandleFn>(slot(mirrored_heap.p, 10))(mirrored_heap.p);
    auto real_slot_ptr = [&](UINT idx) {
        return rt::d3d12_xs::translate_cpu_descriptor_handle(
                   c.device, D3D12_CPU_DESCRIPTOR_HANDLE{shadow_cpu + std::uint64_t(idx) * inc})
            .ptr;
    };
    EXPECT(real_slot_ptr(0) != shadow_cpu);

    auto write_words = [](std::uint64_t at, const g::BufferWords& w) {
        std::memcpy(reinterpret_cast<void*>(at), w.data(), sizeof(w));
    };
    auto encode_res_level = [](const g::Buffer& b) {
        g::BufferWords w = g::encode(b);
        w[3] |= (1u << 24);  // GFX10 RESOURCE_LEVEL = 1
        return w;
    };

    // Slot 0: GFX10 RESOURCE_LEVEL = 1 structured V# in title memory.
    g::Buffer s0{};
    s0.address = block_va + 0x1000;
    s0.stride = 16;
    s0.num_records = 8;
    s0.oob_select = g::OobSelect::structured_with_offset;
    write_words(shadow_cpu + 0 * inc, encode_res_level(s0));

    // Slot 1: Scalar typed V# (R32_FLOAT = 22, DST_SEL = (X, 0, 0, 0), RESOURCE_LEVEL = 1) in title memory.
    g::Buffer s1{};
    s1.address = block_va + 0x2000;
    s1.num_records = 16;
    s1.format = 22;
    s1.swizzle = {g::select_x, g::select_zero, g::select_zero, g::select_zero};
    s1.oob_select = g::OobSelect::raw;
    write_words(shadow_cpu + 1 * inc, encode_res_level(s1));

    // Slot 2: Committed private allocation never passed to add_title_memory (HeapAlloc/VirtualAlloc2-style VA).
    g::Buffer s2{};
    s2.address = untracked_va;
    s2.stride = 32;
    s2.num_records = 4;
    s2.oob_select = g::OobSelect::structured_with_offset;
    write_words(shadow_cpu + 2 * inc, encode_res_level(s2));

    // Slot 3: > 32 MiB and <= 64 MiB committed private allocation (untracked, RESOURCE_LEVEL = 1).
    g::Buffer s3{};
    s3.address = big_va;
    s3.num_records = std::uint32_t(kBigBytes);
    s3.oob_select = g::OobSelect::raw;
    write_words(shadow_cpu + 3 * inc, encode_res_level(s3));

    // Slot 4: Uncommitted MEM_RESERVE address with V#-like words on mirrored heap (must remain untouched, not zeroed).
    g::Buffer s4{};
    s4.address = reserved_va;
    s4.num_records = 64;
    s4.oob_select = g::OobSelect::raw;
    const g::BufferWords reserve_words = g::encode(s4);
    write_words(shadow_cpu + 4 * inc, reserve_words);

    // Slot 5: Oversize (> 64 MiB kTitleWindowMax) committed V# with RESOURCE_LEVEL = 1 (must be zeroed/blocked safely).
    g::Buffer s5{};
    s5.address = oversize_va;
    s5.num_records = std::uint32_t(kOversizeBytes);
    s5.oob_select = g::OobSelect::raw;
    write_words(shadow_cpu + 5 * inc, encode_res_level(s5));

    // Slot 6: Stack/heap pointer + bogus >1 GiB span exceeding committed region (must remain untouched, not zeroed).
    g::Buffer s6{};
    s6.address = untracked_va + 64u;
    s6.num_records = 0x5072BA19u;
    s6.oob_select = g::OobSelect::raw;
    const g::BufferWords span_exceeds_words = encode_res_level(s6);
    write_words(shadow_cpu + 6 * inc, span_exceeds_words);

    void* split_buf = VirtualAlloc(nullptr, 16384u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    EXPECT(split_buf != nullptr);
    DWORD old_split_prot = 0;
    EXPECT(VirtualProtect(static_cast<std::uint8_t*>(split_buf) + 4096u, 4096u, PAGE_READONLY, &old_split_prot));
    const std::uint64_t split_va = reinterpret_cast<std::uintptr_t>(split_buf);

    // Slot 7: GFX10 CACHE_SWIZZLE = 1, hint bits (word3 bits 19-20/25-26), and non-0xFAC untyped swizzle (X,Y,Z,1).
    g::Buffer s7{};
    s7.address = block_va + 0x3000;
    s7.stride = 16;
    s7.num_records = 8;
    s7.swizzle = {g::select_x, g::select_y, g::select_z, g::select_one};
    s7.oob_select = g::OobSelect::structured_with_offset;
    g::BufferWords s7_words = encode_res_level(s7);
    s7_words[1] |= (1u << 30);      // CACHE_SWIZZLE = 1
    s7_words[3] |= 0x06080000u;     // ELEMENT_SIZE + LLC_NOALLOC/MTYPE hint bits
    write_words(shadow_cpu + 7 * inc, s7_words);

    // Slot 8: Multi-region committed private buffer (split by VirtualProtect into 4 KiB + 4 KiB + 8 KiB regions).
    g::Buffer s8{};
    s8.address = split_va;
    s8.num_records = 12288u;        // exceeds the first 4 KiB region, fits in 16 KiB contiguous commit
    s8.oob_select = g::OobSelect::raw;
    write_words(shadow_cpu + 8 * inc, encode_res_level(s8));

    // Slot 9: Constant-only fmt=0 integer lookalike (DST_SEL = (1, 1, 0, 0) -> 0x9, must stay untouched).
    g::Buffer s9{};
    s9.address = untracked_va;
    s9.num_records = 16;
    s9.swizzle = {g::select_one, g::select_one, g::select_zero, g::select_zero};
    s9.oob_select = g::OobSelect::raw;
    const g::BufferWords const_int_words = g::encode(s9);
    write_words(shadow_cpu + 9 * inc, const_int_words);

    rt::d3d12::scan_direct_descriptor_heap(c.device, mirror_gpu);

    EXPECT(vsharp_base(real_slot_ptr(0)) < c.arena);
    EXPECT(vsharp_base(real_slot_ptr(1)) < c.arena);
    EXPECT(vsharp_base(real_slot_ptr(2)) < c.arena);
    EXPECT(vsharp_base(real_slot_ptr(3)) < c.arena);

    g::BufferWords after_reserve{};
    std::memcpy(after_reserve.data(), reinterpret_cast<const void*>(real_slot_ptr(4)), sizeof(after_reserve));
    EXPECT(after_reserve == reserve_words);

    g::BufferWords after_oversize{};
    std::memcpy(after_oversize.data(), reinterpret_cast<const void*>(real_slot_ptr(5)), sizeof(after_oversize));
    EXPECT((after_oversize[0] | after_oversize[1] | after_oversize[2] | after_oversize[3]) == 0);

    g::BufferWords after_span_exceeds{};
    std::memcpy(after_span_exceeds.data(), reinterpret_cast<const void*>(real_slot_ptr(6)), sizeof(after_span_exceeds));
    EXPECT(after_span_exceeds == span_exceeds_words);

    g::BufferWords after_s7{};
    std::memcpy(after_s7.data(), reinterpret_cast<const void*>(real_slot_ptr(7)), sizeof(after_s7));
    EXPECT(vsharp_base(real_slot_ptr(7)) < c.arena);
    EXPECT((after_s7[1] & (1u << 30)) != 0);
    EXPECT(after_s7[3] == s7_words[3]);

    EXPECT(vsharp_base(real_slot_ptr(8)) < c.arena);

    g::BufferWords after_s9{};
    std::memcpy(after_s9.data(), reinterpret_cast<const void*>(real_slot_ptr(9)), sizeof(after_s9));
    EXPECT(after_s9 == const_int_words);

    // Concurrent multi-queue shadow-refresh serialization: Thread B scanning right after Thread A dirties a mirrored
    // page must wait until the in-flight batch finishes translating instead of observing clean raw title VAs.
    {
        constexpr int kRaceIters = 16;
        std::atomic<int> written_iter{-1};
        std::atomic<int> verified_iter{-1};
        std::atomic<bool> race_failed{false};
        std::thread reader([&] {
            for (int iter = 0; iter < kRaceIters; ++iter) {
                while (written_iter.load(std::memory_order_acquire) < iter) {
                    if (race_failed.load(std::memory_order_relaxed)) return;
                }
                rt::d3d12::scan_direct_descriptor_heap(c.device, mirror_gpu);
                const UINT slot_idx = UINT(10 + iter);
                if (vsharp_base(real_slot_ptr(slot_idx)) >= c.arena) {
                    race_failed.store(true, std::memory_order_relaxed);
                    verified_iter.store(iter, std::memory_order_release);
                    return;
                }
                verified_iter.store(iter, std::memory_order_release);
            }
        });
        for (int iter = 0; iter < kRaceIters; ++iter) {
            g::Buffer dyn{};
            dyn.address = block_va + 0x4000 + std::uint64_t(iter & 3) * 0x1000u;
            dyn.stride = 16;
            dyn.num_records = 4;
            dyn.oob_select = g::OobSelect::structured_with_offset;
            write_words(shadow_cpu + std::uint64_t(10 + iter) * inc, encode_res_level(dyn));
            written_iter.store(iter, std::memory_order_release);
            rt::d3d12::scan_direct_descriptor_heap(c.device, mirror_gpu);
            while (verified_iter.load(std::memory_order_acquire) < iter) {
            }
            if (race_failed.load(std::memory_order_relaxed)) break;
        }
        reader.join();
        EXPECT(!race_failed.load(std::memory_order_relaxed));
    }

    // CopyDescriptors / CopyDescriptorsSimple into a mirrored SHADER_VISIBLE heap must sync custom sources and
    // sanitize destination V#s immediately (both from a custom CPU-only staging heap and from dirty mirrored pages).
    {
        rt::d3d12_xs::set_descriptor_heap_allocator(mirrored_heap_alloc, mirrored_heap_free);
        D3D12_DESCRIPTOR_HEAP_DESC stage_desc{};
        stage_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        stage_desc.NumDescriptors = 8;
        stage_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        Ref<ID3D12DescriptorHeap> cpu_stage;
        EXPECT(SUCCEEDED(c.device->CreateDescriptorHeap(&stage_desc, IID_PPV_ARGS(&cpu_stage.p))));
        rt::d3d12_xs::set_descriptor_heap_allocator(nullptr, nullptr);
        const std::uint64_t stage_cpu = reinterpret_cast<XboxHeapHandleFn>(slot(cpu_stage.p, 9))(cpu_stage.p);

        g::Buffer stage_valid{};
        stage_valid.address = block_va + 0x5000;
        stage_valid.stride = 16;
        stage_valid.num_records = 4;
        stage_valid.oob_select = g::OobSelect::structured_with_offset;
        write_words(stage_cpu + 0 * inc, encode_res_level(stage_valid));

        g::Buffer stage_oversize{};
        stage_oversize.address = oversize_va;
        stage_oversize.num_records = std::uint32_t(kOversizeBytes);
        stage_oversize.oob_select = g::OobSelect::raw;
        write_words(stage_cpu + 1 * inc, encode_res_level(stage_oversize));

        c.device->CopyDescriptorsSimple(2, D3D12_CPU_DESCRIPTOR_HANDLE{shadow_cpu + 30 * inc},
                                        D3D12_CPU_DESCRIPTOR_HANDLE{stage_cpu},
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        EXPECT(vsharp_base(real_slot_ptr(30)) < c.arena);
        g::BufferWords blocked_copied{};
        std::memcpy(blocked_copied.data(), reinterpret_cast<const void*>(real_slot_ptr(31)), sizeof(blocked_copied));
        EXPECT((blocked_copied[0] | blocked_copied[1] | blocked_copied[2] | blocked_copied[3]) == 0);

        // Dirty a shader-visible mirrored source slot via direct CPU store and CopyDescriptors from it before submit.
        g::Buffer dirty_src{};
        dirty_src.address = block_va + 0x6000;
        dirty_src.stride = 16;
        dirty_src.num_records = 4;
        dirty_src.oob_select = g::OobSelect::structured_with_offset;
        write_words(shadow_cpu + 32 * inc, encode_res_level(dirty_src));
        const D3D12_CPU_DESCRIPTOR_HANDLE dst_ranges[] = {{shadow_cpu + 33 * inc}};
        const D3D12_CPU_DESCRIPTOR_HANDLE src_ranges[] = {{shadow_cpu + 32 * inc}};
        const UINT range_sizes[] = {1};
        c.device->CopyDescriptors(1, dst_ranges, range_sizes, 1, src_ranges, range_sizes,
                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        EXPECT(vsharp_base(real_slot_ptr(33)) < c.arena);
    }

    aliases.remove_title_memory(split_va);
    aliases.remove_title_memory(reserved_va);
    aliases.remove_title_memory(oversize_va);
    aliases.remove_title_memory(big_va);
    aliases.remove_title_memory(untracked_va);
    aliases.remove_title_memory(block_va);
    VirtualFree(split_buf, 0, MEM_RELEASE);
    VirtualFree(reserved_only, 0, MEM_RELEASE);
    VirtualFree(oversize_buf, 0, MEM_RELEASE);
    VirtualFree(big_buf, 0, MEM_RELEASE);
    VirtualFree(untracked, 0, MEM_RELEASE);
    VirtualFree(block, 0, MEM_RELEASE);
    checks += 15;
    return 0;
}

}  // namespace

int main() {
    int checks = 0;
    if (check_slot133_com_diagnostics(checks)) return 1;
    vktest::Device d;
    const auto device_status = d.initialize();
    if (device_status == vktest::DeviceStatus::unavailable) {
        std::fprintf(stderr, "SKIP: no usable Vulkan 1.3 device\n");
        return 77;
    }
    EXPECT(device_status == vktest::DeviceStatus::ready);

    std::vector<std::uint8_t> fssm = {'F', 'S', 'S', 'M'};
    put32(fssm, 6000);
    for (std::uint32_t i = 0; i < 14; ++i) put32(fssm, 0xbf810000u + i);
    const auto container = shader_container(fssm);
    const testfiles::ScratchDir scratch("gabriela_title_va_test");
    const auto& library = scratch.path();
    EXPECT(testfiles::copy_file(vktest::shader_fixture_path(GABRIELA_TEST_CS_SPV), library / "cs_user_data.spv"));
    {
        std::ofstream index(library / "index.json", std::ios::binary);
        index << "{\"cs_user_data\": {\"stage\": \"cs\", \"fssm_sha256\": \"" << gabriela::sha256_hex(fssm)
              << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"local_size\": [64, 1, 1], "
                 "\"uses_code_base\": true, \"wave64\": false}}";
    }

    {
        rt::d3d12::VulkanDeviceInfo info{};
        info.get_instance_proc = d.instance_proc;
        info.instance = d.instance;
        info.physical = d.physical;
        info.device = d.device;
        info.queue = d.queue;
        info.queue_family = d.family;
        info.buffer_device_address = true;
        info.subgroup = d.subgroup;
        info.shader_dir = library.string();
        ID3D12Device* inner = nullptr;  // owned by the proxy, as in d3d12_compute_test
        EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&inner))));
        Ref<ID3D12Device> device;
        EXPECT(SUCCEEDED(rt::d3d12_xs::create_device_proxy(inner, __uuidof(ID3D12Device),
                                                           reinterpret_cast<void**>(&device.p))));
        rt::d3d12::set_device_outer(inner, device.p);

        // [0] two constants (s4, s5), [1] a root UAV (s6:s7), [2] a one-descriptor table (s8): the console compute
        // layout cs_user_data.comp reads.
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, 0};
        D3D12_ROOT_PARAMETER params[3] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 2};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[1].Descriptor = {0, 0};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = {1, &range};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
        root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        root_desc.Desc_1_0 = {3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        const auto root_blob = serialize(root_desc);
        EXPECT(!root_blob.empty());
        Ref<ID3D12RootSignature> root;
        EXPECT(SUCCEEDED(device->CreateRootSignature(0, root_blob.data(), root_blob.size(), IID_PPV_ARGS(&root.p))));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = root.p;
        pso_desc.CS = {container.data(), container.size()};
        const IID pso_iid = __uuidof(ID3D12PipelineState);
        Ref<ID3D12PipelineState> pso;
        EXPECT(SUCCEEDED(reinterpret_cast<XboxComputePipelineFn>(slot(device.p, 62))(
            device.p, &pso_desc, 0, 0, &pso_iid, reinterpret_cast<void**>(&pso.p))));

        const D3D12_COMMAND_QUEUE_DESC queue_desc{};
        Ref<ID3D12CommandQueue> queue;
        Ref<ID3D12Fence> fence;
        EXPECT(SUCCEEDED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue.p))));
        EXPECT(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.p))));

        Context c;
        c.inner = inner;
        c.device = device.p;
        c.root = root.p;
        c.pso = pso.p;
        c.queue = queue.p;
        c.fence = fence.p;
        c.arena = rt::d3d12::device_arena_size(device.p);
        EXPECT(c.arena > 0);
        if (check_kind(c, "read-write", PAGE_READWRITE, checks)) return 1;
        if (check_kind(c, "write-combined", PAGE_READWRITE | PAGE_WRITECOMBINE, checks)) return 1;
        if (check_title_memory(c, checks)) return 1;
        if (check_direct_heap_and_va_guards(c, checks)) return 1;
        if (check_mirrored_descriptor_heap_va_guards(c, checks)) return 1;
    }
    if (g_mirrored_heap_backing) {
        VirtualFree(g_mirrored_heap_backing, 0, MEM_RELEASE);
        g_mirrored_heap_backing = nullptr;
    }
    for (void* extra : g_extra_heap_backings) VirtualFree(extra, 0, MEM_RELEASE);
    g_extra_heap_backings.clear();
    if (d.validation_errors()) {
        std::fprintf(stderr, "%u validation errors\n", d.validation_errors());
        return 1;
    }
    std::printf("title-placed buffers: a translated shader reached both page kinds through a root view and a buffer "
                "V#; %d descriptor-level negative controls held\n",
                checks);
    return 0;
}
