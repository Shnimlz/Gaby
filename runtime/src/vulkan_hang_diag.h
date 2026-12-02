#pragma once

// GPU hang and device-fault diagnostics for Vulkan submissions:
//  - VK_EXT_device_fault (vkGetDeviceFaultInfoEXT): queried once on VK_ERROR_DEVICE_LOST, printing the driver's fault
//    description and address/vendor records (zero runtime overhead during normal execution).
//  - VK_AMD_buffer_marker (GABRIELA_DEVICE_MARKERS=1): writes per-op TOP_OF_PIPE / BOTTOM_OF_PIPE sequence dwords into
//    a persistently mapped host-coherent ring buffer around dispatches and draws so any hung command still in-flight
//    on the GPU (started_seq == seq && finished_seq != seq) is identified with its shader name, pipeline, and counts.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <vector>

namespace gabriela {

class HangDiagnostics {
public:
    static constexpr std::size_t kRingSize = 4096;
    static constexpr VkDeviceSize kBufferBytes = kRingSize * 2 * sizeof(std::uint32_t);

    struct Entry {
        std::uint32_t seq = 0;
        const char* op = "";
        std::array<char, 96> shader{};
        std::uint64_t pipeline = 0;
        std::uint32_t a = 0;
        std::uint32_t b = 0;
        std::uint32_t c = 0;
        std::uint32_t d = 0;
    };

    struct Functions {
        PFN_vkCreateBuffer create_buffer = nullptr;
        PFN_vkDestroyBuffer destroy_buffer = nullptr;
        PFN_vkGetBufferMemoryRequirements get_buffer_memory_requirements = nullptr;
        PFN_vkAllocateMemory allocate_memory = nullptr;
        PFN_vkFreeMemory free_memory = nullptr;
        PFN_vkBindBufferMemory bind_buffer_memory = nullptr;
        PFN_vkMapMemory map_memory = nullptr;
        PFN_vkUnmapMemory unmap_memory = nullptr;
        PFN_vkCmdWriteBufferMarkerAMD write_buffer_marker = nullptr;
        PFN_vkGetDeviceFaultInfoEXT get_device_fault_info = nullptr;
    };

    HangDiagnostics(VkDevice device, Functions fn, const VkPhysicalDeviceMemoryProperties& memory,
                    bool enable_markers, bool enable_device_fault)
        : device_(device), fn_(fn), device_fault_enabled_(enable_device_fault && fn.get_device_fault_info) {
        if (!enable_markers || !device_ || !fn_.write_buffer_marker || !fn_.create_buffer ||
            !fn_.destroy_buffer || !fn_.get_buffer_memory_requirements || !fn_.allocate_memory || !fn_.free_memory ||
            !fn_.bind_buffer_memory || !fn_.map_memory) {
            return;
        }
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = kBufferBytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (fn_.create_buffer(device_, &info, nullptr, &buffer_) != VK_SUCCESS) return;
        VkMemoryRequirements req{};
        fn_.get_buffer_memory_requirements(device_, buffer_, &req);
        constexpr VkMemoryPropertyFlags want =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        std::uint32_t type = memory.memoryTypeCount;
        for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if (!(req.memoryTypeBits & (1u << i))) continue;
            if ((memory.memoryTypes[i].propertyFlags & want) == want) {
                type = i;
                break;
            }
        }
        if (type == memory.memoryTypeCount) {
            destroy_buffer_and_memory();
            return;
        }
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = type;
        if (fn_.allocate_memory(device_, &alloc, nullptr, &memory_) != VK_SUCCESS ||
            fn_.bind_buffer_memory(device_, buffer_, memory_, 0) != VK_SUCCESS ||
            fn_.map_memory(device_, memory_, 0, kBufferBytes, 0, &mapped_) != VK_SUCCESS || !mapped_) {
            destroy_buffer_and_memory();
            return;
        }
        std::memset(mapped_, 0, kBufferBytes);
        markers_enabled_ = true;
    }

    HangDiagnostics(const HangDiagnostics&) = delete;
    HangDiagnostics& operator=(const HangDiagnostics&) = delete;

    ~HangDiagnostics() { destroy_buffer_and_memory(); }

    bool markers_enabled() const noexcept { return markers_enabled_; }
    bool device_fault_enabled() const noexcept { return device_fault_enabled_; }
    const volatile std::uint32_t* mapped_words() const noexcept {
        return static_cast<const volatile std::uint32_t*>(mapped_);
    }

