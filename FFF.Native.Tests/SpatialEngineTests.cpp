// Pure tests for the unified 3FP spatial engine. No media, no device.
//
// These pin the S0/S1 contract: one SpatialFrame, one engine, bed policies,
// object panning, pre-spatialized bypass, and a scene snapshot that the GUI can
// read without touching codec internals.

#include "3FP/Spatial/SpatialEngine.h"

#include <cmath>
#include <cstdio>
#include <limits>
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
    Check(scene.capabilities.bassManagement, "physical 5.1 has a bass target");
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
    Check(!engine.Snapshot().capabilities.bassManagement, "stereo has no bass target");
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

    // ACN channel 1 is the -x (right-axis) basis. A positive coefficient is
    // therefore positive on the left and negative on the right.
    data[0].assign(8, 0.0f);
    data[1].assign(8, 1.0f);
    Check(engine.Process(frame, output, error), "process -X HOA");
    Check(output.Plane(0)[0] > output.Plane(1)[0], "HOA -X leans left");
    Check(output.Plane(0)[0] > 0.0f && output.Plane(1)[0] < 0.0f,
        "HOA -X keeps opposite signs across the stage");
}

void TestHoaBasisRegression() {
    constexpr std::uint32_t frames = 8;
    constexpr float invBusChannels = 1.0f / 12.0f;
    const auto expected = [](const Vec3 direction, const std::uint32_t component,
        const HoaNormalization normalization) {
        const auto x = direction.x;
        const auto y = direction.y;
        const auto z = direction.z;
        float value = 0.0f;
        switch (component) {
            case 0: value = 1.0f; break;
            case 1: value = -x; break;
            case 2: value = y; break;
            case 3: value = z; break;
            case 4: value = -std::sqrt(3.0f) * x * z; break;
            case 5: value = -std::sqrt(3.0f) * x * y; break;
            case 6: value = 0.5f * (3.0f * y * y - 1.0f); break;
            case 7: value = std::sqrt(3.0f) * y * z; break;
            case 8: value = 0.5f * std::sqrt(3.0f) * (z * z - x * x); break;
            default: break;
        }
        const auto order = component == 0 ? 0u : component < 4 ? 1u : 2u;
        if (normalization == HoaNormalization::N3D)
            value *= std::sqrt(static_cast<float>(2u * order + 1u));
        return value;
    };

    const auto checkComponent = [&](const std::uint32_t component, const std::uint32_t speaker,
        const HoaNormalization normalization, const char* what) {
        SpatialEngine engine;
        std::string error;
        Check(engine.Configure(Config(LayoutId::Layout7_1_4, 12), error), "configure HOA basis regression");

        std::vector<std::vector<float>> data(9, std::vector<float>(frames, 0.0f));
        data[component].assign(frames, 1.0f);
        std::vector<const float*> pointers;
        pointers.reserve(data.size());
        for (const auto& plane : data) pointers.push_back(plane.data());

        SpatialFrame frame;
        frame.sampleRate = 48000;
        frame.frames = frames;
        SpatialElement hoa;
        hoa.id = 21;
        hoa.type = ElementType::Hoa;
        hoa.channels = 9;
        hoa.frames = frames;
        hoa.planar = pointers.data();
        hoa.hoaOrder = 2;
        hoa.hoaNormalization = normalization;
        frame.elements.push_back(hoa);

        SpatialRenderBuffer output;
        Check(engine.Process(frame, output, error), what);
        const auto position = SpeakerPosition(GetLayout(LayoutId::Layout7_1_4).speakers[speaker],
            LayoutId::Layout7_1_4);
        Check(Near(output.Plane(speaker)[0], expected(position, component, normalization) *
            invBusChannels, 1.0e-4f), what);
    };

    // Forward, right, up, and a front/upper diagonal all exercise the new
    // x-right/y-up/z-forward mapping through the actual render entry point.
    checkComponent(3, 2, HoaNormalization::SN3D, "HOA front basis is z");
    checkComponent(1, 7, HoaNormalization::SN3D, "HOA right basis is -x");
    checkComponent(2, 8, HoaNormalization::SN3D, "HOA upper basis is y");
    checkComponent(4, 8, HoaNormalization::SN3D, "HOA diagonal basis is -sqrt3xz");
    checkComponent(3, 2, HoaNormalization::N3D, "HOA N3D first-order scale");
    checkComponent(4, 8, HoaNormalization::N3D, "HOA N3D second-order scale");

    SpatialEngine fuma;
    std::string error;
    Check(fuma.Configure(Config(LayoutId::Layout7_1_4, 12), error), "configure FuMa HOA");
    std::vector<float> constant(frames, 1.0f);
    const float* plane = constant.data();
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = frames;
    SpatialElement hoa;
    hoa.id = 22;
    hoa.type = ElementType::Hoa;
    hoa.channels = 1;
    hoa.frames = frames;
    hoa.planar = &plane;
    hoa.hoaOrder = 0;
    hoa.hoaNormalization = HoaNormalization::FuMa;
    frame.elements.push_back(hoa);
    SpatialRenderBuffer output;
    Check(!fuma.Process(frame, output, error) && error.find("FuMa") != std::string::npos,
        "FuMa HOA is rejected explicitly");
}

void TestHoaGoldenDirections() {
    // Independent numeric oracle, not another copy of HoaBasis. The mono FC
    // probe plus listener pose evaluates the six axes and opposite cube corners
    // through Process -> RenderHoa, including the production rotation path.
    struct Golden {
        float yaw, pitch;
        std::array<float, 9> sn3d;
    };
    constexpr float a = 0.5773502692f; // 1/sqrt(3)
    constexpr float b = 0.8660254038f; // sqrt(3)/2
    const Golden cases[] = {
        {0, 0, {1, 0, 0, 1, 0, 0, -0.5f, 0, b}},       // front
        {180, 0, {1, 0, 0, -1, 0, 0, -0.5f, 0, b}},    // back
        {90, 0, {1, -1, 0, 0, 0, 0, -0.5f, 0, -b}},   // right
        {-90, 0, {1, 1, 0, 0, 0, 0, -0.5f, 0, -b}},   // left
        {0, 90, {1, 0, 1, 0, 0, 0, 1, 0, 0}},         // up
        {0, -90, {1, 0, -1, 0, 0, 0, 1, 0, 0}},       // down
        {45, 35.26438968f, {1, -a, a, a, -a, -a, 0, a, 0}},
        {-135, -35.26438968f, {1, a, -a, -a, -a, -a, 0, a, 0}},
    };
    for (const auto normalization : {HoaNormalization::SN3D, HoaNormalization::N3D}) {
        SpatialEngine engine;
        std::string error;
        Check(engine.Configure(Config(LayoutId::Mono, 1), error), "configure HOA golden probe");
        // Each sample excites a different ACN component, so all 0..8 traverse
        // the real renderer without coupling the expected values to its helper.
        std::vector<std::vector<float>> impulse(9, std::vector<float>(9, 0.0f));
        for (unsigned c = 0; c < 9; ++c) impulse[c][c] = 1.0f;
        BedFixture fixture(LayoutId::Unknown, impulse, 9);
        auto& hoa = fixture.frame.elements.front();
        hoa.type = ElementType::Hoa;
        hoa.hoaOrder = 2;
        hoa.hoaNormalization = normalization;
        for (const auto& golden : cases) {
            Check(engine.SetMonitorRotation(golden.yaw, golden.pitch, 0, error),
                "set HOA golden direction");
            SpatialRenderBuffer output;
            const bool rendered = engine.Process(fixture.frame, output, error, false);
            Check(rendered, "render HOA golden direction");
            if (!rendered || output.Channels() != 1 || output.Frames() != 9) continue;
            for (unsigned c = 0; c < 9; ++c) {
                const float scale = normalization == HoaNormalization::SN3D ? 1.0f :
                    c == 0 ? 1.0f : c < 4 ? 1.7320508076f : 2.2360679775f;
                Check(Near(output.Plane(0)[c], golden.sn3d[c] * scale, 2.0e-5f),
                    "HOA axis/diagonal/antipodal numeric golden ACN0..8");
            }
        }
        for (const auto unsupported : {HoaNormalization::FuMa,
            static_cast<HoaNormalization>(99)}) {
            hoa.hoaNormalization = unsupported;
            SpatialRenderBuffer output;
            Check(!engine.Process(fixture.frame, output, error, false) && !error.empty(),
                "unsupported HOA convention rejected by monitor entry");
            Check(!SpatialEngine::RenderProgrammeReference(fixture.frame, output, error),
                "unsupported HOA convention rejected by programme entry");
        }
    }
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
    Check(!scene.capabilities.bassManagement, "virtual LFE is not a physical bass target");

    // A second block exercises the delay/filter state instead of resetting it.
    Check(engine.Process(fixture.frame, output, error), "process second binaural block");
    Check(std::isfinite(output.Plane(0)[0]) && std::isfinite(output.Plane(1)[0]),
        "binaural state stays finite");
}


