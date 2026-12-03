/*
    SPDX-FileCopyrightText: 2026 KDE Contributors

    SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#include "vulkanutils_p.h"
#include "rendernodecontext_p.h"
#include <logging_vulkan.h>

#include <QScopeGuard>

#include <algorithm>
#include <cstring>
#include <vector>

extern "C" {
#include <drm_fourcc.h>
#include <sys/stat.h>
#include <sys/types.h>
#if defined(__linux__)
#include <sys/sysmacros.h>
#endif
}

#ifdef HAVE_VULKAN
#include <vulkan/vulkan.h>
#endif

namespace
{
#ifdef HAVE_VULKAN
bool hasExtension(const std::vector<VkExtensionProperties> &extensions, const char *name)
{
    return std::any_of(extensions.begin(), extensions.end(), [name](const VkExtensionProperties &ext) {
        return std::strcmp(ext.extensionName, name) == 0;
    });
}

VkFormat drmFormatToVkFormat(uint32_t drmFormat)
{
    switch (drmFormat) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_ARGB2101010:
        return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case DRM_FORMAT_XBGR2101010:
    case DRM_FORMAT_ABGR2101010:
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

bool matchesRenderNode(VkPhysicalDevice physicalDevice, const std::vector<VkExtensionProperties> &extensions, dev_t targetRdev)
{
    if (!hasExtension(extensions, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
        return false;
    }

    VkPhysicalDeviceDrmPropertiesEXT drmProps{};
    drmProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;

    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &drmProps;

    vkGetPhysicalDeviceProperties2(physicalDevice, &props2);

    const int64_t targetMajor = static_cast<int64_t>(major(targetRdev));
    const int64_t targetMinor = static_cast<int64_t>(minor(targetRdev));

    if (drmProps.hasRender && drmProps.renderMajor == targetMajor && drmProps.renderMinor == targetMinor) {
        return true;
    }
    if (drmProps.hasPrimary && drmProps.primaryMajor == targetMajor && drmProps.primaryMinor == targetMinor) {
        return true;
    }

    return false;
}

#ifdef VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME
bool hasVideoEncodeQueue(VkPhysicalDevice physicalDevice)
{
    uint32_t queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount, nullptr);
    if (queueFamilyCount == 0) {
        return false;
    }

    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount, queueFamilies.data());

    return std::any_of(queueFamilies.begin(), queueFamilies.end(), [](const VkQueueFamilyProperties &props) {
        return (props.queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) != 0;
    });
}
#endif
#endif
} // namespace

VulkanUtils::VulkanUtils(VulkanUtils::Private)
{
    const auto renderContext = RenderNodeResolver::resolveForCurrentSession();
    if (!renderContext.hasRenderNode()) {
        qCWarning(PIPEWIREVULKAN_LOGGING) << "Vulkan: could not resolve the current session render node; Vulkan Video encoding will not be auto-selected";
        return;
    }

    probeDevice(renderContext.renderNode);
}

VulkanUtils::~VulkanUtils() = default;

void VulkanUtils::probeDevice(const QByteArray &renderNode)
{
#ifndef HAVE_VULKAN
    Q_UNUSED(renderNode);
    qCDebug(PIPEWIREVULKAN_LOGGING) << "Vulkan: built without Vulkan headers; Vulkan Video probing disabled";
#else
    struct stat nodeStat {};
    if (stat(renderNode.constData(), &nodeStat) != 0) {
        qCWarning(PIPEWIREVULKAN_LOGGING) << "Vulkan: failed to stat render node" << renderNode;
        return;
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "KPipeWire";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "KPipeWire";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    if (VkResult res = vkCreateInstance(&createInfo, nullptr, &instance); res != VK_SUCCESS) {
        qCWarning(PIPEWIREVULKAN_LOGGING) << "Vulkan: failed to create VkInstance:" << res;
        return;
    }

    auto cleanup = qScopeGuard([&instance]() {
        if (instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
        }
    });

    uint32_t deviceCount = 0;
    if (vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr) != VK_SUCCESS || deviceCount == 0) {
        qCWarning(PIPEWIREVULKAN_LOGGING) << "Vulkan: no physical devices found";
        return;
    }

    std::vector<VkPhysicalDevice> devices(deviceCount);
    if (vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data()) != VK_SUCCESS) {
        qCWarning(PIPEWIREVULKAN_LOGGING) << "Vulkan: failed to enumerate physical devices";
        return;
    }

    VkPhysicalDevice matchedDevice = VK_NULL_HANDLE;
    int matchedIndex = -1;
    std::vector<VkExtensionProperties> matchedExtensions;

    for (uint32_t i = 0; i < deviceCount; ++i) {
        VkPhysicalDevice dev = devices[i];
        uint32_t extCount = 0;
        if (vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, nullptr) != VK_SUCCESS) {
            continue;
        }
        std::vector<VkExtensionProperties> extensions(extCount);
        if (vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, extensions.data()) != VK_SUCCESS) {
            continue;
        }

        if (matchesRenderNode(dev, extensions, nodeStat.st_rdev)) {
            matchedDevice = dev;
            matchedIndex = static_cast<int>(i);
            matchedExtensions = std::move(extensions);
            break;
        }
    }

    if (matchedDevice == VK_NULL_HANDLE) {
        qCWarning(PIPEWIREVULKAN_LOGGING) << "Vulkan: no physical device matches render node" << renderNode;
        return;
    }

    VkPhysicalDeviceProperties devProps{};
    vkGetPhysicalDeviceProperties(matchedDevice, &devProps);
    qCDebug(PIPEWIREVULKAN_LOGGING) << "Vulkan: matched physical device" << devProps.deviceName << "for render node" << renderNode;

    // Require DMA-BUF import extensions so FFmpeg can map DRM_PRIME frames zero-copy.
    if (!hasExtension(matchedExtensions, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)
        || !hasExtension(matchedExtensions, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)
        || !hasExtension(matchedExtensions, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME)) {
        qCWarning(PIPEWIREVULKAN_LOGGING) << "Vulkan: device" << devProps.deviceName << "lacks required DMA-BUF import extensions";
        return;
    }

#ifndef VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME
    qCDebug(PIPEWIREVULKAN_LOGGING) << "Vulkan: built against Vulkan headers without VK_KHR_video_encode_queue";
    return;
#else
    if (!hasExtension(matchedExtensions, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME)
        || !hasExtension(matchedExtensions, VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME)
        || !hasVideoEncodeQueue(matchedDevice)) {
        qCDebug(PIPEWIREVULKAN_LOGGING) << "Vulkan: device" << devProps.deviceName << "does not support Vulkan Video encoding";
        return;
    }

    auto getVideoCaps =
        reinterpret_cast<PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR"));
    if (!getVideoCaps) {
        qCWarning(PIPEWIREVULKAN_LOGGING) << "Vulkan: vkGetPhysicalDeviceVideoCapabilitiesKHR unavailable";
        return;
    }

    auto recordProfile = [this](Profile profile, const VkVideoCapabilitiesKHR &caps) {
        ProfileCapabilities info;
        info.supported = true;
        info.minSize = QSize(static_cast<int>(caps.minCodedExtent.width), static_cast<int>(caps.minCodedExtent.height));
        info.maxSize = QSize(static_cast<int>(caps.maxCodedExtent.width), static_cast<int>(caps.maxCodedExtent.height));
        m_profiles.insert(profile, info);
    };

#ifdef VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME
    if (hasExtension(matchedExtensions, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME)) {
        struct H264ProfileQuery {
            Profile profile;
            StdVideoH264ProfileIdc stdProfile;
            const char *name;
        };
        const H264ProfileQuery h264Profiles[] = {
            {Profile::H264Baseline, STD_VIDEO_H264_PROFILE_IDC_BASELINE, "H264 Baseline"},
            {Profile::H264Main, STD_VIDEO_H264_PROFILE_IDC_MAIN, "H264 Main"},
            {Profile::H264High, STD_VIDEO_H264_PROFILE_IDC_HIGH, "H264 High"},
        };

        for (const auto &query : h264Profiles) {
            VkVideoEncodeH264ProfileInfoKHR h264ProfileInfo{};
            h264ProfileInfo.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR;
            h264ProfileInfo.stdProfileIdc = query.stdProfile;

            VkVideoProfileInfoKHR profileInfo{};
            profileInfo.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
            profileInfo.pNext = &h264ProfileInfo;
            profileInfo.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
            profileInfo.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
            profileInfo.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
            profileInfo.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

            VkVideoEncodeH264CapabilitiesKHR h264Caps{};
            h264Caps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR;

            VkVideoEncodeCapabilitiesKHR encodeCaps{};
            encodeCaps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;
            encodeCaps.pNext = &h264Caps;

            VkVideoCapabilitiesKHR caps{};
            caps.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
            caps.pNext = &encodeCaps;

            if (getVideoCaps(matchedDevice, &profileInfo, &caps) == VK_SUCCESS) {
                qCDebug(PIPEWIREVULKAN_LOGGING) << "Vulkan:" << query.name << "supported, min" << caps.minCodedExtent.width << "x"
                                                << caps.minCodedExtent.height << "max" << caps.maxCodedExtent.width << "x" << caps.maxCodedExtent.height;
                recordProfile(query.profile, caps);
            }
        }
    }
#endif

#ifdef VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME
    if (hasExtension(matchedExtensions, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME)) {
        VkVideoEncodeH265ProfileInfoKHR h265ProfileInfo{};
        h265ProfileInfo.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR;
        h265ProfileInfo.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;

        VkVideoProfileInfoKHR profileInfo{};
        profileInfo.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
        profileInfo.pNext = &h265ProfileInfo;
        profileInfo.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        profileInfo.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
        profileInfo.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        profileInfo.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

        VkVideoEncodeH265CapabilitiesKHR h265Caps{};
        h265Caps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR;

        VkVideoEncodeCapabilitiesKHR encodeCaps{};
        encodeCaps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;
        encodeCaps.pNext = &h265Caps;

        VkVideoCapabilitiesKHR caps{};
        caps.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
        caps.pNext = &encodeCaps;

        if (getVideoCaps(matchedDevice, &profileInfo, &caps) == VK_SUCCESS) {
            qCDebug(PIPEWIREVULKAN_LOGGING) << "Vulkan: HEVC Main supported, min" << caps.minCodedExtent.width << "x" << caps.minCodedExtent.height << "max"
                                            << caps.maxCodedExtent.width << "x" << caps.maxCodedExtent.height;
            recordProfile(Profile::HEVCMain, caps);
        }
    }
#endif

#ifdef VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME
    if (hasExtension(matchedExtensions, VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME)) {
        VkVideoEncodeAV1ProfileInfoKHR av1ProfileInfo{};
        av1ProfileInfo.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR;
        av1ProfileInfo.stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;

        VkVideoProfileInfoKHR profileInfo{};
        profileInfo.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
        profileInfo.pNext = &av1ProfileInfo;
        profileInfo.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
        profileInfo.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
        profileInfo.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        profileInfo.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

        VkVideoEncodeAV1CapabilitiesKHR av1Caps{};
        av1Caps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR;

        VkVideoEncodeCapabilitiesKHR encodeCaps{};
        encodeCaps.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;
        encodeCaps.pNext = &av1Caps;

        VkVideoCapabilitiesKHR caps{};
        caps.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
        caps.pNext = &encodeCaps;

        if (getVideoCaps(matchedDevice, &profileInfo, &caps) == VK_SUCCESS) {
            qCDebug(PIPEWIREVULKAN_LOGGING) << "Vulkan: AV1 Main supported, min" << caps.minCodedExtent.width << "x" << caps.minCodedExtent.height << "max"
                                            << caps.maxCodedExtent.width << "x" << caps.maxCodedExtent.height;
            recordProfile(Profile::AV1Main, caps);
        }
    }
#endif

    if (m_profiles.isEmpty()) {
        qCDebug(PIPEWIREVULKAN_LOGGING) << "Vulkan: device" << devProps.deviceName << "has no supported video encode profiles";
        return;
    }

    m_devicePath = renderNode;
    m_deviceIndex = matchedIndex;

    // Cache supported DMA-BUF modifiers for common compositor formats so PipeWire
    // negotiation can pick zero-copy modifiers compatible with Vulkan sampling.
    const uint32_t drmFormats[] = {
        DRM_FORMAT_XRGB8888,
        DRM_FORMAT_ARGB8888,
        DRM_FORMAT_XBGR8888,
        DRM_FORMAT_ABGR8888,
        DRM_FORMAT_XRGB2101010,
        DRM_FORMAT_ARGB2101010,
        DRM_FORMAT_XBGR2101010,
        DRM_FORMAT_ABGR2101010,
    };

    for (uint32_t drmFormat : drmFormats) {
        const VkFormat vkFormat = drmFormatToVkFormat(drmFormat);
        if (vkFormat == VK_FORMAT_UNDEFINED) {
            continue;
        }

        VkDrmFormatModifierPropertiesListEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;

        VkFormatProperties2 formatProps{};
        formatProps.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        formatProps.pNext = &modList;

        vkGetPhysicalDeviceFormatProperties2(matchedDevice, vkFormat, &formatProps);
        if (modList.drmFormatModifierCount == 0) {
            continue;
        }

        std::vector<VkDrmFormatModifierPropertiesEXT> mods(modList.drmFormatModifierCount);
        modList.pDrmFormatModifierProperties = mods.data();
        vkGetPhysicalDeviceFormatProperties2(matchedDevice, vkFormat, &formatProps);

        QSet<uint64_t> supported;
        for (const auto &mod : mods) {
            if ((mod.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0) {
                supported.insert(mod.drmFormatModifier);
            }
        }
        if (!supported.isEmpty()) {
            m_supportedModifiers.insert(drmFormat, std::move(supported));
        }
    }

    qCInfo(PIPEWIREVULKAN_LOGGING) << "Vulkan Video encoding available on" << devProps.deviceName << "(" << renderNode << ")";
#endif
#endif
}

bool VulkanUtils::supportsProfile(Profile profile) const
{
    return m_profiles.value(profile).supported;
}

bool VulkanUtils::supportsAnyVideoEncode() const
{
    return !m_devicePath.isEmpty() && !m_profiles.isEmpty();
}

QByteArray VulkanUtils::devicePath() const
{
    return m_devicePath;
}

int VulkanUtils::deviceIndex() const
{
    return m_deviceIndex;
}

QSize VulkanUtils::minimumSize(Profile profile) const
{
    return m_profiles.value(profile).minSize;
}

QSize VulkanUtils::maximumSize(Profile profile) const
{
    return m_profiles.value(profile).maxSize;
}

bool VulkanUtils::supportsModifier(uint32_t format, uint64_t modifier) const
{
    const auto it = m_supportedModifiers.constFind(format);
    if (it != m_supportedModifiers.constEnd()) {
        return it->contains(modifier);
    }
    return modifier == DRM_FORMAT_MOD_LINEAR;
}

std::shared_ptr<VulkanUtils> VulkanUtils::instance()
{
    static std::shared_ptr<VulkanUtils> instance;
    static QByteArray cachedRenderNode;

    const auto currentRenderNode = RenderNodeResolver::resolveForCurrentSession().renderNode;
    if (!instance || cachedRenderNode != currentRenderNode) {
        instance = std::make_shared<VulkanUtils>(VulkanUtils::Private{});
        cachedRenderNode = currentRenderNode;
    }

    return instance;
}
