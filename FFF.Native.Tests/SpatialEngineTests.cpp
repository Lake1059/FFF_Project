// Pure tests for the unified 3FP spatial engine. No media, no device.
//
// These pin the S0/S1 contract: one SpatialFrame, one engine, bed policies,
// object panning, pre-spatialized bypass, and a scene snapshot that the GUI can
// read without touching codec internals.

#include "3FP/Spatial/SpatialEngine.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

using namespace FFFPlayer::Spatial;

int failures = 0;

void Check(const bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "[spatial-engine-test] FAIL: %s\n", what);
    ++failures;
}

bool Near(const float value, const float expected, const float tolerance = 1.0e-4f) {
    return std::fabs(value - expected) <= tolerance;
}

struct BedFixture {
    std::vector<std::vector<float>> data;
    std::vector<const float*> pointers;
    SpatialFrame frame;

    BedFixture(const LayoutId layout, const std::vector<float>& perChannel, const int frames) {
        const auto channels = static_cast<int>(perChannel.size());
        data.resize(static_cast<std::size_t>(channels));
        pointers.resize(static_cast<std::size_t>(channels));
        for (int channel = 0; channel < channels; ++channel) {
            data[static_cast<std::size_t>(channel)].assign(
                static_cast<std::size_t>(frames), perChannel[static_cast<std::size_t>(channel)]);
            pointers[static_cast<std::size_t>(channel)] = data[static_cast<std::size_t>(channel)].data();
        }
        frame.sampleRate = 48000;
        frame.frames = static_cast<std::uint32_t>(frames);
        SpatialElement bed;
        bed.id = 1;
        bed.type = ElementType::Bed;
        bed.channels = static_cast<std::uint32_t>(channels);
        bed.frames = static_cast<std::uint32_t>(frames);
        bed.planar = pointers.data();
        bed.layout = layout;
        bed.bedPolicy = BedPolicy::Auto;
        frame.elements.push_back(bed);
    }

    BedFixture(const LayoutId layout, const std::vector<std::vector<float>>& perChannel,
        const int frames) {
        const auto channels = static_cast<int>(perChannel.size());
        data = perChannel;
        pointers.resize(static_cast<std::size_t>(channels));
        for (int channel = 0; channel < channels; ++channel) {
            data[static_cast<std::size_t>(channel)].resize(static_cast<std::size_t>(frames));
            pointers[static_cast<std::size_t>(channel)] = data[static_cast<std::size_t>(channel)].data();
        }
        frame.sampleRate = 48000;
        frame.frames = static_cast<std::uint32_t>(frames);
        SpatialElement bed;
        bed.id = 1;
        bed.type = ElementType::Bed;
        bed.channels = static_cast<std::uint32_t>(channels);
        bed.frames = static_cast<std::uint32_t>(frames);
        bed.planar = pointers.data();
        bed.layout = layout;
        bed.bedPolicy = BedPolicy::Auto;
        frame.elements.push_back(bed);
    }
};

SpatialRenderConfig Config(const LayoutId layout, const std::uint32_t channels) {
    SpatialRenderConfig config;
    config.sampleRate = 48000;
    config.outputLayout = layout;
    config.outputChannels = channels;
    return config;
}

void TestDirect51() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout5_1, 6), error), "configure 5.1");

    BedFixture fixture(LayoutId::Layout5_1, {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f}, 8);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process 5.1 direct");
    Check(output.Channels() == 6 && output.Frames() == 8, "5.1 output shape");
    for (std::uint32_t channel = 0; channel < 6; ++channel) {
        Check(Near(output.Plane(channel)[0], static_cast<float>(channel + 1)),
            "5.1 direct channel is not changed");
    }

    const auto scene = engine.Snapshot();
    Check(scene.route == Route::Native, "5.1 route is native");
    Check(scene.outputLayout == LayoutId::Layout5_1, "5.1 scene layout");
    Check(scene.elements.size() == 1, "5.1 scene element count");
    Check(scene.capabilities.objectPosition, "object position capability");
    Check(scene.capabilities.hoa, "HOA capability is exposed");
    Check(!scene.capabilities.binaural, "speaker output is not binaural");
}

