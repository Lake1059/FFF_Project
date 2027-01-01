// Bridge test: AVFrame 5.1 -> SpatialFrame -> SpatialEngine -> AVFrame.
// This is the seam PlayerSession uses before tempo/WASAPI.

#include "3FP/Audio/SpatialAudioBridge.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
}

namespace {

int failures = 0;

void Check(const bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "[spatial-bridge-test] FAIL: %s\n", what);
    ++failures;
}

AVFrame* Make51Frame() {
    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) return nullptr;
    frame->format = AV_SAMPLE_FMT_FLTP;
    frame->sample_rate = 48000;
    frame->nb_samples = 16;
    av_channel_layout_default(&frame->ch_layout, 6);
    if (av_frame_get_buffer(frame, 32) < 0) {
        av_frame_free(&frame);
        return nullptr;
    }
    for (int channel = 0; channel < 6; ++channel) {
        auto* plane = reinterpret_cast<float*>(frame->extended_data[channel]);
        for (int sample = 0; sample < frame->nb_samples; ++sample) {
            plane[sample] = static_cast<float>(channel + 1);
        }
    }
    return frame;
}

void TestProgrammeTapAndBatch() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 2, error, false) && !bridge.Config().headphone,
        "stereo speakers explicitly bypass headphones");
    Check(!bridge.Configure(48000, 6, error, true), "invalid headphone endpoint rejected");
    AVFrame* pcm = av_frame_alloc();
    Check(pcm != nullptr, "allocate packed PCM");
    if (!pcm) return;
    pcm->format = AV_SAMPLE_FMT_S16;
    pcm->sample_rate = 44100;
    pcm->nb_samples = 17640;
    pcm->pts = 101;
    av_channel_layout_default(&pcm->ch_layout, 2);
    if (av_frame_get_buffer(pcm, 32) < 0) {
        Check(false, "allocate packed PCM data");
        av_frame_free(&pcm);
        return;
    }
    auto* samples = reinterpret_cast<std::int16_t*>(pcm->data[0]);
    std::vector<std::int16_t> original(2 * pcm->nb_samples);
    for (int i = 0; i < 2 * pcm->nb_samples; ++i)
        samples[i] = original[i] = static_cast<std::int16_t>(16384 * std::sin(0.07 * i));
    Check(!bridge.ShouldProcess(pcm) && bridge.MeasurePcm(pcm), "direct stereo feeds reference");
    bool unchanged = pcm->pts == 101 && pcm->format == AV_SAMPLE_FMT_S16 && !pcm->metadata;
    for (std::size_t i = 0; i < original.size(); ++i) unchanged &= original[i] == samples[i];
    Check(unchanged, "integer PCM samples and metadata unchanged");
    Check(bridge.ProgrammeSampleRate() == 44100 && bridge.ProgrammeChannels() == 2 &&
        bridge.ProgrammeMeters().blockCount == 1, "native PCM rate and 400 ms gate");
    bridge.FlushTruePeak();
    const auto drained = bridge.ProgrammeMeters();
    Check(drained.maxTruePeakDbtp >= drained.samplePeakDbfs && drained.blockCount == 1,
        "EOS drains only FIR");
    bridge.SetProgrammeEnabled(false);
    Check(!bridge.MeasurePcm(pcm) && !bridge.ProgrammeChannels(), "unsubscribe clears programme");
    bridge.SetProgrammeEnabled(true);

    constexpr int frames = 9600;
    std::vector<float> tone(frames);
    for (int i = 0; i < frames; ++i) tone[i] = 0.25f * std::sin(0.13f * i);
    const float* planes[] = {tone.data(), tone.data()};
    SpatialFrame scene;
    scene.sampleRate = 48000;
    scene.frames = frames;
    SpatialElement element;
    element.id = 19;
    element.layout = LayoutId::Stereo;
    element.channels = 2;
    element.frames = frames;
    element.planar = planes;
    scene.elements.push_back(element);
    bridge.BeginSpatialBatch();
    auto* first = bridge.ProcessSpatialFrame(scene, error);
    Check(first && !bridge.MeasurePcm(first), "marked trial frame cannot feed PCM tap");
    av_frame_free(&first);
    scene.elements.front().frames = 0;
    auto* failed = bridge.ProcessSpatialFrame(scene, error);
    Check(!failed, "partial batch render fails");
    av_frame_free(&failed);
    bridge.DiscardSpatialBatch();
    Check(!bridge.ProgrammeChannels() && bridge.ElementMeters().empty() &&
        bridge.ElementLoudness().empty() && bridge.Snapshot().elements.empty() &&
        !bridge.Meters().channelCount, "discard publishes no trial state");
    Check(bridge.MeasurePcm(pcm) && bridge.ProgrammeMeters().blockCount == 1 &&
        bridge.ProgrammeChannels() == 2, "fallback counts original PCM once");
    av_frame_free(&pcm);
    scene.elements.front().frames = frames;
    bridge.BeginSpatialBatch();
    for (int i = 0; i < 2; ++i) {
        scene.pts = static_cast<std::int64_t>(i) * 2'000'000;
        auto* rendered = bridge.ProcessSpatialFrame(scene, error);
        Check(rendered && bridge.ProgrammeChannels() == 2, "previous reference visible while pending");
        av_frame_free(&rendered);
    }
    bridge.CommitSpatialBatch();
    bridge.CommitSpatialBatch();
    Check(bridge.ProgrammeChannels() == 12 && bridge.ProgrammeMeters().blockCount == 1 &&
        bridge.ElementMeters().size() == 1 && bridge.LoudnessMeters().blockCount == 1,
        "commit integrates only accepted frames exactly once");
}

