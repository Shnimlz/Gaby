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

    struct ProgressCursor {
        std::uint32_t submit_seq = 0;
        std::uint16_t list_index = 0;
        std::uint16_t list_count = 0;
        std::uint32_t cmd_index = 0;
        std::uint32_t cmd_count = 0;
    };

    struct Entry {
        std::uint32_t seq = 0;
        const char* op = "";
        std::array<char, 96> shader{};
        std::uint64_t pipeline = 0;
        std::uint32_t a = 0;
        std::uint32_t b = 0;
        std::uint32_t c = 0;
        std::uint32_t d = 0;
        std::uint32_t user_data_count = 0;
        std::array<std::uint32_t, 32> user_data{};
        std::uint32_t submit_seq = 0;
        std::uint16_t list_index = 0;
        std::uint16_t list_count = 0;
        std::uint32_t cmd_index = 0;
        std::uint32_t cmd_count = 0;
    };

    struct FaultAddressRecord {
        VkDeviceFaultAddressTypeEXT type{};
        std::uint64_t address = 0;
        std::uint64_t precision = 0;
    };
    using FaultEntryHook = void (*)(void* context, const char* kind, const Entry& entry,
                                    const FaultAddressRecord* fault_addrs, std::size_t fault_addr_count);
    using FaultAddressHook = void (*)(void* context, const FaultAddressRecord* fault_addrs,
                                      std::size_t fault_addr_count);

    void set_fault_entry_hook(void* context, FaultEntryHook hook) {
        std::lock_guard lock(mutex_);
        fault_hook_context_ = context;
        fault_hook_ = hook;
    }

    void set_fault_address_hook(void* context, FaultAddressHook hook) {
        std::lock_guard lock(mutex_);
        fault_addr_hook_context_ = context;
        fault_addr_hook_ = hook;
    }

    std::uint32_t allocate_submit_seq() noexcept {
        std::uint32_t s = next_submit_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (s == 0) s = next_submit_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
        return s;
    }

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
        : device_(device), fn_(fn), device_fault_enabled_(enable_device_fault && fn.get_device_fault_info),
          entries_(kRingSize) {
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
                           std::uint32_t a = 0, std::uint32_t b = 0, std::uint32_t c = 0, std::uint32_t d = 0,
                           const std::uint32_t* ud = nullptr, std::uint32_t ud_count = 0,
                           const ProgressCursor* cursor = nullptr) {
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
            const std::uint32_t n = ud ? std::min<std::uint32_t>(ud_count, std::uint32_t(entry.user_data.size())) : 0u;
            entry.user_data_count = n;
            if (n) std::memcpy(entry.user_data.data(), ud, n * sizeof(std::uint32_t));
            if (cursor) {
                entry.submit_seq = cursor->submit_seq;
                entry.list_index = cursor->list_index;
                entry.list_count = cursor->list_count;
                entry.cmd_index = cursor->cmd_index;
                entry.cmd_count = cursor->cmd_count;
            } else {
                entry.submit_seq = 0;
                entry.list_index = 0;
                entry.list_count = 0;
                entry.cmd_index = 0;
                entry.cmd_count = 0;
            }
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

    struct ListBreadcrumb {
        std::uint32_t submit_seq = 0;
        std::uint16_t list_index = 0;
        std::uint16_t list_count = 0;
        std::uint32_t started_ops = 0;
        std::uint32_t finished_ops = 0;
        std::uint32_t last_finished_cmd = 0;
        std::uint32_t first_inflight_cmd = UINT32_MAX;
        std::uint32_t cmd_count = 0;
        bool has_inflight = false;
    };

    void summarize_breadcrumbs(const volatile std::uint32_t* words, std::uint32_t target_submit_seq,
                               std::vector<ListBreadcrumb>& out) const {
        out.clear();
        if (!words || !target_submit_seq) return;
        std::lock_guard lock(mutex_);
        std::atomic_thread_fence(std::memory_order_acquire);
        for (std::size_t i = 0; i < kRingSize; ++i) {
            const Entry& e = entries_[i];
            if (!e.seq || e.submit_seq != target_submit_seq) continue;
            auto it = std::find_if(out.begin(), out.end(), [&](const ListBreadcrumb& b) {
                return b.list_index == e.list_index;
            });
            if (it == out.end()) {
                out.push_back({target_submit_seq, e.list_index, e.list_count, 0, 0, 0, UINT32_MAX, e.cmd_count, false});
                it = std::prev(out.end());
            }
            it->cmd_count = std::max(it->cmd_count, e.cmd_count);
            const std::uint32_t started = words[i * 2];
            const std::uint32_t finished = words[i * 2 + 1];
            if (started == e.seq) {
                ++it->started_ops;
                if (finished == e.seq) {
                    ++it->finished_ops;
                    it->last_finished_cmd = std::max(it->last_finished_cmd, e.cmd_index + 1u);
                } else {
                    it->has_inflight = true;
                    it->first_inflight_cmd = std::min(it->first_inflight_cmd, e.cmd_index);
                }
            }
        }
        std::sort(out.begin(), out.end(), [](const ListBreadcrumb& a, const ListBreadcrumb& b) {
            return a.list_index < b.list_index;
        });
    }

    void dispatch_fault_address_hook(const FaultAddressRecord* fault_addrs, std::size_t fault_addr_count) const {
        FaultAddressHook addr_hook = nullptr;
        void* addr_ctx = nullptr;
        {
            std::lock_guard lock(mutex_);
            addr_hook = fault_addr_hook_;
            addr_ctx = fault_addr_hook_context_;
        }
        if (addr_hook && fault_addrs && fault_addr_count) addr_hook(addr_ctx, fault_addrs, fault_addr_count);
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
        std::vector<FaultAddressRecord> fault_addrs;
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
                    fault_addrs.reserve(addr_n);
                    for (std::uint32_t i = 0; i < addr_n; ++i) {
                        fault_addrs.push_back(
                            {addrs[i].addressType, addrs[i].reportedAddress, addrs[i].addressPrecision});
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
        dispatch_fault_address_hook(fault_addrs.empty() ? nullptr : fault_addrs.data(), fault_addrs.size());
        FaultEntryHook fault_hook = nullptr;
        void* fault_ctx = nullptr;
        {
            std::lock_guard lock(mutex_);
            fault_hook = fault_hook_;
            fault_ctx = fault_hook_context_;
        }
        if (markers_enabled_ && mapped_) {
            const volatile std::uint32_t* words = mapped_words();
            std::vector<Entry> in_flight;
            std::optional<Entry> last_finished;
            std::vector<Entry> recent;
            diagnose_words(words, in_flight, last_finished, recent);
            const std::uint32_t target_submit =
                !in_flight.empty() && in_flight.front().submit_seq ? in_flight.front().submit_seq
                : (last_finished && last_finished->submit_seq)   ? last_finished->submit_seq
                : (!recent.empty() ? recent.back().submit_seq : 0u);
            print_list_breadcrumbs(words, target_submit);
            if (last_finished) {
                std::fprintf(stderr,
                             "[rt] device-fault: last completed op #%u (%s) shader=\"%s\" pipeline=0x%llx "
                             "args=(%u,%u,%u,%u) submit=#%u list=%u/%u cmd=%u/%u\n",
                             last_finished->seq, last_finished->op, last_finished->shader.data(),
                             static_cast<unsigned long long>(last_finished->pipeline),
                             last_finished->a, last_finished->b, last_finished->c, last_finished->d,
                             last_finished->submit_seq, unsigned(last_finished->list_index),
                             unsigned(last_finished->list_count), last_finished->cmd_index,
                             last_finished->cmd_count);
                print_user_data(*last_finished);
                if (fault_hook) {
                    fault_hook(fault_ctx, "last_completed", *last_finished,
                               fault_addrs.empty() ? nullptr : fault_addrs.data(), fault_addrs.size());
                }
            } else {
                std::fprintf(stderr, "[rt] device-fault: last completed op: none\n");
            }
            std::fprintf(stderr, "[rt] device-fault: in-flight ops count=%zu (started && !finished)\n",
                         in_flight.size());
            for (const Entry& e : in_flight) {
                std::fprintf(stderr,
                             "[rt] device-fault: in-flight op #%u (%s) shader=\"%s\" pipeline=0x%llx "
                             "args=(%u,%u,%u,%u) submit=#%u list=%u/%u cmd=%u/%u\n",
                             e.seq, e.op, e.shader.data(), static_cast<unsigned long long>(e.pipeline),
                             e.a, e.b, e.c, e.d, e.submit_seq, unsigned(e.list_index),
                             unsigned(e.list_count), e.cmd_index, e.cmd_count);
                print_user_data(e);
                if (fault_hook) {
                    fault_hook(fault_ctx, "in_flight", e,
                               fault_addrs.empty() ? nullptr : fault_addrs.data(), fault_addrs.size());
                }
            }
            if (in_flight.empty() && !recent.empty()) {
                std::fprintf(stderr, "[rt] device-fault: recent recorded ops (%zu):\n", recent.size());
                for (const Entry& e : recent) {
                    const std::size_t idx = e.seq % kRingSize;
                    std::fprintf(stderr,
                                 "[rt] device-fault: recent op #%u (%s) shader=\"%s\" started=%u finished=%u "
                                 "args=(%u,%u,%u,%u) submit=#%u list=%u/%u cmd=%u/%u\n",
                                 e.seq, e.op, e.shader.data(), words[idx * 2], words[idx * 2 + 1],
                                 e.a, e.b, e.c, e.d, e.submit_seq, unsigned(e.list_index),
                                 unsigned(e.list_count), e.cmd_index, e.cmd_count);
                }
            }
        }
        std::fflush(stderr);
    }

private:
    void print_list_breadcrumbs(const volatile std::uint32_t* words, std::uint32_t submit_seq) const {
        if (!submit_seq) return;
        std::vector<ListBreadcrumb> crumbs;
        summarize_breadcrumbs(words, submit_seq, crumbs);
        if (crumbs.empty()) return;
        std::fprintf(stderr, "[rt] device-fault: breadcrumbs submit=#%u (%u list(s)):",
                     submit_seq, unsigned(crumbs.front().list_count));
        for (const ListBreadcrumb& b : crumbs) {
            if (b.has_inflight) {
                std::fprintf(stderr, " list[%u]=done(%u)/%u(inflight@%u)",
                             unsigned(b.list_index), b.last_finished_cmd, b.cmd_count, b.first_inflight_cmd);
            } else {
                std::fprintf(stderr, " list[%u]=done(%u)/%u",
                             unsigned(b.list_index), b.last_finished_cmd, b.cmd_count);
            }
        }
        std::fprintf(stderr, "\n");
    }

    static bool seq_after(std::uint32_t a, std::uint32_t b) noexcept {
        return a != b && static_cast<std::int32_t>(a - b) > 0;
    }

    static void print_user_data(const Entry& e) {
        bool any = false;
        const std::uint32_t n = std::min<std::uint32_t>(e.user_data_count, std::uint32_t(e.user_data.size()));
        for (std::uint32_t i = 0; i < n; ++i) {
            if (!e.user_data[i]) continue;
            if (!any) {
                std::fprintf(stderr, "[rt] device-fault:   user_data nonzero:");
                any = true;
            }
            std::fprintf(stderr, " s%u=0x%08x", i, e.user_data[i]);
        }
        if (any) std::fprintf(stderr, "\n");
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
    std::vector<Entry> entries_;
    std::uint32_t next_seq_ = 0;
    std::atomic<std::uint32_t> next_submit_seq_{0};
    void* fault_hook_context_ = nullptr;
    FaultEntryHook fault_hook_ = nullptr;
    void* fault_addr_hook_context_ = nullptr;
    FaultAddressHook fault_addr_hook_ = nullptr;
    std::atomic<bool> reported_{false};
};

}  // namespace gabriela
