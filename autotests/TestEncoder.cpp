// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Arjen Hiemstra <ahiemstra@heimr.nl>

#include <QImage>
#include <QScopeGuard>
#include <QtTest>

#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <optional>
#include <unistd.h>
#include <vector>

#include <gbm.h>
#include <libdrm/drm_fourcc.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

#include "encoder_p.h"
#include "gifencoder_p.h"
#include "h264vaapiencoder_p.h"
#include "libopenh264encoder_p.h"
#include "libvpxencoder_p.h"
#include "libvpxvp9encoder_p.h"
#include "libwebpencoder_p.h"
#include "libx264encoder_p.h"
#include "pipewirebaseencodedstream.h"
#include "pipewireproduce_p.h"
#include "vaapiutils_p.h"
#include "vulkanutils_p.h"
#include "vulkanvideoencoder_p.h"

using namespace Qt::StringLiterals;

Q_DECLARE_METATYPE(std::shared_ptr<VulkanVideoEncoder>)
Q_DECLARE_METATYPE(AVCodecID)

namespace
{
bool isVulkanEncoderSupported(const VulkanVideoEncoder *encoder)
{
    return VulkanVideoEncoder::isSupported() && VulkanUtils::instance()->supportsProfile(encoder->vulkanProfile());
}

// Fill a linear DRM_FORMAT_XRGB8888 (little-endian BGRX) buffer with a 4-quadrant
// Red / Green / Blue / White pattern to catch black frames, R<->B swaps, and U<->V swaps.
void fillRgbwXrgb8888Pattern(uint8_t *base, int size, uint32_t stride)
{
    const int half = size / 2;
    for (int y = 0; y < size; ++y) {
        uint8_t *row = base + static_cast<size_t>(y) * stride;
        for (int x = 0; x < size; ++x) {
            uint8_t r = 20;
            uint8_t g = 20;
            uint8_t b = 20;
            if (y < half && x < half) {
                r = 235;
            } else if (y < half && x >= half) {
                g = 235;
            } else if (y >= half && x < half) {
                b = 235;
            } else {
                r = g = b = 235;
            }
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }
}

const AVCodec *findSoftwareDecoder(AVCodecID codecId)
{
    if (codecId == AV_CODEC_ID_AV1) {
        // FFmpeg's built-in "av1" decoder is hardware-only; prefer libdav1d.
        if (const AVCodec *dav1d = avcodec_find_decoder_by_name("libdav1d")) {
            return dav1d;
        }
    }
    const AVCodec *decoder = avcodec_find_decoder(codecId);
    if (decoder && codecId == AV_CODEC_ID_AV1 && std::strcmp(decoder->name, "av1") == 0) {
        return nullptr;
    }
    return decoder;
}
} // namespace

class TestProduce : public PipeWireProduce
{
public:
    TestProduce()
        : PipeWireProduce(PipeWireBaseEncodedStream::Encoder::NoEncoder, 0, 0, 0, Fraction{.numerator = 1, .denominator = 24})
    {
    }

    void processPacket(AVPacket *packet) override
    {
        if (packet && packet->data && packet->size > 0) {
            m_packets.emplace_back(reinterpret_cast<const char *>(packet->data), packet->size);
        }
    }

    void clearPackets()
    {
        m_packets.clear();
    }

    const std::vector<QByteArray> &packets() const
    {
        return m_packets;
    }

    // Expose the resize state reset and let the test drive the queues it
    // clears. In production these are filled while the workers are running.
    using PipeWireProduce::discardFrameState;

    void primeFrameState()
    {
        m_pendingFilterFrames = 3;
        m_pendingEncodeFrames = 2;
    }

    bool frameStateCleared() const
    {
        return m_pendingFilterFrames == 0 && m_pendingEncodeFrames == 0;
    }

private:
    std::vector<QByteArray> m_packets;
};

// This is a pretty simple smoke test that verifies all the encoders can
// initialize properly. This verifies that things like filter chains are correct.
class TestEncoder : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase()
    {
        m_produce = std::make_unique<TestProduce>();
    }