void TestResampledProgrammeCallbacks() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 2, error, false), "configure resampled programme callbacks");
    constexpr std::uint32_t inputFrames = 8820;
    std::vector<float> tone(inputFrames);
    for (std::uint32_t i = 0; i < inputFrames; ++i) tone[i] = 0.25f * std::sin(0.09f * i);
    const float* planes[] = {tone.data(), tone.data()};
    SpatialFrame scene;
    scene.sampleRate = 44100;
    scene.frames = inputFrames;
    SpatialElement element;
    element.id = 27;
    element.layout = LayoutId::Stereo;
    element.channels = 2;
    element.frames = inputFrames;
    element.planar = planes;
    scene.elements.push_back(element);
    struct Reference { std::int64_t pts; std::uint32_t frames; };
    std::vector<Reference> references;
    std::size_t callbacks = 0;
    const ProgrammeFrameCallback capture = [&](const std::int64_t pts,
        const std::uint32_t frames, const std::uint32_t rate, const std::uint32_t channels,
        const LoudnessSnapshot& snapshot) {
        const auto index = callbacks++;
        Check(index < references.size(), "bridge callback corresponds to an accepted source frame");
        if (index < references.size())
            Check(pts == references[index].pts && frames == references[index].frames &&
                rate == 44100 && channels == 12,
                "bridge callback keeps source PTS, rate and sample interval before endpoint resampling");
        Check(snapshot.channelCount == channels && bridge.ProgrammeSampleRate() == rate &&
            bridge.ProgrammeMeters().blockCount == snapshot.blockCount,
            "bridge callback can read its newly committed programme snapshot");
    };
    bridge.BeginSpatialBatch();
    for (int i = 0; i < 3; ++i) {
        scene.pts = 40'000'000'000LL + i * 2'000'000LL;
        references.push_back({scene.pts, inputFrames});
        auto* output = bridge.ProcessSpatialFrame(scene, error);
        Check(output != nullptr, "render resampled pending reference");
        if (output) {
            Check(output->sample_rate == 48000 && output->ch_layout.nb_channels == 2 &&
                output->nb_samples != inputFrames,
                "resampled monitor output retains endpoint geometry");
        }
        av_frame_free(&output);
    }
    Check(!callbacks && !bridge.ProgrammeChannels(), "resampled trial remains unpublished before adoption");
    bridge.CommitSpatialBatch(capture);
    Check(callbacks == 3 && references.size() == 3 && bridge.ProgrammeMeters().valid,
        "resampled accepted batch emits every source reference and advances programme gating");
    bridge.CommitSpatialBatch(capture);
    Check(callbacks == 3, "bridge repeated commit emits no duplicate callbacks");
    const auto committedBlocks = bridge.ProgrammeMeters().blockCount;
    bridge.BeginSpatialBatch();
    auto* pending = bridge.ProcessSpatialFrame(scene, error);
    Check(pending != nullptr, "render resampled reference before partial rejection");
    av_frame_free(&pending);
    scene.elements.front().frames = 0;
    auto* failed = bridge.ProcessSpatialFrame(scene, error);
    Check(!failed, "reject empty resampled element after a pending reference");
    av_frame_free(&failed);
    bridge.DiscardSpatialBatch();
    bridge.CommitSpatialBatch(capture);
    Check(callbacks == 3 && bridge.ProgrammeMeters().blockCount == committedBlocks,
        "discarded resampled references never reach programme callbacks or gating");
}

