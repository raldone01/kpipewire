/*
    SPDX-FileCopyrightText: 2026 David Edmundson <davidedmundson@kde.org>
    SPDX-FileCopyrightText: 2026 KDE Contributors

    SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#include "vulkanvideoencoder_p.h"

#include <algorithm>
#include <cmath>
#include <format>
// >>> BEGIN WORKAROUND: ffmpeg-libplacebo-queue-flags
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>
// <<< END WORKAROUND: ffmpeg-libplacebo-queue-flags

#include <QSize>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/version.h>
#include <libavutil/hwcontext.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
// >>> BEGIN WORKAROUND: ffmpeg-libplacebo-queue-flags
#include <libavutil/version.h>
#ifdef HAVE_VULKAN
#include <libavutil/hwcontext_vulkan.h>
#endif
// <<< END WORKAROUND: ffmpeg-libplacebo-queue-flags
}

#include "logging_record.h"

#ifndef AV_PROFILE_H264_CONSTRAINED_BASELINE // ffmpeg before 8.0
#define AV_PROFILE_H264_CONSTRAINED_BASELINE FF_PROFILE_H264_CONSTRAINED_BASELINE
#define AV_PROFILE_H264_MAIN FF_PROFILE_H264_MAIN
#define AV_PROFILE_H264_HIGH FF_PROFILE_H264_HIGH
#endif

#ifndef AV_PROFILE_HEVC_MAIN // ffmpeg before 8.0
#define AV_PROFILE_HEVC_MAIN FF_PROFILE_HEVC_MAIN
#endif

#ifndef AV_PROFILE_AV1_MAIN // ffmpeg before 8.0
#define AV_PROFILE_AV1_MAIN FF_PROFILE_AV1_MAIN
#endif

using namespace std::string_literals;

VulkanVideoEncoder::VulkanVideoEncoder(PipeWireProduce *produce)
    : HardwareEncoder(produce)
{
}

VulkanVideoEncoder::~VulkanVideoEncoder()
{
    if (m_vulkanContext) {
        av_buffer_unref(&m_vulkanContext);
    }
}

bool VulkanVideoEncoder::hasConversionFilter()
{
    if (avfilter_get_by_name("libplacebo")) {
        return true;
    }

#if LIBAVFILTER_VERSION_MAJOR < 12
    // FFmpeg 7/8's scale_vulkan includes a built-in rgb2yuv Vulkan compute shader.
    // FFmpeg 9 (libavfilter >= 12) switched scale_vulkan to libswscale's graph API,
    // which rejects RGBx -> NV12 on Vulkan with ENOTSUP (-95) on the first frame.
    //
    // To test if a newer FFmpeg release restored scale_vulkan RGBx -> NV12 support
    // (so this guard can be narrowed to only skip broken versions), run:
    //   ffmpeg -hide_banner -init_hw_device vulkan=vk:0 -filter_hw_device vk -f lavfi -i testsrc=size=256x256:rate=30 -frames:v 1 -vf "format=bgr0,hwupload,scale_vulkan=format=nv12:out_range=full,hwdownload,format=nv12" -f null -
    return avfilter_get_by_name("scale_vulkan") != nullptr;
#else
    return false;
#endif
}

bool VulkanVideoEncoder::createVulkanContext()
{
    if (m_vulkanContext) {
        av_buffer_unref(&m_vulkanContext);
    }

    int err = av_hwdevice_ctx_create_derived(&m_vulkanContext, AV_HWDEVICE_TYPE_VULKAN, m_drmContext, 0);
    if (err >= 0) {
        return true;
    }

    // Deriving Vulkan from DRM matches by PCI ID, which can fail on paravirtualized
    // GPUs (e.g. Virtio-GPU Venus). Fall back to the physical device index already
    // matched via VK_EXT_physical_device_drm.
    const int deviceIndex = VulkanUtils::instance()->deviceIndex();
    if (deviceIndex >= 0) {
        const QByteArray indexStr = QByteArray::number(deviceIndex);
        err = av_hwdevice_ctx_create(&m_vulkanContext, AV_HWDEVICE_TYPE_VULKAN, indexStr.constData(), nullptr, 0);
        if (err >= 0) {
            return true;
        }
    }

    qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to create Vulkan hardware device context:" << av_err2str(err);
    return false;
}

// >>> BEGIN WORKAROUND: ffmpeg-libplacebo-queue-flags
// Remove once supported distros build FFmpeg 9+ against libplacebo >= API v365
// (where vf_libplacebo's copy_pl_queue() forwards AVVulkanDeviceContext::queue_flags
// instead of returning AVERROR(EINVAL) when VK_KHR_internally_synchronized_queues is enabled).
#if defined(HAVE_VULKAN) && defined(VK_KHR_internally_synchronized_queues) && LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 29, 100)
namespace {

struct CustomVulkanDeviceState {
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceFeatures2 features2{};
    VkPhysicalDeviceVulkan11Features features11{};
    VkPhysicalDeviceVulkan12Features features12{};
    VkPhysicalDeviceVulkan13Features features13{};
    std::vector<std::string> instExtStorage;
    std::vector<const char *> instExts;
    std::vector<std::string> devExtStorage;
    std::vector<const char *> devExts;

    ~CustomVulkanDeviceState()
    {
        if (device != VK_NULL_HANDLE) {
            vkDestroyDevice(device, nullptr);
        }
        if (instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
        }
    }
};

void freeCustomVulkanDevice(AVHWDeviceContext *ctx)
{
    delete static_cast<CustomVulkanDeviceState *>(ctx->user_opaque);
    ctx->user_opaque = nullptr;
}

} // namespace
#endif

bool VulkanVideoEncoder::recreateVulkanContextWithoutQueueFlags()
{
#if defined(HAVE_VULKAN) && defined(VK_KHR_internally_synchronized_queues) && LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 29, 100)
    if (!m_vulkanContext || !m_vulkanContext->data) {
        return false;
    }

    auto *srcDevCtx = reinterpret_cast<AVHWDeviceContext *>(m_vulkanContext->data);
    auto *srcHwctx = static_cast<AVVulkanDeviceContext *>(srcDevCtx->hwctx);
    if (!srcHwctx || srcHwctx->queue_flags == 0) {
        return false;
    }

    // FFmpeg 9+ enables VK_KHR_internally_synchronized_queues (setting queue_flags != 0)
    // when supported by the driver (e.g. NVIDIA 620+), but libavfilter's vf_libplacebo
    // built against libplacebo < API v365 rejects queue_flags != 0 with AVERROR(EINVAL).
    // Clone the Vulkan device without VK_KHR_internally_synchronized_queues so queue_flags == 0.
    VkPhysicalDeviceIDProperties srcIdProps{};
    srcIdProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 srcProps2{};
    srcProps2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    srcProps2.pNext = &srcIdProps;
    vkGetPhysicalDeviceProperties2(srcHwctx->phys_dev, &srcProps2);

    auto state = std::make_unique<CustomVulkanDeviceState>();

    for (int i = 0; i < srcHwctx->nb_enabled_inst_extensions; ++i) {
        if (srcHwctx->enabled_inst_extensions && srcHwctx->enabled_inst_extensions[i]) {
            state->instExtStorage.emplace_back(srcHwctx->enabled_inst_extensions[i]);
        }
    }
    state->instExts.reserve(state->instExtStorage.size());
    for (const auto &ext : state->instExtStorage) {
        state->instExts.push_back(ext.c_str());
    }

    for (int i = 0; i < srcHwctx->nb_enabled_dev_extensions; ++i) {
        if (!srcHwctx->enabled_dev_extensions || !srcHwctx->enabled_dev_extensions[i]) {
            continue;
        }
        if (std::strcmp(srcHwctx->enabled_dev_extensions[i], VK_KHR_INTERNALLY_SYNCHRONIZED_QUEUES_EXTENSION_NAME) == 0) {
            continue;
        }
        state->devExtStorage.emplace_back(srcHwctx->enabled_dev_extensions[i]);
    }
    state->devExts.reserve(state->devExtStorage.size());
    for (const auto &ext : state->devExtStorage) {
        state->devExts.push_back(ext.c_str());
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "KPipeWire";
    appInfo.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo instInfo{};
    instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instInfo.pApplicationInfo = &appInfo;
    instInfo.enabledExtensionCount = static_cast<uint32_t>(state->instExts.size());
    instInfo.ppEnabledExtensionNames = state->instExts.empty() ? nullptr : state->instExts.data();

    if (vkCreateInstance(&instInfo, nullptr, &state->instance) != VK_SUCCESS) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to create fallback VkInstance without queue_flags";
        return false;
    }

    uint32_t devCount = 0;
    if (vkEnumeratePhysicalDevices(state->instance, &devCount, nullptr) != VK_SUCCESS || devCount == 0) {
        return false;
    }
    std::vector<VkPhysicalDevice> physDevs(devCount);
    if (vkEnumeratePhysicalDevices(state->instance, &devCount, physDevs.data()) != VK_SUCCESS) {
        return false;
    }

    VkPhysicalDevice matchedPhysDev = VK_NULL_HANDLE;
    for (VkPhysicalDevice candidate : physDevs) {
        VkPhysicalDeviceIDProperties candId{};
        candId.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 candProps{};
        candProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        candProps.pNext = &candId;
        vkGetPhysicalDeviceProperties2(candidate, &candProps);
        if (std::memcmp(candId.deviceUUID, srcIdProps.deviceUUID, VK_UUID_SIZE) == 0) {
            matchedPhysDev = candidate;
            break;
        }
    }
    if (matchedPhysDev == VK_NULL_HANDLE) {
        const int idx = VulkanUtils::instance()->deviceIndex();
        if (idx >= 0 && static_cast<uint32_t>(idx) < devCount) {
            matchedPhysDev = physDevs[static_cast<size_t>(idx)];
        } else {
            return false;
        }
    }

    state->features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    state->features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    state->features12.pNext = &state->features13;
    state->features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    state->features11.pNext = &state->features12;
    state->features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    state->features2.pNext = &state->features11;
    vkGetPhysicalDeviceFeatures2(matchedPhysDev, &state->features2);

    std::map<uint32_t, uint32_t> qfCounts;
    for (int i = 0; i < srcHwctx->nb_qf; ++i) {
        if (srcHwctx->qf[i].idx < 0 || srcHwctx->qf[i].num <= 0) {
            continue;
        }
        const auto qIdx = static_cast<uint32_t>(srcHwctx->qf[i].idx);
        const auto qNum = static_cast<uint32_t>(srcHwctx->qf[i].num);
        qfCounts[qIdx] = std::max(qfCounts[qIdx], qNum);
    }
    if (qfCounts.empty()) {
        return false;
    }

    std::vector<std::vector<float>> queuePriorities;
    std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
    queuePriorities.reserve(qfCounts.size());
    queueCreateInfos.reserve(qfCounts.size());
    for (const auto &[qIdx, qNum] : qfCounts) {
        queuePriorities.emplace_back(qNum, 1.0f);
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.flags = 0;
        qci.queueFamilyIndex = qIdx;
        qci.queueCount = qNum;
        qci.pQueuePriorities = queuePriorities.back().data();
        queueCreateInfos.push_back(qci);
    }

    VkDeviceCreateInfo devInfo{};
    devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    devInfo.pNext = &state->features2;
    devInfo.queueCreateInfoCount = static_cast<uint32_t>(queueCreateInfos.size());
    devInfo.pQueueCreateInfos = queueCreateInfos.data();
    devInfo.enabledExtensionCount = static_cast<uint32_t>(state->devExts.size());
    devInfo.ppEnabledExtensionNames = state->devExts.empty() ? nullptr : state->devExts.data();

    if (vkCreateDevice(matchedPhysDev, &devInfo, nullptr, &state->device) != VK_SUCCESS) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to create fallback VkDevice without VK_KHR_internally_synchronized_queues";
        return false;
    }

    AVBufferRef *newCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
    if (!newCtx) {
        return false;
    }

    auto *dstDevCtx = reinterpret_cast<AVHWDeviceContext *>(newCtx->data);
    auto *dstHwctx = static_cast<AVVulkanDeviceContext *>(dstDevCtx->hwctx);
    dstHwctx->get_proc_addr = vkGetInstanceProcAddr;
    dstHwctx->inst = state->instance;
    dstHwctx->phys_dev = matchedPhysDev;
    dstHwctx->act_dev = state->device;
    dstHwctx->device_features = state->features2;
    dstHwctx->enabled_inst_extensions = state->instExts.empty() ? nullptr : state->instExts.data();
    dstHwctx->nb_enabled_inst_extensions = static_cast<int>(state->instExts.size());
    dstHwctx->enabled_dev_extensions = state->devExts.empty() ? nullptr : state->devExts.data();
    dstHwctx->nb_enabled_dev_extensions = static_cast<int>(state->devExts.size());
    dstHwctx->nb_qf = srcHwctx->nb_qf;
    for (int i = 0; i < srcHwctx->nb_qf; ++i) {
        dstHwctx->qf[i] = srcHwctx->qf[i];
    }
    dstHwctx->queue_flags = 0;

    dstDevCtx->user_opaque = state.release();
    dstDevCtx->free = freeCustomVulkanDevice;

    const int initErr = av_hwdevice_ctx_init(newCtx);
    if (initErr < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to initialize fallback Vulkan AVHWDeviceContext:" << av_err2str(initErr);
        av_buffer_unref(&newCtx);
        return false;
    }

    av_buffer_unref(&m_vulkanContext);
    m_vulkanContext = newCtx;
    qCInfo(PIPEWIRERECORD_LOGGING) << "Recreated Vulkan device context without VK_KHR_internally_synchronized_queues (queue_flags=0) for libplacebo compatibility";
    return true;
#else
    return false;
#endif
}
// <<< END WORKAROUND: ffmpeg-libplacebo-queue-flags

bool VulkanVideoEncoder::initialize(const QSize &size)
{
    if (const QByteArray avDebug = qgetenv("KPIPEWIRE_AV_DEBUG"); !avDebug.isEmpty()) {
        av_log_set_level(avDebug == "trace" ? AV_LOG_TRACE : AV_LOG_DEBUG);
    }

    if (!hasConversionFilter()) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "No usable Vulkan RGB-to-NV12 conversion filter (libplacebo) available for" << codecName();
        return false;
    }

    auto codec = avcodec_find_encoder_by_name(codecName());
    if (!codec) {
        qCWarning(PIPEWIRERECORD_LOGGING) << codecName() << "codec not found";
        return false;
    }

    const QByteArray devicePath = checkVulkan(vulkanProfile(), size);
    if (devicePath.isEmpty()) {
        return false;
    }

    // Create DRM device + frames context to import DMA-BUF frames as DRM_PRIME.
    // Prefer BGR0 for Vulkan interop; fall back through common RGBx formats.
    const AVPixelFormat candidates[] = {
        AV_PIX_FMT_BGR0,
        AV_PIX_FMT_BGRA,
        AV_PIX_FMT_RGB0,
        AV_PIX_FMT_RGBA,
        AV_PIX_FMT_0RGB,
        AV_PIX_FMT_ARGB,
    };
    bool drmOk = false;
    for (auto fmt : candidates) {
        qCDebug(PIPEWIRERECORD_LOGGING) << "Trying DRM frames sw_format for Vulkan:" << av_get_pix_fmt_name(fmt);
        if (createDrmContext(devicePath, size, fmt)) {
            drmOk = true;
            break;
        }
    }
    if (!drmOk || !createVulkanContext()) {
        return false;
    }

    if (!buildFilterGraph(size, true)) {
        return false;
    }

    // Try opening with encoding preference tune/usage/content hints first; some Vulkan
    // Video drivers reject specific VkVideoEncodeUsageInfoKHR combinations, so
    // retry once without hints if that fails.
    if (openCodec(codec, size, true)) {
        return true;
    }

    qCWarning(PIPEWIRERECORD_LOGGING) << codecName() << "failed with encoding usage/tune hints, retrying with defaults";
    if (openCodec(codec, size, false)) {
        return true;
    }

    while (fallbackToAlternativeProfile()) {
        if (openCodec(codec, size, true)) {
            return true;
        }
        if (openCodec(codec, size, false)) {
            return true;
        }
    }

    return false;
}

bool VulkanVideoEncoder::buildFilterGraph(const QSize &size, bool allowQueueFlagsFallback)
{
    if (m_avFilterGraph) {
        avfilter_graph_free(&m_avFilterGraph);
        m_inputFilter = nullptr;
        m_outputFilter = nullptr;
    }

    // Build a Vulkan-based filter graph that hw-maps DRM_PRIME frames to Vulkan
    // and converts RGBx to NV12 on the GPU.
    m_avFilterGraph = avfilter_graph_alloc();
    if (!m_avFilterGraph) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Could not create filter graph";
        return false;
    }

    m_inputFilter = avfilter_graph_alloc_filter(m_avFilterGraph, avfilter_get_by_name("buffer"), "in");
    if (!m_inputFilter) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to create the buffer filter";
        return false;
    }

    auto parameters = av_buffersrc_parameters_alloc();
    if (!parameters) {
        qFatal("Failed to allocate memory");
    }

    parameters->format = AV_PIX_FMT_DRM_PRIME;
    parameters->width = size.width();
    parameters->height = size.height();
    parameters->time_base = {1, 1000};
    parameters->hw_frames_ctx = m_drmFramesContext;

    av_buffersrc_parameters_set(m_inputFilter, parameters);
    av_free(parameters);
    parameters = nullptr;

    int ret = avfilter_init_str(m_inputFilter, nullptr);
    if (ret < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to init the buffer filter" << av_err2str(ret);
        return false;
    }

    ret = avfilter_graph_create_filter(&m_outputFilter, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, m_avFilterGraph);
    if (ret < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Could not create buffer output filter" << av_err2str(ret);
        return false;
    }

    const auto colorRange = m_colorRange == PipeWireBaseEncodedStream::ColorRange::Full ? "full"s : "limited"s;
    // Prefer libplacebo when available: it imports AV_PIX_FMT_DRM_PRIME DMA-BUFs
    // directly into Vulkan (PL_HANDLE_DMA_BUF) and converts RGBx -> NV12 with
    // explicit BT.709 color space and range into AV_PIX_FMT_VULKAN output frames.
    AVFilterContext *convertFilter = nullptr;
    AVFilterContext *hwmapFilter = nullptr;
    bool usingLibplacebo = false;
    if (const AVFilter *placebo = avfilter_get_by_name("libplacebo")) {
        usingLibplacebo = true;
        convertFilter = avfilter_graph_alloc_filter(m_avFilterGraph, placebo, "placebo");
        if (!convertFilter) {
            qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to allocate libplacebo filter";
            return false;
        }
        convertFilter->hw_device_ctx = av_buffer_ref(m_vulkanContext);
        const auto args = std::format(
            "format=nv12:colorspace=bt709:color_primaries=bt709:color_trc=bt709:range={}:peak_detect=false:dithering=none",
            colorRange);
        ret = avfilter_init_str(convertFilter, args.c_str());
#if LIBAVFILTER_VERSION_MAJOR < 12
    } else if (const AVFilter *scaleVulkan = avfilter_get_by_name("scale_vulkan")) {
        hwmapFilter = avfilter_graph_alloc_filter(m_avFilterGraph, avfilter_get_by_name("hwmap"), "hwmap");
        if (!hwmapFilter) {
            qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to allocate hwmap filter";
            return false;
        }
        hwmapFilter->hw_device_ctx = av_buffer_ref(m_vulkanContext);
        ret = avfilter_init_str(hwmapFilter, "mode=direct");
        if (ret < 0) {
            qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to init hwmap filter" << av_err2str(ret);
            return false;
        }

        convertFilter = avfilter_graph_alloc_filter(m_avFilterGraph, scaleVulkan, "scale_vulkan");
        if (!convertFilter) {
            qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to allocate scale_vulkan filter";
            return false;
        }
        convertFilter->hw_device_ctx = av_buffer_ref(m_vulkanContext);
        const auto args = std::format("format=nv12:out_range={}", colorRange);
        ret = avfilter_init_str(convertFilter, args.c_str());
#endif
    } else {
        qCWarning(PIPEWIRERECORD_LOGGING) << "No usable Vulkan RGB-to-NV12 conversion filter is available";
        return false;
    }

    if (ret < 0) {
        // >>> BEGIN WORKAROUND: ffmpeg-libplacebo-queue-flags
        if (usingLibplacebo && allowQueueFlagsFallback && ret == AVERROR(EINVAL) && recreateVulkanContextWithoutQueueFlags()) {
            return buildFilterGraph(size, false);
        }
        // <<< END WORKAROUND: ffmpeg-libplacebo-queue-flags
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to init Vulkan conversion filter" << av_err2str(ret);
        return false;
    }

    if (hwmapFilter) {
        if ((ret = avfilter_link(m_inputFilter, 0, hwmapFilter, 0)) < 0
            || (ret = avfilter_link(hwmapFilter, 0, convertFilter, 0)) < 0
            || (ret = avfilter_link(convertFilter, 0, m_outputFilter, 0)) < 0) {
            qCWarning(PIPEWIRERECORD_LOGGING) << "Failed linking Vulkan filter graph" << av_err2str(ret);
            return false;
        }
    } else {
        if ((ret = avfilter_link(m_inputFilter, 0, convertFilter, 0)) < 0
            || (ret = avfilter_link(convertFilter, 0, m_outputFilter, 0)) < 0) {
            qCWarning(PIPEWIRERECORD_LOGGING) << "Failed linking Vulkan filter graph" << av_err2str(ret);
            return false;
        }
    }

    ret = avfilter_graph_config(m_avFilterGraph, nullptr);
    if (ret < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed configuring Vulkan filter graph" << av_err2str(ret);
        return false;
    }

    return true;
}

bool VulkanVideoEncoder::openCodec(const AVCodec *codec, const QSize &size, bool includeHints)
{
    if (m_avCodecContext) {
        avcodec_free_context(&m_avCodecContext);
    }

    m_avCodecContext = avcodec_alloc_context3(codec);
    if (!m_avCodecContext) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Could not allocate video codec context";
        return false;
    }

    Q_ASSERT(!size.isEmpty());
    m_avCodecContext->width = size.width();
    m_avCodecContext->height = size.height();
    m_avCodecContext->max_b_frames = 0;
    m_avCodecContext->gop_size = 100;
    m_avCodecContext->pix_fmt = AV_PIX_FMT_VULKAN;
    m_avCodecContext->time_base = AVRational{1, 1000};
    m_avCodecContext->color_range = m_colorRange == PipeWireBaseEncodedStream::ColorRange::Full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    m_avCodecContext->color_primaries = AVCOL_PRI_BT709;
    m_avCodecContext->color_trc = AVCOL_TRC_BT709;
    m_avCodecContext->colorspace = AVCOL_SPC_BT709;

    const Fraction framerate = m_produce->maxFramerate();
    if (framerate.numerator > 0 && framerate.denominator > 0) {
        m_avCodecContext->framerate = AVRational{int(framerate.numerator), int(framerate.denominator)};
    }

    const int qp = m_quality ? percentageToAbsoluteQuality(m_quality) : defaultQuality();
    m_avCodecContext->global_quality = qp;
    m_avCodecContext->profile = codecProfile();

    auto options = buildVulkanEncodingOptions(includeHints);
    if (qp >= 0) {
        av_dict_set_int(std::inout_ptr(options), "qp", qp, 0);
    }
    maybeLogOptions(options);

    // Assign the Vulkan hardware frames context created by the filter graph.
    auto hwFramesCtx = av_buffersink_get_hw_frames_ctx(m_outputFilter);
    if (!hwFramesCtx) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Could not get Vulkan hardware frames context from filter graph";
        avcodec_free_context(&m_avCodecContext);
        return false;
    }
    m_avCodecContext->hw_frames_ctx = av_buffer_ref(hwFramesCtx);

    if (int result = avcodec_open2(m_avCodecContext, codec, std::inout_ptr(options)); result < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Could not open" << codecName() << "codec:" << av_err2str(result);
        avcodec_free_context(&m_avCodecContext);
        return false;
    }

    return true;
}

void VulkanVideoEncoder::setQuality(std::optional<quint8> quality)
{
    Encoder::setQuality(quality);
    if (m_avCodecContext) {
        const int qp = quality ? percentageToAbsoluteQuality(quality) : defaultQuality();
        std::lock_guard guard(m_avCodecMutex);
        m_avCodecContext->global_quality = qp;
        if (qp >= 0) {
            av_opt_set_int(m_avCodecContext, "qp", qp, AV_OPT_SEARCH_CHILDREN);
        }
    }
}

Encoder::UniqueAVDictionary VulkanVideoEncoder::buildEncodingOptions()
{
    return buildVulkanEncodingOptions(true);
}

Encoder::UniqueAVDictionary VulkanVideoEncoder::buildVulkanEncodingOptions(bool includeHints)
{
    auto options = HardwareEncoder::buildEncodingOptions();

    if (m_encodingPreference == PipeWireBaseEncodedStream::EncodingPreference::Speed) {
        // A depth of >1 can leave a pending frame queued indefinitely in low-latency streaming.
        av_dict_set_int(std::inout_ptr(options), "async_depth", 1, 0);
    }

    if (includeHints) {
        av_dict_set(std::inout_ptr(options), "content", "desktop", 0);

        switch (m_encodingPreference) {
        case PipeWireBaseEncodedStream::EncodingPreference::Speed:
            av_dict_set(std::inout_ptr(options), "tune", "ll", 0);
            av_dict_set(std::inout_ptr(options), "usage", "stream", 0);
            break;
        case PipeWireBaseEncodedStream::EncodingPreference::Quality:
            av_dict_set(std::inout_ptr(options), "tune", "hq", 0);
            av_dict_set(std::inout_ptr(options), "usage", "record", 0);
            break;
        case PipeWireBaseEncodedStream::EncodingPreference::Size:
            av_dict_set(std::inout_ptr(options), "usage", "record", 0);
            break;
        case PipeWireBaseEncodedStream::EncodingPreference::NoPreference:
            break;
        }
    }

    return options;
}

bool VulkanVideoEncoder::fallbackToAlternativeProfile()
{
    return false;
}

H264VulkanEncoder::H264VulkanEncoder(H264Profile profile, PipeWireProduce *produce)
    : VulkanVideoEncoder(produce)
    , m_profile(profile)
{
}

const char *H264VulkanEncoder::codecName() const
{
    return "h264_vulkan";
}

VulkanUtils::Profile H264VulkanEncoder::vulkanProfile() const
{
    switch (m_profile) {
    case H264Profile::Baseline:
        return VulkanUtils::Profile::H264Baseline;
    case H264Profile::Main:
        return VulkanUtils::Profile::H264Main;
    case H264Profile::High:
        return VulkanUtils::Profile::H264High;
    }
    return VulkanUtils::Profile::H264Main;
}

int H264VulkanEncoder::codecProfile() const
{
    switch (m_profile) {
    case H264Profile::Baseline:
        return AV_PROFILE_H264_CONSTRAINED_BASELINE;
    case H264Profile::Main:
        return AV_PROFILE_H264_MAIN;
    case H264Profile::High:
        return AV_PROFILE_H264_HIGH;
    }
    return AV_PROFILE_H264_MAIN;
}

int H264VulkanEncoder::defaultQuality() const
{
    return 25;
}

int H264VulkanEncoder::percentageToAbsoluteQuality(std::optional<quint8> quality)
{
    if (!quality) {
        return -1;
    }

    // H.264 8-bit QP range is 0..51; clamp to 1..51 to avoid lossless QP 0.
    return std::clamp(static_cast<int>(std::lround(51.0 - (quality.value() / 100.0) * 50.0)), 1, 51);
}

Encoder::UniqueAVDictionary H264VulkanEncoder::buildVulkanEncodingOptions(bool includeHints)
{
    auto options = VulkanVideoEncoder::buildVulkanEncodingOptions(includeHints);
    if (m_profile == H264Profile::Baseline) {
        // h264_vulkan defaults to CABAC, which is forbidden in Constrained Baseline.
        av_dict_set(std::inout_ptr(options), "coder", "vlc", 0);
    }
    return options;
}

bool H264VulkanEncoder::fallbackToAlternativeProfile()
{
    if (m_profile == H264Profile::Baseline) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "h264_vulkan failed with Constrained Baseline profile, falling back to Main profile";
        m_profile = H264Profile::Main;
        return true;
    }
    if (m_profile == H264Profile::Main) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "h264_vulkan failed with Main profile, falling back to High profile";
        m_profile = H264Profile::High;
        return true;
    }
    return false;
}

HEVCVulkanEncoder::HEVCVulkanEncoder(PipeWireProduce *produce)
    : VulkanVideoEncoder(produce)
{
}

const char *HEVCVulkanEncoder::codecName() const
{
    return "hevc_vulkan";
}

VulkanUtils::Profile HEVCVulkanEncoder::vulkanProfile() const
{
    return VulkanUtils::Profile::HEVCMain;
}

int HEVCVulkanEncoder::codecProfile() const
{
    return AV_PROFILE_HEVC_MAIN;
}

int HEVCVulkanEncoder::defaultQuality() const
{
    return 26;
}

int HEVCVulkanEncoder::percentageToAbsoluteQuality(std::optional<quint8> quality)
{
    if (!quality) {
        return -1;
    }

    // HEVC 8-bit QP range is 0..51; clamp to 1..51 to avoid lossless QP 0.
    return std::clamp(static_cast<int>(std::lround(51.0 - (quality.value() / 100.0) * 50.0)), 1, 51);
}

AV1VulkanEncoder::AV1VulkanEncoder(PipeWireProduce *produce)
    : VulkanVideoEncoder(produce)
{
}

const char *AV1VulkanEncoder::codecName() const
{
    return "av1_vulkan";
}

VulkanUtils::Profile AV1VulkanEncoder::vulkanProfile() const
{
    return VulkanUtils::Profile::AV1Main;
}

int AV1VulkanEncoder::codecProfile() const
{
    return AV_PROFILE_AV1_MAIN;
}

int AV1VulkanEncoder::defaultQuality() const
{
    return 128;
}

int AV1VulkanEncoder::percentageToAbsoluteQuality(std::optional<quint8> quality)
{
    if (!quality) {
        return -1;
    }

    // AV1 quantizer index (q_idx) range is 0..255; clamp to 1..255.
    return std::clamp(static_cast<int>(std::lround(255.0 - (quality.value() / 100.0) * 254.0)), 1, 255);
}
