#include "pch.h"

#include "3FP/Audio/LicensedSpatialHost.h"

#include "Shared/Windows/Utf8.h"

#include <string>

namespace FFFPlayer::Spatial {

LicensedSpatialHost::~LicensedSpatialHost() {
    Close();
}

bool LicensedSpatialHost::Open(const std::string& modulePathUtf8, std::string& error) noexcept {
    try {
        Close();
        std::wstring path;
        if (!FFFText::TryFromUtf8(modulePathUtf8.c_str(), path) || path.empty()) {
            error = "The licensed spatial module path is not valid UTF-8.";
            return false;
        }
        module_ = LoadLibraryW(path.c_str());
        if (module_ == nullptr) {
            error = "The licensed spatial module could not be loaded.";
            return false;
        }
        const auto entry = reinterpret_cast<FFF3FP_LSGetApiFn>(
            GetProcAddress(static_cast<HMODULE>(module_), FFF3FP_LS_MODULE_ENTRY));
        if (entry == nullptr) {
            error = "The licensed spatial module does not export " FFF3FP_LS_MODULE_ENTRY ".";
            Close();
            return false;
        }
        const auto* const candidate = entry(FFF3FP_LS_API_VERSION);
        if (candidate == nullptr) {
            error = "The licensed spatial module refused the host API version.";
            Close();
            return false;
        }
        if (candidate->size < sizeof(FFF3FP_LicensedSpatialApi) ||
            candidate->version != FFF3FP_LS_API_VERSION) {
            error = "The licensed spatial module reported an incompatible ABI.";
            Close();
            return false;
        }
        // Do not publish an unvalidated table: Close() interprets callbacks from
        // api_, and a truncated or foreign-version table cannot safely provide
        // its destroy pointer.
        api_ = candidate;
        if (api_->is_authorized == nullptr || api_->open_stream == nullptr ||
            api_->decode_render == nullptr || api_->close_stream == nullptr) {
            error = "The licensed spatial module is missing a required entry point.";
            Close();
            return false;
        }
        return true;
    } catch (...) {
        error = "The licensed spatial module could not be opened.";
        Close();
        return false;
    }
}

void LicensedSpatialHost::Close() noexcept {
    try {
        CloseStream();
        if (api_ != nullptr && api_->destroy != nullptr && api_->context != nullptr)
            api_->destroy(api_->context);
        api_ = nullptr;
        if (module_ != nullptr) {
            FreeLibrary(static_cast<HMODULE>(module_));
            module_ = nullptr;
        }
    } catch (...) {
        api_ = nullptr;
        module_ = nullptr;
    }
}

bool LicensedSpatialHost::IsAuthorized(const std::int32_t codecId) const noexcept {
    if (api_ == nullptr || api_->is_authorized == nullptr) return false;
    try {
        return api_->is_authorized(api_->context, codecId) != 0;
    } catch (...) {
        return false;
    }
}

bool LicensedSpatialHost::OpenStream(const FFF3FP_LSStreamDesc& desc, std::string& error) noexcept {
    if (api_ == nullptr || api_->open_stream == nullptr) {
        error = "The licensed spatial module is not loaded.";
        return false;
    }
    try {
        CloseStream();
        void* stream = nullptr;
        if (api_->open_stream(api_->context, &desc, &stream) != FFF3FP_LS_OK || stream == nullptr) {
            error = "The licensed spatial module could not open this stream.";
            return false;
        }
        stream_ = stream;
        return true;
    } catch (...) {
        error = "The licensed spatial module could not open this stream.";
        CloseStream();
        return false;
    }
}

void LicensedSpatialHost::CloseStream() noexcept {
    try {
        if (stream_ != nullptr && api_ != nullptr && api_->close_stream != nullptr)
            api_->close_stream(stream_);
    } catch (...) {
    }
    stream_ = nullptr;
}

bool LicensedSpatialHost::Decode(const std::uint8_t* const data, const std::uint32_t size,
    const std::int64_t position100ns, LicensedPcm& out, std::string& error) noexcept {
    if (api_ == nullptr || api_->decode_render == nullptr || stream_ == nullptr) {
        error = "The licensed spatial stream is not open.";
        return false;
    }
    try {
        FFF3FP_LSPcmBlock block{};
        block.size = sizeof(block);
        block.version = FFF3FP_LS_API_VERSION;
        const auto result = api_->decode_render(stream_, data, size, position100ns, &block);
        if (result != FFF3FP_LS_OK) {
            error = "The licensed spatial module failed to decode an access unit.";
            return false;
        }
        out = {};
        out.route = block.route;
        out.spatialProcessed = block.spatialProcessed;
        out.loudnessApplied = block.loudnessApplied;
        out.limiterApplied = block.limiterApplied;
        out.position100ns = block.position100ns;
        out.sampleRate = block.sampleRate;
        out.channels = block.channelCount;
        out.frames = block.frames;
        if (block.frames == 0) return true;
        if (block.channelCount == 0 || block.channelCount > FFF3FP_LS_MAX_CHANNELS ||
            block.channels == nullptr || block.sampleRate == 0) {
            error = "The licensed spatial module returned an invalid PCM block.";
            return false;
        }
        out.interleaved.resize(static_cast<std::size_t>(block.channelCount) * block.frames);
        for (std::uint32_t channel = 0; channel < block.channelCount; ++channel) {
            if (block.channels[channel] == nullptr) {
                error = "The licensed spatial module returned a null PCM plane.";
                out.interleaved.clear();
                return false;
            }
            for (std::uint32_t frame = 0; frame < block.frames; ++frame)
                out.interleaved[static_cast<std::size_t>(frame) * block.channelCount + channel] =
                    block.channels[channel][frame];
        }
        return true;
    } catch (...) {
        error = "The licensed spatial module could not return PCM.";
        return false;
    }
}

bool LicensedSpatialHost::Flush(std::string& error) noexcept {
    if (api_ == nullptr || stream_ == nullptr) {
        error = "The licensed spatial stream is not open.";
        return false;
    }
    if (api_->flush == nullptr) return true;
    try {
        if (api_->flush(stream_) != FFF3FP_LS_OK) {
            error = "The licensed spatial module could not flush.";
            return false;
        }
        return true;
    } catch (...) {
        error = "The licensed spatial module could not flush.";
        return false;
    }
}

bool LicensedSpatialHost::SetParam(const void* const command) noexcept {
    if (api_ == nullptr || stream_ == nullptr || api_->set_param == nullptr || command == nullptr)
        return false;
    try {
        return api_->set_param(stream_, command) == FFF3FP_LS_OK;
    } catch (...) {
        return false;
    }
}

bool LicensedSpatialHost::GetSceneInfo(FFF3FP_LSSceneInfo& info) noexcept {
    if (api_ == nullptr || stream_ == nullptr || api_->get_scene_info == nullptr)
        return false;
    try {
        info = {};
        info.size = sizeof(info);
        info.version = FFF3FP_LS_API_VERSION;
        return api_->get_scene_info(stream_, &info) == FFF3FP_LS_OK &&
            info.elementCount <= FFF3FP_LS_MAX_ELEMENTS;
    } catch (...) {
        return false;
    }
}

} // namespace FFFPlayer::Spatial