void TestDownmix51ToStereo() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Stereo, 2), error), "configure stereo");
    // FL, FR, FC, LFE, BL, BR
    BedFixture fixture(LayoutId::Layout5_1, {1.0f, 0.5f, 0.25f, 0.5f, 0.2f, 0.1f}, 8);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process 5.1 to stereo");
    Check(output.Channels() == 2, "downmix output channels");
    Check(output.Plane(0)[0] > output.Plane(1)[0], "left keeps the left-heavy bed");
    Check(std::isfinite(output.Plane(0)[0]) && std::isfinite(output.Plane(1)[0]),
        "downmix stays finite");
    Check(output.Plane(0)[0] > 1.0f, "left includes center/LFE/back fold-down");
}

void TestObjectPanning() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout5_1, 6), error), "configure object 5.1");

    std::vector<float> mono(8, 1.0f);
    const float* planes[1] = {mono.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 8;
    SpatialElement object;
    object.id = 7;
    object.type = ElementType::Object;
    object.channels = 1;
    object.frames = 8;
    object.planar = planes;
    object.position = {0.0f, 0.0f, 1.0f};
    object.editablePosition = true;
    frame.elements.push_back(object);

    SpatialRenderBuffer output;
    Check(engine.Process(frame, output, error), "process center object");
    // 5.1 order: FL FR FC LFE BL BR; the center speaker must dominate.
    Check(output.Plane(2)[0] > output.Plane(0)[0], "center object favors FC");
    Check(output.Plane(2)[0] > output.Plane(1)[0], "center object favors FC over FR");
    Check(output.Plane(3)[0] == 0.0f, "objects do not feed LFE");

    object.position = {-1.0f, 0.0f, 0.0f};
    frame.elements[0] = object;
    Check(engine.Process(frame, output, error), "process left object");
    Check(output.Plane(0)[0] > output.Plane(1)[0], "left object favors FL");
}

void TestPreSpatializedBed() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Stereo, 2), error), "configure pre-spatialized");
    BedFixture fixture(LayoutId::Stereo, {0.25f, -0.25f}, 4);
    fixture.frame.preSpatialized = PreSpatializedMode::Bed;
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process pre-spatialized bed");
    Check(Near(output.Plane(0)[0], 0.25f), "pre-spatialized left is copied");
    Check(Near(output.Plane(1)[0], -0.25f), "pre-spatialized right is copied");
    Check(engine.Snapshot().route == Route::ModulePreSpatialized,
        "pre-spatialized scene route");
}

void TestHoaDecode() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout5_1, 6), error), "configure HOA 5.1");

    // First-order ACN/SN3D: W, Y, Z, X. A constant W must feed every
    // non-LFE speaker equally; LFE is intentionally not a HOA target.
    std::vector<std::vector<float>> data(4, std::vector<float>(8, 0.0f));
    for (auto& plane : data) plane.assign(8, 0.0f);
    data[0].assign(8, 1.0f);
    std::vector<const float*> pointers{data[0].data(), data[1].data(), data[2].data(), data[3].data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 8;
    SpatialElement hoa;
    hoa.id = 20;
    hoa.type = ElementType::Hoa;
    hoa.channels = 4;
    hoa.frames = 8;
    hoa.planar = pointers.data();
    hoa.hoaOrder = 1;
    hoa.hoaNormalization = HoaNormalization::SN3D;
    frame.elements.push_back(hoa);

    SpatialRenderBuffer output;
    Check(engine.Process(frame, output, error), "process constant-W HOA");
    Check(Near(output.Plane(0)[0], 1.0f / 6.0f), "HOA W feeds FL");
    Check(Near(output.Plane(1)[0], 1.0f / 6.0f), "HOA W feeds FR");
    Check(Near(output.Plane(3)[0], 0.0f), "HOA never feeds LFE");

    // Pure X (right) must lean to the right speaker.
    data[0].assign(8, 0.0f);
    data[3].assign(8, 1.0f);
    Check(engine.Process(frame, output, error), "process X HOA");
    Check(output.Plane(1)[0] > output.Plane(0)[0], "HOA X leans right");
    Check(output.Plane(0)[0] < 0.0f && output.Plane(1)[0] > 0.0f,
        "HOA X keeps opposite signs across the stage");
}

