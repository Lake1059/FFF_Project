#include "pch.h"

#include "3FP/Spatial/SpatialTypes.h"

#include <array>

namespace FFFPlayer::Spatial {
namespace {

constexpr LayoutDefinition MakeLayout(const LayoutId id, const char* name,
    const std::initializer_list<SpeakerId> speakers) noexcept {
    LayoutDefinition layout{};
    layout.id = id;
    layout.name = name;
    layout.channels = static_cast<std::uint32_t>(speakers.size());
    std::uint32_t index = 0;
    for (const auto speaker : speakers) {
        if (index >= layout.speakers.size()) break;
        layout.speakers[index++] = speaker;
    }
    return layout;
}

const std::array<LayoutDefinition, 18>& Layouts() noexcept {
    static const std::array<LayoutDefinition, 18> layouts = {
        MakeLayout(LayoutId::Unknown, "Unknown", {}),
        MakeLayout(LayoutId::Mono, "Mono", {SpeakerId::FrontCenter}),
        MakeLayout(LayoutId::Stereo, "Stereo", {SpeakerId::FrontLeft, SpeakerId::FrontRight}),
        MakeLayout(LayoutId::Layout2_1, "2.1",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::LowFrequency}),
        MakeLayout(LayoutId::Layout3_0, "3.0",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter}),
        MakeLayout(LayoutId::Quad, "Quad",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::BackLeft, SpeakerId::BackRight}),
        MakeLayout(LayoutId::Layout5_0, "5.0",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::BackLeft, SpeakerId::BackRight}),
        MakeLayout(LayoutId::Layout5_1, "5.1",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackLeft, SpeakerId::BackRight}),
        MakeLayout(LayoutId::Layout6_1, "6.1",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackCenter, SpeakerId::SideLeft,
                SpeakerId::SideRight}),
        MakeLayout(LayoutId::Layout7_1, "7.1",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackLeft, SpeakerId::BackRight,
                SpeakerId::SideLeft, SpeakerId::SideRight}),
        MakeLayout(LayoutId::Layout5_1_2, "5.1.2",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackLeft, SpeakerId::BackRight,
                SpeakerId::TopFrontLeft, SpeakerId::TopFrontRight}),
        MakeLayout(LayoutId::Layout5_1_4, "5.1.4",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackLeft, SpeakerId::BackRight,
                SpeakerId::TopFrontLeft, SpeakerId::TopFrontRight,
                SpeakerId::TopBackLeft, SpeakerId::TopBackRight}),
        MakeLayout(LayoutId::Layout7_1_2, "7.1.2",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackLeft, SpeakerId::BackRight,
                SpeakerId::SideLeft, SpeakerId::SideRight,
                SpeakerId::TopFrontLeft, SpeakerId::TopFrontRight}),
        MakeLayout(LayoutId::Layout7_1_4, "7.1.4",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackLeft, SpeakerId::BackRight,
                SpeakerId::SideLeft, SpeakerId::SideRight,
                SpeakerId::TopFrontLeft, SpeakerId::TopFrontRight,
                SpeakerId::TopBackLeft, SpeakerId::TopBackRight}),
        MakeLayout(LayoutId::Layout9_1_6, "9.1.6",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackLeft, SpeakerId::BackRight,
                SpeakerId::WideLeft, SpeakerId::WideRight,
                SpeakerId::SideLeft, SpeakerId::SideRight,
                SpeakerId::TopFrontLeft, SpeakerId::TopFrontRight,
                SpeakerId::TopBackLeft, SpeakerId::TopBackRight,
                SpeakerId::TopSideLeft, SpeakerId::TopSideRight}),
        MakeLayout(LayoutId::Auro9_1, "Auro 9.1",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackLeft, SpeakerId::BackRight,
                SpeakerId::SideLeft, SpeakerId::SideRight, SpeakerId::TopFrontCenter}),
        MakeLayout(LayoutId::Auro10_1, "Auro 10.1",
            {SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter,
                SpeakerId::LowFrequency, SpeakerId::BackLeft, SpeakerId::BackRight,
                SpeakerId::SideLeft, SpeakerId::SideRight,
                SpeakerId::TopFrontLeft, SpeakerId::TopFrontRight}),
        MakeLayout(LayoutId::Custom, "Custom", {}),
    };
    return layouts;
}

} // namespace

const LayoutDefinition& GetLayout(const LayoutId id) noexcept {
    const auto& layouts = Layouts();
    const auto index = static_cast<std::size_t>(id);
    if (index >= layouts.size()) return layouts[0];
    return layouts[index];
}

LayoutId LayoutForChannels(const std::uint32_t channels) noexcept {
    switch (channels) {
        case 1: return LayoutId::Mono;
        case 2: return LayoutId::Stereo;
        case 3: return LayoutId::Layout3_0;
        case 4: return LayoutId::Quad;
        case 5: return LayoutId::Layout5_0;
        case 6: return LayoutId::Layout5_1;
        case 7: return LayoutId::Layout6_1;
        case 8: return LayoutId::Layout7_1;
        case 9: return LayoutId::Auro9_1;
        case 10: return LayoutId::Layout5_1_4;
        case 12: return LayoutId::Layout7_1_4;
        case 16: return LayoutId::Layout9_1_6;
        default: return LayoutId::Unknown;
    }
}

const char* LayoutName(const LayoutId id) noexcept {
    return GetLayout(id).name;
}