bool SamePcm(const SpatialRenderBuffer& a, const SpatialRenderBuffer& b) {
    if (a.Channels() != b.Channels() || a.Frames() != b.Frames()) return false;
    for (std::uint32_t c = 0; c < a.Channels(); ++c)
        for (std::uint32_t i = 0; i < a.Frames(); ++i)
            if (!Near(a.Plane(c)[i], b.Plane(c)[i], 1.0e-6f)) return false;
    return true;
}

float EarEnergy(const SpatialRenderBuffer& output, const std::uint32_t ear) {
    float energy = 0.0f;
    for (std::uint32_t i = 0; i < output.Frames(); ++i)
        energy += output.Plane(ear)[i] * output.Plane(ear)[i];
    return energy;
}

void TestParametricDirectionCues() {
    // Compare the near ear (zero delay, identical shadow filter) and
    // normalize by steady DC to remove lateral panning gain.
    const auto onset = [](const int slot, const float earHeight, const unsigned ear = 0) {
        SpatialEngine engine;
        auto config = Config(LayoutId::Stereo, 2);
        config.headphone = true;
        config.hrtfEarHeight = earHeight;
        std::vector<float> levels(12, 0.0f);
        levels[slot] = 0.25f;
        BedFixture bed(LayoutId::Layout7_1_4, levels, 256);
        SpatialRenderBuffer output;
        std::string error;
        if (!engine.Configure(config, error) || !engine.Process(bed.frame, output, error) ||
            !(output.Plane(ear)[255] > 0.0f)) {
            Check(false, "render directional step");
            return 0.0f;
        }
        return output.Plane(ear)[0] / output.Plane(ear)[255];
    };
    const auto flat = onset(0, 0);
    const auto top = onset(8, 0);
    Check(top > flat + 0.1f, "default height adds a spectral cue beyond panning");
    Check(onset(8, -1) < top && onset(8, 1) > top, "ear height tunes the top cue");
    Check(Near(onset(0, 1), flat), "ear height leaves horizontal sources unchanged");
    const auto rear = onset(10, 0);
    Check(rear < top - 0.05f && rear > flat, "TBL is softer than TFL but retains elevation");
    Check(Near(onset(9, 0, 1), top) && Near(onset(11, 0, 1), rear),
        "TFR and TBR mirror left-side spectral cues");
    Check(onset(4, 0) < flat - 0.05f, "rear attenuation also applies at ear level");
}

void TestSpatialSceneFallback() {
    SpatialEngine engine, baseline;
    auto config = Config(LayoutId::Stereo, 2);
    config.headphone = true;
    std::string error;
    BedFixture bed(LayoutId::Stereo, {0.5f, 0.25f}, 64);
    SpatialRenderBuffer output, expected;
    for (auto* renderer : {&engine, &baseline}) {
        Check(renderer->Configure(config, error), "configure scene fallback");
        renderer->SetElementGain(1, -6.0f);
        Check(renderer->Process(bed.frame, output, error), "commit scene before fallback");
    }
    const auto revision = engine.ProgrammeRevision();
    const auto channels = engine.ProgrammeMeters().channelCount;
    engine.BeginSpatialBatch();
    bed.frame.preSpatialized = PreSpatializedMode::Binaural;
    Check(engine.Process(bed.frame, output, error), "trial replacement scene");
    engine.DiscardSpatialBatch();
    Check(engine.Snapshot().route == Route::Native && engine.ElementMeters().size() == 1 &&
        engine.Meters().outputPeak > 0, "temporary discard preserves adopted scene and meters");
    engine.ClearSpatialScene();
    const auto scene = engine.Snapshot();
    Check(scene.route == Route::Unknown && scene.elements.empty() && scene.speakers.empty() &&
        engine.ElementMeters().empty() && engine.Meters().channelCount == 0 &&
        engine.Meters().outputPeak == 0, "confirmed fallback clears scene and meters");
    Check(channels > 0 && engine.ProgrammeMeters().channelCount == channels &&
        engine.ProgrammeRevision() == revision, "fallback preserves programme measurement");
    bed.frame.preSpatialized = PreSpatializedMode::None;
    Check(engine.Process(bed.frame, output, error) && baseline.Process(bed.frame, expected, error) &&
        SamePcm(output, expected), "scene invalidation preserves trim and binaural tails");
    bed.frame.preSpatialized = PreSpatializedMode::Binaural;
    Check(engine.Process(bed.frame, output, error) && engine.ElementMeters().empty(),
        "adopted bypass cannot expose old element levels");
}

void TestListenerRotation() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout7_1_4, 12), error), "configure rotation bus");
    BedFixture fixture(LayoutId::Mono, {1.0f}, 8);
    auto& object = fixture.frame.elements.front();
    object.type = ElementType::Object;
    object.position = {0.0f, 0.0f, 1.0f};
    SpatialRenderBuffer output, zero;
    Check(engine.Process(fixture.frame, zero, error), "render zero-pose object");
    Check(engine.SetMonitorRotation(0, 0, 0, error) &&
        engine.Process(fixture.frame, output, error) && SamePcm(output, zero),
        "explicit zero pose preserves PCM");
    Check(engine.SetMonitorRotation(90, 0, 0, error) &&
        engine.Process(fixture.frame, output, error), "render positive yaw");
    Check(output.Plane(6)[0] > output.Plane(7)[0] && output.Plane(6)[0] > output.Plane(2)[0],
        "positive yaw moves world front to listener left");
    Check(engine.SetMonitorRotation(-90, 0, 0, error) &&
        engine.Process(fixture.frame, output, error), "render negative yaw");
    Check(output.Plane(7)[0] > output.Plane(6)[0], "negative yaw moves world front right");
    Check(engine.SetMonitorRotation(0, -60, 0, error) &&
        engine.Process(fixture.frame, output, error), "render pitch looking down");
    Check(output.Plane(8)[0] + output.Plane(9)[0] > output.Plane(0)[0] + output.Plane(1)[0],
        "looking down raises world-front source in listener space");
    object.position = {0.0f, 1.0f, 0.0f};
    Check(engine.SetMonitorRotation(0, 60, 0, error) &&
        engine.Process(fixture.frame, output, error), "render pitch looking up");
    Check(output.Plane(2)[0] > output.Plane(8)[0] && output.Plane(2)[0] > output.Plane(10)[0],
        "looking up brings world-up source toward the front");
    Check(engine.SetMonitorRotation(0, 0, 90, error) &&
        engine.Process(fixture.frame, output, error), "render positive roll");
    Check(output.Plane(6)[0] > output.Plane(7)[0], "right-ear-down roll moves world up left");
    Check(engine.SetMonitorRotation(0, 0, -90, error) &&
        engine.Process(fixture.frame, output, error), "render negative roll");
    Check(output.Plane(7)[0] > output.Plane(6)[0], "negative roll moves world up right");
    const auto pose = engine.MonitorRotation();
    Check(!engine.SetMonitorRotation(std::numeric_limits<float>::quiet_NaN(), 0, 0, error) &&
        !engine.SetMonitorRotation(0, std::numeric_limits<float>::infinity(), 0, error) &&
        !engine.SetMonitorRotation(0, 0, 181, error) &&
        engine.MonitorRotation().rollDegrees == pose.rollDegrees,
        "invalid poses preserve the previous rotation");
    Check(!engine.Snapshot().capabilities.headTracking, "manual pose does not advertise a sensor");

    object.type = ElementType::Bed;
    object.layout = LayoutId::Mono;
    Check(engine.SetMonitorRotation(90, 0, 0, error) &&
        engine.Process(fixture.frame, output, error) && output.Plane(6)[0] > output.Plane(7)[0],
        "bed directions use the same inverse listener yaw");
    BedFixture lfe(LayoutId::Layout5_1, {0.0f, 0.0f, 0.0f, 0.25f, 0.0f, 0.0f}, 8);
    Check(engine.Process(lfe.frame, output, error) && Near(output.Plane(3)[0], 0.25f),
        "listener rotation preserves nondirectional LFE");

    // Pure world-front first-order Z. Positive yaw must evaluate a larger
    // positive field at the listener's left than at the listener's right.
    BedFixture hoa(LayoutId::Unknown, {0.0f, 0.0f, 0.0f, 1.0f}, 8);
    hoa.frame.elements.front().type = ElementType::Hoa;
    hoa.frame.elements.front().hoaOrder = 1;
    Check(engine.Process(hoa.frame, output, error) && output.Plane(6)[0] > 0.0f &&
        output.Plane(7)[0] < 0.0f, "HOA evaluates inverse placement with the same yaw sign");
    Check(engine.SetMonitorRotation(0, -90, 0, error) &&
        engine.Process(hoa.frame, output, error) && output.Plane(8)[0] > 0.0f &&
        output.Plane(9)[0] > 0.0f, "HOA pitch agrees with object placement");
    hoa.data[1].assign(8, 0.0f);
    hoa.data[2].assign(8, 1.0f);
    Check(engine.SetMonitorRotation(0, 0, 90, error) &&
        engine.Process(hoa.frame, output, error) && output.Plane(6)[0] > 0.0f &&
        output.Plane(7)[0] < 0.0f, "HOA roll agrees with object placement");
}