void TestBinauralHeadphone() {
    SpatialEngine engine;
    std::string error;
    auto config = Config(LayoutId::Stereo, 2);
    config.headphone = true;
    Check(engine.Configure(config, error), "configure binaural");

    BedFixture fixture(LayoutId::Stereo, {1.0f, 0.0f}, 64);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process binaural bed");
    Check(output.Channels() == 2, "binaural output is stereo");
    Check(std::isfinite(output.Plane(0)[0]) && std::isfinite(output.Plane(1)[0]),
        "binaural output stays finite");
    Check(output.Plane(0)[0] > output.Plane(1)[0], "left bed leans to left ear");
    Check(output.Plane(0)[0] > 0.0f, "left ear receives the left bed");

    const auto scene = engine.Snapshot();
    Check(scene.binaural, "scene marks binaural");
    Check(scene.renderLayout == LayoutId::Layout7_1_4, "binaural uses 7.1.4 virtual bus");
    Check(scene.renderChannels == 12, "binaural virtual bus has 12 channels");
    Check(scene.outputChannels == 2, "binaural output is 2ch");
    Check(scene.capabilities.binaural, "binaural capability");
    Check(scene.capabilities.hrtfPersonalization, "HRTF personalization capability");

    // A second block exercises the delay/filter state instead of resetting it.
    Check(engine.Process(fixture.frame, output, error), "process second binaural block");
    Check(std::isfinite(output.Plane(0)[0]) && std::isfinite(output.Plane(1)[0]),
        "binaural state stays finite");
}


void TestElementGain() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout5_1, 6), error), "configure element gain");

    std::vector<float> mono(8, 1.0f);
    const float* planes[1] = {mono.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 8;
    SpatialElement object;
    object.id = 42;
    object.type = ElementType::Object;
    object.channels = 1;
    object.frames = 8;
    object.planar = planes;
    object.position = {0.0f, 0.0f, 1.0f};
    frame.elements.push_back(object);

    SpatialRenderBuffer output;
    Check(engine.Process(frame, output, error), "process object before gain");
    const auto before = output.Plane(2)[0];
    engine.SetElementGain(42, -6.0f);
    Check(engine.Process(frame, output, error), "process object after gain");
    Check(output.Plane(2)[0] < before, "element gain lowers the object");
    Check(Near(engine.Snapshot().elements[0].gainDb, -6.0f), "scene reports the trim");
}

void TestElementMonitor() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout5_1, 6), error), "configure element monitor");

    std::vector<float> first(8, 0.5f);
    std::vector<float> second(8, 0.25f);
    const float* firstPlanes[1] = {first.data()};
    const float* secondPlanes[1] = {second.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 8;
    SpatialElement a;
    a.id = 101;
    a.type = ElementType::Object;
    a.channels = 1;
    a.frames = 8;
    a.planar = firstPlanes;
    a.position = {0.0f, 0.0f, 1.0f};
    SpatialElement b = a;
    b.id = 102;
    b.planar = secondPlanes;
    frame.elements.push_back(a);
    frame.elements.push_back(b);

    SpatialRenderBuffer output;
    Check(engine.Process(frame, output, error), "process both objects");
    const auto both = output.Plane(2)[0];

    engine.SetElementSolo(101, true);
    Check(engine.Process(frame, output, error), "process solo first");
    const auto soloFirst = output.Plane(2)[0];
    engine.ClearElementSolo();
    engine.SetElementSolo(102, true);
    Check(engine.Process(frame, output, error), "process solo second");
    const auto soloSecond = output.Plane(2)[0];
    Check(soloFirst > soloSecond * 1.5f, "solo isolates the louder object");
    Check(Near(soloFirst + soloSecond, both, 1.0e-3f), "solo sum preserves the unsoloed mix");

    engine.ClearElementSolo();
    engine.SetElementMute(102, true);
    Check(engine.Process(frame, output, error), "process muted second");
    Check(Near(output.Plane(2)[0], soloFirst, 1.0e-3f), "mute removes only the muted object");
    const auto meters = engine.ElementMeters();
    Check(meters.size() == 2, "element meter table has both objects");
    bool mutedMeterMoves = false;
    for (const auto& meter : meters) {
        if (meter.id == 102) mutedMeterMoves = meter.peak > 0.01f && meter.mute;
    }
    Check(mutedMeterMoves, "muted element still reports pre-mute activity");
}