const char* SpeakerName(const SpeakerId id) noexcept {
    switch (id) {
        case SpeakerId::FrontLeft: return "FL";
        case SpeakerId::FrontRight: return "FR";
        case SpeakerId::FrontCenter: return "FC";
        case SpeakerId::LowFrequency: return "LFE";
        case SpeakerId::BackLeft: return "BL";
        case SpeakerId::BackRight: return "BR";
        case SpeakerId::FrontLeftOfCenter: return "FLC";
        case SpeakerId::FrontRightOfCenter: return "FRC";
        case SpeakerId::BackCenter: return "BC";
        case SpeakerId::SideLeft: return "SL";
        case SpeakerId::SideRight: return "SR";
        case SpeakerId::TopFrontLeft: return "TFL";
        case SpeakerId::TopFrontCenter: return "TFC";
        case SpeakerId::TopFrontRight: return "TFR";
        case SpeakerId::TopBackLeft: return "TBL";
        case SpeakerId::TopBackCenter: return "TBC";
        case SpeakerId::TopBackRight: return "TBR";
        case SpeakerId::TopSideLeft: return "TSL";
        case SpeakerId::TopSideRight: return "TSR";
        case SpeakerId::WideLeft: return "WL";
        case SpeakerId::WideRight: return "WR";
        case SpeakerId::LowFrequency2: return "LFE2";
        default: return "?";
    }
}

bool IsTopSpeaker(const SpeakerId id) noexcept {
    switch (id) {
        case SpeakerId::TopFrontLeft:
        case SpeakerId::TopFrontCenter:
        case SpeakerId::TopFrontRight:
        case SpeakerId::TopBackLeft:
        case SpeakerId::TopBackCenter:
        case SpeakerId::TopBackRight:
        case SpeakerId::TopSideLeft:
        case SpeakerId::TopSideRight:
            return true;
        default:
            return false;
    }
}

Vec3 SpeakerPosition(const SpeakerId id, const LayoutId layout) noexcept {
    constexpr float rootHalf = 0.70710678f;
    constexpr float rootThree = 0.86602540f;
    // 5.x bed surrounds sit at +/-115 degrees (the classic Dolby/Windows
    // placement). 7.1 and the immersive layouts use the discrete +/-135
    // back pair, with side speakers already occupying +/-90.
    const bool surround115 = layout == LayoutId::Layout5_0 ||
        layout == LayoutId::Layout5_1 ||
        layout == LayoutId::Layout5_1_2 ||
        layout == LayoutId::Layout5_1_4;
    constexpr float back115X = 0.90630779f;   // sin(115 deg)
    constexpr float back115Z = -0.42261826f;  // cos(115 deg)
    switch (id) {
        case SpeakerId::FrontLeft: return {-0.5f, 0.0f, rootThree};
        case SpeakerId::FrontRight: return {0.5f, 0.0f, rootThree};
        case SpeakerId::FrontCenter: return {0.0f, 0.0f, 1.0f};
        case SpeakerId::LowFrequency: return {0.0f, -0.2f, 0.8f};
        case SpeakerId::BackLeft:
            return surround115 ? Vec3{-back115X, 0.0f, back115Z}
                               : Vec3{-rootHalf, 0.0f, -rootHalf};
        case SpeakerId::BackRight:
            return surround115 ? Vec3{back115X, 0.0f, back115Z}
                               : Vec3{rootHalf, 0.0f, -rootHalf};
        case SpeakerId::FrontLeftOfCenter: return {-0.3f, 0.0f, 0.95f};
        case SpeakerId::FrontRightOfCenter: return {0.3f, 0.0f, 0.95f};
        case SpeakerId::BackCenter: return {0.0f, 0.0f, -1.0f};
        case SpeakerId::SideLeft: return {-1.0f, 0.0f, 0.0f};
        case SpeakerId::SideRight: return {1.0f, 0.0f, 0.0f};
        case SpeakerId::TopFrontLeft: return {-0.5f, rootHalf, 0.5f};
        case SpeakerId::TopFrontCenter: return {0.0f, rootHalf, rootHalf};
        case SpeakerId::TopFrontRight: return {0.5f, rootHalf, 0.5f};
        case SpeakerId::TopBackLeft: return {-0.5f, rootHalf, -0.5f};
        case SpeakerId::TopBackCenter: return {0.0f, rootHalf, -rootHalf};
        case SpeakerId::TopBackRight: return {0.5f, rootHalf, -0.5f};
        case SpeakerId::TopSideLeft: return {-rootHalf, rootHalf, 0.0f};
        case SpeakerId::TopSideRight: return {rootHalf, rootHalf, 0.0f};
        case SpeakerId::WideLeft: return {-rootThree, 0.0f, 0.5f};
        case SpeakerId::WideRight: return {rootThree, 0.0f, 0.5f};
        case SpeakerId::LowFrequency2: return {0.0f, -0.2f, 0.8f};
        default: return {0.0f, 0.0f, 0.0f};
    }
}

void SpatialRenderBuffer::Resize(const std::uint32_t channels, const std::uint32_t frames) {
    channels_ = channels;
    frames_ = frames;
    if (planes_.size() != channels) planes_.resize(channels);
    for (auto& plane : planes_) {
        if (plane.size() != frames) plane.resize(frames);
    }
}

void SpatialRenderBuffer::Clear() noexcept {
    for (auto& plane : planes_) std::fill(plane.begin(), plane.end(), 0.0f);
}

} // namespace FFFPlayer::Spatial
