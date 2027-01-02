#include "3FP/Hdr/HdrProcessor.h"

extern "C" {
#include <libavcodec/codec_id.h>
#include <libavcodec/codec_par.h>
#include <libavutil/frame.h>
#include <libavutil/hdr_dynamic_metadata.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
}

#include <cmath>
#include <cstdio>
#include <memory>

namespace {

int failures = 0;

void Check(const char* label, const bool condition) {
    if (!condition) {
        ++failures;
        std::printf("FAIL: %s\n", label);
    } else {
        std::printf("ok: %s\n", label);
    }
}

struct ParamsDeleter {
    void operator()(AVCodecParameters* value) const noexcept {
        avcodec_parameters_free(&value);
    }
};
using ParamsPtr = std::unique_ptr<AVCodecParameters, ParamsDeleter>;

struct FrameDeleter {
    void operator()(AVFrame* value) const noexcept { av_frame_free(&value); }
};
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;

ParamsPtr MakeParams(const AVColorTransferCharacteristic transfer) {
    ParamsPtr params(avcodec_parameters_alloc());
    params->codec_type = AVMEDIA_TYPE_VIDEO;
    params->codec_id = AV_CODEC_ID_HEVC;
    params->width = 1920;
    params->height = 1080;
    params->format = AV_PIX_FMT_YUV420P10LE;
    params->bits_per_raw_sample = 10;
    params->color_trc = transfer;
    return params;
}

FramePtr MakeFrame(const AVColorTransferCharacteristic transfer,
    const bool withHdr10Plus, const bool toneMapping) {
    FramePtr frame(av_frame_alloc());
    frame->width = 1920;
    frame->height = 1080;
    frame->format = AV_PIX_FMT_YUV420P10LE;
    frame->color_trc = transfer;
    if (withHdr10Plus) {
        auto* const plus = av_dynamic_hdr_plus_create_side_data(frame.get());
        if (plus == nullptr) return {};
        plus->application_version = 1;
        plus->num_windows = 1;
        auto& window = plus->params[0];
        for (auto& channel : window.maxscl) channel = AVRational{7230, 100000};
        window.average_maxrgb = AVRational{3000, 100000};
        window.fraction_bright_pixels = AVRational{0, 1};
        window.num_distribution_maxrgb_percentiles = 0;
        window.color_saturation_mapping_flag = 0;
        window.tone_mapping_flag = toneMapping ? 1 : 0;
        window.knee_point_x = AVRational{0, 1};
        window.knee_point_y = AVRational{0, 1};
        window.num_bezier_curve_anchors = 0;
    }
    return frame;
}

FFF3FPHdrDynamicMetadataEntry MakeInjectedEntry() {
    FFF3FPHdrDynamicMetadataEntry entry{};
    entry.size = sizeof(entry);
    entry.version = 1;
    entry.frameIndex = 0;
    entry.numWindows = 1;
    auto& window = entry.windows[0];
    window.upperLeftX = 0.0f;
    window.upperLeftY = 0.0f;
    window.lowerRightX = 1.0f;
    window.lowerRightY = 1.0f;
    window.maxScl[0] = window.maxScl[1] = window.maxScl[2] = 0.1f;
    window.averageMaxRgb = 0.05f;
    window.fractionBrightPixels = 0.0f;
    window.toneMappingFlag = 1;
    window.kneePointX = 0.0f;
    window.kneePointY = 0.0f;
    window.numCurveAnchors = 0;
    entry.targetedDisplayNits = 0.0f;
    return entry;
}

void TestHdr10PlusHoldExpiresToStatic() {
    HdrProcessor processor;
    auto params = MakeParams(AVCOL_TRC_SMPTE2084);
    processor.ConfigureStream(params.get());

    auto fresh = MakeFrame(AVCOL_TRC_SMPTE2084, true, true);
    const auto freshState = processor.ProcessFrame(fresh.get(), 0.0f, 100.0f, 0);
    Check("HDR10+ fresh parses dynamic metadata",
        freshState.format == FFF3FPHdrFormat::Hdr10Plus &&
        freshState.dynamicMetadata &&
        freshState.dynamic.kind == HdrMetadataKind::Hdr10Plus);
    Check("HDR10+ fresh peak comes from maxscl",
        freshState.sourcePeakNits > 700.0f && freshState.sourcePeakNits < 750.0f);

    auto state = freshState;
    for (int index = 1; index <= 61; ++index) {
        auto blank = MakeFrame(AVCOL_TRC_SMPTE2084, false, false);
        state = processor.ProcessFrame(blank.get(), 0.0f, 100.0f, index);
    }
    const auto stream = processor.StreamState();
    Check("HDR10+ hold timeout clears frame state",
        state.format == FFF3FPHdrFormat::Hdr10 &&
        state.processingPath == FFF3FPHdrProcessingPath::StaticHdr10 &&
        !state.dynamicMetadata &&
        state.dynamic.kind == HdrMetadataKind::None);
    Check("HDR10+ hold timeout clears stream state",
        stream.format == FFF3FPHdrFormat::Hdr10 &&
        stream.processingPath == FFF3FPHdrProcessingPath::StaticHdr10 &&
        !stream.dynamicMetadata &&
        stream.dynamic.kind == HdrMetadataKind::None);
    Check("HDR10+ hold timeout no longer requires dynamic shader",
        !processor.RequiresMetadataAwareShader());
}

void TestHdr10PlusWithoutCurveIsMarkedBlocking() {
    HdrProcessor processor;
    auto params = MakeParams(AVCOL_TRC_SMPTE2084);
    processor.ConfigureStream(params.get());
    auto frame = MakeFrame(AVCOL_TRC_SMPTE2084, true, false);
    const auto state = processor.ProcessFrame(frame.get(), 0.0f, 100.0f, 0);
    Check("HDR10+ tone_mapping_flag=0 reports blocking degrade",
        state.format == FFF3FPHdrFormat::Hdr10Plus &&
        state.dynamicMetadata &&
        state.dynamic.degrade == HdrMetadataDegrade::ToneMappingAbsent &&
        IsBlockingDegrade(state.dynamic.degrade));
}

void TestConfigureStreamDropsInjectedRuntimeState() {
    HdrProcessor processor;
    auto pq = MakeParams(AVCOL_TRC_SMPTE2084);
    auto hlg = MakeParams(AVCOL_TRC_ARIB_STD_B67);

    // Establish an uninjected PQ frame at index 0.
    processor.ConfigureStream(pq.get());
    auto pqFrame = MakeFrame(AVCOL_TRC_SMPTE2084, false, false);
    processor.ProcessFrame(pqFrame.get(), 0.0f, 100.0f, 0);

    // Switch tracks: the previous track's uninjected frame and lookup index
    // must not be restored by a table reapply/clear.
    processor.ConfigureStream(hlg.get());
    processor.SetInjectedMetadata(nullptr, 0);
    const auto afterClear = processor.State();
    Check("track switch does not restore previous track frame state",
        afterClear.format == FFF3FPHdrFormat::Hlg &&
        afterClear.processingPath == FFF3FPHdrProcessingPath::HlgDisplayMapped);

    // Injected metadata active on one track must be cleared by the next track
    // until that track's own first frame resolves the table again.
    const auto entry = MakeInjectedEntry();
    Check("injected table install accepted",
        processor.SetInjectedMetadata(&entry, 1) == FFFResult::Success);
    auto hlgFrame = MakeFrame(AVCOL_TRC_ARIB_STD_B67, false, false);
    const auto injected = processor.ProcessFrame(hlgFrame.get(), 0.0f, 100.0f, 0);
    Check("injected frame becomes active",
        injected.processingPath == FFF3FPHdrProcessingPath::Hdr10PlusDynamic &&
        processor.InjectedMetadataActive());

    auto pqAgain = MakeParams(AVCOL_TRC_SMPTE2084);
    processor.ConfigureStream(pqAgain.get());
    Check("track switch clears injected active flag", !processor.InjectedMetadataActive());
    std::shared_ptr<const FFF3FPColorTransformPayload> transform;
    Check("track switch clears active color transform",
        !processor.ActiveColorTransform(transform));
}

}  // namespace

int main() {
    TestHdr10PlusHoldExpiresToStatic();
    TestHdr10PlusWithoutCurveIsMarkedBlocking();
    TestConfigureStreamDropsInjectedRuntimeState();
    if (failures != 0) {
        std::printf("FAIL: %d HDR processor case(s)\n", failures);
        return 1;
    }
    std::printf("PASS: HDR processor metadata state\n");
    return 0;
}
