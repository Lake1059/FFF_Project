#include "pch.h"

// JPEG XL 10-bit HDR screenshot encoder over the libjxl C API. In-process on
// purpose: a screenshot save must not outlive the session's lifetime tracking
// the way a helper process would. jxl.dll is delay-loaded and probed at call
// time so a deployment without it degrades to FFFResult::NotSupported instead
// of failing to load the whole player.

#include "3FP/Render/ScreenshotJxlEncoder.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <windows.h>

#if FFF_WITH_LIBJXL
#include <jxl/codestream_header.h>
#include <jxl/color_encoding.h>
#include <jxl/encode.h>
#endif

namespace FFFScreenshotJxl {
namespace {

struct FileHandle {
    FILE* file = nullptr;
    ~FileHandle() { if (file != nullptr) std::fclose(file); }
};

#if FFF_WITH_LIBJXL
struct EncoderHandle {
    JxlEncoder* encoder = nullptr;
    ~EncoderHandle() { if (encoder != nullptr) JxlEncoderDestroy(encoder); }
};
#endif

}  // namespace

bool RuntimeAvailable() noexcept {
#if FFF_WITH_LIBJXL
    // The import library is delay-loaded: resolve jxl.dll explicitly so the
    // answer is a return code instead of a loader hard-fail. In a single-file
    // publish the .NET host extracts native payloads to a private directory;
    // resolve the sibling of this already-loaded module first instead of
    // assuming the process executable directory is the extraction directory.
    if (GetModuleHandleW(L"jxl.dll") != nullptr) return true;
    if (const auto native = GetModuleHandleW(L"FFF.Native.dll"); native != nullptr) {
        std::wstring modulePath(32768, L'\0');
        const auto length = GetModuleFileNameW(native, modulePath.data(),
            static_cast<DWORD>(modulePath.size()));
        if (length > 0 && length < modulePath.size()) {
            modulePath.resize(length);
            const auto separator = modulePath.find_last_of(L"\\/");
            if (separator != std::wstring::npos) {
                modulePath.resize(separator + 1);
                modulePath += L"jxl.dll";
                if (LoadLibraryW(modulePath.c_str()) != nullptr) return true;
            }
        }
    }
    return LoadLibraryW(L"jxl.dll") != nullptr;
#else
    return false;
#endif
}

#if FFF_WITH_LIBJXL
FFFResult EncodePq10(const std::uint16_t* const rgba10, const std::uint32_t width,
    const std::uint32_t height, const char* const pathUtf8,
    const float qualityDistance) noexcept {
    if (rgba10 == nullptr || width == 0 || height == 0 || pathUtf8 == nullptr ||
        !(qualityDistance >= 0.0f) || qualityDistance > 25.0f)
        return FFFResult::InvalidArgument;
    if (!RuntimeAvailable()) return FFFResult::NotSupported;

    const int wideLength = MultiByteToWideChar(CP_UTF8, 0, pathUtf8, -1, nullptr, 0);
    if (wideLength <= 0) return FFFResult::InvalidArgument;
    const auto wide = std::make_unique<wchar_t[]>(static_cast<size_t>(wideLength));
    MultiByteToWideChar(CP_UTF8, 0, pathUtf8, -1, wide.get(), wideLength);

    EncoderHandle guard{};
    guard.encoder = JxlEncoderCreate(nullptr);
    if (guard.encoder == nullptr) return FFFResult::NativeFailure;
    FileHandle output;
    output.file = _wfopen(wide.get(), L"wb");
    if (output.file == nullptr) return FFFResult::InvalidArgument;

    JxlBasicInfo basic{};
    JxlEncoderInitBasicInfo(&basic);
    basic.xsize = width;
    basic.ysize = height;
    basic.bits_per_sample = 10;
    basic.exponent_bits_per_sample = 0;
    basic.num_color_channels = 3;
    basic.num_extra_channels = 1;
    basic.alpha_bits = 10;
    basic.uses_original_profile = qualityDistance <= 0.0f ? JXL_TRUE : JXL_FALSE;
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
    JxlEncoderFrameSettingsSetOption(settings, JXL_ENC_FRAME_SETTING_EFFORT, 5);
    JxlEncoderSetFrameDistance(settings, qualityDistance);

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
        if (used > 0 && std::fwrite(chunk.get(), 1, used, output.file) != used)
            return FFFResult::NativeFailure;
        if (status == JXL_ENC_NEED_MORE_OUTPUT) {
            next = chunk.get();
            avail = chunkSize;
        }
    }
    if (status != JXL_ENC_SUCCESS) return FFFResult::NativeFailure;
    return std::ferror(output.file) == 0 ? FFFResult::Success : FFFResult::NativeFailure;
}
#else
FFFResult EncodePq10(const std::uint16_t*, const std::uint32_t width,
    const std::uint32_t height, const char*, const float) noexcept {
    (void)width; (void)height;
    return FFFResult::NotSupported;
}
#endif

}  // namespace FFFScreenshotJxl