    // Allocates the next non-zero sequence number, stores its metadata in the ring, and (when a live command buffer
    // and buffer marker are present) writes the TOP_OF_PIPE started marker.
    std::uint32_t begin_op(VkCommandBuffer cb, const char* op, const char* shader, std::uint64_t pipeline,
                           std::uint32_t a = 0, std::uint32_t b = 0, std::uint32_t c = 0, std::uint32_t d = 0) {
        if (!markers_enabled_ && !allow_host_only_recording_) return 0;
        std::uint32_t seq = 0;
        {
            std::lock_guard lock(mutex_);
            seq = ++next_seq_;
            if (seq == 0) seq = ++next_seq_;
            Entry& entry = entries_[seq % kRingSize];
            entry.seq = seq;
            entry.op = op ? op : "";
            entry.pipeline = pipeline;
            entry.a = a;
            entry.b = b;
            entry.c = c;
            entry.d = d;
            copy_shader(entry.shader, shader);
        }
        if (markers_enabled_ && cb) {
            const VkDeviceSize offset = VkDeviceSize((seq % kRingSize) * 2) * sizeof(std::uint32_t);
            fn_.write_buffer_marker(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, buffer_, offset, seq);
        }
        return seq;
    }

    void end_op(VkCommandBuffer cb, std::uint32_t seq) const {
        if (!seq || !markers_enabled_ || !cb) return;
        const VkDeviceSize offset = VkDeviceSize((seq % kRingSize) * 2 + 1) * sizeof(std::uint32_t);
        fn_.write_buffer_marker(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, buffer_, offset, seq);
    }

    // Enables ring recording without a Vulkan device buffer (used by unit tests verifying ring-matching logic).
    void enable_host_only_for_test() { allow_host_only_recording_ = true; }

    void diagnose_words(const volatile std::uint32_t* words, std::vector<Entry>& in_flight,
                        std::optional<Entry>& last_finished, std::vector<Entry>& recent) const {
        in_flight.clear();
        last_finished.reset();
        recent.clear();
        if (!words) return;
        std::lock_guard lock(mutex_);
        std::atomic_thread_fence(std::memory_order_acquire);
        for (std::size_t i = 0; i < kRingSize; ++i) {
            const Entry& e = entries_[i];
            if (!e.seq) continue;
            const std::uint32_t started = words[i * 2];
            const std::uint32_t finished = words[i * 2 + 1];
            if (finished == e.seq && (!last_finished || seq_after(e.seq, last_finished->seq)))
                last_finished = e;
            if (started == e.seq && finished != e.seq)
                in_flight.push_back(e);
            recent.push_back(e);
        }
        const auto by_seq = [](const Entry& x, const Entry& y) { return seq_after(y.seq, x.seq); };
        std::sort(in_flight.begin(), in_flight.end(), by_seq);
        std::sort(recent.begin(), recent.end(), by_seq);
        if (recent.size() > 16) recent.erase(recent.begin(), recent.end() - 16);
    }

