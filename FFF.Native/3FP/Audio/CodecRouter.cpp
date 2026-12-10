#include "pch.h"

#include "3FP/Audio/CodecRouter.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace FFFPlayer::Spatial {
namespace {

constexpr CodecDecision Native(const char* family) noexcept {
    return {CodecRoute::Native, family, false};
}

constexpr CodecDecision Licensed(const char* family) noexcept {
    return {CodecRoute::Licensed, family, true};
}

} // namespace

bool IsLicensedCodec(const std::int32_t avCodecId) noexcept {
    switch (avCodecId) {
        case AV_CODEC_ID_AC3:
        case AV_CODEC_ID_EAC3:
        case AV_CODEC_ID_TRUEHD:
        case AV_CODEC_ID_MLP:
        case AV_CODEC_ID_DTS:
            return true;
#ifdef AV_CODEC_ID_AC4
        case AV_CODEC_ID_AC4:
            return true;
#endif
        default:
            return false;
    }
}

CodecDecision ClassifyCodec(const std::int32_t avCodecId,
    const bool passthroughRequested) noexcept {
    switch (avCodecId) {
        case AV_CODEC_ID_AC3:
            return passthroughRequested ? CodecDecision{CodecRoute::Passthrough, "dolby-ac3", true}
                                        : Licensed("dolby-ac3");
        case AV_CODEC_ID_EAC3:
            return passthroughRequested ? CodecDecision{CodecRoute::Passthrough, "dolby-eac3", true}
                                        : Licensed("dolby-eac3");
        case AV_CODEC_ID_TRUEHD:
            return passthroughRequested ? CodecDecision{CodecRoute::Passthrough, "dolby-truehd", true}
                                        : Licensed("dolby-truehd");
        case AV_CODEC_ID_MLP:
            return passthroughRequested ? CodecDecision{CodecRoute::Passthrough, "dolby-mlp", true}
                                        : Licensed("dolby-mlp");
        case AV_CODEC_ID_DTS:
            return passthroughRequested ? CodecDecision{CodecRoute::Passthrough, "dts", true}
                                        : Licensed("dts");
#ifdef AV_CODEC_ID_AC4
        case AV_CODEC_ID_AC4:
            return passthroughRequested ? CodecDecision{CodecRoute::Passthrough, "dolby-ac4", true}
                                        : Licensed("dolby-ac4");
#endif
        case AV_CODEC_ID_AAC:
            return Native("aac");
        case AV_CODEC_ID_MP3:
            return Native("mp3");
        case AV_CODEC_ID_FLAC:
            return Native("flac");
        case AV_CODEC_ID_OPUS:
            return Native("opus");
        case AV_CODEC_ID_VORBIS:
            return Native("vorbis");
        case AV_CODEC_ID_PCM_S16LE:
        case AV_CODEC_ID_PCM_S24LE:
        case AV_CODEC_ID_PCM_S32LE:
        case AV_CODEC_ID_PCM_F32LE:
            return Native("pcm");
        default:
            // Unknown is native on purpose: the kernel already has a decoder for
            // it, and treating unknown as licensed would silence legitimate
            // tracks. The licensed list is explicit and closed.
            return Native("other");
    }
}

} // namespace FFFPlayer::Spatial
