// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Arjen Hiemstra <ahiemstra@heimr.nl>

#include <QScopeGuard>
#include <QtTest>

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
#include <libavutil/hwcontext.h>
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

Q_DECLARE_METATYPE(std::optional<VulkanUtils::Profile>)

class TestProduce : public PipeWireProduce
{
public:
    TestProduce()
        : PipeWireProduce(PipeWireBaseEncodedStream::Encoder::NoEncoder, 0, 0, 0, Fraction{.numerator = 1, .denominator = 24})
    {
    }

    void processPacket([[maybe_unused]] AVPacket *packet) override
    {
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
        QCOMPARE(av1.percentageToAbsoluteQuality(0), 255);
        QCOMPARE(av1.percentageToAbsoluteQuality(50), 128);
        QCOMPARE(av1.percentageToAbsoluteQuality(100), 1);
    }

    void testVulkanGpuFilterGraph()
    {
        if (!avfilter_get_by_name("libplacebo")) {
            QSKIP("Skipping because libplacebo filter is not available");
        }

        AVBufferRef *vkDevice = nullptr;
        if (av_hwdevice_ctx_create(&vkDevice, AV_HWDEVICE_TYPE_VULKAN, "0", nullptr, 0) < 0) {
            QSKIP("Skipping because no Vulkan device could be opened");
        }
        auto vkCleanup = qScopeGuard([&vkDevice] {
            av_buffer_unref(&vkDevice);
        });

        AVFilterGraph *graph = avfilter_graph_alloc();
        QVERIFY(graph != nullptr);
        auto graphCleanup = qScopeGuard([&graph] {
            avfilter_graph_free(&graph);
        });

        AVFilterContext *src = nullptr;
        AVFilterContext *sink = nullptr;
        QCOMPARE(avfilter_graph_create_filter(&src, avfilter_get_by_name("buffer"), "in", "width=512:height=512:pix_fmt=bgr0:time_base=1/1000", nullptr, graph),
                 0);
        QCOMPARE(avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, graph), 0);

        AVFilterContext *upload = avfilter_graph_alloc_filter(graph, avfilter_get_by_name("hwupload"), "upload");
        QVERIFY(upload != nullptr);
        upload->hw_device_ctx = av_buffer_ref(vkDevice);
        QCOMPARE(avfilter_init_str(upload, nullptr), 0);

        AVFilterContext *placebo = avfilter_graph_alloc_filter(graph, avfilter_get_by_name("libplacebo"), "placebo");
        QVERIFY(placebo != nullptr);
        placebo->hw_device_ctx = av_buffer_ref(vkDevice);
        QCOMPARE(avfilter_init_str(placebo, "format=nv12:colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=full:peak_detect=false:dithering=none"), 0);

        QCOMPARE(avfilter_link(src, 0, upload, 0), 0);
        QCOMPARE(avfilter_link(upload, 0, placebo, 0), 0);
        QCOMPARE(avfilter_link(placebo, 0, sink, 0), 0);

        QCOMPARE(avfilter_graph_config(graph, nullptr), 0);

        AVFrame *inFrame = av_frame_alloc();
        QVERIFY(inFrame != nullptr);
        auto inCleanup = qScopeGuard([&inFrame] {
            av_frame_free(&inFrame);
        });
        inFrame->format = AV_PIX_FMT_BGR0;
        inFrame->width = 512;
        inFrame->height = 512;
        inFrame->pts = 0;
        inFrame->duration = 16;
        QCOMPARE(av_frame_get_buffer(inFrame, 32), 0);
        std::memset(inFrame->data[0], 0x40, size_t(inFrame->linesize[0]) * 512);

        QCOMPARE(av_buffersrc_write_frame(src, inFrame), 0);

        AVFrame *outFrame = av_frame_alloc();
        QVERIFY(outFrame != nullptr);
        auto outCleanup = qScopeGuard([&outFrame] {
            av_frame_free(&outFrame);
        });
        // libplacebo's pl_queue needs either a subsequent frame or EOF to finalize
        // frame 0's duration when fps=none; flush with EOF or a second frame.
        int ret = av_buffersink_get_frame(sink, outFrame);
        if (ret == AVERROR(EAGAIN)) {
            inFrame->pts = 16;
            QCOMPARE(av_buffersrc_write_frame(src, inFrame), 0);
            ret = av_buffersink_get_frame(sink, outFrame);
        }
        QCOMPARE(ret, 0);
        QCOMPARE(outFrame->format, int(AV_PIX_FMT_VULKAN));
        QVERIFY(outFrame->hw_frames_ctx != nullptr);
        auto *hwFrames = reinterpret_cast<AVHWFramesContext *>(outFrame->hw_frames_ctx->data);
        QCOMPARE(hwFrames->sw_format, AV_PIX_FMT_NV12);
    }

private:
    std::unique_ptr<TestProduce> m_produce;
};

QTEST_MAIN(TestEncoder)

#include "TestEncoder.moc"
