/*
    SPDX-FileCopyrightText: 2026 David Edmundson <davidedmundson@kde.org>
    SPDX-FileCopyrightText: 2026 KDE Contributors

    SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#include "vulkanvideoencoder_p.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <memory>

#include <QImage>
#include <QSize>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/version.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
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
#if LIBAVFILTER_VERSION_MAJOR < 12
    return avfilter_get_by_name("scale_vulkan") != nullptr;
#else
    // >>> BEGIN WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
    // FFmpeg 9 (libavfilter >= 12) routes same-dimension RGB -> NV12 in scale_vulkan
    // through libswscale's Vulkan graph API, which rejects bgr0 -> nv12 with ENOTSUP.
    // Until FFmpeg fixes scale_vulkan for same-dimension RGB -> NV12, convert RGB -> NV12
    // with swscale and upload to Vulkan via hwupload.
    return avfilter_get_by_name("scale") != nullptr && avfilter_get_by_name("format") != nullptr && avfilter_get_by_name("hwupload") != nullptr;
    // <<< END WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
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

bool VulkanVideoEncoder::initialize(const QSize &size)
{
    if (!hasConversionFilter()) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "No usable Vulkan RGB-to-NV12 conversion filter available for" << codecName();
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

    // Create DRM device + frames context to match the DRM render node when deriving
    // the Vulkan device context (and to import DRM_PRIME frames on FFmpeg < 9).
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

    if (!buildFilterGraph(size)) {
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

bool VulkanVideoEncoder::buildFilterGraph(const QSize &size)
{
    if (m_avFilterGraph) {
        avfilter_graph_free(&m_avFilterGraph);
        m_inputFilter = nullptr;
        m_outputFilter = nullptr;
    }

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

    parameters->width = size.width();
    parameters->height = size.height();
    parameters->time_base = {1, 1000};
#if LIBAVFILTER_VERSION_MAJOR < 12
    parameters->format = AV_PIX_FMT_DRM_PRIME;
    parameters->hw_frames_ctx = m_drmFramesContext;
#else
    // >>> BEGIN WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
    parameters->format = AV_PIX_FMT_RGBA;
    // <<< END WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
#endif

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

#if LIBAVFILTER_VERSION_MAJOR < 12
    const auto colorRange = m_colorRange == PipeWireBaseEncodedStream::ColorRange::Full ? "full"s : "limited"s;
    AVFilterContext *hwmapFilter = avfilter_graph_alloc_filter(m_avFilterGraph, avfilter_get_by_name("hwmap"), "hwmap");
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

    AVFilterContext *convertFilter = avfilter_graph_alloc_filter(m_avFilterGraph, avfilter_get_by_name("scale_vulkan"), "scale_vulkan");
    if (!convertFilter) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to allocate scale_vulkan filter";
        return false;
    }
    convertFilter->hw_device_ctx = av_buffer_ref(m_vulkanContext);
    const auto args = std::format("format=nv12:out_range={}", colorRange);
    ret = avfilter_init_str(convertFilter, args.c_str());
    if (ret < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to init scale_vulkan filter" << av_err2str(ret);
        return false;
    }

    if ((ret = avfilter_link(m_inputFilter, 0, hwmapFilter, 0)) < 0
        || (ret = avfilter_link(hwmapFilter, 0, convertFilter, 0)) < 0
        || (ret = avfilter_link(convertFilter, 0, m_outputFilter, 0)) < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed linking Vulkan filter graph" << av_err2str(ret);
        return false;
    }
#else
    // >>> BEGIN WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
    // FFmpeg 9's scale_vulkan routes same-dimension RGB -> NV12 to libswscale's Vulkan graph
    // API, which rejects bgr0 -> nv12 with ENOTSUP. Convert RGBA -> NV12 with swscale and
    // upload NV12 directly to Vulkan so h264_vulkan/hevc_vulkan/av1_vulkan run on the GPU
    // with zero frame-queue latency.
    const auto scaleRange = m_colorRange == PipeWireBaseEncodedStream::ColorRange::Full ? "full"s : "tv"s;
    AVFilterContext *scaleFilter = avfilter_graph_alloc_filter(m_avFilterGraph, avfilter_get_by_name("scale"), "scale");
    if (!scaleFilter) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to allocate scale filter";
        return false;
    }
    const auto scaleArgs = std::format("out_color_matrix=bt709:out_range={}", scaleRange);
    if ((ret = avfilter_init_str(scaleFilter, scaleArgs.c_str())) < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to init scale filter" << av_err2str(ret);
        return false;
    }

    AVFilterContext *formatFilter = avfilter_graph_alloc_filter(m_avFilterGraph, avfilter_get_by_name("format"), "format");
    if (!formatFilter) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to allocate format filter";
        return false;
    }
    if ((ret = avfilter_init_str(formatFilter, "pix_fmts=nv12")) < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to init format filter" << av_err2str(ret);
        return false;
    }

    AVFilterContext *hwuploadFilter = avfilter_graph_alloc_filter(m_avFilterGraph, avfilter_get_by_name("hwupload"), "hwupload");
    if (!hwuploadFilter) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to allocate hwupload filter";
        return false;
    }
    hwuploadFilter->hw_device_ctx = av_buffer_ref(m_vulkanContext);
    if ((ret = avfilter_init_str(hwuploadFilter, nullptr)) < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to init hwupload filter" << av_err2str(ret);
        return false;
    }

    if ((ret = avfilter_link(m_inputFilter, 0, scaleFilter, 0)) < 0
        || (ret = avfilter_link(scaleFilter, 0, formatFilter, 0)) < 0
        || (ret = avfilter_link(formatFilter, 0, hwuploadFilter, 0)) < 0
        || (ret = avfilter_link(hwuploadFilter, 0, m_outputFilter, 0)) < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed linking Vulkan upload filter graph" << av_err2str(ret);
        return false;
    }
    // <<< END WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
#endif

    ret = avfilter_graph_config(m_avFilterGraph, nullptr);
    if (ret < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed configuring Vulkan filter graph" << av_err2str(ret);
        return false;
    }

    return true;
}

// >>> BEGIN WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
#if LIBAVFILTER_VERSION_MAJOR >= 12
bool VulkanVideoEncoder::filterFrame(const PipeWireFrame &frame)
{
    const QSize size = (m_produce && m_produce->m_stream)
        ? m_produce->m_stream->size()
        : (m_avCodecContext ? QSize(m_avCodecContext->width, m_avCodecContext->height) : QSize());
    if (size.isEmpty()) {
        return false;
    }

    QImage image;
    if (frame.dmabuf) {
        image = QImage(size, QImage::Format_RGBA8888_Premultiplied);
        if (!m_dmaBufHandler.downloadFrame(image, frame)) {
            m_produce->m_stream->renegotiateModifierFailed(frame.format, frame.dmabuf->modifier);
            return false;
        }
    } else if (frame.dataFrame) {
        image = frame.dataFrame->toImage();
        if (image.format() != QImage::Format_RGBA8888_Premultiplied) {
            image = image.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
        }
    } else {
        return false;
    }

    auto avFrameDeleter = [](AVFrame *f) {
        av_frame_free(&f);
    };
    std::unique_ptr<AVFrame, decltype(avFrameDeleter)> avFrame(av_frame_alloc(), avFrameDeleter);
    if (!avFrame) {
        qFatal("Failed to allocate memory");
    }

    avFrame->format = AV_PIX_FMT_RGBA;
    avFrame->width = size.width();
    avFrame->height = size.height();
    av_frame_get_buffer(avFrame.get(), 32);

    const std::uint8_t *buffers[] = {image.constBits(), nullptr};
    const int strides[] = {static_cast<int>(image.bytesPerLine()), 0, 0, 0};
    av_image_copy(avFrame->data, avFrame->linesize, buffers, strides, AV_PIX_FMT_RGBA, size.width(), size.height());

    if (frame.presentationTimestamp) {
        avFrame->pts = m_produce->framePts(frame.presentationTimestamp);
    }

    if (auto result = av_buffersrc_write_frame(m_inputFilter, avFrame.get()); result < 0) {
        qCWarning(PIPEWIRERECORD_LOGGING) << "Failed to submit frame for Vulkan filtering:" << av_err2str(result);
        return false;
    }

    return true;
}
#endif
// <<< END WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12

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
    // >>> BEGIN WORKAROUND: ffmpeg-av1-vulkan-nvidia-qp26
    // Ideally 128 (mid-range on AV1's 0..255 q_idx scale).
    // Capped at 25 because FFmpeg's av1_vulkan on NVIDIA RTX 5060 Ti (driver 620.73.04,
    // FFmpeg 9.0.2) emits corrupt/undecodable AV1 frame headers for most qp >= 26
    // (only scattered content-dependent values above 25 decode cleanly, whereas 1..25
    // is the only contiguous reliable range). This trades higher bitrate for valid
    // bitstreams until the upstream FFmpeg/NVIDIA av1_vulkan bug is fixed.
    return 25;
    // <<< END WORKAROUND: ffmpeg-av1-vulkan-nvidia-qp26
}

int AV1VulkanEncoder::percentageToAbsoluteQuality(std::optional<quint8> quality)
{
    if (!quality) {
        return -1;
    }

    // AV1 quantizer index (q_idx) range is 0..255; clamp to 1..255.
    // >>> BEGIN WORKAROUND: ffmpeg-av1-vulkan-nvidia-qp26
    // Ideally: std::clamp(static_cast<int>(std::lround(255.0 - (quality.value() / 100.0) * 254.0)), 1, 255);
    // Capped to the contiguous reliable range 1..25 because FFmpeg's av1_vulkan on NVIDIA
    // RTX 5060 Ti emits corrupt AV1 frame headers for most qp >= 26 (scattered higher values
    // like 106/156 are likely payload-size/alignment dependent and unsafe across arbitrary frames).
    // Remove once fixed upstream.
    return std::clamp(static_cast<int>(std::lround(25.0 - (quality.value() / 100.0) * 24.0)), 1, 25);
    // <<< END WORKAROUND: ffmpeg-av1-vulkan-nvidia-qp26
}