void TestHeadphoneRotationAndPreBinaural() {
    SpatialEngine left, right;
    auto config = Config(LayoutId::Stereo, 2);
    config.headphone = true;
    std::string error;
    Check(left.Configure(config, error) && right.Configure(config, error), "configure rotated headphones");
    BedFixture fixture(LayoutId::Mono, {0.25f}, 256);
    fixture.frame.elements.front().type = ElementType::Object;
    fixture.frame.elements.front().position = {0.0f, 0.0f, 1.0f};
    SpatialRenderBuffer a, b;
    Check(left.SetMonitorRotation(90, 0, 0, error) && right.SetMonitorRotation(-90, 0, 0, error) &&
        left.Process(fixture.frame, a, error) && right.Process(fixture.frame, b, error),
        "render opposite headphone poses");
    Check(EarEnergy(a, 0) > EarEnergy(a, 1) && EarEnergy(b, 1) > EarEnergy(b, 0),
        "headphone ear energy follows listener yaw");

    SpatialEngine bypass;
    config.bassManagement = true;
    Check(bypass.Configure(config, error), "configure pre-binaural bypass");
    Check(bypass.SetMonitorRotation(90, 45, -30, error), "set bypass pose");
    SpeakerCalibration calibration;
    calibration.id = SpeakerId::FrontLeft;
    calibration.enabled = false;
    calibration.trimDb = -24;
    calibration.delayMs = 2;
    bypass.SetSpeakerCalibration(calibration);
    Check(!bypass.PrepareSofa(L"relative-missing.sofa", error), "request unavailable SOFA for bypass");
    BedFixture binaural(LayoutId::Stereo, {0.25f, -0.125f}, 96);
    binaural.frame.preSpatialized = PreSpatializedMode::Binaural;
    Check(bypass.Process(binaural.frame, a, error), "render already binaural input");
    bool exact = true;
    for (std::uint32_t i = 0; i < a.Frames(); ++i)
        exact &= a.Plane(0)[i] == 0.25f && a.Plane(1)[i] == -0.125f;
    Check(exact, "pre-binaural samples bypass pose, SOFA, bass and physical calibration");
    const auto status = bypass.SofaStatus();
    Check(!status.active && status.reason.find("Pre-spatialized") != std::string::npos,
        "pre-binaural SOFA status reports bypass");
}

void TestSofaUnavailableAndRollback() {
    SpatialEngine fallback, baseline;
    auto config = Config(LayoutId::Stereo, 2);
    config.headphone = true;
    std::string error;
    Check(fallback.Configure(config, error) && baseline.Configure(config, error), "configure SOFA fallback");
    Check(!fallback.PrepareSofa(L"relative-missing.sofa", error) && !error.empty(),
        "missing SOFA has an explicit preparation failure");
    const auto missing = fallback.SofaStatus();
    Check(missing.requested && !missing.ready && !missing.active && missing.reprepareRequired &&
        !missing.reason.empty(), "missing SOFA reports requested fallback and retry state");
    BedFixture fixture(LayoutId::Layout5_1, {0.5f, 0.25f, 0.1f, 0.05f, 0.0f, 0.0f}, 256);
    SpatialRenderBuffer expected, actual;
    fallback.BeginSpatialBatch();
    Check(fallback.Process(fixture.frame, actual, error), "render parametric trial after SOFA failure");
    Check(fallback.Meters().channelCount == 0 && fallback.Snapshot().elements.empty(),
        "trial does not publish monitor snapshots");
    fallback.DiscardSpatialBatch();
    Check(!fallback.ProgrammeMeters().channelCount && fallback.ElementLoudness().empty(),
        "discarded trial does not advance reference or element loudness");
    Check(fallback.Process(fixture.frame, actual, error) && baseline.Process(fixture.frame, expected, error) &&
        SamePcm(actual, expected), "discard rolls back parametric filter history exactly");
    Check(fallback.SofaStatus().reason == missing.reason, "fallback retains its preparation failure reason");
    fallback.Flush();
    Check(!fallback.SofaStatus().ready && fallback.SofaStatus().reprepareRequired,
        "flush requires serial worker preparation");
    fallback.Reset();
    Check(!fallback.SofaStatus().active && fallback.SofaStatus().requested &&
        fallback.SofaStatus().reprepareRequired, "reset retains requested SOFA but invalidates the graph");
    config.headphone = false;
    Check(fallback.Configure(config, error) && !fallback.PrepareSofa(L"relative-missing.sofa", error),
        "speaker endpoint rejects SOFA preparation");
    fallback.DisableSofa();
    const auto disabled = fallback.SofaStatus();
    Check(!disabled.requested && !disabled.ready && !disabled.active && !disabled.reprepareRequired,
        "SOFA disable clears requested and retry state");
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
    engine.SetElementLoudnessEnabled(true);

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

void TestElementLoudnessSubscription() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Stereo, 2), error), "configure element loudness subscription");
    constexpr int frames = 4800; // 100 ms: the detailed meter needs four accepted blocks.
    std::vector<float> tone(frames);
    for (int i = 0; i < frames; ++i) tone[i] = 0.25f * std::sin(0.13f * i);
    BedFixture fixture(LayoutId::Stereo, {tone, tone}, frames);
    SpatialRenderBuffer output;
    const auto render = [&] {
        Check(engine.Process(fixture.frame, output, error), "render element subscription block");
        fixture.frame.pts += 1'000'000;
    };
    const auto detail = [&] {
        const auto table = engine.ElementLoudness();
        Check(table.size() == 1, "subscribed detail contains the active element");
        return table.empty() ? SpatialElementLoudness{} : table.front();
    };
    for (int i = 0; i < 8; ++i) render();
    Check(engine.ElementLoudness().empty(), "element detailed loudness is disabled by default");
    const auto peaks = engine.ElementMeters();
    Check(peaks.size() == 1 && peaks.front().peak > 0.24f && peaks.front().rms > 0.1f,
        "default-disabled detailed loudness leaves element peak and RMS active");
    Check(engine.ProgrammeMeters().valid && engine.LoudnessMeters().valid,
        "programme and monitor loudness run without an element subscription");

    engine.SetElementLoudnessEnabled(true);
    for (auto& plane : fixture.data)
        for (auto& sample : plane) sample *= 0.1f;
    render();
    const auto partial = detail();
    Check(!partial.valid && partial.blockCount == 0 && partial.truePeakDbtp < -30.0f,
        "enabling starts a partial run without earlier loud blocks or peak hold");
    engine.SetElementLoudnessEnabled(true);
    for (int i = 0; i < 3; ++i) render();
    const auto first = detail();
    Check(first.valid && first.blockCount == 1,
        "repeating enable preserves the first partial 400 ms window");

    engine.SetElementGain(1, -6.0f);
    engine.SetElementMute(1, true);
    engine.SetElementSolo(1, true);
    render();
    const auto edited = detail();
    Check(edited.valid && edited.blockCount == first.blockCount + 1,
        "gain mute and solo edits preserve detailed loudness history");
    const auto muted = engine.ElementMeters();
    Check(muted.size() == 1 && muted.front().mute && muted.front().peak > 0.01f &&
        engine.Meters().outputPeak == 0.0f,
        "muted element retains pre-mute detail and activity while output is silent");

    const auto programmeBefore = engine.ProgrammeMeters();
    const auto monitorBefore = engine.LoudnessMeters();
    engine.SetElementLoudnessEnabled(false);
    Check(engine.ElementLoudness().empty(), "disabling immediately clears element detail");
    Check(engine.ProgrammeMeters().blockCount == programmeBefore.blockCount &&
        Near(engine.ProgrammeMeters().maxTruePeakDbtp, programmeBefore.maxTruePeakDbtp) &&
        engine.LoudnessMeters().blockCount == monitorBefore.blockCount,
        "element subscription does not reset programme or monitor histories");
    for (int i = 0; i < 4; ++i) render();
    engine.FlushTruePeak();
    Check(engine.ElementLoudness().empty(), "disabled render and tail drain do not recreate detail");
    engine.SetElementLoudnessEnabled(true);
    render();
    const auto restarted = detail();
    Check(!restarted.valid && restarted.blockCount == 0,
        "reenabling discards the earlier subscribed and unsubscribed histories");
}

