#pragma once

#include <cstdint>

#ifdef FFFNATIVE_EXPORTS
#define FFF3FP_SPATIAL_ROUTER_API __declspec(dllexport)
#else
#define FFF3FP_SPATIAL_ROUTER_API __declspec(dllimport)
#endif

namespace FFFPlayer::Spatial {

// The body's codec policy for spatial audio. Native means the kernel may decode
// and render it. Licensed means the kernel must not touch the bitstream unless a
// module has claimed the track. Passthrough means the module packs IEC 61937.
enum class CodecRoute : std::uint32_t {
    Native = 0,
    Licensed = 1,
    Passthrough = 2,
};

struct CodecDecision {
    CodecRoute route;
    const char* family;
    bool licensed;
};

// `avCodecId` is an FFmpeg AVCodecID. Keep this function free of FFmpeg headers
// so the policy can be unit-tested without linking libavcodec.
CodecDecision FFF3FP_SPATIAL_ROUTER_API ClassifyCodec(std::int32_t avCodecId,
    bool passthroughRequested = false) noexcept;

// True for every codec whose decoder/renderer is authorization-gated. The
// kernel must not route these ids to a decoder; the licensed module owns them.
bool FFF3FP_SPATIAL_ROUTER_API IsLicensedCodec(std::int32_t avCodecId) noexcept;

} // namespace FFFPlayer::Spatial
