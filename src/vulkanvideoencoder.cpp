/*
    SPDX-FileCopyrightText: 2026 KDE Contributors

    SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#include "vulkanvideoencoder_p.h"

#include <algorithm>
#include <cmath>
#include <format>

#include <QSize>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
}

#include "logging_record.h"
#include "pipewireproduce_p.h"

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

namespace
{
int mapQualityPercentageToQp(std::optional<quint8> quality, int maxQp)
{
    if (!quality) {
        return -1;
    }

    // Map 0..100% linearly onto maxQp..1, avoiding lossless QP 0.
    return std::clamp(static_cast<int>(std::lround(maxQp - (quality.value() / 100.0) * (maxQp - 1))), 1, maxQp);
}
} // namespace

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

bool VulkanVideoEncoder::isSupportedFFmpegVersion()
{
    // Require FFmpeg >= 9.2 (including 9.2-dev git builds), which contain the
    // fixes for scale_vulkan RGB -> NV12 conversion and BGRA/BGR0 channel
    // order, av1_vulkan sequence headers, and Vulkan DRM mapping leaks.
    return avfilter_version() >= AV_VERSION_INT(12, 12, 100) && avcodec_version() >= AV_VERSION_INT(63, 29, 101)
        && avutil_version() >= AV_VERSION_INT(61, 21, 102);
}

bool VulkanVideoEncoder::isSupported()
{
    return isSupportedFFmpegVersion() && avfilter_get_by_name("hwmap") != nullptr && avfilter_get_by_name("setparams") != nullptr
        && avfilter_get_by_name("scale_vulkan") != nullptr;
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

bool VulkanVideoEncoder::initialize(const QSize &size)
{
    if (!isSupportedFFmpegVersion()) {
        qCDebug(PIPEWIRERECORD_LOGGING) << "Skipping" << codecName() << "because FFmpeg >= 9.2 is required for Vulkan Video encoding";
        return false;
    }

    if (!isSupported()) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Skipping" << codecName() << "because required Vulkan filters (hwmap, setparams, scale_vulkan) are unavailable";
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

    if (!createDrmContext(devicePath, size, AV_PIX_FMT_BGR0) || !createVulkanContext()) {
        return false;
    }

    if (!buildFilterGraph(size)) {
        return false;
    }

    auto tryOpenCodec = [this, codec, &size]() {
        // Some Vulkan Video drivers reject specific VkVideoEncodeUsageInfoKHR
        // combinations; retry with default options before giving up on a profile.
        if (openCodec(codec, size, true)) {
            return true;
        }
        qCDebug(PIPEWIRERECORD_LOGGING) << codecName() << "failed to open with usage/tune hints, retrying with defaults";
        return openCodec(codec, size, false);
    };

    if (tryOpenCodec()) {
        return true;
    }

    while (fallbackToAlternativeProfile()) {
        if (checkVulkan(vulkanProfile(), size).isEmpty()) {
            continue;
        }
        if (tryOpenCodec()) {
            return true;
        }
    }

    return false;
}

bool VulkanVideoEncoder::buildFilterGraph(const QSize &size)
{
    if (m_avFilterGraph) {
        avfilter_graph_free(&m_avFilterGraph);
        m_inputFilter = nullptr;
        m_outputFilter = nullptr;
    }

    m_avFilterGraph = avfilter_graph_alloc();
    if (!m_avFilterGraph) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Could not create Vulkan filter graph";
        return false;
    }

    m_inputFilter = avfilter_graph_alloc_filter(m_avFilterGraph, avfilter_get_by_name("buffer"), "in");
    if (!m_inputFilter) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to create buffer filter for Vulkan filter graph";
        return false;
    }

    auto parameters = av_buffersrc_parameters_alloc();
    if (!parameters) {
        qFatal("Failed to allocate memory");
    }

    parameters->width = size.width();
    parameters->height = size.height();
    parameters->time_base = {1, 1000};
    parameters->format = AV_PIX_FMT_DRM_PRIME;
    parameters->hw_frames_ctx = m_drmFramesContext;

    int ret = av_buffersrc_parameters_set(m_inputFilter, parameters);
    av_free(parameters);
    if (ret < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to set buffer filter parameters:" << av_err2str(ret);
        return false;
    }

    ret = avfilter_init_str(m_inputFilter, nullptr);
    if (ret < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to initialize buffer filter:" << av_err2str(ret);
        return false;
    }

    ret = avfilter_graph_create_filter(&m_outputFilter, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, m_avFilterGraph);
    if (ret < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to create buffersink filter:" << av_err2str(ret);
        return false;
    }

    auto createFilter = [this](const char *filterName, const char *name, const char *args, AVBufferRef *hwDeviceCtx = nullptr) -> AVFilterContext * {
        AVFilterContext *ctx = avfilter_graph_alloc_filter(m_avFilterGraph, avfilter_get_by_name(filterName), name);
        if (!ctx) {
            qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to allocate" << filterName << "filter";
            return nullptr;
        }
        if (hwDeviceCtx) {
            ctx->hw_device_ctx = av_buffer_ref(hwDeviceCtx);
        }
        if (int initRet = avfilter_init_str(ctx, args); initRet < 0) {
            qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to initialize" << filterName << "filter:" << av_err2str(initRet);
            return nullptr;
        }
        return ctx;
    };

    const auto colorRange = m_colorRange == PipeWireBaseEncodedStream::ColorRange::Full ? "full"s : "limited"s;
    auto *hwmapFilter = createFilter("hwmap", "hwmap", "mode=direct", m_vulkanContext);
    // scale_vulkan has no out_color_matrix option and derives its RGB -> YUV
    // matrix from the input frame's colorspace (rejecting AVCOL_SPC_UNSPECIFIED).
    // Tag SDR BT.709 via metadata-only setparams until PipeWireFrame exposes
    // source colorimetry; out_range is still controlled by scale_vulkan below.
    auto *setparamsFilter = createFilter("setparams", "setparams", "colorspace=bt709:color_primaries=bt709:color_trc=bt709");
    const auto scaleArgs = std::format("format=nv12:out_range={}", colorRange);
    auto *scaleFilter = createFilter("scale_vulkan", "scale_vulkan", scaleArgs.c_str(), m_vulkanContext);
    if (!hwmapFilter || !setparamsFilter || !scaleFilter) {
        return false;
    }

    if ((ret = avfilter_link(m_inputFilter, 0, hwmapFilter, 0)) < 0 || (ret = avfilter_link(hwmapFilter, 0, setparamsFilter, 0)) < 0
        || (ret = avfilter_link(setparamsFilter, 0, scaleFilter, 0)) < 0 || (ret = avfilter_link(scaleFilter, 0, m_outputFilter, 0)) < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to link Vulkan filter graph:" << av_err2str(ret);
        return false;
    }

    ret = avfilter_graph_config(m_avFilterGraph, nullptr);
    if (ret < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to configure Vulkan filter graph:" << av_err2str(ret);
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
        qCWarning(PIPEWIRERECORD_LOGGING) << "Could not allocate video codec context for" << codecName();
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
    return mapQualityPercentageToQp(quality, 51);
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

// Some Vulkan Video drivers advertise Baseline/Main capabilities but fail
// codec initialization unless a higher profile is selected.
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
    return mapQualityPercentageToQp(quality, 51);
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
    return mapQualityPercentageToQp(quality, 255);
}