void TestPcmIdentityRollbackAndRecovery() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 2, error, false), "configure PCM identity recovery bridge");
    AVFrame* pcm = av_frame_alloc();
    Check(pcm != nullptr, "allocate PCM identity fixture");
    if (!pcm) return;
    pcm->format = AV_SAMPLE_FMT_FLTP;
    pcm->sample_rate = 44100;
    pcm->nb_samples = 17640;
    av_channel_layout_default(&pcm->ch_layout, 2);
    if (av_frame_get_buffer(pcm, 32) < 0) {
        Check(false, "allocate PCM identity source planes");
        av_frame_free(&pcm);
        return;
    }
    for (int channel = 0; channel < 2; ++channel)
        for (int i = 0; i < pcm->nb_samples; ++i)
            reinterpret_cast<float*>(pcm->extended_data[channel])[i] =
                0.25f * std::sin(0.09f * i);
    constexpr std::int64_t origin = 60'000'000'000LL;
    struct Reference { std::int64_t pts; std::uint32_t frames; std::uint64_t revision; };
    std::vector<Reference> adopted;
    const ProgrammeFrameCallback capture = [&](const std::int64_t pts,
        const std::uint32_t frames, const std::uint32_t rate, const std::uint32_t channels,
        const LoudnessSnapshot& snapshot) {
        Check(rate == 44100 && channels == 2 && snapshot.channelCount == 2,
            "PCM callback keeps native source geometry");
        adopted.push_back({pts, frames, bridge.ProgrammeRevision()});
    };
    Check(bridge.MeasurePcm(pcm, origin, capture) && adopted.size() == 1,
        "accept timed native PCM reference");
    const auto revision = bridge.ProgrammeRevision();
    const auto blocks = bridge.ProgrammeMeters().blockCount;
    const auto setEqualWeightMap = [&] {
        av_channel_layout_uninit(&pcm->ch_layout);
        Check(av_channel_layout_from_mask(&pcm->ch_layout,
            AV_CH_FRONT_LEFT_OF_CENTER | AV_CH_FRONT_RIGHT_OF_CENTER) >= 0,
            "select a distinct equal-weight source map");
    };
    setEqualWeightMap();
    bridge.BeginSpatialBatch();
    Check(bridge.MeasurePcm(pcm, origin, capture), "stage equal-weight source identity change");
    bridge.DiscardSpatialBatch();
    av_channel_layout_uninit(&pcm->ch_layout);
    av_channel_layout_default(&pcm->ch_layout, 2);
    Check(bridge.MeasurePcm(pcm, origin, capture) && adopted.size() == 1 &&
        bridge.ProgrammeRevision() == revision && bridge.ProgrammeMeters().blockCount == blocks,
        "discard restores source-map cache so a replay remains suppressed");
    setEqualWeightMap();
    bridge.BeginSpatialBatch();
    Check(bridge.MeasurePcm(pcm, origin, capture), "stage source-map change before device loss");
    bridge.Reset(true);
    Check(bridge.Configure(96000, 6, error, false), "recover PCM bridge on a new endpoint");
    av_channel_layout_uninit(&pcm->ch_layout);
    av_channel_layout_default(&pcm->ch_layout, 2);
    Check(bridge.MeasurePcm(pcm, origin, capture) && adopted.size() == 1 &&
        bridge.ProgrammeRevision() == revision && bridge.ProgrammeSampleRate() == 44100 &&
        bridge.ProgrammeMeters().blockCount == blocks,
        "recovery rolls back interrupted map change and preserves source coverage");
    Check(bridge.MeasurePcm(pcm, origin + 2'000'000, capture) && adopted.size() == 2 &&
        adopted.back().pts == origin + 4'000'000 && adopted.back().frames == 8820 &&
        adopted.back().revision == revision,
        "PCM recovery callback describes only the new source suffix");
    setEqualWeightMap();
    Check(bridge.MeasurePcm(pcm, origin, capture) && adopted.size() == 3 &&
        adopted.back().frames == 17640 && adopted.back().revision > revision,
        "accepted equal-weight map change starts a fresh source identity");
    LoudnessSnapshot tail;
    Check(bridge.TakeProgrammeTail(tail) && tail.channelCount == 2 && tail.blockCount == 3 &&
        !bridge.TakeProgrammeTail(tail), "bridge forwards the prior source tail exactly once");
    av_frame_free(&pcm);
}

void TestStandaloneSpatialReferenceAdoption() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 2, error, false), "configure standalone reference adoption");
    constexpr std::uint32_t frames = 8820;
    std::vector<float> tone(frames);
    for (std::uint32_t i = 0; i < frames; ++i) tone[i] = 0.25f * std::sin(0.09f * i);
    const float* planes[] = {tone.data(), tone.data()};
    SpatialFrame frame;
    frame.sampleRate = 44100;
    frame.frames = frames;
    frame.pts = 70'000'000'000LL;
    SpatialElement element;
    element.id = 81;
    element.layout = LayoutId::Stereo;
    element.channels = 2;
    element.frames = frames;
    element.planar = planes;
    frame.elements.push_back(element);
    std::size_t callbacks = 0;
    const ProgrammeFrameCallback capture = [&](const std::int64_t pts,
        const std::uint32_t count, const std::uint32_t rate, const std::uint32_t channels,
        const LoudnessSnapshot&) {
        Check(pts == frame.pts && count == frames && rate == 44100 && channels == 12,
            "standalone spatial callback reports the original source reference");
        ++callbacks;
    };
    frame.elements.front().frames = frames - 1;
    auto* output = bridge.ProcessSpatialFrame(frame, error, capture);
    Check(!output && !callbacks && !bridge.ProgrammeChannels() &&
        bridge.ElementLoudness().empty() && bridge.Snapshot().elements.empty(),
        "standalone short source rejection publishes no programme or monitor state");
    av_frame_free(&output);
    frame.elements.front().frames = frames;
    output = bridge.ProcessSpatialFrame(frame, error, capture);
    Check(output && callbacks == 1 && bridge.ProgrammeSampleRate() == 44100,
        "standalone adopted frame emits its deferred callback");
    av_frame_free(&output);
    const auto revision = bridge.ProgrammeRevision();
    bridge.Reset(true);
    Check(bridge.Configure(96000, 6, error, false), "recover standalone spatial endpoint");
    output = bridge.ProcessSpatialFrame(frame, error, capture);
    Check(output && callbacks == 1 && bridge.ProgrammeRevision() == revision,
        "standalone spatial replay renders without recounting programme");
    av_frame_free(&output);
    frame.pts += 2'000'000;
    output = bridge.ProcessSpatialFrame(frame, error, capture);
    Check(output && callbacks == 2 && bridge.ProgrammeMeters().blockCount == 1 &&
        bridge.ProgrammeRevision() == revision && bridge.ProgrammeSampleRate() == 44100,
        "new spatial interval continues native-rate gating after endpoint recovery");
    av_frame_free(&output);
}

