/*
    SPDX-FileCopyrightText: 2026 KDE Contributors

    SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#pragma once

#include "encoder_p.h"
#include "vulkanutils_p.h"

/**
 * Base class for hardware encoders backed by FFmpeg's Vulkan Video codecs.
 */
class VulkanVideoEncoder : public HardwareEncoder
{
public:
    VulkanVideoEncoder(PipeWireProduce *produce);
    ~VulkanVideoEncoder() override;

    static bool isSupportedFFmpegVersion();
    static bool isSupported();

    virtual const char *codecName() const = 0;
    virtual VulkanUtils::Profile vulkanProfile() const = 0;

    bool initialize(const QSize &size) override;
    void setQuality(std::optional<quint8> quality) override;

protected:
    virtual int codecProfile() const = 0;
    virtual int defaultQuality() const = 0;

    UniqueAVDictionary buildEncodingOptions() override;
    virtual UniqueAVDictionary buildVulkanEncodingOptions(bool includeHints);
    virtual bool fallbackToAlternativeProfile();

private:
    bool createVulkanContext();
    bool buildFilterGraph(const QSize &size);
    bool openCodec(const AVCodec *codec, const QSize &size, bool includeHints);

    AVBufferRef *m_vulkanContext = nullptr;
};

/**
 * A hardware encoder that uses Vulkan Video to encode to H.264.
 */
class H264VulkanEncoder : public VulkanVideoEncoder
{
public:
    H264VulkanEncoder(H264Profile profile, PipeWireProduce *produce);

    const char *codecName() const override;
    VulkanUtils::Profile vulkanProfile() const override;
    int percentageToAbsoluteQuality(std::optional<quint8> quality) override;

protected:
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

    const char *codecName() const override;
    VulkanUtils::Profile vulkanProfile() const override;
    int percentageToAbsoluteQuality(std::optional<quint8> quality) override;

protected:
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

    const char *codecName() const override;
    VulkanUtils::Profile vulkanProfile() const override;
    int percentageToAbsoluteQuality(std::optional<quint8> quality) override;

protected:
    int codecProfile() const override;
    int defaultQuality() const override;
};
