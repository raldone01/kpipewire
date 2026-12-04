/*
    SPDX-FileCopyrightText: 2026 David Edmundson <davidedmundson@kde.org>
    SPDX-FileCopyrightText: 2026 KDE Contributors

    SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#pragma once

#include "encoder_p.h"
#include "vulkanutils_p.h"

extern "C" {
#include <libavfilter/version.h>
}

// >>> BEGIN WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
#if LIBAVFILTER_VERSION_MAJOR >= 12
#include "dmabufhandler.h"
#endif
// <<< END WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12

/**
 * Base class for hardware encoders that use FFmpeg's Vulkan Video backends.
 *
 * Uses a Vulkan filter graph (hwmap + scale_vulkan on FFmpeg < 9, or
 * swscale + hwupload workaround on FFmpeg >= 9) to feed NV12 Vulkan frames
 * to the hardware Vulkan Video encoder.
 */
class VulkanVideoEncoder : public HardwareEncoder
{
public:
    VulkanVideoEncoder(PipeWireProduce *produce);
    ~VulkanVideoEncoder() override;

    static bool hasConversionFilter();

    bool initialize(const QSize &size) override;
    void setQuality(std::optional<quint8> quality) override;
    // >>> BEGIN WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
#if LIBAVFILTER_VERSION_MAJOR >= 12
    bool filterFrame(const PipeWireFrame &frame) override;
#endif
    // <<< END WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12

protected:
    virtual const char *codecName() const = 0;
    virtual VulkanUtils::Profile vulkanProfile() const = 0;
    virtual int codecProfile() const = 0;
    virtual int defaultQuality() const = 0;

    virtual UniqueAVDictionary buildEncodingOptions() override;
    virtual UniqueAVDictionary buildVulkanEncodingOptions(bool includeHints);
    virtual bool fallbackToAlternativeProfile();

private:
    bool createVulkanContext();
    bool buildFilterGraph(const QSize &size);
    bool openCodec(const AVCodec *codec, const QSize &size, bool includeHints);

    AVBufferRef *m_vulkanContext = nullptr;
    // >>> BEGIN WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
#if LIBAVFILTER_VERSION_MAJOR >= 12
    DmaBufHandler m_dmaBufHandler;
#endif
    // <<< END WORKAROUND: ffmpeg9-scale-vulkan-rgb-to-nv12
};

/**
 * A hardware encoder that uses Vulkan Video to encode to H.264.
 */
class H264VulkanEncoder : public VulkanVideoEncoder
{
public:
    H264VulkanEncoder(H264Profile profile, PipeWireProduce *produce);

    int percentageToAbsoluteQuality(std::optional<quint8> quality) override;

protected:
    const char *codecName() const override;
    VulkanUtils::Profile vulkanProfile() const override;
    int codecProfile() const override;
    int defaultQuality() const override;
    UniqueAVDictionary buildVulkanEncodingOptions(bool includeHints) override;
    bool fallbackToAlternativeProfile() override;

private:
    H264Profile m_profile = H264Profile::Main;
};

/**
 * A hardware encoder that uses Vulkan Video to encode to HEVC (H.265).
 */
class HEVCVulkanEncoder : public VulkanVideoEncoder
{
public:
    HEVCVulkanEncoder(PipeWireProduce *produce);

    int percentageToAbsoluteQuality(std::optional<quint8> quality) override;

protected:
    const char *codecName() const override;
    VulkanUtils::Profile vulkanProfile() const override;
    int codecProfile() const override;
    int defaultQuality() const override;
};

/**
 * A hardware encoder that uses Vulkan Video to encode to AV1.
 */
class AV1VulkanEncoder : public VulkanVideoEncoder
{
public:
    AV1VulkanEncoder(PipeWireProduce *produce);

    int percentageToAbsoluteQuality(std::optional<quint8> quality) override;

protected:
    const char *codecName() const override;
    VulkanUtils::Profile vulkanProfile() const override;
    int codecProfile() const override;
    int defaultQuality() const override;
};
