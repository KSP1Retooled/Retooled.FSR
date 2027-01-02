#pragma once

// Linux compatibility header force-included only when building the MIT-licensed FidelityFX SDK 2.4.0
// FSR 3.1.6 Vulkan provider (amd_fidelityfx_upscaler_vk.so). Supplies the MSVC CRT helpers referenced
// by AMD's SDK sources and resolves the 6 instance-level Vulkan entry points from libvulkan.so.1 via
// dlopen/dlsym so the resulting .so has no DT_NEEDED dependency on libvulkan.so.1.

#if !defined(_WIN32)

#include <alloca.h>
#include <cmath>
#include <codecvt>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <dlfcn.h>
#include <locale>

#if defined(__clang__) || defined(__GNUC__)
#define __declspec(x) __attribute__((visibility("default")))
#endif

#ifndef _TRUNCATE
#define _TRUNCATE static_cast<size_t>(-1)
#endif

#ifndef FFX_UNUSED
#define FFX_UNUSED(x) ((void)(x))
#endif

#ifndef UNREFERENCED_PARAMETER
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#endif

#ifndef _countof
template <typename T, size_t N>
constexpr size_t ffx_linux_countof(const T (&)[N]) noexcept
{
    return N;
}
#define _countof(arr) ffx_linux_countof(arr)
#endif

inline int strcpy_s(char* dest, size_t destSize, const char* src)
{
    if (!dest || destSize == 0)
        return -1;
    if (!src)
    {
        dest[0] = '\0';
        return -1;
    }
    size_t len = std::strlen(src);
    if (len >= destSize)
        len = destSize - 1;
    std::memcpy(dest, src, len);
    dest[len] = '\0';
    return 0;
}

template <size_t N>
inline int strcpy_s(char (&dest)[N], const char* src)
{
    return strcpy_s(dest, N, src);
}

inline int strncpy_s(char* dest, size_t destSize, const char* src, size_t count)
{
    if (!dest || destSize == 0)
        return -1;
    if (!src)
    {
        dest[0] = '\0';
        return -1;
    }
    size_t maxCopy = destSize - 1;
    if (count != _TRUNCATE && count < maxCopy)
        maxCopy = count;
    size_t len = 0;
    while (len < maxCopy && src[len] != '\0')
    {
        dest[len] = src[len];
        ++len;
    }
    dest[len] = '\0';
    return 0;
}

template <size_t N>
inline int strncpy_s(char (&dest)[N], const char* src, size_t count)
{
    return strncpy_s(dest, N, src, count);
}

inline int wcscpy_s(wchar_t* dest, size_t destSize, const wchar_t* src)
{
    if (!dest || destSize == 0)
        return -1;
    if (!src)
    {
        dest[0] = L'\0';
        return -1;
    }
    size_t len = std::wcslen(src);
    if (len >= destSize)
        len = destSize - 1;
    std::wmemcpy(dest, src, len);
    dest[len] = L'\0';
    return 0;
}

template <size_t N>
inline int wcscpy_s(wchar_t (&dest)[N], const wchar_t* src)
{
    return wcscpy_s(dest, N, src);
}

inline int wcstombs_s(size_t* converted, char* dest, size_t destSize, const wchar_t* src, size_t maxCount)
{
    if (converted)
        *converted = 0;
    if (!dest || destSize == 0)
        return -1;
    if (!src)
    {
        dest[0] = '\0';
        return -1;
    }
    size_t limit = destSize - 1;
    if (maxCount != _TRUNCATE && maxCount < limit)
        limit = maxCount;
    size_t out = 0;
    for (size_t i = 0; src[i] != L'\0' && out < limit; ++i)
    {
        wchar_t wc = src[i];
        dest[out++] = (wc >= 0 && wc < 128) ? static_cast<char>(wc) : '?';
    }
    dest[out] = '\0';
    if (converted)
        *converted = out + 1;
    return 0;
}

inline int sprintf_s(char* buffer, size_t sizeOfBuffer, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    int result = std::vsnprintf(buffer, sizeOfBuffer, format, args);
    va_end(args);
    return result;
}