    // Queried once on the first VK_ERROR_DEVICE_LOST observed on this VulkanContext.
    void report() {
        if (reported_.exchange(true, std::memory_order_acq_rel)) return;
        std::fprintf(stderr, "[rt] device-fault: VK_ERROR_DEVICE_LOST observed (fault_ext=%d markers=%d)\n",
                     int(device_fault_enabled_), int(markers_enabled_));
        if (device_fault_enabled_ && fn_.get_device_fault_info && device_) {
            VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
            const VkResult probe = fn_.get_device_fault_info(device_, &counts, nullptr);
            if (probe == VK_SUCCESS || probe == VK_INCOMPLETE || counts.addressInfoCount || counts.vendorInfoCount) {
                std::vector<VkDeviceFaultAddressInfoEXT> addrs(counts.addressInfoCount);
                std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
                counts.vendorBinarySize = 0;
                VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
                info.pAddressInfos = addrs.empty() ? nullptr : addrs.data();
                info.pVendorInfos = vendors.empty() ? nullptr : vendors.data();
                const VkResult res = fn_.get_device_fault_info(device_, &counts, &info);
                if (res == VK_SUCCESS || res == VK_INCOMPLETE) {
                    info.description[VK_MAX_DESCRIPTION_SIZE - 1] = '\0';
                    std::fprintf(stderr,
                                 "[rt] device-fault: VK_EXT_device_fault res=%d desc=\"%s\" addrs=%u vendors=%u\n",
                                 int(res), info.description, counts.addressInfoCount, counts.vendorInfoCount);
                    const std::uint32_t addr_n =
                        std::min<std::uint32_t>(counts.addressInfoCount, std::uint32_t(addrs.size()));
                    for (std::uint32_t i = 0; i < addr_n; ++i) {
                        std::fprintf(stderr,
                                     "[rt] device-fault: addr[%u] type=%u va=0x%016llx precision=%llu\n", i,
                                     unsigned(addrs[i].addressType),
                                     static_cast<unsigned long long>(addrs[i].reportedAddress),
                                     static_cast<unsigned long long>(addrs[i].addressPrecision));
                    }
                    const std::uint32_t vendor_n =
                        std::min<std::uint32_t>(counts.vendorInfoCount, std::uint32_t(vendors.size()));
                    for (std::uint32_t i = 0; i < vendor_n; ++i) {
                        vendors[i].description[VK_MAX_DESCRIPTION_SIZE - 1] = '\0';
                        std::fprintf(stderr,
                                     "[rt] device-fault: vendor[%u] desc=\"%s\" code=0x%016llx data=0x%016llx\n", i,
                                     vendors[i].description,
                                     static_cast<unsigned long long>(vendors[i].vendorFaultCode),
                                     static_cast<unsigned long long>(vendors[i].vendorFaultData));
                    }
                }
            }
        }
        if (markers_enabled_ && mapped_) {
            const volatile std::uint32_t* words = mapped_words();
            std::vector<Entry> in_flight;
            std::optional<Entry> last_finished;
            std::vector<Entry> recent;
            diagnose_words(words, in_flight, last_finished, recent);
            if (last_finished) {
                std::fprintf(stderr,
                             "[rt] device-fault: last completed op #%u (%s) shader=\"%s\" pipeline=0x%llx "
                             "args=(%u,%u,%u,%u)\n",
                             last_finished->seq, last_finished->op, last_finished->shader.data(),
                             static_cast<unsigned long long>(last_finished->pipeline),
                             last_finished->a, last_finished->b, last_finished->c, last_finished->d);
            } else {
                std::fprintf(stderr, "[rt] device-fault: last completed op: none\n");
            }
            std::fprintf(stderr, "[rt] device-fault: in-flight ops count=%zu (started && !finished)\n",
                         in_flight.size());
            for (const Entry& e : in_flight) {
                std::fprintf(stderr,
                             "[rt] device-fault: in-flight op #%u (%s) shader=\"%s\" pipeline=0x%llx "
                             "args=(%u,%u,%u,%u)\n",
                             e.seq, e.op, e.shader.data(), static_cast<unsigned long long>(e.pipeline),
                             e.a, e.b, e.c, e.d);
            }
            if (in_flight.empty() && !recent.empty()) {
                std::fprintf(stderr, "[rt] device-fault: recent recorded ops (%zu):\n", recent.size());
                for (const Entry& e : recent) {
                    const std::size_t idx = e.seq % kRingSize;
                    std::fprintf(stderr,
                                 "[rt] device-fault: recent op #%u (%s) shader=\"%s\" started=%u finished=%u "
                                 "args=(%u,%u,%u,%u)\n",
                                 e.seq, e.op, e.shader.data(), words[idx * 2], words[idx * 2 + 1],
                                 e.a, e.b, e.c, e.d);
                }
            }
        }
        std::fflush(stderr);
    }

private:
    static bool seq_after(std::uint32_t a, std::uint32_t b) noexcept {
        return a != b && static_cast<std::int32_t>(a - b) > 0;
    }

    static void copy_shader(std::array<char, 96>& out, const char* src) noexcept {
        if (!src || !*src) {
            out[0] = '\0';
            return;
        }
        const std::size_t n = std::min(out.size() - 1, std::strlen(src));
        std::memcpy(out.data(), src, n);
        out[n] = '\0';
    }

    void destroy_buffer_and_memory() noexcept {
        if (mapped_ && memory_ && fn_.unmap_memory) fn_.unmap_memory(device_, memory_);
        mapped_ = nullptr;
        if (buffer_ && fn_.destroy_buffer) fn_.destroy_buffer(device_, buffer_, nullptr);
        buffer_ = VK_NULL_HANDLE;
        if (memory_ && fn_.free_memory) fn_.free_memory(device_, memory_, nullptr);
        memory_ = VK_NULL_HANDLE;
        markers_enabled_ = false;
    }

    VkDevice device_ = VK_NULL_HANDLE;
    Functions fn_{};
    bool device_fault_enabled_ = false;
    bool markers_enabled_ = false;
    bool allow_host_only_recording_ = false;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VkDeviceMemory memory_ = VK_NULL_HANDLE;
    void* mapped_ = nullptr;
    mutable std::mutex mutex_;
    std::array<Entry, kRingSize> entries_{};
    std::uint32_t next_seq_ = 0;
    std::atomic<bool> reported_{false};
};

}  // namespace gabriela