void TestElementLoudnessBatchSubscription() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Stereo, 2), error), "configure element batch subscription");
    constexpr int frames = 19200;
    std::vector<float> tone(frames);
    for (int i = 0; i < frames; ++i) tone[i] = 0.1f * std::sin(0.13f * i);
    BedFixture fixture(LayoutId::Stereo, {tone, tone}, frames);
    SpatialRenderBuffer output;
    const auto render = [&] {
        Check(engine.Process(fixture.frame, output, error), "render trial element subscription block");
        fixture.frame.pts += 4'000'000;
    };

    engine.BeginSpatialBatch();
    render(); // Rendered while unsubscribed: enabling before adoption must not backfill it.
    engine.SetElementLoudnessEnabled(true);
    engine.CommitSpatialBatch();
    Check(engine.ElementLoudness().empty() && !engine.ElementMeters().empty(),
        "enabling at commit does not adopt pre-subscription detail PCM");
    engine.BeginSpatialBatch();
    render();
    Check(engine.ElementLoudness().empty(), "unadopted subscribed PCM has no visible detail");
    engine.DiscardSpatialBatch();
    Check(engine.ElementLoudness().empty(), "discarded trial does not create detailed meters");

    engine.BeginSpatialBatch();
    render();
    engine.SetElementLoudnessEnabled(false);
    engine.SetElementLoudnessEnabled(true);
    engine.CommitSpatialBatch();
    Check(engine.ElementLoudness().empty(),
        "subscription transitions remove pending PCM captured for an earlier subscription");
    engine.BeginSpatialBatch();
    render();
    engine.SetElementLoudnessEnabled(true);
    engine.CommitSpatialBatch();
    auto table = engine.ElementLoudness();
    Check(table.size() == 1 && table.front().valid && table.front().blockCount == 1,
        "idempotent enable preserves subscribed pending PCM until adoption");

    engine.BeginSpatialBatch();
    render();
    engine.DiscardSpatialBatch();
    table = engine.ElementLoudness();
    Check(table.size() == 1 && table.front().blockCount == 1,
        "discarding later trial preserves accepted detailed history");
    engine.BeginSpatialBatch();
    render();
    engine.CommitSpatialBatch();
    table = engine.ElementLoudness();
    Check(table.size() == 1 && table.front().blockCount == 5,
        "only accepted subscribed trial PCM advances detailed 100 ms gates");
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

void TestProgrammeSplit() {
    std::string error;
    SpatialEngine baseline, monitor;
    auto config = Config(LayoutId::Stereo, 2);
    Check(baseline.Configure(config, error), "configure programme reference");
    config.headphone = true;
    config.masterGainDb = -8.0f;
    config.monoMonitor = true;
    config.limiter = true;
    Check(monitor.Configure(config, error), "configure different listening target");
    monitor.SetElementSolo(1, true);
    monitor.SetElementGain(1, -24.0f);
    monitor.SetNormalizationGainDb(-4.0f);
    Check(monitor.SetMonitorRotation(90, 35, -20, error), "rotate monitor independently of programme");
    constexpr int n = 4800;
    std::vector<float> tone(n);
    for (int i = 0; i < n; ++i) tone[i] = 0.25f * std::sin(0.13f * i);
    BedFixture fixture(LayoutId::Stereo, {tone, tone}, n);
    fixture.frame.elements[0].gainDb = -6.0f;
    auto second = fixture.frame.elements[0];
    second.id = 2;
    fixture.frame.elements.push_back(second);
    SpatialRenderBuffer a, b;
    for (int i = 0; i < 6; ++i) {
        fixture.frame.pts = static_cast<std::int64_t>(i) * 1'000'000;
        if (i == 2) monitor.SetElementMute(1, true);
        if (i == 3) {
            config.headphone = false;
            Check(monitor.Configure(config, error), "switch monitor target without programme reset");
            monitor.SetElementMute(1, true);
            monitor.SetElementMute(2, true);
        }
        Check(baseline.Process(fixture.frame, a, error) && monitor.Process(fixture.frame, b, error),
            "render both programme paths");
    }
    const auto normal = baseline.ProgrammeMeters();
    const auto observed = monitor.ProgrammeMeters();
    Check(normal.valid && observed.valid && observed.channelCount == 12 && observed.blockCount == 3,
        "fixed spatial reference integrates through target switch");
    Check(Near(normal.integratedLufs, observed.integratedLufs) &&
        Near(normal.maxTruePeakDbtp, observed.maxTruePeakDbtp), "monitor edits do not change programme");
    Check(Near(observed.samplePeakDbfs, -12.0206f, 0.01f),
        "coherent sum includes both elements and authored gain");
    Check(monitor.Meters().outputPeak == 0.0f && baseline.Meters().outputPeak > 0.2f,
        "muted monitor differs from reference");
    fixture.frame.presentation.presentationId = 2;
    Check(monitor.Process(fixture.frame, b, error) && !monitor.ProgrammeMeters().valid,
        "presentation change starts a new segment");
    monitor.ResetProgramme();
    Check(!monitor.ProgrammeSampleRate() && !monitor.ProgrammeMeters().channelCount,
        "explicit segment reset clears identity");
}