void TestElementLoudness() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout5_1, 6), error), "configure element loudness");

    constexpr int frames = 48000;
    std::vector<float> loud(static_cast<std::size_t>(frames));
    std::vector<float> quiet(static_cast<std::size_t>(frames));
    for (int index = 0; index < frames; ++index) {
        const auto phase = 2.0f * 3.14159265358979323846f * 1000.0f *
            static_cast<float>(index) / 48000.0f;
        loud[static_cast<std::size_t>(index)] = 0.1f * std::sin(phase);
        quiet[static_cast<std::size_t>(index)] = 0.01f * std::sin(phase);
    }
    const float* loudPlanes[1] = {loud.data()};
    const float* quietPlanes[1] = {quiet.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = frames;
    SpatialElement a;
    a.id = 201;
    a.type = ElementType::Object;
    a.channels = 1;
    a.frames = frames;
    a.planar = loudPlanes;
    a.position = {0.0f, 0.0f, 1.0f};
    SpatialElement b = a;
    b.id = 202;
    b.planar = quietPlanes;
    frame.elements.push_back(a);
    frame.elements.push_back(b);

    SpatialRenderBuffer output;
    Check(engine.Process(frame, output, error), "process element loudness frame");
    const auto table = engine.ElementLoudness();
    Check(table.size() == 2, "element loudness table has both objects");
    const SpatialElementLoudness* loudResult = nullptr;
    const SpatialElementLoudness* quietResult = nullptr;
    for (const auto& item : table) {
        if (item.id == 201) loudResult = &item;
        if (item.id == 202) quietResult = &item;
    }
    Check(loudResult != nullptr && quietResult != nullptr, "element loudness ids survive");
    if (loudResult != nullptr && quietResult != nullptr) {
        Check(loudResult->valid && quietResult->valid, "both element loudness meters become valid");
        Check(loudResult->momentaryLufs > quietResult->momentaryLufs + 18.0f,
            "element loudness tracks each element independently");
        Check(loudResult->truePeakDbtp > quietResult->truePeakDbtp + 18.0f,
            "element true peak tracks each element independently");
    }
}