void TestProgrammeTimingAndKindForwarding() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 2, error, false), "configure timing and reference kind forwarding");
    AVFrame* pcm = av_frame_alloc();
    Check(pcm != nullptr, "allocate timing boundary PCM");
    if (!pcm) return;
    pcm->format = AV_SAMPLE_FMT_FLTP;
    pcm->sample_rate = 48000;
    pcm->nb_samples = 4800;
    av_channel_layout_default(&pcm->ch_layout, 2);
    if (av_frame_get_buffer(pcm, 32) < 0) {
        Check(false, "allocate timing boundary PCM planes");
        av_frame_free(&pcm);
        return;
    }
    std::vector<float> tone(pcm->nb_samples);
    for (int i = 0; i < pcm->nb_samples; ++i) tone[i] = 0.2f * std::sin(0.13f * i);
    for (int channel = 0; channel < 2; ++channel)
        for (int i = 0; i < pcm->nb_samples; ++i)
            reinterpret_cast<float*>(pcm->extended_data[channel])[i] = tone[i];
    struct Reference {
        std::int64_t pts;
        std::uint64_t revision, epoch, tailRevision;
        bool hasTail;
    };
    std::vector<Reference> adopted;
    const ProgrammeFrameCallback capture = [&](const std::int64_t pts,
        const std::uint32_t frames, const std::uint32_t rate, const std::uint32_t channels,
        const LoudnessSnapshot& snapshot) {
        LoudnessSnapshot tail;
        std::uint64_t tailRevision = 0;
        const auto hasTail = bridge.TakeProgrammeTail(tail, tailRevision);
        Check(frames == 4800 && rate == 48000 && channels == 2 && snapshot.channelCount == 2,
            "bridge forwards original source geometry at timing boundaries");
        adopted.push_back({pts, bridge.ProgrammeRevision(), bridge.ProgrammeEpoch(),
            tailRevision, hasTail});
    };
    Check(bridge.MeasurePcm(pcm, 0, capture), "adopt timed PCM before unknown source time");
    const auto timedRevision = bridge.ProgrammeRevision();
    const auto epoch = bridge.ProgrammeEpoch();
    constexpr std::int64_t unknown = std::numeric_limits<std::int64_t>::min();
    bridge.BeginSpatialBatch();
    Check(bridge.MeasurePcm(pcm, unknown, capture), "stage untimed PCM bridge reference");
    bridge.DiscardSpatialBatch();
    Check(adopted.size() == 1 && bridge.ProgrammeRevision() == timedRevision &&
        bridge.ProgrammeEpoch() == epoch, "bridge discard preserves timing identity and reset epoch");
    Check(bridge.MeasurePcm(pcm, unknown, capture) && adopted.size() == 2 &&
        adopted.back().pts == unknown && adopted.back().hasTail &&
        adopted.back().tailRevision == timedRevision && adopted.back().revision > timedRevision &&
        adopted.back().epoch == epoch,
        "bridge untimed callback drains the timed predecessor with its original revision");
    const auto untimedRevision = bridge.ProgrammeRevision();
    Check(bridge.MeasurePcm(pcm, 0, capture) && adopted.size() == 3 &&
        !adopted.back().hasTail && adopted.back().revision > untimedRevision &&
        adopted.back().epoch == epoch + 1,
        "bridge restores known time as a new group without exporting unknown peak tails");
    const auto restoredRevision = bridge.ProgrammeRevision();
    Check(bridge.MeasurePcm(pcm, 0, capture) && adopted.size() == 3,
        "bridge replay suppression restarts from the restored known source");

    const float* planes[] = {tone.data(), tone.data()};
    SpatialFrame scene;
    scene.sampleRate = 48000;
    scene.frames = 4800;
    scene.preSpatialized = PreSpatializedMode::Bed;
    SpatialElement element;
    element.id = 91;
    element.layout = LayoutId::Unknown;
    element.channels = 2;
    element.frames = 4800;
    element.planar = planes;
    scene.elements.push_back(element);
    bridge.BeginSpatialBatch();
    auto* output = bridge.ProcessSpatialFrame(scene, error, capture);
    Check(output != nullptr, "render equal-geometry trial spatial reference");
    av_frame_free(&output);
    bridge.DiscardSpatialBatch();
    Check(bridge.MeasurePcm(pcm, 0, capture) && adopted.size() == 3 &&
        bridge.ProgrammeRevision() == restoredRevision,
        "discarded spatial bridge reference preserves accepted PCM kind and coverage");
    output = bridge.ProcessSpatialFrame(scene, error, capture);
    Check(output && adopted.size() == 4 && adopted.back().revision > restoredRevision &&
        adopted.back().hasTail && adopted.back().tailRevision == restoredRevision &&
        adopted.back().epoch == epoch + 1,
        "bridge accepted spatial reference splits matching PCM geometry at the same PTS");
    av_frame_free(&output);
    const auto spatialRevision = bridge.ProgrammeRevision();
    Check(bridge.MeasurePcm(pcm, 0, capture) && adopted.size() == 5 &&
        adopted.back().revision > spatialRevision && adopted.back().hasTail &&
        adopted.back().tailRevision == spatialRevision && adopted.back().epoch == epoch + 1,
        "bridge fallback PCM splits adopted spatial reference kind and retains tail provenance");
    av_frame_free(&pcm);
}