void TestProgrammeBatchCallbacks() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Stereo, 2), error), "configure programme batch callbacks");
    constexpr std::uint32_t frames = 9600;
    std::vector<float> tone(frames);
    for (std::uint32_t i = 0; i < frames; ++i) tone[i] = 0.25f * std::sin(0.13f * i);
    BedFixture fixture(LayoutId::Stereo, {tone, tone}, frames);
    SpatialRenderBuffer output;
    struct Reference {
        std::int64_t pts;
        std::uint32_t frames, rate, channels;
        LoudnessSnapshot snapshot;
    };
    std::vector<Reference> adopted;
    const ProgrammeFrameCallback capture = [&](const std::int64_t pts,
        const std::uint32_t count, const std::uint32_t rate, const std::uint32_t channels,
        const LoudnessSnapshot& snapshot) {
        // Reading these mutex-protected snapshots also pins the lock-free callback boundary.
        const auto current = engine.ProgrammeMeters();
        Check(current.blockCount == snapshot.blockCount && current.channelCount == channels &&
            engine.ProgrammeSampleRate() == rate, "callback can read the just-advanced programme snapshot");
        adopted.push_back({pts, count, rate, channels, snapshot});
    };
    engine.CommitSpatialBatch(capture);
    Check(adopted.empty(), "commit without a batch emits no programme callbacks");
    engine.BeginSpatialBatch();
    for (int i = 0; i < 2; ++i) {
        fixture.frame.pts = 30'000'000'000LL + i * 2'000'000LL;
        Check(engine.Process(fixture.frame, output, error), "render pending programme callback reference");
    }
    Check(adopted.empty() && !engine.ProgrammeMeters().channelCount,
        "pending references do not publish callbacks or programme snapshots");
    engine.CommitSpatialBatch(capture);
    Check(adopted.size() == 2, "accepted batch emits one callback per reference");
    if (adopted.size() == 2) {
        for (std::size_t i = 0; i < adopted.size(); ++i)
            Check(adopted[i].pts == 30'000'000'000LL + static_cast<std::int64_t>(i) * 2'000'000LL &&
                adopted[i].frames == frames && adopted[i].rate == 48000 && adopted[i].channels == 12,
                "programme callback preserves ordered 64-bit 100ns PTS and reference PCM geometry");
        Check(!adopted[0].snapshot.valid && adopted[0].snapshot.blockCount == 0 &&
            adopted[1].snapshot.valid && adopted[1].snapshot.blockCount == 1,
            "each callback receives its own cumulative snapshot rather than the final batch snapshot");
    }
    engine.CommitSpatialBatch(capture);
    Check(adopted.size() == 2, "repeated commit cannot duplicate programme callbacks");
    engine.BeginSpatialBatch();
    Check(engine.Process(fixture.frame, output, error), "render discarded programme callback reference");
    engine.DiscardSpatialBatch();
    engine.CommitSpatialBatch(capture);
    Check(adopted.size() == 2 && engine.ProgrammeMeters().blockCount == 1,
        "discarded references neither callback nor advance the programme meter");
    engine.BeginSpatialBatch();
    Check(engine.Process(fixture.frame, output, error, false), "render unmeasured batch reference");
    engine.CommitSpatialBatch(capture);
    engine.BeginSpatialBatch();
    engine.CommitSpatialBatch(capture);
    Check(adopted.size() == 2, "unmeasured and empty batches emit no programme callbacks");

    fixture.frame.preSpatialized = PreSpatializedMode::Bed;
    fixture.frame.pts = -100001;
    engine.BeginSpatialBatch();
    Check(engine.Process(fixture.frame, output, error), "render pre-spatialized batch reference");
    engine.CommitSpatialBatch(capture);
    Check(adopted.size() == 3 && adopted.back().pts == -100001 && adopted.back().channels == 2 &&
        adopted.back().snapshot.channelCount == 2 && !adopted.back().snapshot.valid,
        "pre-spatialized callback keeps signed PTS and the actual two-channel reference layout");
    engine.BeginSpatialBatch();
    Check(engine.Process(fixture.frame, output, error), "render reference before programme unsubscribe");
    engine.SetProgrammeEnabled(false);
    engine.CommitSpatialBatch(capture);
    Check(adopted.size() == 3 && !engine.ProgrammeMeters().channelCount,
        "unsubscribe clears pending references without producing callbacks");
}

void TestProgrammeRecoveryAndSegments() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Stereo, 2), error), "configure programme recovery");
    constexpr std::uint32_t frames = 19200;
    constexpr std::int64_t origin = 50'000'000'000LL;
    SpatialRenderBuffer pcm;
    pcm.Resize(2, frames);
    for (std::uint32_t channel = 0; channel < pcm.Channels(); ++channel)
        for (std::uint32_t i = 0; i < frames; ++i)
            pcm.Plane(channel)[i] = 0.25f * std::sin(0.13f * i);
    struct Reference {
        std::int64_t pts;
        std::uint32_t frames, rate;
        std::uint64_t revision;
        LoudnessSnapshot snapshot;
        bool hasTail;
        LoudnessSnapshot tail;
    };
    std::vector<Reference> adopted;
    const ProgrammeFrameCallback capture = [&](const std::int64_t pts,
        const std::uint32_t count, const std::uint32_t rate, const std::uint32_t channels,
        const LoudnessSnapshot& snapshot) {
        LoudnessSnapshot tail;
        const bool hasTail = engine.TakeProgrammeTail(tail);
        Check(channels == 2 && engine.ProgrammeSampleRate() == rate,
            "PCM recovery callback keeps source geometry");
        adopted.push_back({pts, count, rate, engine.ProgrammeRevision(), snapshot, hasTail, tail});
    };
    Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, origin, capture),
        "accept first source interval");
    const auto revision = engine.ProgrammeRevision();
    Check(adopted.size() == 1 && adopted.back().snapshot.blockCount == 1,
        "first source interval yields one gated block");
    engine.Reset(true);
    auto endpoint = Config(LayoutId::Layout5_1, 6);
    endpoint.sampleRate = 96000;
    Check(engine.Configure(endpoint, error) && engine.ProgrammeSampleRate() == 48000 &&
        engine.ProgrammeRevision() == revision && engine.ProgrammeMeters().blockCount == 1,
        "device recovery preserves programme meter, source identity and rate");
    Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, origin, capture) && adopted.size() == 1,
        "fully replayed recovery interval does not count again");
    Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, origin + 2'000'000, capture),
        "accept partially replayed source interval");
    Check(adopted.size() == 2 && adopted.back().pts == origin + 4'000'000 &&
        adopted.back().frames == frames / 2 && adopted.back().snapshot.blockCount == 3 &&
        !adopted.back().hasTail && adopted.back().revision == revision,
        "partial replay callback describes only the newly measured source suffix");
    engine.BeginSpatialBatch();
    Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, origin + 6'000'000, capture),
        "stage next source interval");
    engine.DiscardSpatialBatch();
    Check(adopted.size() == 2 && engine.ProgrammeMeters().blockCount == 3 &&
        engine.ProgrammeRevision() == revision, "discard leaves source coverage and identity untouched");
    Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, origin + 6'000'000, capture) &&
        adopted.size() == 3 && adopted.back().frames == frames && adopted.back().snapshot.blockCount == 7,
        "retry after discard accepts the complete interval");

    SpatialRenderBuffer shortPcm;
    shortPcm.Resize(2, 4800);
    for (std::uint32_t channel = 0; channel < 2; ++channel)
        for (std::uint32_t i = 0; i < shortPcm.Frames(); ++i)
            shortPcm.Plane(channel)[i] = pcm.Plane(channel)[i];
    Check(engine.MeasurePcm(shortPcm, 48000, {1, 1}, false, origin + 20'000'000, capture),
        "accept source interval following a gap");
    Check(adopted.size() == 4 && adopted.back().hasTail && adopted.back().tail.blockCount == 7 &&
        adopted.back().snapshot.blockCount == 7 && adopted.back().snapshot.momentaryLufs == -120.0f &&
        adopted.back().snapshot.shortTermLufs == -120.0f && adopted.back().revision == revision,
        "gap publishes prior FIR cutoff before callback and restarts M/S without dropping integrated history");
    for (int i = 1; i < 4; ++i)
        Check(engine.MeasurePcm(shortPcm, 48000, {1, 1}, false,
            origin + 20'000'000 + i * 1'000'000, capture), "accept contiguous post-gap interval");
    Check(adopted.size() == 7 && adopted.back().snapshot.blockCount == 8 &&
        adopted.back().snapshot.momentaryLufs > -120.0f,
        "post-gap momentary gate contains only its four new source blocks");
    Check(engine.MeasurePcm(shortPcm, 44100, {1, 1}, false, origin, capture),
        "accept changed source rate at previously covered PTS");
    Check(adopted.size() == 8 && adopted.back().hasTail && adopted.back().tail.blockCount == 8 &&
        adopted.back().revision > revision && adopted.back().rate == 44100 &&
        adopted.back().frames == shortPcm.Frames() && !adopted.back().snapshot.valid,
        "new source identity drains old FIR, resets coverage and starts a fresh programme meter");
    LoudnessSnapshot consumed;
    Check(!engine.TakeProgrammeTail(consumed), "programme tail is consumed once");
    engine.Reset();
    Check(!engine.ProgrammeSampleRate() && !engine.ProgrammeMeters().channelCount,
        "source reset clears programme state and recovery coverage");
}