template <size_t N>
inline int sprintf_s(char (&buffer)[N], const char* format, ...)
{
    va_list args;
    va_start(args, format);
    int result = std::vsnprintf(buffer, N, format, args);
    va_end(args);
    return result;
}

inline int swprintf_s(wchar_t* buffer, size_t sizeOfBuffer, const wchar_t* format, ...)
{
    va_list args;
    va_start(args, format);
    int result = std::vswprintf(buffer, sizeOfBuffer, format, args);
    va_end(args);
    return result;
}

inline void OutputDebugStringW(const wchar_t*) {}

// Provide hidden dynamic loaders for the instance-level Vulkan symbols that ffx_vk.cpp calls directly,
// so amd_fidelityfx_upscaler_vk.so never needs DT_NEEDED libvulkan.so.1.
#if defined(VK_NO_PROTOTYPES)
#include <vulkan/vulkan.h>

namespace ffx_linux_vk
{
    inline void* Loader()
    {
        static void* handle = []() -> void* {
            if (void* existing = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_NOLOAD))
                return existing;
            return dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
        }();
        return handle;
    }

    template <typename Fn>
    inline Fn Resolve(const char* name)
    {
        void* loader = Loader();
        return loader ? reinterpret_cast<Fn>(dlsym(loader, name)) : nullptr;
    }
}

static inline PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char* pName)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
    return fn ? fn(device, pName) : nullptr;
}

static inline VkResult vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice, const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* pProperties)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
    return fn ? fn(physicalDevice, pLayerName, pPropertyCount, pProperties) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties* pProperties)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties");
    if (fn)
        fn(physicalDevice, pProperties);
}

static inline void vkGetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2* pProperties)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetPhysicalDeviceProperties2>("vkGetPhysicalDeviceProperties2");
    if (fn)
        fn(physicalDevice, pProperties);
}

static inline void vkGetPhysicalDeviceFeatures2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2* pFeatures)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetPhysicalDeviceFeatures2>("vkGetPhysicalDeviceFeatures2");
    if (fn)
        fn(physicalDevice, pFeatures);
}

static inline void vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties* pMemoryProperties)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties");
    if (fn)
        fn(physicalDevice, pMemoryProperties);
}

static inline VkResult vkCreateBuffer(
    VkDevice device, const VkBufferCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkBuffer* pBuffer)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateBuffer>("vkCreateBuffer");
    return fn ? fn(device, pCreateInfo, pAllocator, pBuffer) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkGetBufferMemoryRequirements(
    VkDevice device, VkBuffer buffer, VkMemoryRequirements* pMemoryRequirements)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements");
    if (fn)
        fn(device, buffer, pMemoryRequirements);
}

static inline void vkDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyBuffer>("vkDestroyBuffer");
    if (fn)
        fn(device, buffer, pAllocator);
}

static inline VkResult vkCreateImage(
    VkDevice device, const VkImageCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkImage* pImage)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkCreateImage>("vkCreateImage");
    return fn ? fn(device, pCreateInfo, pAllocator, pImage) : VK_ERROR_INITIALIZATION_FAILED;
}

static inline void vkGetImageMemoryRequirements(
    VkDevice device, VkImage image, VkMemoryRequirements* pMemoryRequirements)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements");
    if (fn)
        fn(device, image, pMemoryRequirements);
}

static inline void vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* pAllocator)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkDestroyImage>("vkDestroyImage");
    if (fn)
        fn(device, image, pAllocator);
}

static inline VkResult vkAllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo* pAllocateInfo, const VkAllocationCallbacks* pAllocator, VkDeviceMemory* pMemory)
{
    static auto fn = ffx_linux_vk::Resolve<PFN_vkAllocateMemory>("vkAllocateMemory");
    return fn ? fn(device, pAllocateInfo, pAllocator, pMemory) : VK_ERROR_INITIALIZATION_FAILED;
}
#endif

#endif