void TestElementLoudnessSubscriptionForwarding() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 2, error, false), "configure element subscription bridge");
    constexpr std::uint32_t frames = 4800;
    std::vector<float> tone(frames);
    for (std::uint32_t i = 0; i < frames; ++i) tone[i] = 0.25f * std::sin(0.13f * i);
    const float* planes[] = {tone.data(), tone.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = frames;
    SpatialElement element;
    element.id = 89;
    element.layout = LayoutId::Stereo;
    element.channels = 2;
    element.frames = frames;
    element.planar = planes;
    frame.elements.push_back(element);
    const auto render = [&] {
        auto* output = bridge.ProcessSpatialFrame(frame, error);
        Check(output != nullptr, "render subscribed element through bridge");
        av_frame_free(&output);
        frame.pts += 1'000'000;
    };
    for (int i = 0; i < 8; ++i) render();
    Check(bridge.ElementLoudness().empty() && bridge.ElementMeters().size() == 1 &&
        bridge.ElementMeters().front().peak > 0.24f,
        "bridge defaults to lightweight element activity without detailed loudness");
    Check(bridge.ProgrammeMeters().valid && bridge.LoudnessMeters().valid,
        "bridge default leaves programme and monitor meters running");
    bridge.SetElementLoudnessEnabled(true);
    for (auto& sample : tone) sample *= 0.1f;
    render();
    auto detail = bridge.ElementLoudness();
    Check(detail.size() == 1 && !detail.front().valid && !detail.front().blockCount &&
        detail.front().truePeakDbtp < -30.0f,
        "bridge enable starts detailed partial window at subscription time");
    bridge.SetElementLoudnessEnabled(true);
    for (int i = 0; i < 3; ++i) render();
    detail = bridge.ElementLoudness();
    Check(detail.size() == 1 && detail.front().valid && detail.front().blockCount == 1,
        "bridge repeated enable preserves accumulating detail");
    const auto programmeBefore = bridge.ProgrammeMeters().blockCount;
    const auto monitorBefore = bridge.LoudnessMeters().blockCount;
    bridge.SetElementLoudnessEnabled(false);
    bridge.FlushTruePeak();
    Check(bridge.ElementLoudness().empty() &&
        bridge.ProgrammeMeters().blockCount == programmeBefore &&
        bridge.LoudnessMeters().blockCount == monitorBefore,
        "bridge disable and EOS clear detail without resetting other measurement gates");
    bridge.BeginSpatialBatch();
    render();
    bridge.SetElementLoudnessEnabled(true);
    bridge.CommitSpatialBatch();
    Check(bridge.ElementLoudness().empty(),
        "bridge commit cannot backfill detail rendered before subscription");
    bridge.BeginSpatialBatch();
    for (int i = 0; i < 4; ++i) render();
    bridge.DiscardSpatialBatch();
    Check(bridge.ElementLoudness().empty(), "bridge discarded subscribed batch has no detailed history");
    bridge.BeginSpatialBatch();
    for (int i = 0; i < 4; ++i) render();
    bridge.CommitSpatialBatch();
    detail = bridge.ElementLoudness();
    Check(detail.size() == 1 && detail.front().valid && detail.front().blockCount == 1,
        "bridge accepted subscribed batch creates exactly its own detailed window");
    bridge.Reset(true);
    Check(bridge.ElementLoudness().empty(), "bridge endpoint reset clears detailed window");
    render();
    detail = bridge.ElementLoudness();
    Check(detail.size() == 1 && !detail.front().valid,
        "bridge endpoint reset preserves detail subscription and starts a fresh window");
    bridge.SetElementLoudnessEnabled(false);
    bridge.ResetMeters();
    render();
    Check(bridge.ElementLoudness().empty() && !bridge.ElementMeters().empty(),
        "bridge reset meters cannot recreate unsubscribed detail");
}

void TestHoaBridgeGolden() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 12, error, false), "configure HOA bridge golden");
    std::vector<std::vector<float>> data(9, std::vector<float>(9, 0.0f));
    std::vector<const float*> planes;
    for (unsigned c = 0; c < 9; ++c) {
        data[c][c] = 1.0f;
        planes.push_back(data[c].data());
    }
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 9;
    SpatialElement hoa;
    hoa.id = 79;
    hoa.type = ElementType::Hoa;
    hoa.channels = 9;
    hoa.frames = 9;
    hoa.planar = planes.data();
    hoa.hoaOrder = 2;
    frame.elements.push_back(hoa);
    // FC, LFE and TFL in 7.1.4: independent numeric SN3D goldens.
    const unsigned slots[] = {2, 3, 8};
    const float golden[][9] = {
        {1, 0, 0, 1, 0, 0, -0.5f, 0, 0.8660254038f},
        {0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, 0.5f, 0.7071067812f, 0.5f, 0.4330127019f,
            0.6123724357f, 0.25f, 0.6123724357f, 0}
    };
    for (const auto normalization : {HoaNormalization::SN3D, HoaNormalization::N3D}) {
        frame.elements.front().hoaNormalization = normalization;
        auto* output = bridge.ProcessSpatialFrame(frame, error);
        Check(output && output->format == AV_SAMPLE_FMT_FLTP &&
            output->ch_layout.nb_channels == 12 && output->nb_samples == 9,
            "HOA bridge preserves planar output shape");
        if (output && output->format == AV_SAMPLE_FMT_FLTP &&
            output->ch_layout.nb_channels == 12 && output->nb_samples == 9) {
            for (unsigned row = 0; row < 3; ++row) {
                const auto* samples = reinterpret_cast<const float*>(output->extended_data[slots[row]]);
                for (unsigned c = 0; c < 9; ++c) {
                    const float scale = normalization == HoaNormalization::SN3D ? 1.0f :
                        c == 0 ? 1.0f : c < 4 ? 1.7320508076f : 2.2360679775f;
                    Check(std::fabs(samples[c] - golden[row][c] * scale / 12.0f) < 2.0e-5f,
                        "HOA bridge ACN0..8 numeric golden including silent LFE");
                }
            }
        }
        av_frame_free(&output);
        frame.pts += 1875; // nine samples at 48 kHz, in 100 ns units
    }
    for (const auto unsupported : {HoaNormalization::FuMa, static_cast<HoaNormalization>(99)}) {
        frame.elements.front().hoaNormalization = unsupported;
        auto* output = bridge.ProcessSpatialFrame(frame, error);
        Check(!output && !error.empty(), "bridge propagates unsupported HOA convention failure");
        av_frame_free(&output);
    }
}

