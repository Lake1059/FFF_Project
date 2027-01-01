#include "pch.h"
#include "3FP/Disc/DiscInput.h"
#include <libbluray/bluray.h>
#include <libbluray/player_settings.h>
#include <libbluray/overlay.h>
#include <libbluray/keys.h>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}
#include <algorithm>
#include <filesystem>
#include <sstream>

namespace {
std::uint32_t Color(int y, int cb, int cr, int alpha, bool hd) {
    const double luma = 1.164383 * (y - 16);
    const auto channel = [alpha](double value) { return static_cast<unsigned>(
        std::clamp(static_cast<int>(value + 0.5), 0, 255)) * alpha / 255; };
    return (static_cast<unsigned>(alpha) << 24) |
        (channel(luma + (hd ? 1.792741 : 1.596027) * (cr - 128)) << 16) |
        (channel(luma - (hd ? 0.213249 : 0.391762) * (cb - 128) -
            (hd ? 0.532909 : 0.812968) * (cr - 128)) << 8) |
        channel(luma + (hd ? 2.112402 : 2.017232) * (cb - 128));
}
std::filesystem::path LocalPath(const std::string& path) {
    return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(path.data()), path.size()));
}
std::string Utf8Path(const std::filesystem::path& path) {
    auto u8 = path.u8string(); return {reinterpret_cast<const char*>(u8.data()), u8.size()};
}
}

DiscInput::DiscInput(std::atomic<bool>& cancel) : cancel_(cancel) {}
DiscInput::~DiscInput() {
    ResetSubtitleDecoder();
    if (io_) { av_freep(&io_->buffer); avio_context_free(&io_); }
    if (bd_) { bd_register_overlay_proc(bd_, nullptr, nullptr); bd_close(bd_); }
}
bool DiscInput::IsDiscPath(const std::string& path) {
    try {
        const auto p = LocalPath(path);
        auto ext = p.extension().wstring();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
        if (ext == L".bdmv") return true;
        if (!std::filesystem::is_directory(p)) return false;
        auto name = p.filename().wstring();
        std::transform(name.begin(), name.end(), name.begin(), ::towupper);
        if (name == L"BDMV") return true;
        return std::filesystem::is_directory(p / L"BDMV");
    } catch (...) { return false; }
}
bool DiscInput::Open(const std::string& path, bool preferTopMenu) {
    auto p = LocalPath(path);
    auto extension = p.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(), ::towlower);
    if (extension == L".bdmv" && !std::filesystem::is_directory(p)) p = p.parent_path();
    if (p.filename().empty() && p != p.root_path()) p = p.parent_path();
    auto name = p.filename().wstring();
    std::transform(name.begin(), name.end(), name.begin(), ::towupper);
    if (name == L"BDMV" && !std::filesystem::is_directory(p / L"BDMV")) p = p.parent_path();
    auto source = Utf8Path(p);
    bd_ = bd_open(source.c_str(), nullptr);
    if (bd_) {
        const auto* info = bd_get_disc_info(bd_);
        if (!info || !info->bluray_detected) { bd_close(bd_); bd_ = nullptr; }
        else {
            if (info->aacs_detected && !info->aacs_handled) {
                error_ = "This Blu-ray requires an available AACS decoder."; return false;
            }
            if (info->bdplus_detected && !info->bdplus_handled) {
                error_ = "This Blu-ray requires an available BD+ decoder."; return false;
            }
            if (info->num_bdj_titles && !info->bdj_handled) {
                error_ = "This disc uses BD-J menus, which are not available in this build."; return false;
            }
            titleCount_ = info->num_hdmv_titles;
            topMenuSupported_ = !info->no_menu_support && info->top_menu_supported;
            bd_register_overlay_proc(bd_, this, OverlayCallback);
            if (!bd_play(bd_)) { error_ = "The Blu-ray navigation VM could not start."; return false; }
            // Enter the top menu before reads execute the First Play commands.
            // The session retries with First Play if the menu cannot open a demuxer.
            startedAtTopMenu_ = preferTopMenu && topMenuSupported_ && bd_menu_call(bd_, -1) == 1;
            aspect_ = 16.0 / 9;
            return true;
        }
    }
    error_ = "The source is not a readable Blu-ray disc."; return false;
}
int DiscInput::InterruptCallback(void* context) {
    const auto* self = static_cast<DiscInput*>(context);
    return self->cancel_.load() || (self->opening_ && GetTickCount64() > self->openDeadline_) ? 1 : 0;
}

