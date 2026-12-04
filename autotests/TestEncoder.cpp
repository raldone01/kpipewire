// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Arjen Hiemstra <ahiemstra@heimr.nl>

#include <QImage>
#include <QScopeGuard>
#include <QtTest>

#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/version.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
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
#include "pwhelpers.h"
#include "vaapiutils_p.h"
#include "vulkanutils_p.h"
#include "vulkanvideoencoder_p.h"

using namespace Qt::StringLiterals;

Q_DECLARE_METATYPE(std::optional<VulkanUtils::Profile>)
Q_DECLARE_METATYPE(AVCodecID)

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
        QTest::addColumn<std::optional<VulkanUtils::Profile>>("vulkanProfile");

        QTest::addRow("h264_vaapi_main") << std::shared_ptr<Encoder>(new H264VAAPIEncoder(Encoder::H264Profile::Main, m_produce.get())) << "h264_vaapi"_ba
                                         << std::optional<VulkanUtils::Profile>{};
        QTest::addRow("h264_vaapi_baseline") << std::shared_ptr<Encoder>(new H264VAAPIEncoder(Encoder::H264Profile::Baseline, m_produce.get()))
                                             << "h264_vaapi"_ba << std::optional<VulkanUtils::Profile>{};
        QTest::addRow("h264_vaapi_high") << std::shared_ptr<Encoder>(new H264VAAPIEncoder(Encoder::H264Profile::High, m_produce.get())) << "h264_vaapi"_ba
                                         << std::optional<VulkanUtils::Profile>{};

        QTest::addRow("h264_vulkan_main") << std::shared_ptr<Encoder>(new H264VulkanEncoder(Encoder::H264Profile::Main, m_produce.get())) << "h264_vulkan"_ba
                                          << std::optional<VulkanUtils::Profile>{VulkanUtils::Profile::H264Main};
        QTest::addRow("h264_vulkan_baseline") << std::shared_ptr<Encoder>(new H264VulkanEncoder(Encoder::H264Profile::Baseline, m_produce.get()))
                                              << "h264_vulkan"_ba << std::optional<VulkanUtils::Profile>{VulkanUtils::Profile::H264Baseline};
        QTest::addRow("h264_vulkan_high") << std::shared_ptr<Encoder>(new H264VulkanEncoder(Encoder::H264Profile::High, m_produce.get())) << "h264_vulkan"_ba
                                          << std::optional<VulkanUtils::Profile>{VulkanUtils::Profile::H264High};
        QTest::addRow("hevc_vulkan") << std::shared_ptr<Encoder>(new HEVCVulkanEncoder(m_produce.get())) << "hevc_vulkan"_ba
                                     << std::optional<VulkanUtils::Profile>{VulkanUtils::Profile::HEVCMain};
        QTest::addRow("av1_vulkan") << std::shared_ptr<Encoder>(new AV1VulkanEncoder(m_produce.get())) << "av1_vulkan"_ba
                                    << std::optional<VulkanUtils::Profile>{VulkanUtils::Profile::AV1Main};

        QTest::addRow("x264_main") << std::shared_ptr<Encoder>(new LibX264Encoder(Encoder::H264Profile::Main, m_produce.get())) << "libx264"_ba
                                   << std::optional<VulkanUtils::Profile>{};
        QTest::addRow("x264_baseline") << std::shared_ptr<Encoder>(new LibX264Encoder(Encoder::H264Profile::Baseline, m_produce.get())) << "libx264"_ba
                                       << std::optional<VulkanUtils::Profile>{};
        QTest::addRow("x264_high") << std::shared_ptr<Encoder>(new LibX264Encoder(Encoder::H264Profile::High, m_produce.get())) << "libx264"_ba
                                   << std::optional<VulkanUtils::Profile>{};

        QTest::addRow("openh264_main") << std::shared_ptr<Encoder>(new LibOpenH264Encoder(Encoder::H264Profile::Main, m_produce.get())) << "libopenh264"_ba
                                       << std::optional<VulkanUtils::Profile>{};
        QTest::addRow("openh264_baseline") << std::shared_ptr<Encoder>(new LibOpenH264Encoder(Encoder::H264Profile::Baseline, m_produce.get()))
                                           << "libopenh264"_ba << std::optional<VulkanUtils::Profile>{};
        QTest::addRow("openh264_high") << std::shared_ptr<Encoder>(new LibOpenH264Encoder(Encoder::H264Profile::High, m_produce.get())) << "libopenh264"_ba
                                       << std::optional<VulkanUtils::Profile>{};

        QTest::addRow("vp8") << std::shared_ptr<Encoder>(new LibVpxEncoder(m_produce.get())) << "libvpx"_ba << std::optional<VulkanUtils::Profile>{};
        QTest::addRow("vp9") << std::shared_ptr<Encoder>(new LibVpxVp9Encoder(m_produce.get())) << "libvpx-vp9"_ba << std::optional<VulkanUtils::Profile>{};

        QTest::addRow("gif") << std::shared_ptr<Encoder>(new GifEncoder(m_produce.get())) << "gif"_ba << std::optional<VulkanUtils::Profile>{};
        QTest::addRow("webp") << std::shared_ptr<Encoder>(new LibWebPEncoder(m_produce.get())) << "libwebp"_ba << std::optional<VulkanUtils::Profile>{};
    }

    void testEncoder()
    {
        QFETCH(std::shared_ptr<Encoder>, encoder);
        QFETCH(QByteArray, avcodecEncoder);
        QFETCH(std::optional<VulkanUtils::Profile>, vulkanProfile);

        if (!avcodec_find_encoder_by_name(avcodecEncoder.data())) {
            QSKIP("Skipping because the encoder was not found");
        }

        if (avcodecEncoder.contains("vaapi") && VaapiUtils::instance()->devicePath().isEmpty()) {
            QSKIP("Skipping because hardware encoding is not supported on this device");
        }

        if (vulkanProfile && !VulkanUtils::instance()->supportsProfile(*vulkanProfile)) {
            QSKIP("Skipping because Vulkan Video encoding is not supported for this profile on this device");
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
            std::optional<VulkanUtils::Profile> vulkanProfile;
            std::function<std::shared_ptr<Encoder>()> make;
        };
        const std::vector<Case> cases = {
            {"x264",
             "libx264"_ba,
             std::nullopt,
             [this] {
                 return std::shared_ptr<Encoder>(new LibX264Encoder(Encoder::H264Profile::Main, m_produce.get()));
             }},
            {"openh264",
             "libopenh264"_ba,
             std::nullopt,
             [this] {
                 return std::shared_ptr<Encoder>(new LibOpenH264Encoder(Encoder::H264Profile::Main, m_produce.get()));
             }},
            {"vp8",
             "libvpx"_ba,
             std::nullopt,
             [this] {
                 return std::shared_ptr<Encoder>(new LibVpxEncoder(m_produce.get()));
             }},
            {"vp9",
             "libvpx-vp9"_ba,
             std::nullopt,
             [this] {
                 return std::shared_ptr<Encoder>(new LibVpxVp9Encoder(m_produce.get()));
             }},
            {"h264_vaapi",
             "h264_vaapi"_ba,
             std::nullopt,
             [this] {
                 return std::shared_ptr<Encoder>(new H264VAAPIEncoder(Encoder::H264Profile::Main, m_produce.get()));
             }},
            {"h264_vulkan",
             "h264_vulkan"_ba,
             VulkanUtils::Profile::H264Main,
             [this] {
                 return std::shared_ptr<Encoder>(new H264VulkanEncoder(Encoder::H264Profile::Main, m_produce.get()));
             }},
            {"hevc_vulkan",
             "hevc_vulkan"_ba,
             VulkanUtils::Profile::HEVCMain,
             [this] {
                 return std::shared_ptr<Encoder>(new HEVCVulkanEncoder(m_produce.get()));
             }},
            {"av1_vulkan",
             "av1_vulkan"_ba,
             VulkanUtils::Profile::AV1Main,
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
            if (testCase.vulkanProfile && !VulkanUtils::instance()->supportsProfile(*testCase.vulkanProfile)) {
                continue;
            }
            // Build at one size, then build a fresh encoder at a different size,
            // exactly as the mid-stream rebuild does.
            QVERIFY2(testCase.make()->initialize(QSize(512, 512)), testCase.name);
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
        // >>> BEGIN WORKAROUND: ffmpeg-av1-vulkan-nvidia-qp26
        // Ideally 255 (0%), 128 (50%), 1 (100%) once av1_vulkan qp >= 26 is fixed upstream.
        QCOMPARE(av1.percentageToAbsoluteQuality(0), 25);
        QCOMPARE(av1.percentageToAbsoluteQuality(50), 13);
        QCOMPARE(av1.percentageToAbsoluteQuality(100), 1);
        // <<< END WORKAROUND: ffmpeg-av1-vulkan-nvidia-qp26
    }

    void testVulkanEncodeDecodeRoundtrip_data()
    {
        QTest::addColumn<std::shared_ptr<Encoder>>("encoder");
        QTest::addColumn<QByteArray>("avcodecEncoder");
        QTest::addColumn<VulkanUtils::Profile>("vulkanProfile");
        QTest::addColumn<AVCodecID>("codecId");

        QTest::addRow("h264_vulkan") << std::shared_ptr<Encoder>(new H264VulkanEncoder(Encoder::H264Profile::Main, m_produce.get()))
                                     << "h264_vulkan"_ba << VulkanUtils::Profile::H264Main << AV_CODEC_ID_H264;
        QTest::addRow("hevc_vulkan") << std::shared_ptr<Encoder>(new HEVCVulkanEncoder(m_produce.get()))
                                     << "hevc_vulkan"_ba << VulkanUtils::Profile::HEVCMain << AV_CODEC_ID_HEVC;
        QTest::addRow("av1_vulkan") << std::shared_ptr<Encoder>(new AV1VulkanEncoder(m_produce.get()))
                                    << "av1_vulkan"_ba << VulkanUtils::Profile::AV1Main << AV_CODEC_ID_AV1;
    }

    void testVulkanEncodeDecodeRoundtrip()
    {
#if LIBAVFILTER_VERSION_MAJOR < 12
        QSKIP("Skipping CPU-backed Vulkan roundtrip test on FFmpeg < 9 (requires DMA-BUF input)");
#else
        QFETCH(std::shared_ptr<Encoder>, encoder);
        QFETCH(QByteArray, avcodecEncoder);
        QFETCH(VulkanUtils::Profile, vulkanProfile);
        QFETCH(AVCodecID, codecId);

        if (!avcodec_find_encoder_by_name(avcodecEncoder.data())) {
            const QByteArray msg = QByteArrayLiteral("NOT TESTED: FFmpeg build does not include Vulkan encoder '") + avcodecEncoder + '\'';
            QSKIP(msg.constData());
        }
        if (!VulkanUtils::instance()->supportsProfile(vulkanProfile)) {
            const QByteArray msg = QByteArrayLiteral("NOT TESTED: GPU/driver does not advertise Vulkan Video encode support for '") + avcodecEncoder + '\'';
            QSKIP(msg.constData());
        }

        constexpr int kSize = 512;
        constexpr int kHalf = kSize / 2;

        // Build a 4-quadrant RGBA test pattern:
        //   Top-left:     Red   (235,  20,  20)
        //   Top-right:    Green ( 20, 235,  20)
        //   Bottom-left:  Blue  ( 20,  20, 235)
        //   Bottom-right: White (235, 235, 235)
        // This catches all-black output, R<->B channel swaps, and U<->V chroma swaps.
        QImage pattern(kSize, kSize, QImage::Format_RGBA8888_Premultiplied);
        for (int y = 0; y < kSize; ++y) {
            auto *row = pattern.scanLine(y);
            for (int x = 0; x < kSize; ++x) {
                uint8_t r = 20, g = 20, b = 20;
                if (y < kHalf && x < kHalf) {
                    r = 235;
                } else if (y < kHalf && x >= kHalf) {
                    g = 235;
                } else if (y >= kHalf && x < kHalf) {
                    b = 235;
                } else {
                    r = g = b = 235;
                }
                row[x * 4 + 0] = r;
                row[x * 4 + 1] = g;
                row[x * 4 + 2] = b;
                row[x * 4 + 3] = 255;
            }
        }

        m_produce->clearPackets();
        encoder->setQuality(90);
        QVERIFY(encoder->initialize(QSize(kSize, kSize)));

        for (int i = 0; i < 3; ++i) {
            PipeWireFrame frame;
            frame.format = SPA_VIDEO_FORMAT_RGBA;
            frame.presentationTimestamp = std::chrono::milliseconds(i * 33);
            frame.dataFrame = std::make_shared<PipeWireFrameData>(
                SPA_VIDEO_FORMAT_RGBA, pattern.bits(), pattern.size(), pattern.bytesPerLine(), new PipeWireFrameCleanupFunction([] {}));
            QVERIFY(encoder->filterFrame(frame));
            encoder->encodeFrame(10);
            encoder->receivePacket();
        }
        encoder->finish();
        encoder->receivePacket();

        const auto &packets = m_produce->packets();
        QVERIFY2(!packets.empty(), "Vulkan encoder produced no packets");

        const AVCodec *decoder = nullptr;
        if (codecId == AV_CODEC_ID_AV1) {
            // FFmpeg's built-in "av1" decoder is hwaccel-only; prefer libdav1d for software decode.
            decoder = avcodec_find_decoder_by_name("libdav1d");
        }
        if (!decoder) {
            decoder = avcodec_find_decoder(codecId);
        }
        if (!decoder || (codecId == AV_CODEC_ID_AV1 && std::strcmp(decoder->name, "av1") == 0)) {
            const QByteArray msg = QStringLiteral(
                                       "PARTIALLY TESTED ONLY: '%1' encoded %2 packet(s), but pixel decoding was NOT verified "
                                       "because this FFmpeg build has no software decoder for codec '%3' "
                                       "(install full FFmpeg / libdav1d to run full decode + color verification)")
                                       .arg(QLatin1String(avcodecEncoder))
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
        if (const AVCodecContext *encCtx = encoder->avCodecContext(); encCtx && encCtx->extradata && encCtx->extradata_size > 0) {
            decCtx->extradata = static_cast<uint8_t *>(av_mallocz(size_t(encCtx->extradata_size) + AV_INPUT_BUFFER_PADDING_SIZE));
            QVERIFY(decCtx->extradata != nullptr);
            std::memcpy(decCtx->extradata, encCtx->extradata, size_t(encCtx->extradata_size));
            decCtx->extradata_size = encCtx->extradata_size;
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
            while (avcodec_receive_frame(decCtx, decFrame) == 0) {
                gotDecodedFrame = true;
                break;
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

        // Convert decoded YUV frame to RGBA for pixel verification.
        QImage decoded(kSize, kSize, QImage::Format_RGBA8888_Premultiplied);
        SwsContext *sws = sws_getContext(
            decFrame->width, decFrame->height, static_cast<AVPixelFormat>(decFrame->format),
            kSize, kSize, AV_PIX_FMT_RGBA,
            SWS_BILINEAR, nullptr, nullptr, nullptr);
        QVERIFY(sws != nullptr);
        auto swsCleanup = qScopeGuard([&sws] {
            sws_freeContext(sws);
        });
        const int srcColorspace = (decFrame->colorspace == AVCOL_SPC_BT709 || decFrame->colorspace == AVCOL_SPC_UNSPECIFIED)
            ? SWS_CS_ITU709
            : SWS_CS_DEFAULT;
        const int srcRange = (decFrame->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
        sws_setColorspaceDetails(sws,
                                 sws_getCoefficients(srcColorspace), srcRange,
                                 sws_getCoefficients(SWS_CS_ITU709), 1,
                                 0, 1 << 16, 1 << 16);

        uint8_t *dstData[4] = {decoded.bits(), nullptr, nullptr, nullptr};
        int dstLinesize[4] = {int(decoded.bytesPerLine()), 0, 0, 0};
        QCOMPARE(sws_scale(sws, decFrame->data, decFrame->linesize, 0, decFrame->height, dstData, dstLinesize), kSize);

        auto checkQuadrant = [&](int x, int y, const char *label, bool wantR, bool wantG, bool wantB) {
            const uint8_t *px = decoded.constScanLine(y) + x * 4;
            const int r = px[0], g = px[1], b = px[2];
            const bool ok = (wantR ? r > 180 : r < 80)
                && (wantG ? g > 180 : g < 80)
                && (wantB ? b > 180 : b < 80);
            const QByteArray msg = QStringLiteral("%1 quadrant at (%2,%3) decoded as RGB(%4,%5,%6)")
                                       .arg(QLatin1String(label)).arg(x).arg(y).arg(r).arg(g).arg(b)
                                       .toUtf8();
            QVERIFY2(ok, msg.constData());
        };

        checkQuadrant(kHalf / 2, kHalf / 2, "Red (top-left)", true, false, false);
        checkQuadrant(kHalf + kHalf / 2, kHalf / 2, "Green (top-right)", false, true, false);
        checkQuadrant(kHalf / 2, kHalf + kHalf / 2, "Blue (bottom-left)", false, false, true);
        checkQuadrant(kHalf + kHalf / 2, kHalf + kHalf / 2, "White (bottom-right)", true, true, true);
        qInfo() << "Verified" << kSize << "x" << kSize << "RGBW encode/decode roundtrip for" << avcodecEncoder
                << "using FFmpeg decoder" << decoder->name << "(" << packets.size() << "packets)";
#endif
    }

private:
    std::unique_ptr<TestProduce> m_produce;
};

QTEST_MAIN(TestEncoder)

#include "TestEncoder.moc"