    void testEncoder_data()
    {
        QTest::addColumn<std::shared_ptr<Encoder>>("encoder");
        QTest::addColumn<QByteArray>("avcodecEncoder");

        QTest::addRow("h264_vaapi_main") << std::shared_ptr<Encoder>(new H264VAAPIEncoder(Encoder::H264Profile::Main, m_produce.get())) << "h264_vaapi"_ba;
        QTest::addRow("h264_vaapi_baseline") << std::shared_ptr<Encoder>(new H264VAAPIEncoder(Encoder::H264Profile::Baseline, m_produce.get()))
                                             << "h264_vaapi"_ba;
        QTest::addRow("h264_vaapi_high") << std::shared_ptr<Encoder>(new H264VAAPIEncoder(Encoder::H264Profile::High, m_produce.get())) << "h264_vaapi"_ba;

        QTest::addRow("h264_vulkan_main") << std::shared_ptr<Encoder>(new H264VulkanEncoder(Encoder::H264Profile::Main, m_produce.get())) << "h264_vulkan"_ba;
        QTest::addRow("h264_vulkan_baseline") << std::shared_ptr<Encoder>(new H264VulkanEncoder(Encoder::H264Profile::Baseline, m_produce.get()))
                                              << "h264_vulkan"_ba;
        QTest::addRow("h264_vulkan_high") << std::shared_ptr<Encoder>(new H264VulkanEncoder(Encoder::H264Profile::High, m_produce.get())) << "h264_vulkan"_ba;
        QTest::addRow("hevc_vulkan") << std::shared_ptr<Encoder>(new HEVCVulkanEncoder(m_produce.get())) << "hevc_vulkan"_ba;
        QTest::addRow("av1_vulkan") << std::shared_ptr<Encoder>(new AV1VulkanEncoder(m_produce.get())) << "av1_vulkan"_ba;

        QTest::addRow("x264_main") << std::shared_ptr<Encoder>(new LibX264Encoder(Encoder::H264Profile::Main, m_produce.get())) << "libx264"_ba;
        QTest::addRow("x264_baseline") << std::shared_ptr<Encoder>(new LibX264Encoder(Encoder::H264Profile::Baseline, m_produce.get())) << "libx264"_ba;
        QTest::addRow("x264_high") << std::shared_ptr<Encoder>(new LibX264Encoder(Encoder::H264Profile::High, m_produce.get())) << "libx264"_ba;

        QTest::addRow("openh264_main") << std::shared_ptr<Encoder>(new LibOpenH264Encoder(Encoder::H264Profile::Main, m_produce.get())) << "libopenh264"_ba;
        QTest::addRow("openh264_baseline") << std::shared_ptr<Encoder>(new LibOpenH264Encoder(Encoder::H264Profile::Baseline, m_produce.get()))
                                           << "libopenh264"_ba;
        QTest::addRow("openh264_high") << std::shared_ptr<Encoder>(new LibOpenH264Encoder(Encoder::H264Profile::High, m_produce.get())) << "libopenh264"_ba;

        QTest::addRow("vp8") << std::shared_ptr<Encoder>(new LibVpxEncoder(m_produce.get())) << "libvpx"_ba;
        QTest::addRow("vp9") << std::shared_ptr<Encoder>(new LibVpxVp9Encoder(m_produce.get())) << "libvpx-vp9"_ba;

        QTest::addRow("gif") << std::shared_ptr<Encoder>(new GifEncoder(m_produce.get())) << "gif"_ba;
        QTest::addRow("webp") << std::shared_ptr<Encoder>(new LibWebPEncoder(m_produce.get())) << "libwebp"_ba;
    }

    void testEncoder()
    {
        QFETCH(std::shared_ptr<Encoder>, encoder);
        QFETCH(QByteArray, avcodecEncoder);

        if (!avcodec_find_encoder_by_name(avcodecEncoder.data())) {
            QSKIP("Skipping because the encoder was not found");
        }

        if (avcodecEncoder.contains("vaapi") && VaapiUtils::instance()->devicePath().isEmpty()) {
            QSKIP("Skipping because hardware encoding is not supported on this device");
        }

        if (const auto *vulkanEncoder = dynamic_cast<const VulkanVideoEncoder *>(encoder.get()); vulkanEncoder && !isVulkanEncoderSupported(vulkanEncoder)) {
            QSKIP("Skipping because Vulkan Video encoding is not supported for this profile or FFmpeg version");
        }

        QVERIFY(encoder->initialize(QSize(512, 512)));
    }