void TestSpeakerCalibration() {
    SpatialEngine engine;
    std::string error;
    auto config = Config(LayoutId::Layout5_1, 6);
    config.bedPolicy = BedPolicy::Direct;
    Check(engine.Configure(config, error), "configure speaker calibration");

    BedFixture fixture(LayoutId::Layout5_1, std::vector<float>(6, 0.25f), 96);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process uncalibrated speaker");
    const auto baseline = output.Plane(0)[0];

    SpeakerCalibration frontLeft;
    frontLeft.id = SpeakerId::FrontLeft;
    frontLeft.enabled = false;
    engine.SetSpeakerCalibration(frontLeft);
    Check(engine.Process(fixture.frame, output, error), "process disabled speaker");
    Check(Near(output.Plane(0)[0], 0.0f), "disabled speaker is muted");
    Check(Near(output.Plane(1)[0], baseline), "disabling one speaker leaves the others");

    frontLeft.enabled = true;
    frontLeft.trimDb = -6.0f;
    engine.SetSpeakerCalibration(frontLeft);
    Check(engine.Process(fixture.frame, output, error), "process trimmed speaker");
    Check(Near(output.Plane(0)[0], baseline * 0.501187f, 1.0e-3f),
        "speaker trim is applied at the output bus");

    engine.ClearSpeakerCalibration();
    std::vector<std::vector<float>> impulse(6, std::vector<float>(96, 0.0f));
    impulse[0][0] = 1.0f;
    BedFixture delayed(LayoutId::Layout5_1, impulse, 96);
    frontLeft.enabled = true;
    frontLeft.trimDb = 0.0f;
    frontLeft.delayMs = 1.0f;
    engine.SetSpeakerCalibration(frontLeft);
    Check(engine.Process(delayed.frame, output, error), "process delayed speaker");
    Check(Near(output.Plane(0)[0], 0.0f), "delay holds the first sample");
    Check(Near(output.Plane(0)[48], 1.0f, 1.0e-3f), "1 ms delay lands on sample 48");

    engine.ClearSpeakerCalibration();
    engine.SetTestSignal(SpeakerId::FrontLeft, 1, -20.0f, true);
    Check(engine.Process(delayed.frame, output, error), "process white test noise");
    bool noiseSeen = false;
    for (std::uint32_t frame = 0; frame < 96; ++frame) {
        if (std::fabs(output.Plane(0)[frame]) > 0.001f) noiseSeen = true;
        Check(Near(output.Plane(1)[frame], 0.0f), "test noise stays on the selected speaker");
    }
    Check(noiseSeen, "white test noise reaches the selected speaker");
    engine.SetTestSignal(SpeakerId::FrontLeft, 1, -20.0f, false);
    Check(engine.Process(delayed.frame, output, error), "process after test noise");
    Check(Near(output.Plane(0)[0], 1.0f, 1.0e-3f), "programme returns after test noise");
}

void TestLoudnessMeter() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Stereo, 2), error), "configure loudness meter");

    constexpr int frames = 48000;
    std::vector<float> sine(static_cast<std::size_t>(frames));
    for (int index = 0; index < frames; ++index) {
        sine[static_cast<std::size_t>(index)] = 0.1f * std::sin(
            2.0f * 3.14159265358979323846f * 1000.0f * static_cast<float>(index) / 48000.0f);
    }
    BedFixture fixture(LayoutId::Stereo, std::vector<std::vector<float>>{sine, sine}, frames);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process 1 kHz loudness frame");

    const auto loudness = engine.LoudnessMeters();
    std::printf("[loudness] valid=%d blockCount=%u momentary=%.3f shortTerm=%.3f integrated=%.3f lra=%.2f tp=%.3f maxTp=%.3f sample=%.3f\n",
        loudness.valid ? 1 : 0, loudness.blockCount,
        static_cast<double>(loudness.momentaryLufs), static_cast<double>(loudness.shortTermLufs),
        static_cast<double>(loudness.integratedLufs), static_cast<double>(loudness.loudnessRangeLu),
        static_cast<double>(loudness.truePeakDbtp), static_cast<double>(loudness.maxTruePeakDbtp),
        static_cast<double>(loudness.samplePeakDbfs));
    Check(loudness.valid, "loudness meter becomes valid after 400 ms");
    // Dual-mono -20 dBFS peak 1 kHz sine: each channel is -23.0 dBFS RMS,
    // the two channels sum to -20.0 LUFS before the +0.65 dB K-weighting and
    // the -0.691 offset, so the meter settles around -20.0 LUFS.
    Check(loudness.integratedLufs > -21.0f && loudness.integratedLufs < -19.0f,
        "integrated loudness matches a 1 kHz reference");
    Check(loudness.momentaryLufs > -21.0f && loudness.momentaryLufs < -19.0f,
        "momentary loudness matches the same reference");
    Check(engine.Snapshot().capabilities.loudness, "loudness capability is exposed");
}

