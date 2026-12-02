#pragma once

// Tracks live and recently unbound Vulkan object GPU virtual address bindings via
// VK_EXT_device_address_binding_report so VK_ERROR_DEVICE_LOST reports identify which buffer,
// image, or memory object holds—or recently held—a faulting VA.
//
// Enabled by default when VK_EXT_debug_utils and VK_EXT_device_address_binding_report are both
// supported; set GABRIELA_ADDRESS_BINDINGS=0 to disable.

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace gabriela::address_binding {

struct Entry {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    VkObjectType type = VK_OBJECT_TYPE_UNKNOWN;
    std::uint64_t handle = 0;
    bool internal = false;        // VK_DEVICE_ADDRESS_BINDING_INTERNAL_OBJECT_BIT_EXT
    double bound_at = 0.0;        // seconds since tracking started
    double unbound_at = 0.0;      // seconds since tracking started; 0 while live
};

/// Maintains live GPU address bindings and a bounded history of recent unbinds.
class Record {
public:
    static constexpr std::size_t kKeptUnbound = 16384;

    void record(Entry e, bool bind, double now) {
        std::lock_guard lock(mutex_);
        if (bind) {
            e.bound_at = now;
            e.unbound_at = 0.0;
            live_.emplace(e.base, e);
            ++binds_;
            return;
        }
        ++unbinds_;
        auto [first, last] = live_.equal_range(e.base);
        for (auto it = first; it != last; ++it) {
            if (it->second.handle != e.handle || it->second.size != e.size) continue;
            e = it->second;
            live_.erase(it);
            break;
        }
        e.unbound_at = now;
        unbound_.push_back(e);
        if (unbound_.size() > kKeptUnbound) unbound_.pop_front();
    }

    std::string report(std::uint64_t address, std::uint64_t precision) const {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return "binding history busy (lock held during fault)\n";
        std::string out;
        char line[192];
        std::snprintf(line, sizeof(line),
                      "0x%" PRIx64 " (precision 0x%" PRIx64 "): %" PRIu64 " binds, %" PRIu64 " unbinds, %zu live\n",
                      address, precision, binds_, unbinds_, live_.size());
        out += line;
        const std::uint64_t align = precision > 1 ? precision : 1;
        const std::uint64_t lo = (align & (align - 1)) == 0 ? (address & ~(align - 1)) : (address - (address % align));
        const std::uint64_t hi = (UINT64_MAX - lo < align) ? UINT64_MAX : (lo + align);
        const auto end_of = [](const Entry& e) {
            return (e.size > UINT64_MAX - e.base) ? UINT64_MAX : (e.base + e.size);
        };
        const auto overlaps = [&](const Entry& e) {
            return e.size > 0 && e.base < hi && end_of(e) > lo;
        };
        const auto inside = [&](const Entry& e) {
            return e.size > 0 && address >= e.base && (address - e.base) < e.size;
        };
        int containing = 0;
        const Entry* below = nullptr;
        const Entry* above = nullptr;
        for (const auto& [base, e] : live_) {
            if (overlaps(e)) {
                if (containing++ < 16) {
                    out += describe(inside(e) ? "live, containing" : "live, on the page", e, address);
                }
                continue;
            }
            const std::uint64_t end = end_of(e);
            if (end <= lo && (!below || end > end_of(*below))) below = &e;
            if (base >= hi && (!above || base < above->base)) above = &e;
        }
        if (below) out += describe("live, nearest below", *below, address);
        if (above) out += describe("live, nearest above", *above, address);
        int held = 0;
        for (auto it = unbound_.rbegin(); it != unbound_.rend() && held < 16; ++it) {
            if (!overlaps(*it)) continue;
            out += describe(inside(*it) ? "unbound, held it" : "unbound, held the page", *it, address);
            ++held;
        }
        if (!containing && !held) out += "  nothing live or recently unbound there\n";
        return out;
    }

private:
    static const char* type_name(VkObjectType t) noexcept {
        switch (t) {
        case VK_OBJECT_TYPE_BUFFER: return "buffer";
        case VK_OBJECT_TYPE_IMAGE: return "image";
        case VK_OBJECT_TYPE_DEVICE_MEMORY: return "memory";
        case VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR: return "acceleration structure";
        case VK_OBJECT_TYPE_COMMAND_BUFFER: return "command buffer";
        case VK_OBJECT_TYPE_PIPELINE: return "pipeline";
        case VK_OBJECT_TYPE_QUERY_POOL: return "query pool";
        case VK_OBJECT_TYPE_DESCRIPTOR_POOL: return "descriptor pool";
        default: return "object";
        }
    }

    static std::string describe(const char* what, const Entry& e, std::uint64_t address) {
        const std::uint64_t end = (e.size > UINT64_MAX - e.base) ? UINT64_MAX : (e.base + e.size);
        const char* relation = "before";
        std::uint64_t distance = 0;
        if (address >= e.base && address < end) {
            relation = "into";
            distance = address - e.base;
        } else if (address >= end) {
            relation = "past the end of";
            distance = address - end;
        } else {
            relation = "before";
            distance = e.base - address;
        }
        char unbound_buf[48]{};
        if (e.unbound_at > 0.0) std::snprintf(unbound_buf, sizeof(unbound_buf), ", unbound at %.2f s", e.unbound_at);
        char line[320];
        std::snprintf(line, sizeof(line),
                      "  %s: %s%s 0x%" PRIx64 "..0x%" PRIx64 " (%" PRIu64 " KiB) handle=0x%" PRIx64
                      " bound=%.2fs%s (0x%" PRIx64 " %s it)\n",
                      what, type_name(e.type), e.internal ? " (driver-internal)" : "", e.base, end, e.size >> 10,
                      e.handle, e.bound_at, unbound_buf, distance, relation);
        return line;
    }

    mutable std::mutex mutex_;
    std::multimap<std::uint64_t, Entry> live_;
    std::deque<Entry> unbound_;
    std::uint64_t binds_ = 0;
    std::uint64_t unbinds_ = 0;
};

struct State {
    std::mutex install;
    Record record;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    VkPhysicalDeviceAddressBindingReportFeaturesEXT feature{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT};
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    VkInstance messenger_instance = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT destroy_messenger = nullptr;
    std::atomic<bool> on{false};
};

inline State& state() {
    static State s;
    return s;
}

inline bool requested() {
#ifdef _WIN32
    char value[8]{};
    std::size_t len = 0;
    if (getenv_s(&len, value, sizeof(value), "GABRIELA_ADDRESS_BINDINGS") == 0 && len > 1)
        return value[0] != '0' || value[1] != '\0';
#else
    const char* value = std::getenv("GABRIELA_ADDRESS_BINDINGS");
    if (value && *value) return value[0] != '0' || value[1] != '\0';
#endif
    return true;
}

inline VKAPI_ATTR VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT,
                                                 VkDebugUtilsMessageTypeFlagsEXT types,
                                                 const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (!(types & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) || !data) return VK_FALSE;
    const VkDeviceAddressBindingCallbackDataEXT* binding = nullptr;
    for (auto* p = static_cast<const VkBaseInStructure*>(data->pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT) {
            binding = reinterpret_cast<const VkDeviceAddressBindingCallbackDataEXT*>(p);
            break;
        }
    }
    if (!binding) return VK_FALSE;
    State& s = state();
    Entry e{};
    e.base = binding->baseAddress;
    e.size = binding->size;
    e.internal = (binding->flags & VK_DEVICE_ADDRESS_BINDING_INTERNAL_OBJECT_BIT_EXT) != 0;
    if (data->objectCount && data->pObjects) {
        e.type = data->pObjects[0].objectType;
        e.handle = data->pObjects[0].objectHandle;
    }
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - s.start).count();
    s.record.record(e, binding->bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT, now);
    return VK_FALSE;
}