void TestProgrammeUnknownPtsIsolation() {
    SpatialEngine engine, clean;
    constexpr std::int64_t unknown = std::numeric_limits<std::int64_t>::min();
    constexpr std::uint32_t frames = 4800;
    SpatialRenderBuffer pcm;
    pcm.Resize(2, frames);
    const auto fill = [&](const float amplitude) {
        for (std::uint32_t channel = 0; channel < pcm.Channels(); ++channel)
            for (std::uint32_t i = 0; i < frames; ++i)
                pcm.Plane(channel)[i] = amplitude * std::sin(0.13f * i);
    };
    struct Reference {
        std::int64_t pts;
        std::uint64_t revision, epoch, tailRevision;
        bool hasTail;
        LoudnessSnapshot snapshot, tail;
    };
    std::vector<Reference> adopted;
    const ProgrammeFrameCallback capture = [&](const std::int64_t pts,
        const std::uint32_t count, const std::uint32_t rate, const std::uint32_t channels,
        const LoudnessSnapshot& snapshot) {
        LoudnessSnapshot tail;
        std::uint64_t tailRevision = 0;
        const auto hasTail = engine.TakeProgrammeTail(tail, tailRevision);
        Check(count == frames && rate == 48000 && channels == 2,
            "unknown timing keeps accepted source PCM geometry");
        adopted.push_back({pts, engine.ProgrammeRevision(), engine.ProgrammeEpoch(),
            tailRevision, hasTail, snapshot, tail});
    };
    fill(0.8f);
    for (int i = 0; i < 32; ++i)
        Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, i * 1'000'000LL, capture),
            "integrate timed source before unknown timestamp");
    const auto timedRevision = engine.ProgrammeRevision();
    const auto timedEpoch = engine.ProgrammeEpoch();
    const auto timed = engine.ProgrammeMeters();
    Check(timed.valid && timed.blockCount == 29 && timed.shortTermLufs > -120.0f,
        "timed baseline has integrated and short-term history");
    engine.BeginSpatialBatch();
    Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, unknown, capture),
        "stage an untimed reference");
    engine.DiscardSpatialBatch();
    Check(engine.ProgrammeRevision() == timedRevision && engine.ProgrammeEpoch() == timedEpoch &&
        engine.MeasurePcm(pcm, 48000, {1, 1}, false, 0, capture) && adopted.size() == 32,
        "discarded untimed reference preserves timed identity, epoch and replay coverage");

    fill(1.2f);
    for (int i = 0; i < 4; ++i) {
        Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, unknown, capture),
            "accept untimed reference without replay suppression");
        Check(adopted.back().pts == unknown && adopted.back().epoch == timedEpoch &&
            adopted.back().revision > timedRevision,
            "untimed callback preserves unknown PTS and adopts an isolated revision");
        Check(adopted.back().hasTail == (i == 0),
            "only the timed predecessor exports a FIR tail into the untimed callback");
        if (i == 0) {
            Check(adopted.back().tailRevision == timedRevision &&
                adopted.back().tail.blockCount == timed.blockCount &&
                !adopted.back().snapshot.valid && !adopted.back().snapshot.blockCount &&
                adopted.back().snapshot.shortTermLufs == -120.0f,
                "predecessor tail retains its revision while untimed integration starts empty");
        }
    }
    const auto unknownRevision = engine.ProgrammeRevision();
    Check(adopted.size() == 36 && adopted.back().snapshot.blockCount == 1,
        "untimed references keep live metering without inheriting timed integrated blocks");
    engine.FlushTruePeak();
    fill(0.001f);
    engine.BeginSpatialBatch();
    Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, 0, capture),
        "stage timed restoration after unknown PTS");
    engine.DiscardSpatialBatch();
    Check(engine.ProgrammeRevision() == unknownRevision && engine.ProgrammeEpoch() == timedEpoch,
        "discarded timed restoration cannot advance the logical epoch");
    for (int i = 0; i < 4; ++i) {
        Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, i * 1'000'000LL, capture) &&
            clean.MeasurePcm(pcm, 48000, {1, 1}, false, i * 1'000'000LL),
            "adopt quiet timed source after unknown timestamp");
        Check(adopted.back().epoch == timedEpoch + 1 &&
            adopted.back().revision > unknownRevision && !adopted.back().hasTail,
            "timed restoration starts one new group without exporting untimed FIR state");
        const auto actual = adopted.back().snapshot;
        const auto expected = clean.ProgrammeMeters();
        Check(actual.valid == expected.valid && actual.blockCount == expected.blockCount &&
            Near(actual.momentaryLufs, expected.momentaryLufs) &&
            Near(actual.shortTermLufs, expected.shortTermLufs) &&
            Near(actual.integratedLufs, expected.integratedLufs) &&
            Near(actual.loudnessRangeLu, expected.loudnessRangeLu) &&
            Near(actual.truePeakDbtp, expected.truePeakDbtp) &&
            Near(actual.maxTruePeakDbtp, expected.maxTruePeakDbtp) &&
            Near(actual.samplePeakDbfs, expected.samplePeakDbfs),
            "restored timed meter matches clean integration, filters, LRA and peak holds");
    }
    Check(adopted.size() == 40 && adopted.back().snapshot.blockCount == 1 &&
        engine.MeasurePcm(pcm, 48000, {1, 1}, false, 0, capture) && adopted.size() == 40,
        "restored source accepts a formerly covered PTS once and suppresses its later replay");
    engine.ResetProgramme();
    Check(engine.ProgrammeEpoch() == timedEpoch + 2, "explicit source reset advances the logical epoch");
}

void TestProgrammeReferenceKindAdoption() {
    SpatialEngine engine;
    std::string error;
    BedFixture fixture(LayoutId::Unknown, {0.1f, 0.1f}, 4800);
    fixture.frame.preSpatialized = PreSpatializedMode::Bed;
    SpatialRenderBuffer pcm;
    Check(SpatialEngine::RenderProgrammeReference(fixture.frame, pcm, error),
        "render equal-geometry pre-spatialized reference");
    Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, 0), "accept initial PCM reference kind");
    const auto pcmRevision = engine.ProgrammeRevision();
    const auto epoch = engine.ProgrammeEpoch();
    std::size_t callbacks = 0;
    const ProgrammeFrameCallback capture = [&](std::int64_t, std::uint32_t,
        std::uint32_t, std::uint32_t, const LoudnessSnapshot&) { ++callbacks; };
    engine.BeginSpatialBatch();
    Check(engine.MeasureSpatialProgramme(fixture.frame, error, capture), "stage spatial reference kind");
    engine.DiscardSpatialBatch();
    Check(!callbacks && engine.ProgrammeRevision() == pcmRevision &&
        engine.MeasurePcm(pcm, 48000, {1, 1}, false, 0, capture) && !callbacks,
        "discarded spatial trial cannot replace PCM kind or its replay coverage");
    Check(engine.MeasureSpatialProgramme(fixture.frame, error, capture) && callbacks == 1 &&
        engine.ProgrammeRevision() > pcmRevision && engine.ProgrammeEpoch() == epoch,
        "adopted spatial kind splits equal-weight PCM reference at the same timestamp");
    const auto spatialRevision = engine.ProgrammeRevision();
    Check(engine.MeasurePcm(pcm, 48000, {1, 1}, false, 0, capture) && callbacks == 2 &&
        engine.ProgrammeRevision() > spatialRevision && engine.ProgrammeEpoch() == epoch,
        "accepted fallback PCM splits adopted spatial kind without advancing reset epoch");
}