void TestTruePeakMeter() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Stereo, 2), error), "configure true-peak meter");

    constexpr int frames = 2000;
    std::vector<float> signal(static_cast<std::size_t>(frames));
    for (int index = 0; index < frames; ++index) {
        signal[static_cast<std::size_t>(index)] = std::sin(
            3.14159265358979323846f * 0.5f * static_cast<float>(index) +
            3.14159265358979323846f * 0.25f);
    }
    BedFixture fixture(LayoutId::Stereo, {signal, signal}, frames);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process inter-sample peak frame");
    const auto loudness = engine.LoudnessMeters();
    std::printf("[true-peak] sample=%.3f true=%.3f maxTrue=%.3f\n",
        static_cast<double>(loudness.samplePeakDbfs),
        static_cast<double>(loudness.truePeakDbtp),
        static_cast<double>(loudness.maxTruePeakDbtp));
    Check(loudness.samplePeakDbfs < -2.0f, "sample peak is about -3 dBFS");
    Check(loudness.maxTruePeakDbtp > loudness.samplePeakDbfs + 1.5f,
        "true peak finds the inter-sample peak");

    engine.ResetMeters();
    const auto reset = engine.LoudnessMeters();
    Check(!reset.valid && reset.integratedLufs <= -119.0f, "loudness reset clears the integration");
}

void TestBassManagement() {
    SpatialEngine engine;
    std::string error;
    auto config = Config(LayoutId::Layout5_1, 6);
    config.bassManagement = true;
    config.bassCrossoverHz = 80.0f;
    config.bassGainDb = 0.0f;
    Check(engine.Configure(config, error), "configure bass management");

    BedFixture fixture(LayoutId::Layout5_1, {0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}, 512);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process bass-managed bed");
    Check(output.Plane(3)[511] > 0.1f, "bass is routed to LFE");
    Check(output.Plane(0)[511] < 0.1f, "low frequency is removed from FL");
    Check(engine.Snapshot().capabilities.bassManagement, "bass management capability");
}

void TestLimiter() {
    SpatialEngine engine;
    std::string error;
    auto config = Config(LayoutId::Stereo, 2);
    config.limiter = true;
    config.limiterThresholdDb = -6.0f;
    Check(engine.Configure(config, error), "configure limiter");

    BedFixture fixture(LayoutId::Stereo, {1.0f, 1.0f}, 64);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process limited bed");
    const auto threshold = std::pow(10.0f, -6.0f / 20.0f);
    Check(output.Plane(0)[0] <= threshold + 1.0e-4f, "left is limited");
    Check(output.Plane(1)[0] <= threshold + 1.0e-4f, "right is limited");
    Check(engine.Snapshot().capabilities.limiter, "limiter capability");
}


void TestBedPolicyOverride() {
    SpatialEngine engine;
    std::string error;
    auto config = Config(LayoutId::Stereo, 2);
    config.bedPolicy = BedPolicy::Direct;
    Check(engine.Configure(config, error), "configure direct bed override");

    // FL, FR, FC, LFE, BL, BR: center only. Direct maps the center to the
    // nearest speaker on the left; an automatic downmix feeds both sides.
    BedFixture fixture(LayoutId::Layout5_1, {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f}, 8);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process direct bed override");
    Check(output.Plane(0)[0] > 0.9f, "direct center stays on the left");
    Check(output.Plane(1)[0] < 0.1f, "direct center does not fold to the right");
}

void TestMonoMonitor() {
    SpatialEngine engine;
    std::string error;
    auto config = Config(LayoutId::Stereo, 2);
    config.monoMonitor = true;
    Check(engine.Configure(config, error), "configure mono monitor");

    BedFixture fixture(LayoutId::Stereo, {1.0f, 0.0f}, 8);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process mono monitor");
    Check(Near(output.Plane(0)[0], 0.5f), "mono monitor averages left");
    Check(Near(output.Plane(1)[0], 0.5f), "mono monitor averages right");
}