inline void install_messenger(VkInstance instance, PFN_vkGetInstanceProcAddr get) {
    if (!requested() || !instance || !get) return;
    const auto create =
        reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(get(instance, "vkCreateDebugUtilsMessengerEXT"));
    if (!create) return;
    VkDebugUtilsMessengerCreateInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT;
    info.pfnUserCallback = &on_message;
    State& s = state();
    std::lock_guard lock(s.install);
    if (s.messenger) return;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    if (create(instance, &info, nullptr, &messenger) == VK_SUCCESS) {
        s.messenger = messenger;
        s.messenger_instance = instance;
        s.destroy_messenger =
            reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(get(instance, "vkDestroyDebugUtilsMessengerEXT"));
    }
}

inline bool enable_device(VkInstance instance, VkPhysicalDevice physical, PFN_vkGetPhysicalDeviceFeatures2 query,
                          std::span<const VkExtensionProperties> advertised, std::vector<const char*>& extensions,
                          VkDeviceCreateInfo& device) {
    if (!requested() || !query) return false;
    State& s = state();
    {
        std::lock_guard lock(s.install);
        if (!s.messenger || s.messenger_instance != instance) return false;
    }
    const bool has = std::any_of(advertised.begin(), advertised.end(), [](const auto& e) {
        return std::strcmp(e.extensionName, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME) == 0;
    });
    if (!has) return false;
    s.feature = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &s.feature};
    query(physical, &features);
    if (!s.feature.reportAddressBinding) return false;
    extensions.push_back(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
    s.feature.pNext = const_cast<void*>(device.pNext);
    device.pNext = &s.feature;
    s.on.store(true, std::memory_order_release);
    return true;
}

inline void uninstall_messenger(VkInstance instance) {
    State& s = state();
    std::lock_guard lock(s.install);
    if (!s.messenger || s.messenger_instance != instance) return;
    if (s.destroy_messenger) s.destroy_messenger(instance, s.messenger, nullptr);
    s.messenger = VK_NULL_HANDLE;
    s.messenger_instance = VK_NULL_HANDLE;
    s.destroy_messenger = nullptr;
    s.on.store(false, std::memory_order_release);
}

inline void describe(std::uint64_t address, std::uint64_t precision) {
    State& s = state();
    if (!s.on.load(std::memory_order_acquire)) return;
    const std::string text = s.record.report(address, precision);
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t end = text.find('\n', at);
        const std::size_t len = (end == std::string::npos ? text.size() : end) - at;
        std::fprintf(stderr, "[rt] address-binding: %.*s\n", int(len), text.c_str() + at);
        if (end == std::string::npos) break;
        at = end + 1;
    }
}

}  // namespace gabriela::address_binding