void TestTenChannelLayoutLabels() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 10, error, false),
        "configure 5.1.4 speaker bridge");
    std::vector<float> mono(32, 0.5f);
    const float* pointers[] = {mono.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 32;
    SpatialElement object;
    object.id = 78;
    object.type = ElementType::Object;
    object.layout = LayoutId::Mono;
    object.channels = 1;
    object.frames = frame.frames;
    object.planar = pointers;
    object.position = {0, 0, 1};
    frame.elements.push_back(object);
    auto* output = bridge.ProcessSpatialFrame(frame, error);
    Check(output != nullptr, "bridge renders a 10-channel frame");
    if (output != nullptr) {
        Check(output->ch_layout.nb_channels == 10, "bridge output stays 10 channels");
        Check(av_channel_layout_channel_from_index(&output->ch_layout, 4) == AV_CHAN_BACK_LEFT &&
            av_channel_layout_channel_from_index(&output->ch_layout, 5) == AV_CHAN_BACK_RIGHT,
            "bridge labels 5.1.4 bed as BL/BR, not FFmpeg's SL/SR");
        Check(av_channel_layout_channel_from_index(&output->ch_layout, 6) == AV_CHAN_TOP_FRONT_LEFT,
            "bridge labels 5.1.4 plane 6 as TFL");
        av_frame_free(&output);
    }
    bridge.Reset();
}

void TestTwelveChannelTopOutput() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 12, error, false),
        "configure 7.1.4 speaker bridge");

    std::vector<float> mono(64, 1.0f);
    const float* pointers[] = {mono.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 64;
    SpatialElement object;
    object.id = 77;
    object.type = ElementType::Object;
    object.layout = LayoutId::Mono;
    object.channels = 1;
    object.frames = frame.frames;
    object.planar = pointers;
    object.position = {-0.5f, 0.70710678f, 0.5f}; // TFL
    frame.elements.push_back(object);

    auto* output = bridge.ProcessSpatialFrame(frame, error);
    Check(output != nullptr, "bridge renders a 12-channel top object");
    if (output != nullptr) {
        Check(output->ch_layout.nb_channels == 12, "bridge output stays 12 channels");
        Check(av_channel_layout_channel_from_index(&output->ch_layout, 8) ==
            AV_CHAN_TOP_FRONT_LEFT,
            "bridge labels 7.1.4 plane 8 as TFL, not FFmpeg's 5.1.6 TFC");
        Check(reinterpret_cast<const float*>(output->extended_data[8])[0] > 0.5f,
            "bridge TFL slot carries the top object");
        Check(reinterpret_cast<const float*>(output->extended_data[8])[0] >
            reinterpret_cast<const float*>(output->extended_data[0])[0],
            "bridge TFL dominates FL");
        av_frame_free(&output);
    }
    bridge.Reset();
}

