// Unit tests for TitleImagePool (runtime/src/vulkan_title_image_pool.h). CPU-only, no Vulkan instance:
// synthetic device callbacks exercise alignment, type separation, retirement-before-reuse, 8/16 MiB caps, and
// fallback on bind failure or > 8 MiB allocations.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "../src/vulkan_title_image_pool.h"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {
unsigned allocated, freed, destroyed, next_type;
bool fail_alloc, fail_bind;
VkDeviceSize last_offset, last_alloc_size;

VKAPI_ATTR VkResult VKAPI_CALL bind_image(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize offset) {
    last_offset = offset;
    return fail_bind ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroy_image(VkDevice, VkImage, const VkAllocationCallbacks*) { ++destroyed; }
VKAPI_ATTR void VKAPI_CALL free_memory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) { ++freed; }

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::fprintf(stderr, "failed at line %d: %s\n", __LINE__, #cond); \
            return 1; \
        } \
    } while (false)
}  // namespace

int main() {
    gabriela::TitleImagePool pool;
    VkMemoryRequirements req{800, 2048, 1};
    unsigned next_image = 0;
    const auto make = [&] {
        const auto image = reinterpret_cast<VkImage>(static_cast<std::uintptr_t>(++next_image));
        return pool.bind(VK_NULL_HANDLE, image, req, bind_image, destroy_image, free_memory,
                         [](VkDeviceSize size, std::uint32_t& type) {
                             last_alloc_size = size;
                             type = next_type;
                             return fail_alloc
                                        ? VkDeviceMemory{}
                                        : reinterpret_cast<VkDeviceMemory>(static_cast<std::uintptr_t>(++allocated));
                         });
    };

    auto a = make();
    CHECK(a && last_offset == 0);
    auto b = make();
    CHECK(b && last_offset == 2048 && allocated == 1 && b->page == a->page);

    // Simulate retiring `a` before draining deferred deletion: slot stays reserved until `retired.reset()`.
    auto retired = std::move(a);
    auto c = make();
    CHECK(c && last_offset == 4096 && destroyed == 0);
    retired.reset();
    CHECK(destroyed == 1 && freed == 0);

    // Failed vkBindImageMemory must not destroy the caller's VkImage and must return slot 0 cleanly.
    fail_bind = true;
    CHECK(!make() && last_offset == 0 && destroyed == 1);
    fail_bind = false;
    a = make();
    CHECK(a && last_offset == 0 && allocated == 1);

    // Incompatible memoryTypeBits opens a separate page with matching type.
    req.memoryTypeBits = 2;
    next_type = 1;
    auto other = make();
    CHECK(other && other->page != a->page && allocated == 2);
    b.reset();
    c.reset();
    a.reset();
    other.reset();
    CHECK(freed == 2 && destroyed == 5);

    // 2 MiB images pack 4 per 8 MiB page.
    req.size = VkDeviceSize{2} << 20;
    std::vector<std::unique_ptr<gabriela::PooledTitleImage>> live;
    for (int i = 0; i < 5; ++i) live.push_back(make());
    CHECK(live.front() && live.back() && allocated == 4 && last_offset == 0);
    CHECK(live[0]->page == live[3]->page && live[4]->page != live[3]->page);
    live.clear();
    CHECK(freed == 4 && destroyed == 10);

    fail_alloc = true;
    CHECK(!make() && allocated == 4 && freed == 4);
    fail_alloc = false;

    // > 2 MiB .. 8 MiB classes cap page_size at 16 MiB (no VRAM bloat) and pack tightly.
    req = {VkDeviceSize{5632} << 10, 65536, 2};
    for (int i = 0; i < 3; ++i) live.push_back(make());
    CHECK(live[0] && live[1] && live[2] && live[0]->page == live[1]->page && live[2]->page != live[1]->page);
    CHECK(last_alloc_size <= (VkDeviceSize{16} << 20) && allocated == 6);
    live.clear();
    CHECK(freed == 6);

    req = {VkDeviceSize{8} << 20, 65536, 2};
    for (int i = 0; i < 3; ++i) live.push_back(make());
    CHECK(live[0] && live[1] && live[2] && live[0]->page == live[1]->page && live[2]->page != live[1]->page);
    CHECK(last_alloc_size == (VkDeviceSize{16} << 20) && allocated == 8);
    live.clear();
    CHECK(freed == 8);

    // > 8 MiB exceeds largest_slot and falls back to dedicated allocation.
    req.size = (VkDeviceSize{8} << 20) + 1;
    CHECK(!make() && allocated == 8);

    // Size-class padding stays aligned to req.alignment and bounded by 1/8th.
    req = {701440, 512, 2};
    a = make();
    b = make();
    CHECK(a && b && a->page == b->page && last_offset % req.alignment == 0);
    CHECK(last_offset >= req.size && last_offset <= req.size + req.size / 8);
    a.reset();
    b.reset();
    CHECK(freed == 9);
    std::puts("title image pool alignment, type separation, retirement, reuse, 8MiB/16MiB cap and fallback OK");
}