bool DiscInput::OpenDemux(AVFormatContext** format, bool openingTopMenu) {
    if (io_) { av_freep(&io_->buffer); avio_context_free(&io_); }
    auto* buffer = static_cast<unsigned char*>(av_malloc(32768));
    if (!buffer) return false;
    io_ = avio_alloc_context(buffer, 32768, 0, this, ReadCallback, nullptr, nullptr);
    if (!io_) { av_free(buffer); return false; }
    io_->seekable = 0;
    *format = avformat_alloc_context();
    if (!*format) return false;
    (*format)->pb = io_;
    (*format)->flags |= AVFMT_FLAG_CUSTOM_IO;
    (*format)->interrupt_callback = {InterruptCallback, this};
    (*format)->probesize = 256 * 1024;
    (*format)->max_analyze_duration = 500000;
    opening_ = true;
    openDeadline_ = GetTickCount64() + (openingTopMenu ? 4000 : 15000);
    auto result = avformat_open_input(format, nullptr, av_find_input_format(bd_ ? "mpegts" : "mpeg"), nullptr);
    if (result >= 0) result = avformat_find_stream_info(*format, nullptr);
    opening_ = false;
    restart_ = false;
    if (failed_) return false;
    if (result < 0) { error_ = "Could not inspect audio/video at the current disc position."; return false; }
    if (openingTopMenu) {
        const auto video = av_find_best_stream(*format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        const auto* parameters = video >= 0 ? (*format)->streams[video]->codecpar : nullptr;
        if (!parameters || parameters->width <= 0 || parameters->height <= 0) {
            error_ = "The Blu-ray top menu did not open a usable video stream.";
            return false;
        }
    }
    return true;
}
void DiscInput::CloseDemux(AVFormatContext** format) {
    avformat_close_input(format);
    if (io_) { av_freep(&io_->buffer); avio_context_free(&io_); }
    ResetSubtitleDecoder();
}
void DiscInput::Barrier(bool restart) {
    if (!opening_) { held_ = true; restart_ |= restart; }
}

int DiscInput::ReadCallback(void* context, std::uint8_t* buffer, int size) {
    try { return static_cast<DiscInput*>(context)->Read(buffer, size); }
    catch (...) { auto* self = static_cast<DiscInput*>(context); self->failed_ = true;
        self->error_ = "Disc navigation failed."; return AVERROR(EIO); }
}
int DiscInput::Read(std::uint8_t* buffer, int size) {
    if (InterruptCallback(this)) return AVERROR_EXIT;
    if (held_ || ended_) return AVERROR_EOF;
    if (failed_) return AVERROR(EIO);
    if (!pendingRead_.empty()) {
        const auto count = std::min<size_t>(size, pendingRead_.size());
        std::memcpy(buffer, pendingRead_.data(), count);
        pendingRead_.erase(pendingRead_.begin(), pendingRead_.begin() + count);
        return static_cast<int>(count);
    }
    for (int attempt = 0; attempt < 512 && !cancel_; ++attempt) {
        {
            BD_EVENT event{};
            const int result = bd_read_ext(bd_, buffer, size, &event);
            HandleBluRayEvent(event.event, event.param);
            if (failed_) return AVERROR(EIO);
            if (result > 0) {
                // A read at a clip boundary can return bytes from the new clip
                // with PLAYITEM before the queued DISCONTINUITY. Handle the rest
                // of that read's events before handing its bytes to the demuxer.
                while (bd_get_event(bd_, &event)) {
                    HandleBluRayEvent(event.event, event.param);
                    if (failed_) return AVERROR(EIO);
                }
                invalidReads_ = 0;
                if (held_) { pendingRead_.assign(buffer, buffer + result); return AVERROR_EOF; }
                return result;
            }
            if (result < 0 && !event.event && ++invalidReads_ > 100) {
                failed_ = true; error_ = "The Blu-ray navigation VM did not select a playable stream."; return AVERROR(EIO);
            }
            if (event.event == BD_EVENT_IDLE || (result < 0 && !event.event)) {
                held_ = true; wait_ = true; break;
            }
        }
        if (held_) return AVERROR_EOF;
    }
    if (cancel_) return AVERROR_EXIT;
    held_ = true; wait_ = true;
    return AVERROR_EOF;
}
void DiscInput::HandleBluRayEvent(unsigned event, unsigned parameter) {
    switch (event) {
    case BD_EVENT_ERROR: case BD_EVENT_ENCRYPTED: case BD_EVENT_READ_ERROR:
        failed_ = true; error_ = "Blu-ray navigation or disc read error: " + std::to_string(event); break;
    case BD_EVENT_TITLE:
        if (title_ != static_cast<int>(parameter)) activation_ = {};
        title_ = parameter;
        break;
    case BD_EVENT_PLAYLIST:
        if (playlist_ != parameter) { activation_ = {}; Barrier(true); }
        playItem_ = 0; UpdateBluRayTitle(parameter); break;
    case BD_EVENT_PLAYITEM: playItem_ = parameter; UpdateBluRayTitle(playlist_); break;
    case BD_EVENT_CHAPTER: chapter_ = parameter; break;
    case BD_EVENT_AUDIO_STREAM: audioId_ = parameter; break;
    case BD_EVENT_PG_TEXTST_STREAM: bluraySubtitle_ = parameter; ClearSubtitle(); break;
    case BD_EVENT_PG_TEXTST: bluraySubtitleEnabled_ = parameter != 0; ClearSubtitle(); break;
    case BD_EVENT_MENU:
        menu_ = parameter != 0;
        if (!menu_) activation_ = {};
        break;
    case BD_EVENT_STILL_TIME:
        stillSeconds_ = parameter; stillStarted_ = 0; held_ = true; break;
    case BD_EVENT_PLAYLIST_STOP: case BD_EVENT_SEEK: case BD_EVENT_DISCONTINUITY:
        Barrier(true); break;
    }
}
void DiscInput::PollBluRayNavigation() {
    // A zero-length read runs the HDMV VM without consuming media. Page changes
    // and highlight changes can occur while an indefinite still remains active.
    for (unsigned i = 0; i < 128; ++i) {
        BD_EVENT event{};
        const auto result = bd_read_ext(bd_, nullptr, 0, &event);
        if (result < 0) { failed_ = true; error_ = "The Blu-ray navigation VM failed."; break; }
        if (!event.event) break;
        HandleBluRayEvent(event.event, event.param);
        if (failed_) break;
    }
    if (restart_) ResetAfterNavigationJump();
}

void DiscInput::ResetAfterNavigationJump() {
    held_ = ended_ = wait_ = false;
    stillSeconds_ = -1;
    pendingRead_.clear();
    activation_ = {};
    restart_ = true;
    ClearSubtitle();
}

void DiscInput::TickMenu() {
    const auto now = GetTickCount64();
    if (!menu_ || failed_ || restart_ || now < nextMenuTick_) return;
    nextMenuTick_ = now + 16;
    // Advance button effects independently of transport reads, including during stills.
    PollBluRayNavigation();
    if (failed_ || !MenuActivationPending()) return;
    if (now >= activation_.deadline) {
        activation_ = {};
    } else if (ActivateMenuButton(activation_.command, activation_.x, activation_.y) != 0) {
        activation_ = {};
        PollBluRayNavigation();
    }
}

bool DiscInput::PollHold(bool drained) {
    if (!held_ || !drained) return false;
    if (stillSeconds_ >= 0) {
        if (!stillStarted_) stillStarted_ = GetTickCount64();
        if (!stillSeconds_ || GetTickCount64() - stillStarted_ < static_cast<unsigned>(stillSeconds_) * 1000ull)
            return false;
        bd_read_skip_still(bd_);
        stillSeconds_ = -1;
    }
    if (wait_) {
        Sleep(10);
        wait_ = false;
    }
    held_ = false;
    return true;
}
void DiscInput::UpdateBluRayTitle(unsigned playlist) {
    playlist_ = playlist;
    auto* info = bd_get_playlist_info(bd_, playlist, 0);
    if (!info) return;
    duration_ = info->duration * 10000000 / 90000;
    chapterCount_ = info->chapter_count;
    audioPids_.clear(); subtitlePids_.clear();
    if (playItem_ < info->clip_count) {
        const auto& clip = info->clips[playItem_];
        for (unsigned i = 0; i < clip.audio_stream_count; ++i) audioPids_.push_back(clip.audio_streams[i].pid);
        for (unsigned i = 0; i < clip.pg_stream_count; ++i) subtitlePids_.push_back(clip.pg_streams[i].pid);
    }
    chapters_.clear();
    for (unsigned i = 0; i < info->chapter_count; ++i) chapters_.push_back(info->chapters[i].start * 10000000 / 90000);
    bd_free_title_info(info);
}
std::int64_t DiscInput::Position() const {
    return bd_ ? bd_tell_time(bd_) * 10000000 / 90000 : 0;
}
int DiscInput::AudioStream(AVFormatContext* format) const {
    if (!format || audioId_ < 0) return -1;
    for (unsigned i = 0; i < format->nb_streams; ++i) {
        const auto* stream = format->streams[i];
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        if (bd_ && audioId_ > 0 && audioId_ <= static_cast<int>(audioPids_.size()) &&
            stream->id == audioPids_[audioId_ - 1]) return static_cast<int>(i);
    }
    return -1;
}
void DiscInput::SelectAudioStream(AVFormatContext* format, int stream) {
    if (!format || stream < 0 || stream >= static_cast<int>(format->nb_streams)) return;
    (void)format; (void)stream;
}
bool DiscInput::Seek(std::int64_t value) {
    if (menu_ || value < 0) return false;
    bool ok = bd_ && bd_seek_time(bd_, value * 9 / 1000) >= 0;
    if (ok) ResetAfterNavigationJump();
    return ok;
}

bool DiscInput::CallTopMenu() {
    if (!topMenuSupported_) return false;
    // Explicitly asking for the player menu also works during a masked intro.
    // Scope the restriction change to this one call.
    if (!bd_set_player_setting(bd_, BLURAY_PLAYER_SETTING_UO_RESTRICTION_LEVEL,
            BLURAY_PLAYER_SETTING_UO_RESTRICTION_DISABLED)) return false;
    const bool opened = bd_menu_call(bd_, -1) == 1;
    bd_set_player_setting(bd_, BLURAY_PLAYER_SETTING_UO_RESTRICTION_LEVEL,
        BLURAY_PLAYER_SETTING_UO_RESTRICTION_RELAXED);
    return opened;
}

// Zero defers a click rejected during a menu effect. A mouse miss is final.
int DiscInput::ActivateMenuButton(Command command, int x, int y) {
    if (command == Command::MouseActivate) {
        if (x < 0 || y < 0 || x >= graphics_.width || y >= graphics_.height) return -1;
        const auto hit = bd_mouse_select(bd_, -1, x, y);
        if (hit <= 0) return hit < 0 ? 0 : -1;
        return bd_user_input(bd_, -1, BD_VK_MOUSE_ACTIVATE);
    }
    return bd_user_input(bd_, -1, BD_VK_ENTER);
}

bool DiscInput::Navigate(Command command, int value, int y) {
    if (!bd_ || failed_) return false;
    if (command == Command::RootMenu || command == Command::Back || command == Command::Title) {
        const auto jumped = command == Command::Title ? value > 0 && bd_play_title(bd_, value) == 1 : CallTopMenu();
        if (!jumped) return false;
        ResetAfterNavigationJump();
        PollBluRayNavigation();
        return !failed_;
    }
    if (command == Command::Chapter) {
        return value > 0 && value <= static_cast<int>(chapters_.size()) && Seek(chapters_[value - 1]);
    }
    // A natural clip boundary already owns its buffered first packets.
    if (restart_) return false;
    PollBluRayNavigation();
    if (failed_ || restart_) return false;
    switch (command) {
    case Command::Up: case Command::Down: case Command::Left: case Command::Right: {
        activation_ = {};
        constexpr int keys[] = { BD_VK_UP, BD_VK_DOWN, BD_VK_LEFT, BD_VK_RIGHT };
        bd_user_input(bd_, -1, keys[static_cast<int>(command)]);
        break;
    }
    case Command::Activate: case Command::MouseActivate:
        if (!menu_) return false;
        activation_ = {};
        if (ActivateMenuButton(command, value, y) == 0)
            activation_ = {command, value, y, GetTickCount64() + 1500};
        break;
    case Command::PopupMenu:
        activation_ = {};
        bd_user_input(bd_, -1, BD_VK_POPUP);
        break;
    case Command::MouseMove:
        if (!menu_ || value < 0 || y < 0 || value >= graphics_.width || y >= graphics_.height) return false;
        bd_mouse_select(bd_, -1, value, y);
        break;
    case Command::Audio: bd_select_stream(bd_, BLURAY_AUDIO_STREAM, value, 1); break;
    case Command::Subtitle:
        subtitleSelection_ = value;
        ClearSubtitle();
        bd_select_stream(bd_, BLURAY_PG_TEXTST_STREAM, std::max(1, value), value > 0);
        break;
    default: return false;
    }
    PollBluRayNavigation();
    return !failed_;
}
std::string DiscInput::StatusJson() const {
    std::ostringstream json;
    json << "{\"kind\":\"bluray\",\"menu\":" << (menu_ ? "true" : "false")
        << ",\"waiting\":" << (held_ ? "true" : "false") << ",\"title\":" << title_
        << ",\"chapter\":" << chapter_ << ",\"titles\":" << titleCount_ << ",\"chapters\":" << chapterCount_
        << ",\"playlist\":" << playlist_ << ",\"width\":" << graphics_.width << ",\"height\":" << graphics_.height
        << ",\"aspect\":" << aspect_ << ",\"overlaySequence\":" << graphics_.sequence << '}';
    return json.str();
}
void DiscInput::OverlayCallback(void* context, const bd_overlay_s* overlay) {
    auto* self = static_cast<DiscInput*>(context);
    try { self->HandleOverlay(overlay); } catch (...) { self->failed_ = true; self->error_ = "Could not retain disc graphics."; }
}
void DiscInput::HandleOverlay(const bd_overlay_s* overlay) {
    if (!overlay) { for (auto& plane : planes_) plane = {}; PublishGraphics(); return; }
    if (overlay->plane > 1) return;
    auto& plane = planes_[overlay->plane];
    if (overlay->cmd == BD_OVERLAY_INIT) {
        if (!overlay->w || !overlay->h || overlay->w > 4096 || overlay->h > 2160) return;
        plane = {}; plane.width = overlay->w; plane.height = overlay->h;
        plane.indices.assign(static_cast<size_t>(plane.width) * plane.height, 255);
    } else if (overlay->cmd == BD_OVERLAY_CLOSE) {
        plane = {}; PublishGraphics();
    } else if (overlay->cmd == BD_OVERLAY_CLEAR || overlay->cmd == BD_OVERLAY_HIDE) {
        std::fill(plane.indices.begin(), plane.indices.end(), 255); plane.visible = false;
    } else if (overlay->cmd == BD_OVERLAY_DRAW || overlay->cmd == BD_OVERLAY_WIPE) {
        if (overlay->palette) for (int i = 0; i < 256; ++i) {
            const auto& p = overlay->palette[i]; plane.palette[i] = Color(p.Y, p.Cb, p.Cr, i == 255 ? 0 : p.T, true);
        }
        if (plane.indices.empty()) return;
        const auto* rle = overlay->img;
        unsigned run = 0, index = 255;
        for (int y = 0; y < overlay->h; ++y) for (int x = 0; x < overlay->w; ++x) {
        if (overlay->cmd == BD_OVERLAY_DRAW && rle) {
                if (!run && !rle->len && x == 0) ++rle;
                if (!run) { run = rle->len; index = std::min<unsigned>(255, rle->color); ++rle; }
                if (!run) return;
                --run;
            }
            const int dx = overlay->x + x, dy = overlay->y + y;
            if (dx < plane.width && dy < plane.height && (rle || overlay->cmd == BD_OVERLAY_WIPE))
                plane.indices[static_cast<size_t>(dy) * plane.width + dx] = static_cast<uint8_t>(index);
        }
        plane.visible = true;
    } else if (overlay->cmd == BD_OVERLAY_FLUSH) PublishGraphics();
}
void DiscInput::PublishGraphics() {
    const int width = std::max({planes_[0].width, planes_[1].width, subtitlePixels_.empty() ? 0 : subtitleWidth_});
    const int height = std::max({planes_[0].height, planes_[1].height, subtitlePixels_.empty() ? 0 : subtitleHeight_});
    graphics_.width = width; graphics_.height = height;
    graphics_.pixels.assign(static_cast<size_t>(width) * height * 4, 0);
    if (!subtitlePixels_.empty()) for (int y = 0; y < subtitleHeight_; ++y)
        std::memcpy(graphics_.pixels.data() + static_cast<size_t>(y) * width * 4,
            subtitlePixels_.data() + static_cast<size_t>(y) * subtitleWidth_ * 4, static_cast<size_t>(subtitleWidth_) * 4);
    for (const auto& p : planes_) if (p.visible) {
        for (int y = 0; y < p.height; ++y) for (int x = 0; x < p.width; ++x) {
            const auto color = p.palette[p.indices[static_cast<size_t>(y) * p.width + x]];
            auto* out = &graphics_.pixels[(static_cast<size_t>(y) * width + x) * 4];
            const unsigned alpha = color >> 24;
            for (int c = 0; c < 4; ++c) out[c] = static_cast<uint8_t>(
                ((color >> (c * 8)) & 255) + out[c] * (255 - alpha) / 255);
        }
    }
    ++graphics_.sequence;
}
void DiscInput::ResetSubtitleDecoder() {
    avcodec_free_context(&subtitleDecoder_); subtitleDecoderStream_ = -1;
}
void DiscInput::ClearSubtitle() {
    ResetSubtitleDecoder(); subtitlePixels_.clear();
    if (bd_) PublishGraphics();
}
void DiscInput::DecodeSubtitle(const AVPacket* packet, AVFormatContext* format) {
    if (!packet || packet->stream_index < 0 || packet->stream_index >= static_cast<int>(format->nb_streams)) return;
    const auto* stream = format->streams[packet->stream_index];
    const auto codecId = stream->codecpar->codec_id;
    if (codecId != AV_CODEC_ID_HDMV_PGS_SUBTITLE) return;
    if (!menu_ && subtitleSelection_ == 0) return;
    if (!menu_ && subtitleSelection_ > 0) {
        int ordinal = 0;
        for (unsigned i = 0; i <= static_cast<unsigned>(packet->stream_index); ++i)
            if (format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) ++ordinal;
        if (ordinal != subtitleSelection_) return;
    }
    else if (bd_ && subtitleSelection_ < 0 && (!bluraySubtitleEnabled_ || bluraySubtitle_ <= 0 ||
        bluraySubtitle_ > static_cast<int>(subtitlePids_.size()) || stream->id != subtitlePids_[bluraySubtitle_ - 1])) return;
    if (subtitleDecoderStream_ != packet->stream_index) {
        ResetSubtitleDecoder();
        subtitleDecoder_ = avcodec_alloc_context3(avcodec_find_decoder(codecId));
        if (!subtitleDecoder_) return;
        avcodec_parameters_to_context(subtitleDecoder_, stream->codecpar);
        if (avcodec_open2(subtitleDecoder_, subtitleDecoder_->codec, nullptr) < 0) { ResetSubtitleDecoder(); return; }
        subtitleDecoderStream_ = packet->stream_index;
    }
    AVSubtitle sub{}; int got = 0;
    const auto result = avcodec_decode_subtitle2(subtitleDecoder_, &sub, &got, const_cast<AVPacket*>(packet));
    if (result >= 0 && got) {
        if (subtitleDecoder_->width > 0 && subtitleDecoder_->height > 0) {
            subtitleWidth_ = subtitleDecoder_->width; subtitleHeight_ = subtitleDecoder_->height;
        }
        if (subtitleWidth_ <= 0 || subtitleHeight_ <= 0 || subtitleWidth_ > 4096 || subtitleHeight_ > 2160) {
            avsubtitle_free(&sub); return;
        }
        subtitlePixels_.assign(static_cast<size_t>(subtitleWidth_) * subtitleHeight_ * 4, 0);
        for (unsigned i = 0; i < sub.num_rects; ++i) {
            const auto* rect = sub.rects[i];
            if (!rect || !rect->data[0] || !rect->data[1]) continue;
            const auto* palette = reinterpret_cast<const uint32_t*>(rect->data[1]);
            for (int y = 0; y < rect->h; ++y) for (int x = 0; x < rect->w; ++x) {
                const int dx = x + rect->x, dy = y + rect->y;
                if (dx < 0 || dy < 0 || dx >= subtitleWidth_ || dy >= subtitleHeight_) continue;
                const auto index = rect->data[0][y * rect->linesize[0] + x];
                if (index >= rect->nb_colors) continue;
                const auto c = palette[index]; const auto alpha = c >> 24;
                const auto offset = static_cast<size_t>(dy) * subtitleWidth_ + dx;
                auto* out = subtitlePixels_.data() + offset * 4;
                for (int k = 0; k < 3; ++k) out[k] = static_cast<uint8_t>(((c >> (k * 8)) & 255) * alpha / 255);
                out[3] = static_cast<uint8_t>(alpha);
            }
        }
        {
            // PGS is decoded from the same navigation stream; IG remains above it.
            PublishGraphics();
        }
    }
    avsubtitle_free(&sub);
}