void TestListeningNodeForwarding() {
    using namespace FFFPlayer::Spatial;
    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 12, error, false), "configure speaker bridge for monitor rotation");
    Check(bridge.SetMonitorRotation(90, 15, -20, error), "bridge accepts listener pose");
    auto pose = bridge.MonitorRotation();
    Check(pose.yawDegrees == 90 && pose.pitchDegrees == 15 && pose.rollDegrees == -20 &&
        !pose.headTracking, "bridge returns manual listener pose without sensor tracking");
    Check(!bridge.SetMonitorRotation(181, 0, 0, error) && bridge.MonitorRotation().rollDegrees == -20,
        "bridge rejects invalid listener pose without losing accepted values");
    Check(bridge.SetMonitorRotation(90, 0, 0, error), "set bridge yaw");
    std::vector<float> mono(256, 0.25f);
    const float* pointers[] = {mono.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = static_cast<std::uint32_t>(mono.size());
    SpatialElement object;
    object.id = 42;
    object.type = ElementType::Object;
    object.layout = LayoutId::Mono;
    object.channels = 1;
    object.frames = frame.frames;
    object.planar = pointers;
    object.position = {0, 0, 1};
    frame.elements.push_back(object);
    auto* output = bridge.ProcessSpatialFrame(frame, error);
    Check(output && output->ch_layout.nb_channels == 12 &&
        reinterpret_cast<const float*>(output->extended_data[6])[0] >
        reinterpret_cast<const float*>(output->extended_data[7])[0],
        "bridge listener rotation reaches actual object rendering");
    av_frame_free(&output);

    Check(bridge.Configure(48000, 2, error, true), "configure bridge SOFA fallback");
    Check(!bridge.PrepareSofa(L"relative-missing.sofa", error), "bridge reports missing SOFA");
    const auto missing = bridge.SofaStatus();
    Check(missing.requested && !missing.ready && !missing.active && missing.reprepareRequired &&
        !missing.reason.empty(), "bridge forwards explicit SOFA fallback status");
    output = bridge.ProcessSpatialFrame(frame, error);
    Check(output && output->ch_layout.nb_channels == 2 && !bridge.SofaStatus().active &&
        bridge.SofaStatus().reason == missing.reason, "bridge keeps playing parametric fallback");
    av_frame_free(&output);
    bridge.Reset();
    Check(bridge.SofaStatus().requested && bridge.SofaStatus().reprepareRequired &&
        !bridge.SofaStatus().ready, "bridge reset preserves request and invalidates graph");
    bridge.DisableSofa();
    Check(!bridge.SofaStatus().requested && !bridge.SofaStatus().reprepareRequired,
        "bridge disable clears SOFA request");

    Check(bridge.Configure(48000, 6, error, false), "configure physical ownership bridge");
    Check(bridge.SetMonitorRotation(0, 0, 0, error), "clear physical bridge rotation");
    SpatialRenderConfig tuning;
    tuning.bassManagement = true;
    Check(bridge.ApplyTuning(tuning, error), "enable legacy physical bridge processing");
    SpeakerCalibration front;
    front.id = SpeakerId::FrontLeft;
    front.enabled = false;
    front.delayMs = 2;
    bridge.SetSpeakerCalibration(front);
    bridge.SetDeviceProcessingEnabled(true);
    auto* source = Make51Frame();
    output = bridge.Process(source, 0, error);
    Check(output && reinterpret_cast<const float*>(output->extended_data[0])[0] == 1.0f &&
        reinterpret_cast<const float*>(output->extended_data[3])[0] == 4.0f,
        "bridge physical owner bypasses engine bass and speaker calibration");
    av_frame_free(&output);
    Check(bridge.Configure(48000, 6, error, false) && bridge.ApplyTuning(tuning, error),
        "reconfigure bridge with device-owned physical processing");
    output = bridge.Process(source, 0, error);
    Check(output && reinterpret_cast<const float*>(output->extended_data[0])[0] == 1.0f &&
        reinterpret_cast<const float*>(output->extended_data[3])[0] == 4.0f,
        "bridge device ownership survives same-endpoint reconfiguration");
    av_frame_free(&output);
    bridge.Reset();
    output = bridge.Process(source, 0, error);
    Check(output && reinterpret_cast<const float*>(output->extended_data[0])[0] == 1.0f &&
        reinterpret_cast<const float*>(output->extended_data[3])[0] == 4.0f,
        "bridge reset retains explicit device ownership");
    av_frame_free(&output);
    bridge.SetDeviceProcessingEnabled(false);
    output = bridge.Process(source, 0, error);
    Check(output && reinterpret_cast<const float*>(output->extended_data[0])[0] == 0.0f,
        "bridge restores engine physical processing when device owner is disabled");
    av_frame_free(&output);
    av_frame_free(&source);
}

} // namespace

