#include "pch.h"

// JPEG XL 10-bit HDR screenshot encoder over the libjxl C API. In-process on
// purpose: a screenshot save must not outlive the session's lifetime tracking
// the way a helper process would. The encoder is linked statically from
// third_party/libjxl (encoder-only build: skcms CMS, bundled highway/brotli,
// no decoder/tools), so the export is simply absent when FFF_WITH_LIBJXL is
// not defined and no runtime DLL probe is needed.

#include "3FP/Render/ScreenshotJxlEncoder.h"

#include <cerrno>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>

#include <windows.h>

#if FFF_WITH_LIBJXL
#include <jxl/codestream_header.h>
#include <jxl/color_encoding.h>
#include <jxl/encode.h>
#endif

namespace FFFScreenshotJxl {
namespace {

#if FFF_WITH_LIBJXL
// Writes the codestream beside the destination and atomically replaces it only
// after the encoder has flushed and closed successfully. A failed encode must
// never truncate an existing screenshot or leave a partial .jxl behind.
class TempOutput {
public:
    explicit TempOutput(std::wstring target) : target_(std::move(target)) {}
    ~TempOutput() { Abort(); }

    TempOutput(const TempOutput&) = delete;
    TempOutput& operator=(const TempOutput&) = delete;

    FFFResult Open() noexcept {
        const auto pid = static_cast<unsigned long>(_getpid());
        for (unsigned attempt = 0; attempt < 64; ++attempt) {
            path_ = target_ + L".tmp." + std::to_wstring(pid) + L"." +
                std::to_wstring(attempt);
            const int fd = _wopen(path_.c_str(),
                _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
            if (fd >= 0) {
                file_ = _fdopen(fd, "wb");
                if (file_ == nullptr) {
                    _close(fd);
                    DeleteFileW(path_.c_str());
                    path_.clear();
                    return FFFResult::NativeFailure;
                }
                return FFFResult::Success;
            }
            if (errno != EEXIST) {
                path_.clear();
                return FFFResult::InvalidArgument;
            }
        }
        path_.clear();
        return FFFResult::InvalidArgument;
    }

    FILE* file() const noexcept { return file_; }

    FFFResult CloseAndReplace() noexcept {
        if (file_ == nullptr) return FFFResult::NativeFailure;
        bool ok = std::ferror(file_) == 0;
        if (std::fflush(file_) != 0) ok = false;
        if (std::fclose(file_) != 0) ok = false;
        file_ = nullptr;
        if (!ok) return FFFResult::NativeFailure;
        if (!MoveFileExW(path_.c_str(), target_.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return FFFResult::NativeFailure;
        path_.clear();
        return FFFResult::Success;
    }

private:
    void Abort() noexcept {
        if (file_ != nullptr) {
            std::fclose(file_);
            file_ = nullptr;
        }
        if (!path_.empty()) {
            DeleteFileW(path_.c_str());
            path_.clear();
        }
    }

    std::wstring target_;
    std::wstring path_;
    FILE* file_ = nullptr;
};

struct EncoderHandle {
    JxlEncoder* encoder = nullptr;
    ~EncoderHandle() { if (encoder != nullptr) JxlEncoderDestroy(encoder); }
};
#endif

}  // namespace

bool RuntimeAvailable() noexcept {
#if FFF_WITH_LIBJXL
    return true;
#else
    return false;
#endif
}

#if FFF_WITH_LIBJXL
FFFResult EncodePq10(const std::uint16_t* const rgba10, const std::uint32_t width,
    const std::uint32_t height, const char* const pathUtf8) noexcept {
    if (rgba10 == nullptr || width == 0 || height == 0 || pathUtf8 == nullptr)
        return FFFResult::InvalidArgument;
    if (!RuntimeAvailable()) return FFFResult::NotSupported;

    const int wideLength = MultiByteToWideChar(CP_UTF8, 0, pathUtf8, -1, nullptr, 0);
    if (wideLength <= 0) return FFFResult::InvalidArgument;
    const auto wide = std::make_unique<wchar_t[]>(static_cast<size_t>(wideLength));
    MultiByteToWideChar(CP_UTF8, 0, pathUtf8, -1, wide.get(), wideLength);

    EncoderHandle guard{};
    guard.encoder = JxlEncoderCreate(nullptr);
    if (guard.encoder == nullptr) return FFFResult::NativeFailure;
    TempOutput output(wide.get());
    if (output.Open() != FFFResult::Success) return FFFResult::InvalidArgument;

    JxlBasicInfo basic{};
    JxlEncoderInitBasicInfo(&basic);
    basic.xsize = width;
    basic.ysize = height;
    basic.bits_per_sample = 10;
    basic.exponent_bits_per_sample = 0;
    basic.num_color_channels = 3;
    basic.num_extra_channels = 1;
    basic.alpha_bits = 10;
    // Lossless product only: the original profile is required for the modular
    // lossless path (a perceptual XYB profile would make the encoder lossy).
    basic.uses_original_profile = JXL_TRUE;
    if (JxlEncoderSetBasicInfo(guard.encoder, &basic) != JXL_ENC_SUCCESS)
        return FFFResult::NativeFailure;

    // Declare the product through color fields alone (CICP 9-16-9 equivalent):
    // BT.2020 primaries, D65, absolute PQ, relative intent. Never feed an ICC
    // here -- an embedded ICC overrides the fields and would drop the PQ
    // transfer (TrueToneCap's HDR-path lesson).
    JxlColorEncoding color{};
    color.color_space = JXL_COLOR_SPACE_RGB;
    color.white_point = JXL_WHITE_POINT_D65;
    color.primaries = JXL_PRIMARIES_2100;
    color.transfer_function = JXL_TRANSFER_FUNCTION_PQ;
    color.rendering_intent = JXL_RENDERING_INTENT_RELATIVE;
    if (JxlEncoderSetColorEncoding(guard.encoder, &color) != JXL_ENC_SUCCESS)
        return FFFResult::NativeFailure;

    JxlEncoderFrameSettings* const settings =
        JxlEncoderFrameSettingsCreate(guard.encoder, nullptr);
    if (settings == nullptr) return FFFResult::NativeFailure;
    // Lossless parameters (2026-12-25 sweep, 1080p RGBA16 PQ):
    //   EFFORT=7 is the knee (UI-like e6 202.6 KB -> e7 180.8 KB, e8 175.8,
    //   e9 171.6; photo-like e6 2690 -> e7 2599, e8 2567, e9 2493 KB);
    //   MODULAR_NB_PREV_CHANNELS=2 adds -1.7% (UI-like) / -11.3% (photo-like)
    //   at effort 7. Predictor 15 and effort 8+ buy <1.5% more for multiples
    //   of the encode time. Other modular options measured no gain or worse.
    JxlEncoderFrameSettingsSetOption(settings, JXL_ENC_FRAME_SETTING_EFFORT, 7);
    JxlEncoderFrameSettingsSetOption(settings, JXL_ENC_FRAME_SETTING_MODULAR, 1);
    JxlEncoderFrameSettingsSetOption(settings,
        JXL_ENC_FRAME_SETTING_MODULAR_NB_PREV_CHANNELS, 2);
    if (JxlEncoderSetFrameLossless(settings, JXL_TRUE) != JXL_ENC_SUCCESS)
        return FFFResult::NativeFailure;

    JxlPixelFormat pixelFormat{};
    pixelFormat.num_channels = 4;   // RGBA: the capture carries opaque alpha
    pixelFormat.data_type = JXL_TYPE_UINT16;
    pixelFormat.endianness = JXL_NATIVE_ENDIAN;
    pixelFormat.align = 0;
    const auto pixels = static_cast<size_t>(width) * height;
    // libjxl's JXL_TYPE_UINT16 buffers are full 16-bit range regardless of the
    // declared sample depth: a raw 10-bit code would be read as a 16-bit code
    // (near-black, near-transparent). Scale each 10-bit code into 16 bits.
    const auto full = std::make_unique<std::uint16_t[]>(pixels * 4u);
    for (size_t i = 0; i < pixels * 4u; ++i)
        full[i] = static_cast<std::uint16_t>(
            (static_cast<std::uint32_t>(rgba10[i]) * 65535u + 1023u / 2u) / 1023u);
    if (JxlEncoderAddImageFrame(settings, &pixelFormat, full.get(),
            pixels * 4u * sizeof(std::uint16_t)) != JXL_ENC_SUCCESS)
        return FFFResult::NativeFailure;
    // Mark the end of input: without this the last frame is never marked as
    // final and ProcessOutput drains an incomplete codestream (decode-side
    // JXL_DEC_NEED_MORE_INPUT).
    JxlEncoderCloseInput(guard.encoder);

    // Stream the codestream through a fixed buffer; NEED_MORE_OUTPUT means the
    // buffer is full, not an error.
    constexpr size_t chunkSize = 1u << 16;
    const auto chunk = std::make_unique<std::uint8_t[]>(chunkSize);
    uint8_t* next = chunk.get();
    size_t avail = chunkSize;
    JxlEncoderStatus status = JXL_ENC_NEED_MORE_OUTPUT;
    while (status == JXL_ENC_NEED_MORE_OUTPUT) {
        status = JxlEncoderProcessOutput(guard.encoder, &next, &avail);
        const size_t used = chunkSize - avail;
        if (used > 0 && std::fwrite(chunk.get(), 1, used, output.file()) != used)
            return FFFResult::NativeFailure;
        if (status == JXL_ENC_NEED_MORE_OUTPUT) {
            next = chunk.get();
            avail = chunkSize;
        }
    }
    if (status != JXL_ENC_SUCCESS) return FFFResult::NativeFailure;
    if (std::ferror(output.file()) != 0) return FFFResult::NativeFailure;
    return output.CloseAndReplace();
}
#else
FFFResult EncodePq10(const std::uint16_t*, const std::uint32_t width,
    const std::uint32_t height, const char*) noexcept {
    (void)width; (void)height;
    return FFFResult::NotSupported;
}
#endif

}  // namespace FFFScreenshotJxl