    // A mid-stream source resize is handled by PipeWireProduce::reconfigureStream(),
    // which discards the encoder and creates a fresh one for the new size. Verify
    // every encoder sets up cleanly when (re)created at a second, different size.
    void testReinitializeAtNewSize()
    {
        struct Case {
            const char *name;
            QByteArray avcodecEncoder;
            std::function<std::shared_ptr<Encoder>()> make;
        };
        const std::vector<Case> cases = {
            {"x264",
             "libx264"_ba,
             [this] {
                 return std::shared_ptr<Encoder>(new LibX264Encoder(Encoder::H264Profile::Main, m_produce.get()));
             }},
            {"openh264",
             "libopenh264"_ba,
             [this] {
                 return std::shared_ptr<Encoder>(new LibOpenH264Encoder(Encoder::H264Profile::Main, m_produce.get()));
             }},
            {"vp8",
             "libvpx"_ba,
             [this] {
                 return std::shared_ptr<Encoder>(new LibVpxEncoder(m_produce.get()));
             }},
            {"vp9",
             "libvpx-vp9"_ba,
             [this] {
                 return std::shared_ptr<Encoder>(new LibVpxVp9Encoder(m_produce.get()));
             }},
            {"h264_vaapi",
             "h264_vaapi"_ba,
             [this] {
                 return std::shared_ptr<Encoder>(new H264VAAPIEncoder(Encoder::H264Profile::Main, m_produce.get()));
             }},
            {"h264_vulkan",
             "h264_vulkan"_ba,
             [this] {
                 return std::shared_ptr<Encoder>(new H264VulkanEncoder(Encoder::H264Profile::Main, m_produce.get()));
             }},
            {"hevc_vulkan",
             "hevc_vulkan"_ba,
             [this] {
                 return std::shared_ptr<Encoder>(new HEVCVulkanEncoder(m_produce.get()));
             }},
            {"av1_vulkan",
             "av1_vulkan"_ba,
             [this] {
                 return std::shared_ptr<Encoder>(new AV1VulkanEncoder(m_produce.get()));
             }},
        };

        bool ranAny = false;
        for (const auto &testCase : cases) {
            if (!avcodec_find_encoder_by_name(testCase.avcodecEncoder.data())) {
                continue;
            }
            if (testCase.avcodecEncoder.contains("vaapi") && VaapiUtils::instance()->devicePath().isEmpty()) {
                continue;
            }
            auto first = testCase.make();
            if (const auto *vulkanEncoder = dynamic_cast<const VulkanVideoEncoder *>(first.get()); vulkanEncoder && !isVulkanEncoderSupported(vulkanEncoder)) {
                continue;
            }
            // Build at one size, then build a fresh encoder at a different size,
            // exactly as the mid-stream rebuild does.
            QVERIFY2(first->initialize(QSize(512, 512)), testCase.name);
            QVERIFY2(testCase.make()->initialize(QSize(1280, 720)), testCase.name);
            ranAny = true;
        }

        if (!ranAny) {
            QSKIP("No usable encoders available to test");
        }
    }

    // A mid-stream resize replaces the encoder. discardFrameState() must drop
    // the queue accounting for work that belonged to the old encoder.
    void testDiscardFrameStateOnResize()
    {
        m_produce->primeFrameState();
        QVERIFY(!m_produce->frameStateCleared());

        m_produce->discardFrameState();
        QVERIFY(m_produce->frameStateCleared());
    }