int main() {
    TestProgrammeTapAndBatch();
    TestResampledProgrammeCallbacks();
    TestPcmIdentityRollbackAndRecovery();
    TestStandaloneSpatialReferenceAdoption();
    TestProgrammeTimingAndKindForwarding();
    TestElementLoudnessSubscriptionForwarding();
    TestHoaBridgeGolden();
    TestTenChannelLayoutLabels();
    TestTwelveChannelTopOutput();
    TestListeningNodeForwarding();
    using namespace FFFPlayer::Spatial;

    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 6, error), "configure 5.1 bridge");

    AVFrame* source = Make51Frame();
    Check(source != nullptr, "allocate 5.1 source frame");
    if (source != nullptr) {
        Check(bridge.ShouldProcess(source), "5.1 source enters the bridge");
        AVFrame* rendered = bridge.Process(source, 0, error);
        Check(rendered != nullptr, "bridge renders 5.1");
        if (rendered != nullptr) {
            Check(rendered->ch_layout.nb_channels == 6, "bridge keeps 5.1 output");
            Check(rendered->nb_samples == 16, "bridge keeps frame count");
            Check(reinterpret_cast<float*>(rendered->extended_data[0])[0] == 1.0f,
                "bridge preserves FL");
            Check(reinterpret_cast<float*>(rendered->extended_data[1])[0] == 2.0f,
                "bridge preserves FR");
            Check(av_dict_get(rendered->metadata, "FFF3FP_SPATIAL_PROCESSED", nullptr, 0) != nullptr,
                "bridge marks the rendered frame");
            av_frame_free(&rendered);
        }
        av_frame_free(&source);
    }

    // Host tuning rides on top of the endpoint geometry: the bridge keeps its
    // sample rate/channel count and only replaces the post-stage fields.
    {
        SpatialRenderConfig tuning;
        tuning.masterGainDb = 0.0f;
        tuning.bassManagement = true;
        tuning.bassCrossoverHz = 80.0f;
        tuning.bassGainDb = 0.0f;
        tuning.limiter = true;
        tuning.limiterThresholdDb = -1.0f;
        tuning.limiterReleaseMs = 120.0f;
        tuning.hrtfHeadWidthScale = 1.2f;
        tuning.hrtfCrossfeed = 0.1f;
        Check(bridge.ApplyTuning(tuning, error), "apply render tuning");
        const auto applied = bridge.Config();
        Check(applied.sampleRate == 48000 && applied.outputChannels == 6,
            "tuning keeps endpoint geometry");
        Check(applied.bassManagement && applied.limiter, "tuning is stored on the bridge");
        Check(applied.hrtfHeadWidthScale == 1.2f && applied.hrtfCrossfeed == 0.1f,
            "HRTF tuning is stored on the bridge");

        AVFrame* low = av_frame_alloc();
        Check(low != nullptr, "allocate low-frequency frame");
        if (low != nullptr) {
            low->format = AV_SAMPLE_FMT_FLTP;
            low->sample_rate = 48000;
            low->nb_samples = 512;
            av_channel_layout_default(&low->ch_layout, 6);
            Check(av_frame_get_buffer(low, 32) >= 0, "allocate low-frequency planes");
            for (int channel = 0; channel < 6; ++channel) {
                auto* plane = reinterpret_cast<float*>(low->extended_data[channel]);
                for (int sample = 0; sample < low->nb_samples; ++sample)
                    plane[sample] = channel == 0 ? 1.0f : 0.0f;
            }
            AVFrame* rendered = bridge.Process(low, 0, error);
            Check(rendered != nullptr, "bridge renders bass-managed frame");
            if (rendered != nullptr) {
                Check(reinterpret_cast<float*>(rendered->extended_data[3])[511] > 0.1f,
                    "bass management sends low frequency to LFE");
                Check(reinterpret_cast<float*>(rendered->extended_data[0])[511] < 0.1f,
                    "bass management removes low frequency from FL");
                av_frame_free(&rendered);
            }
            av_frame_free(&low);
        }
        // Restore defaults so the direct-copy assertions below see unity gain.
        Check(bridge.ApplyTuning(SpatialRenderConfig{}, error), "reset render tuning");
    }

    // A stereo endpoint is the automatic binaural target. A stereo source still
    // stays direct, but a 5.1 source must enter the bridge and come out 2ch.
    Check(bridge.Configure(48000, 2, error) && bridge.Config().headphone,
        "legacy stereo endpoint keeps automatic binaural policy");
    AVFrame* stereo = av_frame_alloc();
    Check(stereo != nullptr, "allocate stereo frame");
    if (stereo != nullptr) {
        stereo->format = AV_SAMPLE_FMT_FLTP;
        stereo->sample_rate = 48000;
        stereo->nb_samples = 8;
        av_channel_layout_default(&stereo->ch_layout, 2);
        Check(av_frame_get_buffer(stereo, 32) >= 0, "allocate stereo planes");
        Check(!bridge.ShouldProcess(stereo), "stereo source stays direct");
        av_frame_free(&stereo);
    }

    AVFrame* binauralSource = Make51Frame();
    Check(binauralSource != nullptr, "allocate binaural source frame");
    if (binauralSource != nullptr) {
        Check(bridge.ShouldProcess(binauralSource), "5.1 source enters binaural bridge");
        Check(bridge.MeasurePcm(binauralSource) && bridge.ProgrammeChannels() == 6,
            "measure planar 5.1 in original layout");
        AVFrame* binaural = bridge.Process(binauralSource, 0, error);
        Check(binaural != nullptr, "bridge renders 5.1 to binaural");
        if (binaural != nullptr) {
            Check(binaural->ch_layout.nb_channels == 2, "binaural output is stereo");
            Check(!bridge.MeasurePcm(binaural) && bridge.ProgrammeChannels() == 6,
                "binaural output cannot replace the six-channel reference");
            Check(binaural->nb_samples == 16, "binaural keeps frame count");
            Check(std::isfinite(reinterpret_cast<float*>(binaural->extended_data[0])[0]) &&
                std::isfinite(reinterpret_cast<float*>(binaural->extended_data[1])[0]),
                "binaural samples are finite");
            Check(av_dict_get(binaural->metadata, "FFF3FP_SPATIAL_PROCESSED", nullptr, 0) != nullptr,
                "binaural frame is marked");
            av_frame_free(&binaural);
        }
        av_frame_free(&binauralSource);
    }

    // A module that already spatialized must not be processed twice.
    AVFrame* processed = Make51Frame();
    if (processed != nullptr) {
        av_dict_set(&processed->metadata, "FFF3FP_SPATIAL_PROCESSED", "1", 0);
        Check(!bridge.ShouldProcess(processed), "pre-spatialized frame is skipped");
        av_frame_free(&processed);
    }

    if (failures == 0) {
        std::printf("[spatial-bridge-test] PASS: AVFrame -> SpatialFrame -> AVFrame\n");
        return 0;
    }
    return 1;
}