void TestStrictProgrammeReference() {
    BedFixture fixture(LayoutId::Stereo, {0.25f, -0.5f}, 16);
    fixture.frame.sampleRate = 44100;
    SpatialRenderBuffer reference;
    std::string error;
    Check(!SpatialEngine::RenderProgrammeReference(fixture.frame, reference, error, true) &&
        !error.empty(), "strict reference rejects incomplete authored gain");
    fixture.frame.authoredGainComplete = true;
    Check(SpatialEngine::RenderProgrammeReference(fixture.frame, reference, error, true) &&
        reference.Channels() == 12 && reference.Frames() == fixture.frame.frames &&
        Near(reference.Plane(0)[0], 0.25f) && Near(reference.Plane(1)[0], -0.5f),
        "strict reference renders authored source samples without endpoint resampling");
    fixture.frame.preSpatialized = PreSpatializedMode::Bed;
    fixture.frame.elements.front().gainDb = -12.0f;
    Check(SpatialEngine::RenderProgrammeReference(fixture.frame, reference, error, true) &&
        reference.Channels() == 2 && Near(reference.Plane(0)[0], 0.25f) &&
        Near(reference.Plane(1)[0], -0.5f),
        "pre-spatialized reference preserves source PCM without repeating authored gain");
    fixture.frame.elements.front().frames = 15;
    Check(!SpatialEngine::RenderProgrammeReference(fixture.frame, reference, error, true),
        "strict reference rejects short element PCM");
    fixture.frame.elements.front().frames = 16;
    fixture.pointers[1] = nullptr;
    Check(!SpatialEngine::RenderProgrammeReference(fixture.frame, reference, error, true),
        "strict reference rejects a missing source plane");
    fixture.frame.elements.clear();
    Check(!SpatialEngine::RenderProgrammeReference(fixture.frame, reference, error, true),
        "strict reference rejects an unexplained empty source frame");
    fixture.frame.decoderPostProcessTail = true;
    Check(SpatialEngine::RenderProgrammeReference(fixture.frame, reference, error, true) &&
        reference.Empty(), "explicit decoder postprocessor tail contributes no invented programme PCM");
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

void TestPhysicalProcessingOwnership() {
    std::string error;
    auto config = Config(LayoutId::Layout5_1, 6);
    config.bassManagement = true;
    SpatialEngine baseline, calibrated, owned;
    Check(baseline.Configure(config, error) && calibrated.Configure(config, error) &&
        owned.Configure(config, error), "configure physical-processing ownership");
    SpeakerCalibration sub;
    sub.id = SpeakerId::LowFrequency;
    sub.trimDb = -6.0f;
    calibrated.SetSpeakerCalibration(sub);
    SpeakerCalibration front;
    front.id = SpeakerId::FrontLeft;
    front.trimDb = -12.0f;
    front.delayMs = 1.0f;
    owned.SetSpeakerCalibration(front);
    owned.SetDeviceProcessingEnabled(true);
    BedFixture fixture(LayoutId::Layout5_1, {0.5f, 0.0f, 0.0f, 0.25f, 0.0f, 0.0f}, 512);
    SpatialRenderBuffer a, b, c;
    Check(baseline.Process(fixture.frame, a, error) && calibrated.Process(fixture.frame, b, error),
        "render bass routing before sub calibration");
    Check(Near(b.Plane(3)[511], a.Plane(3)[511] * 0.501187f, 1.0e-5f),
        "sub trim covers original LFE and redirected bass exactly once");
    Check(owned.Process(fixture.frame, c, error) && Near(c.Plane(0)[0], 0.5f) &&
        Near(c.Plane(0)[511], 0.5f) && Near(c.Plane(3)[511], 0.25f),
        "device-owned processing bypasses legacy bass, trim and delay");
    fixture.frame.preSpatialized = PreSpatializedMode::Bed;
    Check(owned.Process(fixture.frame, c, error) && Near(c.Plane(0)[0], 0.5f) &&
        Near(c.Plane(3)[511], 0.25f), "device ownership also covers pre-spatialized beds");
    Check(owned.Configure(config, error) && owned.Process(fixture.frame, c, error) &&
        Near(c.Plane(0)[0], 0.5f) && Near(c.Plane(3)[511], 0.25f),
        "same-endpoint reconfiguration preserves explicit device ownership");
    owned.Reset();
    Check(owned.Process(fixture.frame, c, error) && Near(c.Plane(0)[0], 0.5f) &&
        Near(c.Plane(3)[511], 0.25f), "reset preserves explicit device ownership");
    owned.SetDeviceProcessingEnabled(false);
    Check(owned.Process(fixture.frame, c, error) && Near(c.Plane(0)[0], 0.0f) &&
        c.Plane(0)[511] < 0.2f && c.Plane(3)[511] > 0.25f,
        "explicit device disable restores retained bass, trim and delay for pre-spatialized beds");

    SpatialEngine tails;
    Check(tails.Configure(config, error), "configure ownership tail reset");
    tails.SetSpeakerCalibration(front);
    BedFixture impulse(LayoutId::Layout5_1,
        std::vector<std::vector<float>>{{1.0f}, {0.0f}, {0.0f}, {0.0f}, {0.0f}, {0.0f}}, 16);
    Check(tails.Process(impulse.frame, c, error), "prime legacy bass and speaker-delay tails");
    tails.SetDeviceProcessingEnabled(true);
    tails.SetDeviceProcessingEnabled(false);
    BedFixture silence(LayoutId::Layout5_1, std::vector<float>(6, 0.0f), 96);
    Check(tails.Process(silence.frame, c, error) && EarEnergy(c, 0) == 0.0f && EarEnergy(c, 3) == 0.0f,
        "ownership transition cannot resurrect old bass or delay tails");

    SpatialEngine headphones, dirtyHeadphones;
    config = Config(LayoutId::Stereo, 2);
    config.headphone = true;
    Check(headphones.Configure(config, error), "configure clean headphone processing");
    config.bassManagement = true;
    Check(dirtyHeadphones.Configure(config, error), "configure headphone with physical settings");
    front.enabled = false;
    dirtyHeadphones.SetSpeakerCalibration(front);
    sub.enabled = false;
    dirtyHeadphones.SetSpeakerCalibration(sub);
    fixture.frame.preSpatialized = PreSpatializedMode::None;
    Check(headphones.Process(fixture.frame, a, error) && dirtyHeadphones.Process(fixture.frame, b, error) &&
        SamePcm(a, b), "headphone virtual bus ignores physical bass and speaker calibration");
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

void TestBackCenterAutoUpmixMarker() {
    std::printf("[spatial-engine-test] MARKER backcenter-auto-upmix-6_1\n");
    const LayoutId targets[] = {LayoutId::Layout7_1, LayoutId::Layout7_1_4};
    for (const auto layout : targets) {
        SpatialEngine engine;
        std::string error;
        const auto channels = GetLayout(layout).channels;
        Check(engine.Configure(Config(layout, channels), error),
            "marker configure BackCenter Auto upmix");

        // Layout6_1 order: FL, FR, FC, LFE, BC, SL, SR. Isolate BC so a
        // silent result proves the missing upmix mapping.
        BedFixture fixture(LayoutId::Layout6_1,
            {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}, 8);
        SpatialRenderBuffer output;
        Check(engine.Process(fixture.frame, output, error),
            "marker process BackCenter Auto upmix");

        int backLeft = -1;
        int backRight = -1;
        const auto& target = GetLayout(layout);
        for (std::uint32_t channel = 0; channel < target.channels; ++channel) {
            if (target.speakers[channel] == SpeakerId::BackLeft) backLeft = static_cast<int>(channel);
            if (target.speakers[channel] == SpeakerId::BackRight) backRight = static_cast<int>(channel);
        }
        Check(backLeft >= 0 && backRight >= 0,
            "marker target exposes BackLeft and BackRight");
        if (backLeft >= 0 && backRight >= 0) {
            Check(Near(output.Plane(static_cast<std::uint32_t>(backLeft))[0], 0.70710678f),
                "marker BackCenter reaches BackLeft");
            Check(Near(output.Plane(static_cast<std::uint32_t>(backRight))[0], 0.70710678f),
                "marker BackCenter reaches BackRight");
        }
    }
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

void TestSixtyFourElements() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout7_1_4, 12), error),
        "configure 64-element bus");

    constexpr std::uint32_t count = 64;
    constexpr std::uint32_t frames = 256;
    std::vector<std::vector<float>> data(count, std::vector<float>(frames, 0.015625f));
    std::vector<const float*> planes(count);
    for (std::uint32_t i = 0; i < count; ++i) planes[i] = data[i].data();

    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = frames;
    frame.elements.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        SpatialElement object;
        object.id = i + 1;
        object.type = ElementType::Object;
        object.channels = 1;
        object.frames = frames;
        object.planar = &planes[i];
        const auto azimuth = static_cast<float>(i) * 2.39996323f; // golden angle
        const auto elevation = (i & 1u) ? 0.6f : -0.35f;
        const auto horizontal = std::sqrt((std::max)(0.0f, 1.0f - elevation * elevation));
        object.position = {horizontal * std::cos(azimuth), elevation,
            horizontal * std::sin(azimuth)};
        object.editablePosition = true;
        frame.elements.push_back(object);
    }

    SpatialRenderBuffer output;
    Check(engine.Process(frame, output, error), "process 64 simultaneous objects");
    Check(output.Channels() == 12 && output.Frames() == frames, "64-element output shape");
    float energy = 0.0f;
    for (std::uint32_t channel = 0; channel < output.Channels(); ++channel)
        for (std::uint32_t i = 0; i < output.Frames(); ++i) {
            const auto sample = output.Plane(channel)[i];
            Check(std::isfinite(sample), "64-element output stays finite");
            energy += sample * sample;
        }
    Check(energy > 0.0f, "64-element bus carries energy");
    Check(engine.Snapshot().elements.size() == count, "scene lists all 64 objects");
    Check(engine.ElementMeters().size() == count, "element meters cover all 64 objects");
    Check(engine.Process(frame, output, error), "64-element second block");
}