    void testVulkanQualityMapping()
    {
        H264VulkanEncoder h264(Encoder::H264Profile::Main, m_produce.get());
        QCOMPARE(h264.percentageToAbsoluteQuality(std::nullopt), -1);
        QCOMPARE(h264.percentageToAbsoluteQuality(0), 51);
        QCOMPARE(h264.percentageToAbsoluteQuality(50), 26);
        QCOMPARE(h264.percentageToAbsoluteQuality(100), 1);

        HEVCVulkanEncoder hevc(m_produce.get());
        QCOMPARE(hevc.percentageToAbsoluteQuality(std::nullopt), -1);
        QCOMPARE(hevc.percentageToAbsoluteQuality(0), 51);
        QCOMPARE(hevc.percentageToAbsoluteQuality(50), 26);
        QCOMPARE(hevc.percentageToAbsoluteQuality(100), 1);

        AV1VulkanEncoder av1(m_produce.get());
        QCOMPARE(av1.percentageToAbsoluteQuality(std::nullopt), -1);
        QCOMPARE(av1.percentageToAbsoluteQuality(0), 255);
        QCOMPARE(av1.percentageToAbsoluteQuality(50), 128);
        QCOMPARE(av1.percentageToAbsoluteQuality(100), 1);
    }

    void testVulkanEncodeDecodeRoundtrip_data()
    {
        QTest::addColumn<std::shared_ptr<VulkanVideoEncoder>>("encoder");
        QTest::addColumn<AVCodecID>("codecId");

        QTest::addRow("h264_vulkan") << std::shared_ptr<VulkanVideoEncoder>(new H264VulkanEncoder(Encoder::H264Profile::Main, m_produce.get()))
                                     << AV_CODEC_ID_H264;
        QTest::addRow("hevc_vulkan") << std::shared_ptr<VulkanVideoEncoder>(new HEVCVulkanEncoder(m_produce.get())) << AV_CODEC_ID_HEVC;
        QTest::addRow("av1_vulkan") << std::shared_ptr<VulkanVideoEncoder>(new AV1VulkanEncoder(m_produce.get())) << AV_CODEC_ID_AV1;
    }

