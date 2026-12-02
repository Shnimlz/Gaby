#pragma once

// Suballocates optimal-tiled, non-sparse, non-dedicated VkImages into shared 8/16 MiB VkDeviceMemory pages so
// streamed textures avoid one vkAllocateMemory call per image. Each slot returns only inside ~PooledTitleImage()
// after DeferredDeletionQueue retires and destroys the owning VkImage.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace gabriela {

/// A single shared VkDeviceMemory block divided into fixed-stride slots for compatible image allocations.
struct TitleImagePage {
    VkDevice device{};
    VkDeviceMemory memory{};
    PFN_vkFreeMemory free_memory{};
    std::uint32_t type = 0;
    std::uint32_t capacity = 0;
    std::uint32_t allocated = 0;
    std::mutex mutex;
    std::vector<std::uint32_t> returned;

    ~TitleImagePage() {
        if (memory && free_memory) free_memory(device, memory, nullptr);
    }

    bool take(std::uint32_t& slot) {
        std::lock_guard lock(mutex);
        if (!returned.empty()) {
            slot = returned.back();
            returned.pop_back();
        } else if (allocated < capacity) {
            slot = allocated++;
        } else {
            return false;
        }
        return true;
    }

    void release(std::uint32_t slot) {
        std::lock_guard lock(mutex);
        returned.push_back(slot);
    }
};

/// Lifetime guard uniting a pooled VkImage with its slot reservation; destroys the image before returning the slot.
struct PooledTitleImage {
    PooledTitleImage() = default;
    PooledTitleImage(const PooledTitleImage&) = delete;
    PooledTitleImage& operator=(const PooledTitleImage&) = delete;

    std::shared_ptr<TitleImagePage> page;
    std::uint32_t slot = 0;
    VkImage image{};
    PFN_vkDestroyImage destroy_image{};

    ~PooledTitleImage() {
        if (image && page && destroy_image) destroy_image(page->device, image, nullptr);
        if (page) page->release(slot);
    }
};

/// Segregated size-class suballocator backed by weak page references; idle pages free when their last image retires.
class TitleImagePool {
public:
    /// Binds `image` (which must not require dedicated allocation) into a pooled page slot, or returns null on fallback.
    template<class Allocate>
    std::unique_ptr<PooledTitleImage> bind(VkDevice device, VkImage image, const VkMemoryRequirements& req,
                                           PFN_vkBindImageMemory bind_image, PFN_vkDestroyImage destroy_image,
                                           PFN_vkFreeMemory free_memory, Allocate allocate) {
        constexpr VkDeviceSize largest_slot = VkDeviceSize{8} << 20;
        const VkDeviceSize needed = (std::max)(req.size, req.alignment);
        if (!needed || needed > largest_slot || !req.memoryTypeBits) return {};
        // Eight size classes per power of two keep padding below one eighth (besides required alignment).
        const VkDeviceSize quantum = (std::max)(req.alignment, (std::max)(VkDeviceSize{1}, std::bit_floor(needed) / 8));
        const VkDeviceSize stride = (needed + quantum - 1) & ~(quantum - 1);
        const VkDeviceSize max_page =
            stride > (VkDeviceSize{2} << 20) ? (VkDeviceSize{16} << 20) : (VkDeviceSize{8} << 20);
        if (!stride || stride > max_page) return {};
        const VkDeviceSize max_bytes = (std::min)(max_page, 256 * stride);
        const auto capacity = static_cast<std::uint32_t>(max_bytes / stride);
        if (!capacity) return {};
        const VkDeviceSize page_size = stride * capacity;
        auto allocation = std::make_unique<PooledTitleImage>();
        std::lock_guard lock(mutex_);
        auto& pages = classes_[stride];
        std::erase_if(pages, [](const auto& page) { return page.expired(); });
        for (const auto& weak : pages) {
            auto page = weak.lock();
            if (page && (req.memoryTypeBits & (1u << page->type)) && page->take(allocation->slot)) {
                allocation->page = std::move(page);
                break;
            }
        }
        if (!allocation->page) {
            auto page = std::make_shared<TitleImagePage>();
            page->device = device;
            page->free_memory = free_memory;
            page->capacity = capacity;
            page->returned.reserve(page->capacity);
            page->memory = allocate(page_size, page->type);
            if (!page->memory) return {};
            pages.push_back(page);
            page->take(allocation->slot);
            allocation->page = std::move(page);
        }
        if (bind_image(device, image, allocation->page->memory, stride * allocation->slot) != VK_SUCCESS) return {};
        allocation->destroy_image = destroy_image;
        allocation->image = image;
        return allocation;
    }

private:
    std::mutex mutex_;
    std::map<VkDeviceSize, std::vector<std::weak_ptr<TitleImagePage>>> classes_;
};

}  // namespace gabriela
