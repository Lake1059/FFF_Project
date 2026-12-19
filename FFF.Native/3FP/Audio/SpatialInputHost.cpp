#include "pch.h"

#include "3FP/Audio/SpatialInputHost.h"

#include "Shared/Windows/Utf8.h"

#include <string>
#include <utility>

namespace FFFPlayer::Spatial {

SpatialInputHost::~SpatialInputHost() {
    Close();
}

bool SpatialInputHost::Open(const std::string& modulePathUtf8, std::string& error) noexcept {
    try {
        Close();
        std::wstring path;
        if (!FFFText::TryFromUtf8(modulePathUtf8.c_str(), path) || path.empty()) {
            error = "The spatial input module path is not valid UTF-8.";
            return false;
        }
        module_ = LoadLibraryW(path.c_str());
        if (module_ == nullptr) {
            error = "The spatial input module could not be loaded.";
            return false;
        }
        const auto entry = reinterpret_cast<FFF3FP_SIGetApiFn>(
            GetProcAddress(static_cast<HMODULE>(module_), FFF3FP_SI_MODULE_ENTRY));
        if (entry == nullptr) {
            error = "The spatial input module does not export " FFF3FP_SI_MODULE_ENTRY ".";
            Close();
            return false;
        }
        const auto* const candidate = entry(FFF3FP_SI_API_VERSION);
        if (candidate == nullptr) {
            error = "The spatial input module refused the host API version.";
            Close();
            return false;
        }
        if (candidate->size < sizeof(FFF3FP_SpatialInputApi) ||
            candidate->version != FFF3FP_SI_API_VERSION) {
            error = "The spatial input module reported an incompatible ABI.";
            Close();
            return false;
        }
        // Do not publish an unvalidated table: Close() interprets callbacks from
        // api_, and a truncated or foreign-version table cannot safely provide
        // its destroy pointer.
        api_ = candidate;
        if (api_->is_authorized == nullptr || api_->open_stream == nullptr ||
            api_->push_packet == nullptr || api_->read_frame == nullptr ||
            api_->close_stream == nullptr) {
            error = "The spatial input module is missing a required entry point.";
            Close();
            return false;
        }
        return true;
    } catch (...) {
        error = "The spatial input module could not be opened.";
        Close();
        return false;
    }
}

void SpatialInputHost::Close() noexcept {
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

bool SpatialInputHost::IsAuthorized(const std::int32_t codecId) const noexcept {
    if (api_ == nullptr || api_->is_authorized == nullptr) return false;
    try {
        return api_->is_authorized(api_->context, codecId) != 0;
    } catch (...) {
        return false;
    }
}

bool SpatialInputHost::OpenStream(const FFF3FP_SIOpenDesc& desc, std::string& error) noexcept {
    if (api_ == nullptr || api_->open_stream == nullptr) {
        error = "The spatial input module is not loaded.";
        return false;
    }
    try {
        CloseStream();
        void* stream = nullptr;
        if (api_->open_stream(api_->context, &desc, &stream) != FFF3FP_SI_OK || stream == nullptr) {
            error = "The spatial input module could not open this stream.";
            return false;
        }
        stream_ = stream;
        streamSampleRate_ = desc.outputSampleRate;
        return true;
    } catch (...) {
        error = "The spatial input module could not open this stream.";
        CloseStream();
        return false;
    }
}

void SpatialInputHost::CloseStream() noexcept {
    try {
        if (stream_ != nullptr && api_ != nullptr && api_->close_stream != nullptr)
            api_->close_stream(stream_);
    } catch (...) {
    }
    stream_ = nullptr;
    planePointers_.clear();
}

bool SpatialInputHost::PushPacket(const std::uint8_t* const data, const std::uint32_t size,
    const std::int64_t position100ns, const std::uint32_t flags,
    std::string& error) noexcept {
    if (api_ == nullptr || api_->push_packet == nullptr || stream_ == nullptr) {
        error = "The spatial input stream is not open.";
        return false;
    }
    try {
        const auto result = api_->push_packet(stream_, data, size, position100ns, flags);
        if (result != FFF3FP_SI_OK) {
            error = "The spatial input module failed to accept an access unit.";
            return false;
        }
        return true;
    } catch (...) {
        error = "The spatial input module could not accept an access unit.";
        return false;
    }
}

bool SpatialInputHost::ReadFrame(SpatialFrame& out, bool& needMore, bool& endOfStream,
    std::string& error) noexcept {
    needMore = false;
    endOfStream = false;
    if (api_ == nullptr || api_->read_frame == nullptr || stream_ == nullptr) {
        error = "The spatial input stream is not open.";
        return false;
    }
    try {
        FFF3FP_SIFrame source{};
        source.size = sizeof(source);
        source.version = FFF3FP_SI_API_VERSION;
        const auto result = api_->read_frame(stream_, &source);
        if (result == FFF3FP_SI_NEED_MORE_INPUT ||
            (result == FFF3FP_SI_OK && source.frames == 0)) {
            needMore = true;
            return false;
        }
        if (result == FFF3FP_SI_END_OF_STREAM) {
            endOfStream = true;
            return false;
        }
        if (result != FFF3FP_SI_OK) {
            error = "The spatial input module failed to return a frame.";
            return false;
        }
        if (source.version != FFF3FP_SI_API_VERSION ||
            source.size < offsetof(FFF3FP_SIFrame, elements)) {
            error = "The spatial input module returned a truncated or incompatible frame.";
            return false;
        }
        if (source.sampleRate == 0 || source.elementCount > FFF3FP_SI_MAX_ELEMENTS) {
            error = "The spatial input module returned an invalid frame header.";
            return false;
        }
        if (source.preSpatialized > FFF3FP_SI_PRE_BINAURAL) {
            error = "The spatial input module returned an invalid pre-spatialized mode.";
            return false;
        }

        SpatialFrame frame;
        frame.pts = source.position100ns;
        frame.sampleRate = source.sampleRate != 0 ? source.sampleRate : streamSampleRate_;
        frame.frames = source.frames;
        frame.preSpatialized = static_cast<PreSpatializedMode>(source.preSpatialized);
        frame.elements.reserve(source.elementCount);
        planePointers_.clear();
        planePointers_.reserve(source.elementCount);

        for (std::uint32_t index = 0; index < source.elementCount; ++index) {
            const auto& input = source.elements[index];
            if (input.size < offsetof(FFF3FP_SIElement, gainDb) + sizeof(input.gainDb) ||
                input.version != FFF3FP_SI_API_VERSION) {
                error = "The spatial input module returned a truncated or incompatible element.";
                return false;
            }
            if (input.channels == 0 || input.channels > FFF3FP_SI_MAX_CHANNELS ||
                input.planar == nullptr) {
                error = "The spatial input module returned an invalid element.";
                return false;
            }
            if (input.type > FFF3FP_SI_ELEMENT_BINAURAL ||
                input.layout > FFF3FP_SI_LAYOUT_CUSTOM ||
                input.bedPolicy > FFF3FP_SI_BED_OFF ||
                input.hoaNormalization > FFF3FP_SI_HOA_FUMA) {
                error = "The spatial input module returned an element with an unknown enum.";
                return false;
            }
            const auto frames = input.frames != 0 ? input.frames : source.frames;
            if (frames == 0 || frames > source.frames) {
                error = "The spatial input module returned an element with an invalid length.";
                return false;
            }
            std::vector<const float*> planes(static_cast<std::size_t>(input.channels), nullptr);
            for (std::uint32_t channel = 0; channel < input.channels; ++channel) {
                planes[channel] = input.planar[channel];
                if (planes[channel] == nullptr) {
                    error = "The spatial input module returned a null element plane.";
                    return false;
                }
            }
            planePointers_.push_back(std::move(planes));

            SpatialElement element;
            element.id = input.id;
            element.type = static_cast<ElementType>(input.type);
            element.channels = input.channels;
            element.frames = frames;
            element.planar = planePointers_.back().data();
            element.layout = static_cast<LayoutId>(input.layout);
            element.bedPolicy = static_cast<BedPolicy>(input.bedPolicy);
            element.hoaOrder = input.hoaOrder;
            element.hoaNormalization = static_cast<HoaNormalization>(input.hoaNormalization);
            element.position = {input.position[0], input.position[1], input.position[2]};
            element.width = input.width;
            element.divergence = input.divergence;
            element.gainDb = input.gainDb;
            const auto mapOffset = offsetof(FFF3FP_SIElement, channelMapCount);
            if (input.size >= mapOffset + sizeof(input.channelMapCount)) {
                if (input.channelMapCount > input.channels ||
                    input.channelMapCount > FFF3FP_SI_MAX_CHANNELS) {
                    error = "The spatial input module returned an invalid channel map.";
                    return false;
                }
                element.channelMap.reserve(input.channelMapCount);
                for (std::uint32_t channel = 0; channel < input.channelMapCount; ++channel) {
                    if (input.channelMap[channel] == FFF3FP_SI_SPEAKER_UNKNOWN) {
                        error = "The spatial input module returned an unknown channel map entry.";
                        return false;
                    }
                    element.channelMap.push_back({channel,
                        static_cast<SpeakerId>(input.channelMap[channel]), 1.0f, 0});
                }
            } else if (element.layout == LayoutId::Custom) {
                error = "The spatial input module omitted the channel map for a custom layout.";
                return false;
            }
            element.editablePosition = (input.flags & FFF3FP_SI_EFLAG_EDITABLE_POSITION) != 0;
            element.editableGain = (input.flags & FFF3FP_SI_EFLAG_EDITABLE_GAIN) != 0;
            element.screenLock = (input.flags & FFF3FP_SI_EFLAG_SCREEN_LOCK) != 0;
            frame.elements.push_back(std::move(element));
        }

        out = std::move(frame);
        return true;
    } catch (...) {
        error = "The spatial input module could not return a frame.";
        return false;
    }
}

bool SpatialInputHost::Seek(const std::int64_t position100ns, std::string& error) noexcept {
    if (api_ == nullptr || api_->seek == nullptr || stream_ == nullptr) {
        error = "The spatial input module does not support seek.";
        return false;
    }
    try {
        if (api_->seek(stream_, position100ns) != FFF3FP_SI_OK) {
            error = "The spatial input module failed to seek.";
            return false;
        }
        planePointers_.clear();
        return true;
    } catch (...) {
        error = "The spatial input module failed to seek.";
        return false;
    }
}

bool SpatialInputHost::Flush(std::string& error) noexcept {
    if (api_ == nullptr || api_->flush == nullptr || stream_ == nullptr) {
        error = "The spatial input module does not support flush.";
        return false;
    }
    try {
        if (api_->flush(stream_) != FFF3FP_SI_OK) {
            error = "The spatial input module failed to flush.";
            return false;
        }
        planePointers_.clear();
        return true;
    } catch (...) {
        error = "The spatial input module failed to flush.";
        return false;
    }
}

bool SpatialInputHost::GetCapabilities(std::uint32_t& flags) const noexcept {
    flags = 0;
    if (api_ == nullptr || api_->get_capabilities == nullptr || stream_ == nullptr) return false;
    try {
        return api_->get_capabilities(stream_, &flags) == FFF3FP_SI_OK;
    } catch (...) {
        return false;
    }
}

bool SpatialInputHost::GetLatency(std::uint32_t& frames) const noexcept {
    frames = 0;
    if (api_ == nullptr || api_->get_latency == nullptr || stream_ == nullptr) return false;
    try {
        return api_->get_latency(stream_, &frames) == FFF3FP_SI_OK;
    } catch (...) {
        return false;
    }
}

bool SpatialInputHost::GetScene(FFF3FP_SIScene& scene) const noexcept {
    if (api_ == nullptr || api_->get_scene == nullptr || stream_ == nullptr) return false;
    try {
        scene.size = sizeof(scene);
        scene.version = FFF3FP_SI_API_VERSION;
        if (api_->get_scene(stream_, &scene) != FFF3FP_SI_OK) return false;
        return scene.version == FFF3FP_SI_API_VERSION &&
            scene.size >= offsetof(FFF3FP_SIScene, elements) &&
            scene.elementCount <= FFF3FP_SI_MAX_ELEMENTS;
    } catch (...) {
        return false;
    }
}

} // namespace FFFPlayer::Spatial