void TestTopSpeakerObject() {
    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout7_1_4, 12), error),
        "configure 7.1.4 top-speaker route");

    std::vector<float> mono(8, 1.0f);
    const float* planes[1] = {mono.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 8;
    SpatialElement object;
    object.id = 21;
    object.type = ElementType::Object;
    object.channels = 1;
    object.frames = 8;
    object.planar = planes;
    object.position = {-0.5f, 0.70710678f, 0.5f}; // TFL unit-sphere
    object.width = 0.0f;
    frame.elements.push_back(object);

    SpatialRenderBuffer output;
    Check(engine.Process(frame, output, error), "process top-front object");
    Check(output.Channels() == 12, "7.1.4 render bus has 12 channels");
    // Layout7_1_4 order: FL FR FC LFE BL BR SL SR TFL TFR TBL TBR.
    Check(output.Plane(8)[0] > 0.50f, "TFL receives the top-front object");
    Check(output.Plane(8)[0] > output.Plane(0)[0],
        "TFL dominates FL for a top-front object");
    Check(output.Plane(8)[0] > output.Plane(9)[0],
        "TFL dominates TFR for a top-front object");

    const auto scene = engine.Snapshot();
    Check(scene.renderChannels == 12 && scene.renderLayout == LayoutId::Layout7_1_4,
        "scene reports the 7.1.4 render bus");
    Check(scene.speakers.size() == 12, "scene lists all 12 render speakers");
    if (scene.speakers.size() == 12) {
        Check(scene.speakers[8].id == SpeakerId::TopFrontLeft,
            "scene slot 8 is TFL");
        Check(Near(scene.speakers[8].position.y, 0.70710678f, 1.0e-3f),
            "scene TFL uses the unit-sphere 45-degree height");
    }
}

void TestSpeakerLayoutGeometry() {
    const auto& layout714 = GetLayout(LayoutId::Layout7_1_4);
    Check(layout714.channels == 12, "7.1.4 has 12 channels");
    Check(layout714.speakers[0] == SpeakerId::FrontLeft &&
        layout714.speakers[1] == SpeakerId::FrontRight &&
        layout714.speakers[2] == SpeakerId::FrontCenter &&
        layout714.speakers[3] == SpeakerId::LowFrequency,
        "7.1.4 front/LFE slot order");
    Check(layout714.speakers[4] == SpeakerId::BackLeft &&
        layout714.speakers[5] == SpeakerId::BackRight &&
        layout714.speakers[6] == SpeakerId::SideLeft &&
        layout714.speakers[7] == SpeakerId::SideRight,
        "7.1.4 surround/side slot order");
    Check(layout714.speakers[8] == SpeakerId::TopFrontLeft &&
        layout714.speakers[9] == SpeakerId::TopFrontRight &&
        layout714.speakers[10] == SpeakerId::TopBackLeft &&
        layout714.speakers[11] == SpeakerId::TopBackRight,
        "7.1.4 height slot order");

    const auto top = SpeakerPosition(SpeakerId::TopFrontLeft, LayoutId::Layout7_1_4);
    const auto azimuth = std::atan2(top.x, top.z) * 180.0f / 3.14159265f;
    const auto elevation = std::asin(top.y) * 180.0f / 3.14159265f;
    Check(Near(azimuth, -45.0f, 0.1f), "TFL azimuth is -45 degrees");
    Check(Near(elevation, 45.0f, 0.1f), "TFL elevation is 45 degrees");

    const auto back51 = SpeakerPosition(SpeakerId::BackLeft, LayoutId::Layout5_1);
    const auto back51Azimuth = std::atan2(back51.x, back51.z) * 180.0f / 3.14159265f;
    Check(Near(back51Azimuth, -115.0f, 0.1f),
        "5.1 back-left uses the 115-degree surround placement");
    const auto back71 = SpeakerPosition(SpeakerId::BackLeft, LayoutId::Layout7_1_4);
    const auto back71Azimuth = std::atan2(back71.x, back71.z) * 180.0f / 3.14159265f;
    Check(Near(back71Azimuth, -135.0f, 0.1f),
        "7.1.4 back-left uses the discrete 135-degree placement");
    const auto length = std::sqrt(back51.x * back51.x + back51.y * back51.y +
        back51.z * back51.z);
    Check(Near(length, 1.0f, 1.0e-3f), "back-left stays on the unit sphere");

    SpatialEngine engine;
    std::string error;
    Check(engine.Configure(Config(LayoutId::Layout5_1, 6), error),
        "configure 5.1 scene snapshot");
    BedFixture fixture(LayoutId::Layout5_1, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}, 8);
    SpatialRenderBuffer output;
    Check(engine.Process(fixture.frame, output, error), "process 5.1 scene snapshot");
    const auto scene = engine.Snapshot();
    Check(scene.renderLayout == LayoutId::Layout5_1 && scene.speakers.size() == 6,
        "5.1 scene lists six speakers");
    if (scene.speakers.size() == 6) {
        const auto sceneBack = scene.speakers[4].position;
        const auto sceneAzimuth = std::atan2(sceneBack.x, sceneBack.z) * 180.0f / 3.14159265f;
        Check(Near(sceneAzimuth, -115.0f, 0.1f),
            "5.1 scene publishes the 115-degree back-left");
    }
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
    TestHoaBasisRegression();
    TestHoaGoldenDirections();
    TestBinauralHeadphone();
    TestParametricDirectionCues();
    TestSpatialSceneFallback();
    TestListenerRotation();
    TestHeadphoneRotationAndPreBinaural();
    TestSofaUnavailableAndRollback();
    TestElementGain();
    TestElementMonitor();
    TestElementLoudness();
    TestElementLoudnessSubscription();
    TestElementLoudnessBatchSubscription();
    TestSpeakerCalibration();
    TestLoudnessMeter();
    TestProgrammeSplit();
    TestProgrammeBatchCallbacks();
    TestProgrammeRecoveryAndSegments();
    TestProgrammeUnknownPtsIsolation();
    TestProgrammeReferenceKindAdoption();
    TestStrictProgrammeReference();
    TestTruePeakMeter();
    TestBassManagement();
    TestPhysicalProcessingOwnership();
    TestLimiter();
    TestBedPolicyOverride();
    TestBackCenterAutoUpmixMarker();
    TestMonoMonitor();
    TestObjectWidthScale();
    TestSixtyFourElements();
    TestTopSpeakerObject();
    TestSpeakerLayoutGeometry();
    TestMeter();
    TestClipCounter();
    TestInvalidConfig();
    if (failures == 0) {
        std::printf("[spatial-engine-test] PASS: frame + bed + object + HOA + binaural + bass + limiter + monitor + meter\n");
        return 0;
    }
    return 1;
}