void TestObjectWidthScale() {
    SpatialEngine engine;
    std::string error;
    auto narrow = Config(LayoutId::Layout5_1, 6);
    narrow.objectWidthScale = 0.0f;
    Check(engine.Configure(narrow, error), "configure narrow objects");

    std::vector<float> mono(8, 1.0f);
    const float* planes[1] = {mono.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 8;
    SpatialElement object;
    object.id = 9;
    object.type = ElementType::Object;
    object.channels = 1;
    object.frames = 8;
    object.planar = planes;
    object.position = {0.0f, 0.0f, 1.0f};
    object.width = 1.0f;
    frame.elements.push_back(object);

    SpatialRenderBuffer narrowOutput;
    Check(engine.Process(frame, narrowOutput, error), "process narrow object");
    const auto narrowFl = narrowOutput.Plane(0)[0];

    auto wide = Config(LayoutId::Layout5_1, 6);
    wide.objectWidthScale = 1.0f;
    Check(engine.Configure(wide, error), "configure wide objects");
    SpatialRenderBuffer wideOutput;
    Check(engine.Process(frame, wideOutput, error), "process wide object");
    Check(wideOutput.Plane(0)[0] > narrowFl, "object width scale widens FL");
}

void TestMeter() {
    SpatialEngine engine;
    std::string error;
    auto config = Config(LayoutId::Stereo, 2);
    config.limiter = true;
    config.limiterThresholdDb = -6.0f;
    Check(engine.Configure(config, error), "configure meter limiter");

    BedFixture fixture(LayoutId::Stereo, {1.0f, 1.0f}, 64);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process metered frame");
    const auto meter = engine.Meters();
    Check(Near(meter.inputPeak, 1.0f), "meter reports input peak");
    Check(meter.outputPeak <= 0.5012f, "meter output peak follows limiter");
    Check(meter.limiterGainDb > 5.9f, "meter reports limiter gain reduction");
    Check(meter.channelCount == 2, "meter reports channel count");
    Check(meter.channelPeak[0] > 0.49f && meter.channelPeak[1] > 0.49f,
        "meter reports per-channel peaks");

    engine.ResetMeters();
    const auto reset = engine.Meters();
    Check(reset.clipCount == 0 && reset.inputPeak == 0.0f, "meter reset clears the snapshot");
}

void TestClipCounter() {
    SpatialEngine engine;
    std::string error;
    auto config = Config(LayoutId::Stereo, 2);
    config.masterGainDb = 6.0f;
    Check(engine.Configure(config, error), "configure clip counter");

    BedFixture fixture(LayoutId::Stereo, {1.0f, 1.0f}, 16);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process clipped frame");
    const auto meter = engine.Meters();
    Check(meter.clipCount == 32, "clip counter counts over-full samples");
    Check(meter.outputPeak > 1.9f, "clip counter sees the boosted peak");
}

void TestInvalidConfig() {
    SpatialEngine engine;
    std::string error;
    SpatialRenderConfig config;
    config.sampleRate = 48000;
    config.outputLayout = LayoutId::Layout5_1;
    config.outputChannels = 2;
    Check(!engine.Configure(config, error), "layout/channel mismatch is refused");
}

} // namespace

int main() {
    TestDirect51();
    TestDownmix51ToStereo();
    TestObjectPanning();
    TestPreSpatializedBed();
    TestHoaDecode();
    TestBinauralHeadphone();
    TestElementGain();
    TestElementMonitor();
    TestElementLoudness();
    TestSpeakerCalibration();
    TestLoudnessMeter();
    TestTruePeakMeter();
    TestBassManagement();
    TestLimiter();
    TestBedPolicyOverride();
    TestMonoMonitor();
    TestObjectWidthScale();
    TestMeter();
    TestClipCounter();
    TestInvalidConfig();
    if (failures == 0) {
        std::printf("[spatial-engine-test] PASS: frame + bed + object + HOA + binaural + bass + limiter + monitor + meter\n");
        return 0;
    }
    return 1;
}