    void testVulkanEncodeDecodeRoundtrip()
    {
        QFETCH(std::shared_ptr<VulkanVideoEncoder>, encoder);
        QFETCH(AVCodecID, codecId);

        if (!VulkanVideoEncoder::isSupportedFFmpegVersion()) {
            QSKIP("Skipping because FFmpeg >= 9.2 (or git) is required for Vulkan Video encoding");
        }

        const char *codecName = encoder->codecName();
        if (!avcodec_find_encoder_by_name(codecName)) {
            const QByteArray msg = QStringLiteral("Skipping because FFmpeg does not include '%1'").arg(QLatin1String(codecName)).toUtf8();
            QSKIP(msg.constData());
        }
        if (!VulkanVideoEncoder::isSupported()) {
            const QByteArray msg = QStringLiteral("Skipping because FFmpeg is missing required Vulkan filter support (hwmap/setparams/scale_vulkan) for '%1'")
                                       .arg(QLatin1String(codecName))
                                       .toUtf8();
            QSKIP(msg.constData());
        }
        if (!VulkanUtils::instance()->supportsProfile(encoder->vulkanProfile())) {
            const QByteArray msg =
                QStringLiteral("Skipping because the device does not support Vulkan Video encoding for '%1'").arg(QLatin1String(codecName)).toUtf8();
            QSKIP(msg.constData());
        }

        constexpr int kSize = 512;
        constexpr int kHalf = kSize / 2;

        const QByteArray devicePath = VulkanUtils::instance()->devicePath();
        const int drmFd = open(devicePath.constData(), O_RDWR | O_CLOEXEC);
        if (drmFd < 0) {
            QSKIP("Skipping because DRM render node could not be opened for GBM DMA-BUF allocation");
        }
        auto drmCleanup = qScopeGuard([drmFd] {
            close(drmFd);
        });

        gbm_device *gbm = gbm_create_device(drmFd);
        if (!gbm) {
            QSKIP("Skipping because GBM device creation failed on this render node");
        }
        auto gbmCleanup = qScopeGuard([gbm] {
            gbm_device_destroy(gbm);
        });

        gbm_bo *bo = gbm_bo_create(gbm, kSize, kSize, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
        if (!bo) {
            const uint64_t linearModifier = DRM_FORMAT_MOD_LINEAR;
            bo = gbm_bo_create_with_modifiers(gbm, kSize, kSize, GBM_FORMAT_XRGB8888, &linearModifier, 1);
        }
        if (!bo) {
            QSKIP("Skipping because linear GBM DMA-BUF allocation is unavailable on this device");
        }
        auto boCleanup = qScopeGuard([bo] {
            gbm_bo_destroy(bo);
        });

        uint32_t stride = 0;
        void *mapData = nullptr;
        void *mapped = gbm_bo_map(bo, 0, 0, kSize, kSize, GBM_BO_TRANSFER_WRITE, &stride, &mapData);
        if (!mapped) {
            QSKIP("Skipping because mapping the GBM DMA-BUF failed on this device");
        }
        fillRgbwXrgb8888Pattern(static_cast<uint8_t *>(mapped), kSize, stride);
        gbm_bo_unmap(bo, mapData);

        const int dmabufFd = gbm_bo_get_fd(bo);
        QVERIFY2(dmabufFd >= 0, "Failed to export DMA-BUF fd from GBM buffer object");
        auto fdCleanup = qScopeGuard([dmabufFd] {
            close(dmabufFd);
        });

        DmaBufAttributes dmabuf;
        dmabuf.width = kSize;
        dmabuf.height = kSize;
        dmabuf.format = DRM_FORMAT_XRGB8888;
        dmabuf.modifier = gbm_bo_get_modifier(bo);
        dmabuf.planes.append(DmaBufPlane{
            .fd = dmabufFd,
            .offset = gbm_bo_get_offset(bo, 0),
            .stride = gbm_bo_get_stride(bo),
        });

        m_produce->clearPackets();
        // Use 50% quality (QP 26 for H.264/HEVC, QP 128 for AV1) to exercise mid-range QP encoding.
        encoder->setQuality(50);
        QVERIFY(encoder->initialize(QSize(kSize, kSize)));

        for (int i = 0; i < 3; ++i) {
            PipeWireFrame frame;
            frame.format = SPA_VIDEO_FORMAT_BGRx;
            frame.presentationTimestamp = std::chrono::milliseconds(i * 33);
            frame.dmabuf = dmabuf;
            QVERIFY(encoder->filterFrame(frame));
            encoder->encodeFrame(10);
            encoder->receivePacket();
        }
        encoder->finish();
        encoder->receivePacket();

        QByteArray extradata;
        if (const AVCodecContext *encCtx = encoder->avCodecContext(); encCtx && encCtx->extradata && encCtx->extradata_size > 0) {
            extradata = QByteArray(reinterpret_cast<const char *>(encCtx->extradata), encCtx->extradata_size);
        }
        // Release the encoder before closing the DMA-BUF and GBM device.
        encoder.reset();

        const auto &packets = m_produce->packets();
        QVERIFY2(!packets.empty(), "Vulkan encoder produced no packets");

        const AVCodec *decoder = findSoftwareDecoder(codecId);
        if (!decoder) {
            const QByteArray msg = QStringLiteral("Skipping pixel verification for '%1' (%2 packet(s) encoded): no software decoder available for '%3'")
                                       .arg(QLatin1String(codecName))
                                       .arg(packets.size())
                                       .arg(QLatin1String(avcodec_get_name(codecId)))
                                       .toUtf8();
            QSKIP(msg.constData());
        }

        AVCodecContext *decCtx = avcodec_alloc_context3(decoder);
        QVERIFY(decCtx != nullptr);
        auto decCleanup = qScopeGuard([&decCtx] {
            avcodec_free_context(&decCtx);
        });
        if (!extradata.isEmpty()) {
            decCtx->extradata = static_cast<uint8_t *>(av_mallocz(size_t(extradata.size()) + AV_INPUT_BUFFER_PADDING_SIZE));
            QVERIFY(decCtx->extradata != nullptr);
            std::memcpy(decCtx->extradata, extradata.constData(), size_t(extradata.size()));
            decCtx->extradata_size = int(extradata.size());
        }
        QCOMPARE(avcodec_open2(decCtx, decoder, nullptr), 0);

        AVFrame *decFrame = av_frame_alloc();
        AVPacket *pkt = av_packet_alloc();
        QVERIFY(decFrame != nullptr && pkt != nullptr);
        auto frameCleanup = qScopeGuard([&decFrame, &pkt] {
            av_frame_free(&decFrame);
            av_packet_free(&pkt);
        });

        bool gotDecodedFrame = false;
        auto drainDecoder = [&]() {
            if (avcodec_receive_frame(decCtx, decFrame) == 0) {
                gotDecodedFrame = true;
            }
        };

        for (const QByteArray &raw : packets) {
            av_packet_unref(pkt);
            QCOMPARE(av_new_packet(pkt, int(raw.size())), 0);
            std::memcpy(pkt->data, raw.constData(), size_t(raw.size()));
            const int sendRet = avcodec_send_packet(decCtx, pkt);
            QVERIFY2(sendRet >= 0 || sendRet == AVERROR(EAGAIN), av_err2str(sendRet));
            drainDecoder();
            if (gotDecodedFrame) {
                break;
            }
        }
        if (!gotDecodedFrame) {
            avcodec_send_packet(decCtx, nullptr);
            drainDecoder();
        }

        QVERIFY2(gotDecodedFrame, "Decoder failed to produce a frame from Vulkan-encoded packets");
        QCOMPARE(decFrame->width, kSize);
        QCOMPARE(decFrame->height, kSize);

        QImage decoded(kSize, kSize, QImage::Format_RGBA8888_Premultiplied);
        SwsContext *sws = sws_getContext(decFrame->width,
                                         decFrame->height,
                                         static_cast<AVPixelFormat>(decFrame->format),
                                         kSize,
                                         kSize,
                                         AV_PIX_FMT_RGBA,
                                         SWS_BILINEAR,
                                         nullptr,
                                         nullptr,
                                         nullptr);
        QVERIFY(sws != nullptr);
        auto swsCleanup = qScopeGuard([&sws] {
            sws_freeContext(sws);
        });
        const int srcColorspace = (decFrame->colorspace == AVCOL_SPC_BT709 || decFrame->colorspace == AVCOL_SPC_UNSPECIFIED) ? SWS_CS_ITU709 : SWS_CS_DEFAULT;
        const int srcRange = (decFrame->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
        sws_setColorspaceDetails(sws, sws_getCoefficients(srcColorspace), srcRange, sws_getCoefficients(SWS_CS_ITU709), 1, 0, 1 << 16, 1 << 16);

        uint8_t *dstData[4] = {decoded.bits(), nullptr, nullptr, nullptr};
        int dstLinesize[4] = {int(decoded.bytesPerLine()), 0, 0, 0};
        QCOMPARE(sws_scale(sws, decFrame->data, decFrame->linesize, 0, decFrame->height, dstData, dstLinesize), kSize);

        auto checkQuadrant = [&](int x, int y, const char *label, bool wantR, bool wantG, bool wantB) {
            const uint8_t *px = decoded.constScanLine(y) + x * 4;
            const int r = px[0];
            const int g = px[1];
            const int b = px[2];
            const bool ok = (wantR ? r > 180 : r < 80) && (wantG ? g > 180 : g < 80) && (wantB ? b > 180 : b < 80);
            const QByteArray msg =
                QStringLiteral("%1 quadrant at (%2,%3) decoded as RGB(%4,%5,%6)").arg(QLatin1String(label)).arg(x).arg(y).arg(r).arg(g).arg(b).toUtf8();
            QVERIFY2(ok, msg.constData());
        };

        checkQuadrant(kHalf / 2, kHalf / 2, "Red (top-left)", true, false, false);
        checkQuadrant(kHalf + kHalf / 2, kHalf / 2, "Green (top-right)", false, true, false);
        checkQuadrant(kHalf / 2, kHalf + kHalf / 2, "Blue (bottom-left)", false, false, true);
        checkQuadrant(kHalf + kHalf / 2, kHalf + kHalf / 2, "White (bottom-right)", true, true, true);
        qInfo() << "Verified" << kSize << "x" << kSize << "zero-copy DMA-BUF RGBW encode/decode roundtrip for" << codecName << "using FFmpeg decoder"
                << decoder->name << "(" << packets.size() << "packets)";
    }

private:
    std::unique_ptr<TestProduce> m_produce;
};

QTEST_MAIN(TestEncoder)

#include "TestEncoder.moc"
