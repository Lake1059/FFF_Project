#include "pch.h"
#include "3FP/Render/VideoRenderer.h"
#include "3FP/Render/D3D12/D3D12VideoRenderer.h"
#include "3FP/Render/TimedTextStrokeStyle.h"
#include "3FP/Core/ThreadNaming.h"
#include "3FP/Render/CicpSupport.h"
#include "3FP/Render/ShaderBytecode.h"
#include "3FP/Render/SdrShaderBytecode.h"
#include "3FP/Render/ColorMathCpu.h"
#include "3FP/Render/ScreenshotJxlEncoder.h"
#include "3FP/Render/ScreenshotToneMap.h"
#include <emmintrin.h>
#include <climits>
#include <new>
#include "3FP/Render/NvidiaVideoExtensions.h"

// Used only by the presenter thread, to keep its waits in reach of the pacing ceiling.
// Linked by pragma rather than in the .vcxproj: the project carries several
// AdditionalDependencies lists and only some of them are the configuration actually
// shipping, so a source-side reference is the one that cannot be missed.
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")

// MMCSS for the presenter thread (docs/111 D-03). Same reasoning as winmm above:
// a source-side reference is the one no configuration can miss.
#include <avrt.h>
#pragma comment(lib, "avrt.lib")

#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
extern "C" void FFF_ZCWhitePoint(float, float, float, float) noexcept;
extern "C" void FFF_LedgerPresentStamp() noexcept;
extern "C" void FFF_LedgerPresentComplete(std::uint64_t, std::uint64_t, std::int64_t) noexcept;
#endif

namespace {

// Per-playback slots for renderer-originated diagnostic notices.
enum RendererNoticeBit : std::uint32_t {
    RendererNoticeHdrDemoted = 0,
    RendererNoticeHdr10Fallback,
    RendererNoticeSdrFallback,
    RendererNoticeVrrRejected,
    RendererNoticeVrrDowngraded,
};

// AVHWDeviceContext::free is a plain function pointer, so the decoder-binding
// count travels through user_opaque instead of a capturing lambda.
struct D3D12DecoderBinding {
    std::shared_ptr<std::atomic<std::uint32_t>> count;
};

// RAII MMCSS registration for the presenter. FFF_NOMMCSS=1 (or any value whose
// first character is not '0') disables it, exactly the rule the audio renderer
// honours, so one switch turns both off for an A/B run.
class MmcssThreadScope final {
public:
    explicit MmcssThreadScope(const wchar_t* taskName) noexcept {
        static const bool disabled = [] {
            wchar_t value[8] = {};
            if (GetEnvironmentVariableW(L"FFF_NOMMCSS", value, 8) == 0) return false;
            return value[0] != L'0';
        }();
        if (disabled || taskName == nullptr) return;
        taskIndex_ = 0;
        handle_ = AvSetMmThreadCharacteristicsW(taskName, &taskIndex_);
    }
    ~MmcssThreadScope() noexcept {
        if (handle_ != nullptr) AvRevertMmThreadCharacteristics(handle_);
    }
    MmcssThreadScope(const MmcssThreadScope&) = delete;
    MmcssThreadScope& operator=(const MmcssThreadScope&) = delete;

private:
    HANDLE handle_ = nullptr;
    DWORD taskIndex_ = 0;
};

} // namespace

extern "C" {
#include <libavcodec/codec_par.h>
#include <libavcodec/codec_id.h>
#include <libavutil/frame.h>
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/hwcontext_d3d12va.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixfmt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/rational.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <d2d1effects.h>
#include <d2d1helper.h>
#include <DirectXPackedVector.h>
#include <roapi.h>
#include <windows.graphics.display.h>
#include <windows.graphics.display.interop.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <cstring>
#include <mutex>
#include <string_view>
#include <unordered_set>

using Microsoft::WRL::ComPtr;

// Kernel log sink (PlayerApi.cpp). Declared at global scope with external linkage, the
// same way PrefetchService/PlacementPolicy reach it: a declaration inside the unnamed
// namespace below would bind to a different, internal-linkage entity.

namespace {
template<class T> void ReleaseCom(T*& resource) noexcept {
    if (resource != nullptr) { resource->Release(); resource = nullptr; }
}

DXGI_RATIONAL FrameRateRational(const double hz) noexcept {
    if (!(hz > 0.0) || !std::isfinite(hz)) return {60, 1};
    auto numerator = static_cast<UINT>(std::lround(std::clamp(hz, 1.0, 240.0) * 1000.0));
    UINT denominator = 1000;
    auto a = numerator;
    auto b = denominator;
    while (b != 0) {
        const auto remainder = a % b;
        a = b;
        b = remainder;
    }
    const auto divisor = a != 0 ? a : 1;
    return {numerator / divisor, denominator / divisor};
}

UINT TrueHdrMaxDimension() noexcept {
    static const UINT value = [] {
        wchar_t text[16]{};
        const auto written = GetEnvironmentVariableW(
            L"FFF3FP_TRUEHDR_MAX_DIM", text, ARRAYSIZE(text));
        if (written == 0 || written >= ARRAYSIZE(text)) return 1080u;
        if (_wcsicmp(text, L"source") == 0 || _wcsicmp(text, L"src") == 0) return 1u;
        return static_cast<UINT>(_wtoi(text));
    }();
    return value;
}

// QPC pair used by the presenter's pacing bookkeeping. Declared here because the presenter
// thread (TimedTextThread) is defined a few thousand lines before that code lives.
std::int64_t QpcTicks() noexcept {
    static const std::int64_t frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    return frequency;
}

std::int64_t QpcNowValue() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

// TrueHDR 步进账的开关。与 VSR 分开一个变量，只因为两路会在同一帧里各重建一次，
// 一份日志分不清是谁。

// One refresh is 6.94 ms wide on a 144 Hz panel, and the presenter's waits are on that pitch
// once the ceiling allows it. This process otherwise runs at the default system timer
// resolution -- the release cadence measured here had a 15.7 ms median, i.e. the quantisation
// is coarser than the period it has to wait out -- so no condition_variable::wait_for in this
// process can keep a high-ceiling schedule. The presenter therefore raises the resolution
// while it is presenting and releases it as soon as a wake-up has nothing to present.
//
// Deliberately scoped to the presenter thread rather than to a call site, because it is
// process-wide and refcounted: the session's own Sleep(1)/wait_for release loop gets the
// same correction while the request is held. The cost is a higher timer interrupt rate while
// frames are flowing; a parked presenter (paused / ended / still image) releases it on the
// first idle poll instead of keeping the process paying it until the thread exits (P2-8).
struct PresenterTimerResolution {
    bool raised = false;

    PresenterTimerResolution() noexcept { Raise(); }
    ~PresenterTimerResolution() noexcept { Release(); }
    PresenterTimerResolution(const PresenterTimerResolution&) = delete;
    PresenterTimerResolution& operator=(const PresenterTimerResolution&) = delete;

    // Idempotent on purpose: the presenter calls these once per wake-up, so a request that
    // is already held must not be counted twice -- timeBeginPeriod/timeEndPeriod are
    // process-wide and refcounted, and an extra timeEndPeriod would drop a 1 ms request
    // this process still relies on.
    void Raise() noexcept {
        if (raised) return;
        raised = timeBeginPeriod(1) == 0;
    }

    void Release() noexcept {
        if (!raised) return;
        timeEndPeriod(1);
        raised = false;
    }
};

float DetectDisplayRefreshRate(const HWND window) noexcept {
    // Report the refresh rate of the monitor hosting the playback window, un-corrected.
    //
    // This used to clamp to [60,120], whose stated purpose was to keep a high-refresh
    // display from building an unbounded presentation queue. That bound is now the
    // explicit job of the automatic flip-rate bound, and leaving it here meant every
    // consumer of this
    // number was handed a wrong fact: on a 144 Hz panel the caller was told 120, so any
    // cadence derived from it was 20% off before it started. Measured on this machine:
    // EnumDisplaySettings says 144, and the swap chain's own frame statistics recover
    // 143.995-144.012 Hz run to run.
    //
    // The remaining guard only rejects garbage (a driver reporting 0 or 1 Hz), not panels.
    if (window == nullptr) return 60.0f;
    const auto monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr) return 60.0f;
    MONITORINFOEXW monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (!GetMonitorInfoW(monitor, &monitorInfo)) return 60.0f;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsExW(monitorInfo.szDevice, ENUM_CURRENT_SETTINGS, &mode, 0) ||
        mode.dmDisplayFrequency < 2) return 60.0f;
    return std::clamp(static_cast<float>(mode.dmDisplayFrequency), 20.0f, 1000.0f);
}

// DISPLAYCONFIG SDR white = SDRWhiteLevel / 1000 * 80 nits.
// Use 72-byte path entries, QDC_DATABASE_CURRENT and the target id for the white-level query.
bool ReadWindowsDisplayLuminance(const HMONITOR monitor,
    HdrDisplayCapabilities& capabilities) noexcept {
    if (monitor == nullptr) return false;
    const auto initializeResult = RoInitialize(RO_INIT_MULTITHREADED);
    const auto shouldUninitialize = SUCCEEDED(initializeResult);
    bool read = false;
    do {
        HSTRING_HEADER classHeader{};
        HSTRING className = nullptr;
        if (FAILED(WindowsCreateStringReference(
                RuntimeClass_Windows_Graphics_Display_DisplayInformation,
                ARRAYSIZE(RuntimeClass_Windows_Graphics_Display_DisplayInformation) - 1,
                &classHeader, &className)) || className == nullptr) break;
        ComPtr<IDisplayInformationStaticsInterop> statics;
        if (FAILED(RoGetActivationFactory(className, IID_PPV_ARGS(&statics)))) break;
        ComPtr<ABI::Windows::Graphics::Display::IDisplayInformation5> information;
        if (FAILED(statics->GetForMonitor(monitor, IID_PPV_ARGS(&information)))) break;
        ComPtr<ABI::Windows::Graphics::Display::IAdvancedColorInfo> color;
        if (FAILED(information->GetAdvancedColorInfo(&color)) || color == nullptr) break;
        float minimum = 0.0f;
        float maximum = 0.0f;
        float fullFrame = 0.0f;
        float sdrWhite = 0.0f;
        if (FAILED(color->get_MinLuminanceInNits(&minimum)) ||
            FAILED(color->get_MaxLuminanceInNits(&maximum)) ||
            FAILED(color->get_MaxAverageFullFrameLuminanceInNits(&fullFrame))) break;
        if (!std::isfinite(maximum) || maximum <= 0.0f) break;
        capabilities.maximumNits = maximum;
        if (std::isfinite(minimum) && minimum >= 0.0f)
            capabilities.minimumNits = minimum;
        if (std::isfinite(fullFrame) && fullFrame > 0.0f)
            capabilities.maximumFullFrameNits = fullFrame;
        // Optional: older builds and non-Advanced-Color desktops report 0.
        // Failure here must not invalidate the luminance read above.
        if (SUCCEEDED(color->get_SdrWhiteLevelInNits(&sdrWhite)) &&
            std::isfinite(sdrWhite) && sdrWhite > 0.0f)
            capabilities.sdrWhiteLevelNits = sdrWhite;
        read = true;
    } while (false);
    if (shouldUninitialize) RoUninitialize();
    return read;
}

// SDK 28000 moves size into DISPLAYCONFIG_DEVICE_INFO_HEADER; older SDKs use
// the two-argument API. requires/if constexpr selects the installed SDK layout.
template <typename Packet>
bool QueryDisplayConfigInfo(Packet& packet) noexcept {
    if constexpr (requires { packet.header.size; }) {
        packet.header.size = sizeof(Packet);
        return DisplayConfigGetDeviceInfo(&packet.header) == ERROR_SUCCESS;
    } else {
        return DisplayConfigGetDeviceInfo(&packet.header, sizeof(Packet)) == ERROR_SUCCESS;
    }
}

// Same system value as AdvancedColorInfo::SdrWhiteLevelInNits, read through
// DISPLAYCONFIG instead of WinRT: no RoInitialize, works where the WinRT call
// briefly fails. GET_SDR_WHITE_LEVEL's header.id is the TARGET id.
//
// QDC_DATABASE_CURRENT is the documented starting point, but drivers may reject
// it outright with ERROR_INVALID_PARAMETER (87). Measured here on a 10-bit HDR
// panel over a USB-C link: QDC_DATABASE_CURRENT -> 87, QDC_ALL_PATHS -> OK and
// SDR_WHITE_LEVEL reads 100 nits (the value WinRT reports on the same desktop).
// So the flagship query is retried with the unfiltered enumeration rather than
// silently returning 0, and an unfiltered list only counts active paths.
bool ReadSdrWhiteLevelDisplayConfig(const HMONITOR monitor, float& nits) noexcept {
    nits = 0.0f;
    if (monitor == nullptr) return false;
    MONITORINFOEXW monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (!GetMonitorInfoW(monitor, &monitorInfo)) return false;

    const auto query = [&monitorInfo, &nits](const UINT32 flags) noexcept -> bool {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        if (GetDisplayConfigBufferSizes(flags, &pathCount, &modeCount) != ERROR_SUCCESS)
            return false;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        if (QueryDisplayConfig(flags, &pathCount, paths.data(), &modeCount, modes.data(),
                               nullptr) != ERROR_SUCCESS)
            return false;
        for (UINT32 index = 0; index < pathCount; ++index) {
            // QDC_ALL_PATHS also lists disconnected targets and stale clones.
            if (flags != QDC_DATABASE_CURRENT &&
                (paths[index].flags & DISPLAYCONFIG_PATH_ACTIVE) == 0)
                continue;
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
            source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.adapterId = paths[index].sourceInfo.adapterId;
            source.header.id = paths[index].sourceInfo.id;
            if (!QueryDisplayConfigInfo(source)) continue;
            if (_wcsicmp(source.viewGdiDeviceName, monitorInfo.szDevice) != 0) continue;
            DISPLAYCONFIG_SDR_WHITE_LEVEL sdr{};
            sdr.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            sdr.header.adapterId = paths[index].sourceInfo.adapterId;
            sdr.header.id = paths[index].targetInfo.id;
            // A target that refuses the query must not veto its siblings.
            if (!QueryDisplayConfigInfo(sdr)) continue;
            const auto value = static_cast<float>(sdr.SDRWhiteLevel) / 1000.0f * 80.0f;
            if (std::isfinite(value) && value > 0.0f) {
                nits = value;
                return true;
            }
        }
        return false;
    };
    if (query(QDC_DATABASE_CURRENT)) return true;
    return query(QDC_ALL_PATHS);
}

constexpr std::uint32_t OutputBitDepthForSource(const std::uint32_t sourceBitDepth,
    const bool hdr) noexcept {
    // An scRGB-mode session uses a 16-bit floating-point swap chain (linear Rec.709
    // primaries, 1.0 = 80 nits) so the display's tone mapper receives full-precision
    // linear light and DWM does not rewrite the extra bits away. Whether a session is in
    // that mode comes from WantsScRgbPresentationPath: HDR transfer, wide-gamut
    // primaries, or - under the default Auto policy - any source deeper than 8 bits.
    // A session that stayed SDR keeps the gamma chain: 10-bit for deep sources, 8-bit
    // otherwise.
    if (hdr) return 16;
    if (sourceBitDepth > 8) return 10;
    return 8;
}

// The single ladder behind every output-buffer format. There are exactly three
// output cases -- 8-bit B8G8R8A8, 10-bit R10G10B10A2, and 16-bit scRGB FP16 -- and both
// swap-chain paths (CreateSwapChain and ReconfigureSwapChain), both pixel readbacks and
// the host's media-info line have to agree on where the boundaries are. Duplicating the
// comparison here is what would let a fourth case appear in only one of them.
constexpr DXGI_FORMAT SwapChainFormatForOutputBits(const std::uint32_t outputBits) noexcept {
    if (outputBits >= 16) return DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (outputBits >= 10) return DXGI_FORMAT_R10G10B10A2_UNORM;
    return DXGI_FORMAT_B8G8R8A8_UNORM;
}

// HDR10 is deliberately not a user preference: the 16F scRGB chain keeps the
// linear-light precision the renderer needs. This switch only permits a 10-bit
// HDR10 fallback after the scRGB chain has been rejected by the driver/display.
bool Hdr10FallbackRequested() noexcept {
    static const bool requested = [] {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_HDR10_OUTPUT", value, 8);
        const bool enabled = written > 0 && written < 8 && value[0] == L'1';
        if (enabled) std::fprintf(stderr, "[video] HDR10 fallback permitted\n");
        return enabled;
    }();
    return requested;
}

// HDR10 defaults to decoder-surface direct sampling + the three-plane shader
// (PQ->nits->709->/80). The D3D11 VP hdrRgb bridge arm is an explicit fallback,
// enabled only by this override, used for A/B against the direct path.
bool HdrRgbBridgeForced() noexcept {
    static const bool forced = [] {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_HDR_BRIDGE", value, 8);
        const bool enabled = written > 0 && written < 8 && value[0] == L'1';
        if (enabled) std::fprintf(stderr, "[video] HDR10 hdrRgb bridge forced on\n");
        return enabled;
    }();
    return forced;
}

bool SkipPresentRequested() noexcept {
    static const bool requested = [] {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_TEST_SKIP_PRESENT", value, 8);
        const bool enabled = written > 0 && written < 8 && value[0] == L'1';
        if (enabled) std::fprintf(stderr, "[video] presentation skipped (diagnostic)\n");
        return enabled;
    }();
    return requested;
}

// The tier ladder is "prefer 16, fall back to 10". `hdr` here is the *output mode*
// (actualMode_ == MapToHdr), which an SDR source also gets under the default Auto policy
// once its bit depth exceeds 8 (WantsScRgbPresentationPath) -- so 16 is not reserved for
// HDR content, only for sessions that reached the scRGB chain. The 10-bit tier is what is
// left when that chain cannot be established: a display Windows does not report as
// Advanced Color, an OS/driver without the ACM colour-space API, a swap chain that
// rejects G10, or a caller that asked for sdrScRgbMode = Never. 12-bit and 16-bit SDR
// sources that end up in the fallback stay at 10 bits (DXGI has no 12-bit output).
static_assert(OutputBitDepthForSource(0, false) == 8);      // depth not reported
static_assert(OutputBitDepthForSource(8, false) == 8);
static_assert(OutputBitDepthForSource(10, false) == 10);
static_assert(OutputBitDepthForSource(12, false) == 10);
static_assert(OutputBitDepthForSource(16, false) == 10);
static_assert(OutputBitDepthForSource(8, true) == 16 &&
    OutputBitDepthForSource(16, true) == 16);
// No input selects a fourth format, and the >=16 arm is the scRGB one.
static_assert(SwapChainFormatForOutputBits(8) == DXGI_FORMAT_B8G8R8A8_UNORM);
static_assert(SwapChainFormatForOutputBits(10) == DXGI_FORMAT_R10G10B10A2_UNORM);
static_assert(SwapChainFormatForOutputBits(16) == DXGI_FORMAT_R16G16B16A16_FLOAT);
static_assert(SwapChainFormatForOutputBits(12) == DXGI_FORMAT_R10G10B10A2_UNORM);
static_assert(SwapChainFormatForOutputBits(OutputBitDepthForSource(16, false)) ==
    DXGI_FORMAT_R10G10B10A2_UNORM);
static_assert(SwapChainFormatForOutputBits(OutputBitDepthForSource(16, true)) ==
    DXGI_FORMAT_R16G16B16A16_FLOAT);

float Clamp01(const float value) noexcept { return std::clamp(value, 0.0f, 1.0f); }

constexpr bool IsBt2020ColorSpace(const AVColorSpace colorSpace) noexcept {
    return colorSpace == AVCOL_SPC_BT2020_NCL || colorSpace == AVCOL_SPC_BT2020_CL;
}

constexpr bool IsJpegFullRangeFormat(const AVPixelFormat format) noexcept {
    switch (format) {
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUVJ444P:
    case AV_PIX_FMT_YUVJ440P:
    case AV_PIX_FMT_YUVJ411P:
        return true;
    default:
        return false;
    }
}

static_assert(IsJpegFullRangeFormat(AV_PIX_FMT_YUVJ420P) &&
    !IsJpegFullRangeFormat(AV_PIX_FMT_YUV420P));

constexpr float FullRangeChromaOffset(const std::uint32_t bitDepth) noexcept {
    return bitDepth == 0 ? 0.5f :
        static_cast<float>(1u << (bitDepth - 1u)) /
        static_cast<float>((1u << bitDepth) - 1u);
}

static_assert(FullRangeChromaOffset(8) > 0.501f && FullRangeChromaOffset(8) < 0.502f &&
    FullRangeChromaOffset(10) > 0.500f && FullRangeChromaOffset(10) < 0.501f);

int ToSwsColorSpace(const AVFrame* frame, const bool rec2020Fallback) noexcept {
    const auto colorSpace = frame != nullptr ? frame->colorspace : AVCOL_SPC_UNSPECIFIED;
    const auto width = frame != nullptr ? frame->width : 0;
    switch (colorSpace) {
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        return SWS_CS_BT2020;
    case AVCOL_SPC_BT709:
        return SWS_CS_ITU709;
    case AVCOL_SPC_FCC:
        return SWS_CS_FCC;
    case AVCOL_SPC_SMPTE240M:
        return SWS_CS_SMPTE240M;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        return SWS_CS_ITU601;
    default:
        if (rec2020Fallback) return SWS_CS_BT2020;
        // Untagged HD/UHD sources conventionally use Rec.709; SD uses Rec.601.
        return width >= 1280 ? SWS_CS_ITU709 : SWS_CS_ITU601;
    }
}

bool IsFullRange(const AVFrame* frame) noexcept {
    if (frame->color_range == AVCOL_RANGE_JPEG) return true;
    if (IsJpegFullRangeFormat(static_cast<AVPixelFormat>(frame->format))) return true;
    const auto* descriptor = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
    return descriptor != nullptr && (descriptor->flags & AV_PIX_FMT_FLAG_RGB) != 0;
}

bool IsRec2020(const AVFrame* frame) noexcept {
    return frame->color_primaries == AVCOL_PRI_BT2020 ||
        IsBt2020ColorSpace(frame->colorspace);
}

// Regenerate ShaderBytecode.h with tools/generate_shader_bytecode.py after HLSL changes.
// Gamut and Transfer indices below must stay in sync with the shader bytecode.

// Gamut: 0=709, 1=2020, 2=Display P3, 3=DCI-P3, 4=SMPTE C, 5=PAL.
// P3 video commonly uses BT2020_NCL matrix coefficients.
std::uint32_t ResolveSourceGamut(const AVFrame* frame, const bool hdrSource) noexcept {
    if (frame->color_primaries == AVCOL_PRI_SMPTE431) return 3u;
    if (frame->color_primaries == AVCOL_PRI_SMPTE432) return 2u;
    if (frame->color_primaries == AVCOL_PRI_BT2020) return 1u;
    if (frame->color_primaries == AVCOL_PRI_SMPTE170M || frame->color_primaries == AVCOL_PRI_SMPTE240M) return 4u;
    if (frame->color_primaries == AVCOL_PRI_BT470BG) return 5u;
    if (frame->color_primaries != AVCOL_PRI_UNSPECIFIED && frame->color_primaries != AVCOL_PRI_RESERVED0) return 0u;
    if (hdrSource || IsRec2020(frame)) return 1u;
    return 0u;
}

DXGI_COLOR_SPACE_TYPE VideoProcessorInputColorSpace(const int colorSpace,
    const bool fullRange, const std::uint32_t width) noexcept {
    if (IsBt2020ColorSpace(static_cast<AVColorSpace>(colorSpace))) {
        return fullRange ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020 :
            DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
    }
    if (colorSpace == AVCOL_SPC_BT709 ||
        (colorSpace == AVCOL_SPC_UNSPECIFIED && width >= 1280)) {
        return fullRange ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 :
            DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    }
    return fullRange ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 :
        DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
}

float PqToNits(float value) noexcept {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;
    value = std::pow(Clamp01(value), 1.0f / m2);
    const auto numerator = std::max(value - c1, 0.0f);
    const auto denominator = std::max(c2 - c3 * value, 1.0e-6f);
    return 10000.0f * std::pow(numerator / denominator, 1.0f / m1);
}

float NitsToPq(float nits) noexcept {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;
    const auto powered = std::pow(Clamp01(nits / 10000.0f), m1);
    return std::pow((c1 + c2 * powered) / (1.0f + c3 * powered), m2);
}

float HlgInvOetf(float value) noexcept {
    constexpr float a = 0.17883277f;
    constexpr float b = 0.28466892f;
    constexpr float c = 0.55991073f;
    // No input clamp on purpose: the shader arm does not clamp either, and the
    // two must agree on out-of-range signals (P010 superwhites land slightly
    // above 1.0 and the exponential branch maps them past 1000 nits, which the
    // DWM rolloff then compresses). Clamping here would silently cap the
    // diagnostic path a reference below the production path.
    return value <= 0.5f ? value * value / 3.0f :
        (std::exp((value - c) / a) + b) / 12.0f;
}

float Bt709ToLinear(float value) noexcept {
    value = Clamp01(value);
    return value < 0.081f ? value / 4.5f : std::pow((value + 0.099f) / 1.099f, 1.0f / 0.45f);
}

float LinearToBt709(float value) noexcept {
    value = std::max(value, 0.0f);
    return Clamp01(value < 0.018f ? 4.5f * value : 1.099f * std::pow(value, 0.45f) - 0.099f);
}

void Convert2020To709(float& r, float& g, float& b) noexcept {
    const auto nr = 1.660491f * r - 0.587641f * g - 0.072850f * b;
    const auto ng = -0.124550f * r + 1.132900f * g - 0.008349f * b;
    const auto nb = -0.018151f * r - 0.100579f * g + 1.118730f * b;
    r = nr; g = ng; b = nb;
}

void Convert709To2020(float& r, float& g, float& b) noexcept {
    const auto nr = 0.627404f * r + 0.329283f * g + 0.043313f * b;
    const auto ng = 0.069097f * r + 0.919540f * g + 0.011362f * b;
    const auto nb = 0.016392f * r + 0.088013f * g + 0.895595f * b;
    r = nr; g = ng; b = nb;
}

// Display P3 / DCI-P3 (D65 white point) to linear Rec.709. A pure matrix like
// Convert2020To709: P3 red sits outside Rec.709 and produces a negative green
// and blue, which is exactly what the FP16 scRGB swap chain can carry, so
// nothing is clamped here.
void ConvertP3To709(float& r, float& g, float& b) noexcept {
    const auto nr = 1.224810f * r - 0.224970f * g - 0.000025f * b;
    const auto ng = -0.042043f * r + 1.042084f * g + 0.000018f * b;
    const auto nb = -0.019642f * r - 0.078649f * g + 1.098527f * b;
    r = nr; g = ng; b = nb;
}

float Bt2390HdrToSdrPq(const float pq, const float sourcePeak,
    const float targetPeak) noexcept {
    const auto sourceMaximum = std::max(sourcePeak, 1.0f);
    const auto targetMaximum = std::clamp(targetPeak, 1.0f, sourceMaximum);
    const auto sourcePq = NitsToPq(sourceMaximum);
    const auto targetPq = NitsToPq(targetMaximum);
    if (sourcePq <= 1.0e-6f || targetPq >= sourcePq)
        return std::clamp(pq, 0.0f, targetPq);

    const auto normalizedTarget = targetPq / sourcePq;
    const auto knee = std::clamp(1.5f * normalizedTarget - 0.5f, 0.0f, 1.0f);
    const auto signal = std::clamp(pq / sourcePq, 0.0f, 1.0f);
    auto mapped = signal;
    if (signal > knee && knee < 1.0f) {
        const auto t = (signal - knee) / (1.0f - knee);
        const auto t2 = t * t;
        const auto t3 = t2 * t;
        const auto h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
        const auto h10 = t3 - 2.0f * t2 + t;
        const auto h01 = -2.0f * t3 + 3.0f * t2;
        mapped = h00 * knee + h10 * (1.0f - knee) +
            h01 * normalizedTarget;
    }
    return std::clamp(mapped * sourcePq, 0.0f, targetPq);
}

struct Float3 { float r, g, b; };

// BT.2100 HLG reference OOTF folded in (gamma = 1.2, nominal peak 1000 nits):
// Yd = alpha * Ys^(gamma-1) * Yc. The gamma is taken on the scene LUMINANCE
// Yc = dot(E, BT.2020 weights) and the one resulting scale multiplies all
// three channels. Pow-ing each channel on its own is only equivalent for
// grays; on saturated pixels it effectively multiplies every channel by
// Yc^(-0.2) -- up to 1.76x on pure blue -- which is exactly the
// saturated-highlight over-brightening the DWM rolloff renders as blown-out
// HDR (see docs/141).
Float3 HlgToNits(const Float3 value) noexcept {
    const Float3 scene{HlgInvOetf(value.r), HlgInvOetf(value.g), HlgInvOetf(value.b)};
    const auto yc = 0.2627f * scene.r + 0.6780f * scene.g + 0.0593f * scene.b;
    const auto scale = 1000.0f * std::pow(std::max(yc, 0.0f), 0.2f);
    return {scale * scene.r, scale * scene.g, scale * scene.b};
}

Float3 Linear2020NitsToIpt(const Float3 value) noexcept {
    const Float3 lms{
        0.4120363867f * value.r + 0.5239119120f * value.g + 0.0640549816f * value.b,
        0.1666602187f * value.r + 0.7203952135f * value.g + 0.1129461230f * value.b,
        0.0241123586f * value.r + 0.0754749627f * value.g + 0.9004079374f * value.b};
    const Float3 lmsPq{NitsToPq(lms.r), NitsToPq(lms.g), NitsToPq(lms.b)};
    return {
        0.4000f * lmsPq.r + 0.4000f * lmsPq.g + 0.2000f * lmsPq.b,
        4.4550f * lmsPq.r - 4.8510f * lmsPq.g + 0.3960f * lmsPq.b,
        0.8056f * lmsPq.r + 0.3572f * lmsPq.g - 1.1628f * lmsPq.b};
}

Float3 IptToLinear2020Nits(const Float3 value) noexcept {
    const Float3 lmsPq{
        value.r + 0.0975689f * value.g + 0.205226f * value.b,
        value.r - 0.1138760f * value.g + 0.133217f * value.b,
        value.r + 0.0326151f * value.g - 0.676887f * value.b};
    const Float3 lms{PqToNits(lmsPq.r), PqToNits(lmsPq.g), PqToNits(lmsPq.b)};
    return {
        3.4368148291f * lms.r - 2.5067738012f * lms.g + 0.0699519280f * lms.b,
        -0.7910582378f * lms.r + 1.9836016695f * lms.g - 0.1925448343f * lms.b,
        -0.0257268061f * lms.r - 0.0991417663f * lms.g + 1.1248741444f * lms.b};
}

float IptChromaHull(const float intensity) noexcept {
    return ((intensity - 6.0f) * intensity + 9.0f) * intensity;
}

Float3 MapHdrToSdr(const Float3 rec2020Nits, const float sourcePeak,
    const float targetPeak) noexcept {
    auto ipt = Linear2020NitsToIpt(rec2020Nits);
    const auto originalIntensity = ipt.r;
    const auto mappedIntensity = Bt2390HdrToSdrPq(
        originalIntensity, sourcePeak, targetPeak);
    ipt.r = mappedIntensity;
    if (originalIntensity <= 1.0e-6f || mappedIntensity <= 1.0e-6f) {
        ipt.g = ipt.b = 0.0f;
    } else {
        // Reducing IPT intensity must not increase P/I or T/I saturation. The
        // destination hull can impose an even tighter chroma limit.
        const auto chromaScale = std::clamp(std::min(
            mappedIntensity / originalIntensity,
            IptChromaHull(mappedIntensity) /
                std::max(IptChromaHull(originalIntensity), 1.0e-6f)), 0.0f, 1.0f);
        ipt.g *= chromaScale;
        ipt.b *= chromaScale;
    }
    return IptToLinear2020Nits(ipt);
}

constexpr const char* VertexShaderSource = R"(
struct Output { float4 position : SV_Position; float2 uv : TEXCOORD0; };
Output main(uint id : SV_VertexID) {
    Output value;
    value.uv = float2((id << 1) & 2, id & 2);
    value.position = float4(value.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return value;
})";

constexpr const char* PixelShaderSource = R"(
cbuffer Settings : register(b0) {
    // Gamut: 0 = Rec.709, 1 = Rec.2020, 2 = P3 (DCI/Display).
    uint ColorMode; uint Transfer; uint Gamut; uint Reserved;
    float SdrPeak; float HdrPeak; float PaperWhite; float TargetPeak;
    float SourceWidth; float SourceHeight; float OutputWidth; float OutputHeight;
    uint InputLayout; float SampleScale; float YOffset; float YScale;
    float COffset; float CScale; float Kr; float Kb;
    float2 ChromaOffset; float2 ImageMode;
    uint Projection360; float ViewYaw; float ViewPitch; float ViewFovY;
    float ViewAspect; float ViewRotation; float3 ViewPadding;
};
#ifdef FFF_SDR_LAYOUT
// Compile-time specialization only: sampling and color formulas stay identical.
#define InputLayout FFF_SDR_LAYOUT
#define ColorMode 0
#define Transfer 0
#define Gamut 0
#define Reserved 0
#define Projection360 0
#endif
// ST 2094 (HDR10+ / HDR Vivid) dynamic tone mapping, bound at register(b2).
//
// This is a separate buffer on purpose: when a stream carries no dynamic
// metadata, DynamicEnabled stays 0 and every branch below falls through to the
// original BT.2390 path byte for byte. Keeping the new state out of the b0
// cbuffer means the existing path cannot be perturbed by layout changes.
//
// CurveLut holds the reconstructed per-window tone curve(s), sampled uniformly
// over x in [0,1]. WindowMin/Max carry the normalised rectangles used to pick
// which curve a pixel uses.
//
// The last row is a single float packed beside WindowMax2 because HLSL does not
// allow two scalars to share a 16-byte register row: writing
// `float2 WindowMin2; float2 WindowMax2; float WindowBlend;` silently widens the
// buffer and shifts every field after it.
//
// Rows 5..8 carry the caller-supplied colour transform (kind 3) and are appended
// for the same reason the ST 2094 block is a separate buffer at all: with
// TransformEnabled == 0 every branch that consults them is byte-for-byte the
// original path.
cbuffer DynamicSettings : register(b2) {
    uint DynamicEnabled;      // 0 = use the original mapping only
    uint DynamicWindowCount;  // 1..3 ST 2094 processing windows
    uint DynamicFlags;        // bits 0..2: window 0..2 applies B.5 saturation mapping
    float WindowBlend;        // half-width of the rectangle cross-fade band
    float DynamicSourcePeak;  // content peak for this frame (nits)
    float DynamicTargetPeak;  // the content's targeted display peak (nits)
    float2 DynamicPad0;
    float2 WindowMin0; float2 WindowMax0;
    float2 WindowMin1; float2 WindowMax1;
    float2 WindowMin2; float2 WindowMax2;
    uint TransformEnabled;    // 0 = no colour transform this frame
    uint TransformDomain;     // 0 = table replaces component->RGB, 1 = table runs on coded RGB
    uint TransformLutBound;   // 1 = TransformLut (t4) holds the uploaded table
    uint TransformPad0;
    // Row-major output matrix (out = M * rgb), applied to the linear-light signal
    // after transfer decoding, before gamut conversion. All zero = identity.
    float4 TransformMatrix0;
    float4 TransformMatrix1;
    float4 TransformMatrix2;
    // Rows 9..15 (ST 2094-40 Annex B), matching DynamicShaderSettings field-for-field.
    float4 WindowInputScale;  // xyz = 1/S_norm for windows 0..2, w = nominal TML T (nits)
    float4 WindowTargetPeak;  // xyz = per-window TP_w (nits), w = display peak D (nits)
    float4 DynamicLocalInfo;  // xy = picture W/H (pixels), z = overlap option, w = 1 for ST 2094-50 App5 else 0
    float4 Ellipse1PosRot;    // xy = centre (px), z = cos(theta), w = sin(theta)
    float4 Ellipse1Axes;      // x = a1, y = a2, z = b2, w = 1 ellipse / 0 rectangle
    float4 Ellipse2PosRot;
    float4 Ellipse2Axes;
};
// Optional auxiliary video layer (the second, generically selected stream).
// Its own buffer for the same reason the ST 2094 block is separate: with
// ElComposeHeader.x == 0 every branch that consults it is the original path.
//
// The planes carry raw code values (R16_UINT), not normalised samples. The
// module's v2 parameters turn those codes into a signal-domain residual;
// this buffer holds only that neutral arithmetic and the supplied matrix.
cbuffer ElComposition : register(b3) {
    uint4 ElComposeHeader;   // x = 0/1; remaining lanes are reserved/padding
    uint4 ElNlqValid;         // per-component 0/1 enable
    uint4 ElNlqOffset;        // neutral auxiliary code
    float4 ElNlqSlope;        // Q-normalized deadzone slope
    float4 ElNlqThreshold;    // Q-normalized deadzone threshold
    float4 ElNlqInMax;        // Q-normalized residual magnitude clamp
    float4 ElYccToRgb0;       // row-major residual matrix
    float4 ElYccToRgb1;
    float4 ElYccToRgb2;
};
#if defined(FFF_D3D12_SOURCE_ARRAY) && defined(FFF_EL_PACKED)
// Combined: the EL surface is also a decoder array; its DPB slice arrives in the
// spare b0 Reserved uint alongside the base slice in ImageMode.y.
Texture2DArray<float> ElLuma : register(t5);
Texture2DArray<float2> ElChroma : register(t6);
#elif defined(FFF_EL_PACKED)
// Hardware auxiliary surface. DXGI exposes a P010 surface only through normalised
// views -- core R16/R16G16 formats carry no UINT plane of it -- so BOTH planes are
// declared float here and the code values are recovered by ElSampleCode below. t7
// stays unbound: U and V share one interleaved chroma plane.
Texture2D<float> ElLuma : register(t5);
Texture2D<float2> ElChroma : register(t6);
#else
Texture2D<uint> ElPlane0 : register(t5);
Texture2D<uint> ElPlane1 : register(t6);
Texture2D<uint> ElPlane2 : register(t7);
#endif
Texture2D<float4> CurveLut : register(t3);
// Kind-3 colour transform: 33^3 texels, each a float3, axes spanning the coded
// [0,1] domain. Sampled through LinearSampler (clamped), so out-of-range coded
// values clamp at the table edges instead of wrapping around.
Texture3D<float4> TransformLut : register(t4);
#ifdef FFF_D3D12_SOURCE_ARRAY
// Native D3D12VA surfaces are texture arrays: the selected DPB slice is part of
// the resource, not a separate 2D texture. The D3D12-only permutation samples
// that slice directly; every other backend keeps the plain Texture2D contract.
Texture2DArray<float4> Source : register(t0);
Texture2DArray<float4> ChromaU : register(t1);
Texture2DArray<float4> ChromaV : register(t2);
#define FFF_SOURCE_TEXTURE Texture2DArray<float4>
#else
Texture2D<float4> Source : register(t0);
Texture2D<float4> ChromaU : register(t1);
Texture2D<float4> ChromaV : register(t2);
#define FFF_SOURCE_TEXTURE Texture2D<float4>
#endif
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
SamplerState PanoramaSampler : register(s2);
float3 PqToNits(float3 v) {
    const float m1=2610.0/16384.0, m2=2523.0/32.0, c1=3424.0/4096.0, c2=2413.0/128.0, c3=2392.0/128.0;
    v=pow(saturate(v),1.0/m2); return 10000.0*pow(max(v-c1,0.0)/max(c2-c3*v,0.000001),1.0/m1);
}
float3 NitsToPq(float3 v) {
    const float m1=2610.0/16384.0, m2=2523.0/32.0, c1=3424.0/4096.0, c2=2413.0/128.0, c3=2392.0/128.0;
    v=pow(saturate(v/10000.0),m1); return pow((c1+c2*v)/(1.0+c3*v),m2);
}
float HlgInvOetf(float v) {
    const float a=0.17883277,b=0.28466892,c=0.55991073;
    return v<=0.5 ? v*v/3.0 : (exp((v-c)/a)+b)/12.0;
}
// BT.2100 reference OOTF (gamma=1.2, nominal peak 1000 nits) folded in. The
// gamma acts on the scene LUMINANCE Yc, and the single resulting scale
// multiplies all three channels. Pow-ing each channel on its own is only
// equivalent for grays; on saturated pixels it effectively multiplies every
// channel by Yc^(-0.2) -- up to 1.76x on pure blue -- which is exactly the
// saturated-highlight over-brightening the DWM rolloff renders as blown-out
// HDR (see docs/141).
float3 HlgToNits(float3 v) {
    const float3 e=max(float3(HlgInvOetf(v.r),HlgInvOetf(v.g),HlgInvOetf(v.b)),0.0);
    const float yc=dot(e,float3(0.2627,0.6780,0.0593));
    return 1000.0*pow(max(yc,0.0),0.2)*e;
}
float LinearOne(float v) { v=saturate(v); return v<0.081 ? v/4.5 : pow((v+0.099)/1.099,1.0/0.45); }
float Bt709EncodeOne(float v) { v=saturate(v); return v<0.018053968510807 ? 4.5*v : 1.09929682680944*pow(v,0.45)-0.09929682680944; }
float3 ToLinear709(float3 v) { return float3(LinearOne(v.r),LinearOne(v.g),LinearOne(v.b)); }
float SrgbDecode(float v) { return v<=0.04045?v/12.92:pow((v+0.055)/1.055,2.4); }
float SrgbEncode(float v) { return v<=0.0031308?12.92*v:1.055*pow(v,1.0/2.4)-0.055; }
float3 ToSrgb(float3 v) { return float3(SrgbEncode(v.r),SrgbEncode(v.g),SrgbEncode(v.b)); }
float ClLinear(float v);
// Transfer: 0=709, 1=PQ, 2=HLG, 3=scRGB, 4=sRGB, 5=gamma2.2, 6=gamma2.8, 7=linear, 8=240M.
float DecodeSdrOne(float v) {
    if(Transfer==0 && Kr==-1.0)return ClLinear(v);
    if(Transfer==4)return SrgbDecode(v);
    if(Transfer==5)return pow(max(v,0.0),2.2);
    if(Transfer==6)return pow(max(v,0.0),2.8);
    if(Transfer==7)return v;
    if(Transfer==8)return v<0.0912?v/4.0:pow((v+0.1115)/1.1115,1.0/0.45);
    return LinearOne(v);
}
float3 DecodeSdr(float3 v) { return float3(DecodeSdrOne(v.r),DecodeSdrOne(v.g),DecodeSdrOne(v.b)); }
float ClLinear(float v) { return v<0.081242858298635?v/4.5:pow(max((v+0.09929682680944)/1.09929682680944,0.0),1.0/0.45); }
float ClEncode(float v) { return v<0.018053968510807?4.5*v:1.09929682680944*pow(max(v,0.0),0.45)-0.09929682680944; }
float3 DecodeYuv(float y,float2 c) {
    // Negative Kr values identify non-matrix encodings without changing the cbuffer ABI.
    if(Kr==-1.0){
        float r=y+c.y*(c.y<=0.0?1.7184:0.9936);
        float b=y+c.x*(c.x<=0.0?1.9404:1.5816);
        float g=ClEncode((ClLinear(y)-0.2627*ClLinear(r)-0.0593*ClLinear(b))/0.6780);
        return float3(r,g,b);
    }
    if(Kr==-2.0)return float3(y+c.y-c.x,y+c.x,y-c.y-c.x);
    float kg=1.0-Kr-Kb;
    return float3(y+(2.0-2.0*Kr)*c.y,
        y-Kb*(2.0-2.0*Kb)/kg*c.x-Kr*(2.0-2.0*Kr)/kg*c.y,
        y+(2.0-2.0*Kb)*c.x);
}

float3 To2020(float3 v) { return mul(float3x3(0.627404,0.329283,0.043313, 0.069097,0.919540,0.011362, 0.016392,0.088013,0.895595),v); }
float3 To709(float3 v) { return mul(float3x3(1.660491,-0.587641,-0.072850, -0.124550,1.132900,-0.008349, -0.018151,-0.100579,1.118730),v); }
// Display P3 (D65) to linear Rec.709. Not clamped: P3 red maps to a
// negative green and blue, which the FP16 scRGB swap chain carries verbatim.
// DCI-P3 is the same primaries under the cinema white point and has its own
// Bradford-adapted matrix below (DciTo709), selected by Gamut==3.
float3 P3To709(float3 v) { return mul(float3x3(1.224810,-0.224970,-0.000025, -0.042043,1.042084,0.000018, -0.019642,-0.078649,1.098527),v); }
// DCI-P3 uses its cinema white point; Bradford-adapt to D65 before Rec.709.
float3 DciTo709(float3 v) { return mul(float3x3(1.157516406,-0.154962378,-0.002554028, -0.041500072,1.045567923,-0.004067852, -0.018050039,-0.078578273,1.096628312),v); }
float3 SourceTo709(float3 v) {
    if(Gamut==1)return To709(v);
    if(Gamut==2)return P3To709(v);
    if(Gamut==3)return DciTo709(v);
    if(Gamut==4)return mul(float3x3(0.939542064,0.050181357,0.010276579, 0.017772223,0.965792862,0.016434914, -0.001621600,-0.004369750,1.005991350),v);
    if(Gamut==5)return mul(float3x3(1.044043209,-0.044043209,0, 0,1,0, 0,0.011793378,0.988206622),v);
    return v;
}

float Bt2390HdrToSdrPq(float value,float sourcePeak,float targetPeak) {
    float sourceMaximum=max(sourcePeak,1.0);
    float targetMaximum=clamp(targetPeak,1.0,sourceMaximum);
    float sourcePq=NitsToPq(sourceMaximum.xxx).r;
    float targetPq=NitsToPq(targetMaximum.xxx).r;
    if(sourcePq<=0.000001||targetPq>=sourcePq)
        return clamp(value,0.0,targetPq);
    float normalizedTarget=targetPq/sourcePq;
    float knee=clamp(1.5*normalizedTarget-0.5,0.0,1.0);
    float signal=clamp(value/sourcePq,0.0,1.0);
    if(signal<=knee||knee>=1.0)return clamp(value,0.0,targetPq);
    float t=(signal-knee)/(1.0-knee);
    float t2=t*t,t3=t2*t;
    float mapped=(2.0*t3-3.0*t2+1.0)*knee+
        (t3-2.0*t2+t)*(1.0-knee)+(-2.0*t3+3.0*t2)*normalizedTarget;
    return min(mapped*sourcePq,targetPq);
}
float3 Linear2020NitsToIpt(float3 value) {
    float3 lms=mul(float3x3(
        0.4120363867,0.5239119120,0.0640549816,
        0.1666602187,0.7203952135,0.1129461230,
        0.0241123586,0.0754749627,0.9004079374),value);
    float3 lmsPq=NitsToPq(lms);
    return mul(float3x3(
        0.4000,0.4000,0.2000,
        4.4550,-4.8510,0.3960,
        0.8056,0.3572,-1.1628),lmsPq);
}
float3 IptToLinear2020Nits(float3 value) {
    float3 lmsPq=mul(float3x3(
        1.0,0.0975689,0.205226,
        1.0,-0.1138760,0.133217,
        1.0,0.0326151,-0.676887),value);
    float3 lms=PqToNits(lmsPq);
    return mul(float3x3(
        3.4368148291,-2.5067738012,0.0699519280,
        -0.7910582378,1.9836016695,-0.1925448343,
        -0.0257268061,-0.0991417663,1.1248741444),lms);
}
float IptChromaHull(float intensity) {
    return ((intensity-6.0)*intensity+9.0)*intensity;
}
float3 ToneHdrToSdr(float3 rec2020Nits,float sourcePeak,float targetPeak) {
    float3 ipt=Linear2020NitsToIpt(rec2020Nits);
    float originalIntensity=ipt.x;
    float mappedIntensity=Bt2390HdrToSdrPq(originalIntensity,sourcePeak,targetPeak);
    ipt.x=mappedIntensity;
    if(originalIntensity<=0.000001||mappedIntensity<=0.000001) {
        ipt.yz=0.0;
    } else {
        float2 hull=float2(IptChromaHull(originalIntensity),IptChromaHull(mappedIntensity));
        float chromaScale=saturate(min(mappedIntensity/originalIntensity,
            hull.y/max(hull.x,0.000001)));
        ipt.yz*=chromaScale;
    }
    return IptToLinear2020Nits(ipt);
}
// ST 2094-40 Annex B evaluation. CurveLut has 12 rows of 1024 samples (pinned by
// C++ static_asserts): rows 0..2 = exact 8.7.4 F_N(s) for windows 0..2, rows
// 3..5 = B.5 saturation gain f_SCSM(s) for windows 0..2, rows 6..9 = ST 2094-50
// alternate gain curves and row 10 = App5 parameters.
float SampleCurveRow(float row,float value) {
    const float texel=(saturate(value)*1023.0+0.5)/1024.0;
    return CurveLut.SampleLevel(LinearSampler,float2(texel,(row+0.5)/12.0),0).r;
}
// ST 2094-50 (Application #5) relative-gain evaluation: C = M_in * nits / L_white
// (A.3), G(C) = sum_a u_a * Gain_a(Mix_a(C)) in log2 stops (6.2.5 with baseline
// zero-gain slot omitted, 6.3.2 eq 6-7, 6.4 eq 9-10), T = C * 2^G, then
// L_white,target * M_gain,target * T (A.4).
float App5Param(uint index) { return CurveLut.Load(int3(int(index),10,0)).r; }
float App5GainCurve(uint a,float x) {
    // Non-uniform quadratic LUT grid x = 64*u^2 (dense in shadows where toe curvature is high).
    const float u=sqrt(saturate(x/64.0));
    const float texel=(u*1023.0+0.5)/1024.0;
    return CurveLut.SampleLevel(LinearSampler,float2(texel,(float(a)+6.0+0.5)/12.0),0).r;
}
float3 MapSmpte2094App5(float3 nits2020) {
    const float lWhite=max(App5Param(18),1.0);
    const float lWhiteTarget=max(App5Param(19),1.0);
    const float3x3 mIn=float3x3(
        App5Param(0),App5Param(1),App5Param(2),
        App5Param(3),App5Param(4),App5Param(5),
        App5Param(6),App5Param(7),App5Param(8));
    const float3x3 mOut=float3x3(
        App5Param(9),App5Param(10),App5Param(11),
        App5Param(12),App5Param(13),App5Param(14),
        App5Param(15),App5Param(16),App5Param(17));
    float3 c=max(mul(mIn,max(nits2020,0.0))/lWhite,0.0);
    float3 g=float3(0.0,0.0,0.0);
    if(App5Param(50)>0.5) {
        const uint numAlts=(uint)clamp(round(App5Param(21)),0.0,4.0);
        [unroll] for(uint a=0u;a<4u;++a) {
            if(a>=numAlts)break;
            const float w=App5Param(22u+a);
            if(w<=0.000001)continue;
            const uint kb=26u+a*6u;
            const float k0=App5Param(kb+0u),k1=App5Param(kb+1u),k2=App5Param(kb+2u);
            const float k3=App5Param(kb+3u),k4=App5Param(kb+4u),k5=App5Param(kb+5u);
            const float fCommon=dot(c,float3(k0,k1,k2))+
                max(c.r,max(c.g,c.b))*k3+min(c.r,min(c.g,c.b))*k4;
            const float3 m=c*k5+fCommon;
            g+=w*float3(App5GainCurve(a,m.r),App5GainCurve(a,m.g),App5GainCurve(a,m.b));
        }
    }
    const float3 t=c*exp2(clamp(g,-32.0,32.0));
    return max(mul(mOut,t),0.0)*lWhiteTarget;
}
// T/UWA 005.1-2024 HDR display adaptation (clauses 9.4/9.5).  Curve row 0
// is the baked fMAX_TM(FMAX) curve in normalized PQ code and row 3 is the
// per-pixel saturation gain Sca.  Both baseline transfer functions arrive
// here as linear BT.2020 cd/m2, so the same PQ-domain curve applies to PQ
// and HLG Vivid alike; the baseline difference is handled before this point.
float3 MapHdrVivid(float3 nits2020) {
    const float3 srcNits=max(nits2020,float3(0.0,0.0,0.0));
    const float maxNits=max(srcNits.r,max(srcNits.g,srcNits.b));
    if(maxNits<=0.000001)return float3(0.0,0.0,0.0);
    const float s=NitsToPq(float3(maxNits,maxNits,maxNits)).x;
    const float mappedMaxPq=SampleCurveRow(0.0,s);
    const float mappedMaxNits=max(PqToNits(float3(mappedMaxPq,mappedMaxPq,mappedMaxPq)).x,0.0);
    float3 tm=srcNits*(mappedMaxNits/maxNits);
    if((DynamicFlags&1u)!=0u) {
        // Clause 9.5: chroma scaling in PQ-domain BT.2020 NCL YCbCr.
        const float3 pq=NitsToPq(max(tm,float3(0.0,0.0,0.0)));
        const float y=dot(pq,float3(0.2627,0.6780,0.0593));
        float2 cbcr=float2(-0.1396*pq.r-0.3604*pq.g+0.5000*pq.b,
                            0.5000*pq.r-0.4598*pq.g-0.0402*pq.b);
        cbcr*=SampleCurveRow(3.0,s);
        const float3 pqOut=float3(
            y+1.4746*cbcr.y,
            y-0.1645*cbcr.x-0.5713*cbcr.y,
            y+1.8814*cbcr.x-0.0001*cbcr.y);
        tm=PqToNits(max(pqOut,float3(0.0,0.0,0.0)));
    }
    return tm;
}
// B.5.2 saturation correction on normalised linear BT.2020 RGB with the B.12
// gamut limiter (eta <= 4, NCL luma weights 0.2627/0.6780/0.0593 in the BT.1886
// intermediate domain). Since Cb/Cr are linear in (V - Y'), the YCbCr round
// trip of the chroma vector reduces exactly to k * (V - Y').
float3 DynamicMapSaturation(float3 rgbNorm,float gain) {
    const float3 v=pow(saturate(rgbNorm),1.0/2.4);
    const float y=dot(v,float3(0.2627,0.6780,0.0593));
    const float3 c=v-float3(y,y,y);
    float eta=4.0;
    if(c.r>0.0)eta=min(eta,(1.0-y)/c.r);else if(c.r<0.0)eta=min(eta,-y/c.r);
    if(c.g>0.0)eta=min(eta,(1.0-y)/c.g);else if(c.g<0.0)eta=min(eta,-y/c.g);
    if(c.b>0.0)eta=min(eta,(1.0-y)/c.b);else if(c.b<0.0)eta=min(eta,-y/c.b);
    const float k=min(gain,max(0.0,eta));
    return pow(saturate(y+k*c),2.4);
}
// Render one window on linear BT.2020 rgb01 (1.0 = 10000 nits) -> linear nits
// on that window's targeted display (B.3, B.4, B.5).
float3 RenderDynamicWindow(float invScale,float tpW,float curveRow,float gainRow,
    bool applySat,float3 rgb01) {
    if(invScale<=0.0||tpW<=0.0)return float3(0.0,0.0,0.0);
    // (B.3) normalise by S_norm and clamp to 1.
    const float3 normalized=min(float3(1.0,1.0,1.0),max(float3(0.0,0.0,0.0),rgb01)*invScale);
    const float s=max(normalized.r,max(normalized.g,normalized.b));
    const float f=SampleCurveRow(curveRow,s);
    // (B.4) r(s) = F_N(s)/s, r(0) = 0 (black stays black even when Ks=0).
    const float r=s>0.0?(f/s):0.0;
    const float3 toneMapped=min(float3(1.0,1.0,1.0),max(float3(0.0,0.0,0.0),r*normalized));
    const float3 mapped=applySat?DynamicMapSaturation(toneMapped,SampleCurveRow(gainRow,s)):toneMapped;
    return max(float3(0.0,0.0,0.0),mapped*tpW);
}
// Smooth rectangle weight used for injected multi-window tables (no ellipse).
// Ramps symmetrically around each border by WindowBlend so adjacent rectangles
// cross-fade instead of leaving a seam.
float DynamicLocalRectWeight(float2 sampleUv,float2 minimum,float2 maximum) {
    const float b=max(WindowBlend,0.001);
    const float2 lower=smoothstep(minimum-b,minimum+b,sampleUv);
    const float2 upper=1.0-smoothstep(maximum-b,maximum+b,sampleUv);
    return saturate(min(lower.x,lower.y)*min(upper.x,upper.y));
}
// ST 2094-40 6.1/6.3/(B.13)-(B.15) elliptical pixel selector in picture pixel
// coordinates. Rotation follows normative 6.3 (clockwise from +x, y down).
float DynamicEllipseWeight(float2 px,float2 rectMin,float2 rectMax,
    float2 center,float cs,float sn,float a1,float a2,float b2) {
    if(px.x<rectMin.x||px.x>rectMax.x||px.y<rectMin.y||px.y>rectMax.y)return 0.0;
    if(a2<=0.0||b2<=0.0)return 0.0;
    const float2 d=px-center;
    const float along=cs*d.x+sn*d.y;
    const float across=cs*d.y-sn*d.x;
    const float dist=sqrt((along/a2)*(along/a2)+(across/b2)*(across/b2));
    if(dist>=1.0)return 0.0;
    if(a2*dist<a1||a2<=a1)return 1.0;
    return saturate(0.5+0.5*cos((a2*dist-a1)*3.14159265359/(a2-a1)));
}
float DynamicLocalWeight(int slot,float2 sampleUv) {
    const float2 picSpan=max(DynamicLocalInfo.xy,float2(2.0,2.0))-1.0;
    const float2 px=sampleUv*picSpan;
    if(slot==1) {
        if(Ellipse1Axes.w>0.5)
            return DynamicEllipseWeight(px,WindowMin1*picSpan,WindowMax1*picSpan,
                Ellipse1PosRot.xy,Ellipse1PosRot.z,Ellipse1PosRot.w,Ellipse1Axes.x,Ellipse1Axes.y,Ellipse1Axes.z);
        return DynamicLocalRectWeight(sampleUv,WindowMin1,WindowMax1);
    }
    if(slot==2) {
        if(Ellipse2Axes.w>0.5)
            return DynamicEllipseWeight(px,WindowMin2*picSpan,WindowMax2*picSpan,
                Ellipse2PosRot.xy,Ellipse2PosRot.z,Ellipse2PosRot.w,Ellipse2Axes.x,Ellipse2Axes.y,Ellipse2Axes.z);
        return DynamicLocalRectWeight(sampleUv,WindowMin2,WindowMax2);
    }
    return 0.0;
}
// B.6.4 combination of window 0's base rendering with local windows 1 and 2,
// performed in linear nits on the targeted display (linear combinations of
// renderings commute with linear gamut/gamma-free scaling).
float3 MapHdr10PlusAnnexB(float2 sampleUv,float3 rgb01) {
    const float3 base=RenderDynamicWindow(WindowInputScale.x,WindowTargetPeak.x,
        0.0,3.0,(DynamicFlags&1u)!=0u,rgb01);
    if(DynamicWindowCount<=1u)return base;
    const float w1=saturate(DynamicLocalWeight(1,sampleUv));
    const float w2=DynamicWindowCount>2u?saturate(DynamicLocalWeight(2,sampleUv)):0.0;
    if(w1<=0.0&&w2<=0.0)return base;
    const float3 p1=w1>0.0?RenderDynamicWindow(WindowInputScale.y,WindowTargetPeak.y,
        1.0,4.0,(DynamicFlags&2u)!=0u,rgb01):base;
    const float3 p2=w2>0.0?RenderDynamicWindow(WindowInputScale.z,WindowTargetPeak.z,
        2.0,5.0,(DynamicFlags&4u)!=0u,rgb01):base;
    if(DynamicLocalInfo.z>0.5) {
        // (B.17) Layering: first window with non-zero weight over window 0.
        return w1>0.0?(w1*p1+(1.0-w1)*base):(w2*p2+(1.0-w2)*base);
    }
    // (B.16) Weighted average: sum_j [w_j psi_j + (1-w_j) psi_0] * w_j / sum(w).
    const float total=w1+w2;
    if(total<=0.000001)return base;
    return (w1*p1+(1.0-w1)*base)*(w1/total)+(w2*p2+(1.0-w2)*base)*(w2/total);
}
float Sinc(float value) {
    value=abs(value);
    if(value<0.00001)return 1.0;
    const float angle=3.14159265359*value;
    return sin(angle)/angle;
}
float Lanczos3Weight(float value) {
    value=abs(value);
    return value>=3.0?0.0:Sinc(value)*Sinc(value/3.0);
}
#ifdef FFF_D3D12_SOURCE_ARRAY
uint SourceSlice() { return (uint)ImageMode.y; }
uint2 SourceDimensions(FFF_SOURCE_TEXTURE sourceTexture) {
    uint width,height,elements;
    sourceTexture.GetDimensions(width,height,elements);
    return uint2(width,height);
}
float4 SourceSampleLevel(FFF_SOURCE_TEXTURE sourceTexture,SamplerState samplerState,float2 uv) {
    return sourceTexture.SampleLevel(samplerState,float3(uv,SourceSlice()),0);
}
float4 SourceLoad(FFF_SOURCE_TEXTURE sourceTexture,int2 coordinate) {
    return sourceTexture.Load(int4(coordinate,SourceSlice(),0));
}
#else
uint2 SourceDimensions(FFF_SOURCE_TEXTURE sourceTexture) {
    uint width,height;
    sourceTexture.GetDimensions(width,height);
    return uint2(width,height);
}
float4 SourceSampleLevel(FFF_SOURCE_TEXTURE sourceTexture,SamplerState samplerState,float2 uv) {
    return sourceTexture.SampleLevel(samplerState,uv,0);
}
float4 SourceLoad(FFF_SOURCE_TEXTURE sourceTexture,int2 coordinate) {
    return sourceTexture.Load(int3(coordinate,0));
}
#endif
float4 LoadClamped(FFF_SOURCE_TEXTURE sourceTexture,int2 coordinate,uint2 dimensions) {
    return SourceLoad(sourceTexture,clamp(coordinate,int2(0,0),int2(dimensions)-1));
}float4 SampleLanczos3(FFF_SOURCE_TEXTURE sourceTexture,float2 uv,uint2 dimensions) {
    float2 position=uv*float2(dimensions)-0.5;
    int2 origin=int2(floor(position));
    float2 fraction=position-float2(origin);
    float4 total=0.0;
    float weightTotal=0.0;
    [unroll] for(int y=-2;y<=3;++y) {
        const float wy=Lanczos3Weight(float(y)-fraction.y);
        [unroll] for(int x=-2;x<=3;++x) {
            const float weight=wy*Lanczos3Weight(float(x)-fraction.x);
            total+=LoadClamped(sourceTexture,origin+int2(x,y),dimensions)*weight;
            weightTotal+=weight;
        }
    }
    const float4 filtered=total/max(abs(weightTotal),0.000001);
    // Clamp the negative Lanczos lobes to the local bilinear footprint.  This
    // retains edge detail without creating bright or dark halos around lines.
    const float4 a=LoadClamped(sourceTexture,origin,dimensions);
    const float4 b=LoadClamped(sourceTexture,origin+int2(1,0),dimensions);
    const float4 c=LoadClamped(sourceTexture,origin+int2(0,1),dimensions);
    const float4 d=LoadClamped(sourceTexture,origin+int2(1,1),dimensions);
    return clamp(filtered,min(min(a,b),min(c,d)),max(max(a,b),max(c,d)));
}
int WrapPanoramaX(int coordinate,uint width) {
    int wrapped=coordinate%int(width);
    return wrapped<0?wrapped+int(width):wrapped;
}
float4 LoadPanorama(FFF_SOURCE_TEXTURE sourceTexture,int2 coordinate,uint2 dimensions) {
    int2 wrapped=int2(WrapPanoramaX(coordinate.x,dimensions.x),
        clamp(coordinate.y,0,int(dimensions.y)-1));
    return SourceLoad(sourceTexture,wrapped);
}
float4 SampleLanczos3Panorama(FFF_SOURCE_TEXTURE sourceTexture,float2 uv,uint2 dimensions) {
    float2 position=float2(frac(uv.x),saturate(uv.y))*float2(dimensions)-0.5;
    int2 origin=int2(floor(position));
    float2 fraction=position-float2(origin);
    float4 total=0.0;
    float weightTotal=0.0;
    [unroll] for(int y=-2;y<=3;++y) {
        const float wy=Lanczos3Weight(float(y)-fraction.y);
        [unroll] for(int x=-2;x<=3;++x) {
            const float weight=wy*Lanczos3Weight(float(x)-fraction.x);
            total+=LoadPanorama(sourceTexture,origin+int2(x,y),dimensions)*weight;
            weightTotal+=weight;
        }
    }
    const float4 filtered=total/max(abs(weightTotal),0.000001);
    const float4 a=LoadPanorama(sourceTexture,origin,dimensions);
    const float4 b=LoadPanorama(sourceTexture,origin+int2(1,0),dimensions);
    const float4 c=LoadPanorama(sourceTexture,origin+int2(0,1),dimensions);
    const float4 d=LoadPanorama(sourceTexture,origin+int2(1,1),dimensions);
    return clamp(filtered,min(min(a,b),min(c,d)),max(max(a,b),max(c,d)));
}
// Normalized visible-frame UV to texture UV scale. Owned copies and CPU planes
// have texture size == SourceWidth x SourceHeight -> scale is (1,1). A directly
// borrowed decoder surface can carry coded-size padding (e.g. 1088 rows for a
// 1080p frame): its visible pixels sit in the top-left SourceWidth x SourceHeight
// texels, so texture UV must be scaled by that ratio before SampleLevel.
float2 VisibleToTextureUvScale(uint2 textureDimensions) {
    return float2(
        min(SourceWidth,(float)textureDimensions.x)/max((float)textureDimensions.x,1.0),
        min(SourceHeight,(float)textureDimensions.y)/max((float)textureDimensions.y,1.0));
}
uint2 VisibleExtentInTexels(uint2 textureDimensions) {
    return min(uint2(max(floor(SourceWidth+0.5),1.0),max(floor(SourceHeight+0.5),1.0)),
        textureDimensions);
}
float4 SamplePanorama(FFF_SOURCE_TEXTURE sourceTexture,float2 uv) {
    const uint2 dimensions=VisibleExtentInTexels(SourceDimensions(sourceTexture));
    return SampleLanczos3Panorama(sourceTexture,uv,dimensions);
}
// Output extent expressed on the source axes: ViewRotation 90/270 maps source X
// to output Y (see main's UV rotation), so footprint must swap output W/H then.
float2 SourceLumaFootprint() {
    const uint2 lumaExtent=VisibleExtentInTexels(SourceDimensions(Source));
    const bool quarterTurn=(ViewRotation>0.5&&ViewRotation<1.5)||(ViewRotation>2.5);
    const float2 outputExtent=quarterTurn?float2(OutputHeight,OutputWidth):
        float2(OutputWidth,OutputHeight);
    return float2(lumaExtent)/max(outputExtent,float2(1.0,1.0));
}
// Single-pass anti-aliased downsampling for paths that bypass the separable scale
// chain (diagnostic fastScale opt-in). The unscaled
// SampleLanczos3 below keeps a fixed 3-texel support and therefore aliases when
// shrinking, while SampleChroma's plain bilinear tap has no prefilter at all.
//
// Like ScalePixelShaderSource, widen the Lanczos3 support by the source-texel
// footprint (radius/scale) and sum the discrete kernel over integer texels, then
// normalize by the weight sum for exact DC gain. Sampling through LinearSampler at
// exact texel centres is an exact per-texel fetch (no extra bilinear blur), while
// still going through SourceSampleLevel so Texture2DArray slice selection works.
float4 SampleLanczos3Downscale(FFF_SOURCE_TEXTURE sourceTexture,float2 baseUv,
        uint2 visibleDims,float2 footprint) {
    const uint2 texDimensions=SourceDimensions(sourceTexture);
    const float2 invTex=1.0/float2(texDimensions);
    const float2 widen=max(footprint,float2(1.0,1.0));
    const float2 support=3.0*widen;
    // Center expressed in texel-centre coordinates: integer k is texel k's centre.
    const float2 center=baseUv*float2(texDimensions)-0.5;
    const int2 lo=max(int2(ceil(center-support)),int2(floor(center-float2(16.0,16.0))));
    const int2 hi=min(int2(floor(center+support)),int2(ceil(center+float2(16.0,16.0))));
    const int2 maxIndex=int2(visibleDims)-1;
    float4 total=0.0;
    float weightTotal=0.0;
    [loop] for(int y=lo.y;y<=hi.y;++y) {
        const float wy=Lanczos3Weight((float(y)-center.y)/widen.y);
        [loop] for(int x=lo.x;x<=hi.x;++x) {
            const float weight=wy*Lanczos3Weight((float(x)-center.x)/widen.x);
            const int2 t=clamp(int2(x,y),int2(0,0),maxIndex);
            total+=SourceSampleLevel(sourceTexture,LinearSampler,
                (float2(t)+float2(0.5,0.5))*invTex)*weight;
            weightTotal+=weight;
        }
    }
    return total/max(weightTotal,0.0001);
}
float4 SampleVideo(FFF_SOURCE_TEXTURE sourceTexture,float2 uv) {
    // Integer texel loads (Lanczos3 / ImageMode) operate directly in texture
    // texel space, so pass the visible extent as the kernel extent and clamp.
    const uint2 textureDimensions=SourceDimensions(sourceTexture);
    const uint2 dimensions=VisibleExtentInTexels(textureDimensions);
    const uint width=dimensions.x,height=dimensions.y;
    if(abs(OutputWidth-float(width))<0.01&&abs(OutputHeight-float(height))<0.01)
        return SourceSampleLevel(sourceTexture,PointSampler,
            uv*VisibleToTextureUvScale(textureDimensions));
    // Still images enlarged: each source pixel becomes a square block of output
    // pixels, so the picture keeps its own pixel grid and reads as a crisp
    // magnification instead of a smeared interpolation. ImageMode.x carries the flag.
    // Sampling is done with an explicit texel index rather than a point sampler so
    // the block edges land exactly on the source texel centres at any zoom factor.
    if(ImageMode.x>0.5) {
        const int2 texel=int2(floor(uv*float2(dimensions)));
        return SourceLoad(sourceTexture,clamp(texel,int2(0,0),int2(dimensions)-1));
    }
    const float2 lumaFootprint=SourceLumaFootprint();
    if(max(lumaFootprint.x,lumaFootprint.y)>1.02)
        return SampleLanczos3Downscale(sourceTexture,
            uv*VisibleToTextureUvScale(textureDimensions),dimensions,lumaFootprint);
    return SampleLanczos3(sourceTexture,uv,dimensions);
}
// Chroma is already a subsampled plane. Running the luma Lanczos kernel over it
// at output resolution costs 36 loads per plane (72 for 4:2:0) and sharpens a
// signal that was filtered before encoding. Hardware bilinear is the correct
// reconstruction here -- except once the output shrinks the chroma grid itself
// (chroma footprint > 1), where a single bilinear tap aliases colour edges.
float4 SampleChroma(FFF_SOURCE_TEXTURE sourceTexture,float2 uv) {
    const uint2 texDimensions=SourceDimensions(sourceTexture);
    const uint2 lumaDimensions=SourceDimensions(Source);
    const float2 uvScale=VisibleToTextureUvScale(lumaDimensions);
    const float2 lumaSpan=float2(VisibleExtentInTexels(lumaDimensions));
    const float2 chromaToLuma=float2(texDimensions)/max(lumaSpan,float2(1.0,1.0));
    const float2 chromaFootprint=SourceLumaFootprint()*chromaToLuma;
    if(max(chromaFootprint.x,chromaFootprint.y)>1.05)
        return SampleLanczos3Downscale(sourceTexture,uv*uvScale,texDimensions,chromaFootprint);
    return SourceSampleLevel(sourceTexture,LinearSampler,uv*uvScale);
}
// Panorama chroma still needs the wrap sampler on U: using the clamped chroma
// sampler here would draw a seam where the equirectangular image wraps.
float4 SampleChromaPanorama(FFF_SOURCE_TEXTURE sourceTexture,float2 uv) {
    return SourceSampleLevel(sourceTexture,PanoramaSampler,
        uv*VisibleToTextureUvScale(SourceDimensions(Source)));
}
// Nearest code of one auxiliary plane at the base layer's sampling coordinate.
// Each plane has its own size (4:2:0 chroma is half resolution), so the texel is
// resolved against that plane's own dimensions rather than the source texture's.
int ElSample(Texture2D<uint> plane,float2 uv) {
    uint width,height;
    plane.GetDimensions(width,height);
    const int2 extent=int2(width,height);
    const int2 texel=clamp(int2(floor(uv*float2(extent))),int2(0,0),extent-1);
    return int(plane.Load(int3(texel,0)).r);
}
#ifdef FFF_EL_PACKED
// Code value of a normalised view of a hardware P010 surface. The surface keeps its
// 10 valid bits in the TOP of each 16-bit word, and R16_UNORM hands them over as
// v / 65535, so the word is recovered by the multiply and the code by the shift.
// Both steps are exact in float32 (integers below 2^24), which is what lets the
// integer composition below produce the same numbers as the planar path.
int ElSampleCode(float value) { return int(round(value*65535.0))>>6; }
#if defined(FFF_D3D12_SOURCE_ARRAY) && defined(FFF_EL_PACKED)
int ElSampleLuma(Texture2DArray<float> plane,float2 uv) {
    uint width,height,layers;
    plane.GetDimensions(width,height,layers);
    const int2 extent=int2(width,height);
    const int2 texel=clamp(int2(floor(uv*float2(extent))),int2(0,0),extent-1);
    return ElSampleCode(plane.Load(int4(texel,(int)Reserved,0)));
}
uint2 ElSampleChroma(Texture2DArray<float2> plane,float2 uv) {
    uint width,height,layers;
    plane.GetDimensions(width,height,layers);
    const int2 extent=int2(width,height);
    const int2 texel=clamp(int2(floor(uv*float2(extent))),int2(0,0),extent-1);
    const float2 interleaved=plane.Load(int4(texel,(int)Reserved,0));
    return uint2(ElSampleCode(interleaved.x),ElSampleCode(interleaved.y));
}
#else
int ElSampleLuma(Texture2D<float> plane,float2 uv) {
    uint width,height;
    plane.GetDimensions(width,height);
    const int2 extent=int2(width,height);
    const int2 texel=clamp(int2(floor(uv*float2(extent))),int2(0,0),extent-1);
    return ElSampleCode(plane.Load(int3(texel,0)));
}
uint2 ElSampleChroma(Texture2D<float2> plane,float2 uv) {
    uint width,height;
    plane.GetDimensions(width,height);
    const int2 extent=int2(width,height);
    const int2 texel=clamp(int2(floor(uv*float2(extent))),int2(0,0),extent-1);
    const float2 interleaved=plane.Load(int3(texel,0));
    return uint2(ElSampleCode(interleaved.x),ElSampleCode(interleaved.y));
}
#endif
#endif
// The enhancement layer's grid is independent from the BL grid.  The reference
// path treats a smaller EL as left-sited horizontally and centred vertically,
// then uses the nearest integer scale ratio.  Keep the mapping in normalized
// BL coordinates so the luma and chroma planes receive the same layer
// alignment before their own 4:2:0 lookup.
float2 AlignElLayerUv(float2 blUv) {
    uint width,height;
#if defined(FFF_D3D12_SOURCE_ARRAY) && defined(FFF_EL_PACKED)
    uint layers;
    ElLuma.GetDimensions(width,height,layers);
#elif defined(FFF_EL_PACKED)
    ElLuma.GetDimensions(width,height);
#else
    ElPlane0.GetDimensions(width,height);
#endif
    const float2 ratio=float2(width,height)/float2(max(SourceWidth,1.0),max(SourceHeight,1.0));
    const float2 scale=float2(
        ratio.x>=1.0?max(round(ratio.x),1.0):1.0/max(round(1.0/ratio.x),1.0),
        ratio.y>=1.0?max(round(ratio.y),1.0):1.0/max(round(1.0/ratio.y),1.0));
    const float2 layerSiting=float2(ratio.x<1.0?-0.5:0.0,0.0);
    return blUv*scale-layerSiting*scale;
}
// Decode the auxiliary layer's dead-zone residual. The module supplies raw
// code offsets and Q-normalized slope/threshold/inMax values. The residual is
// returned in the signal domain, transformed by yccToRgb, and added
// after the kind-3 table rather than to coded samples.
float3 SampleElResidual(float2 lumaUv,float2 chromaUv) {
    if(ElComposeHeader.x==0) return 0.0;
#ifdef FFF_EL_PACKED
    const uint2 packedChroma=ElSampleChroma(ElChroma,chromaUv);
    const int3 elCode=int3(ElSampleLuma(ElLuma,lumaUv),(int)packedChroma.x,(int)packedChroma.y);
#else
    const int3 elCode=int3(ElSample(ElPlane0,lumaUv),ElSample(ElPlane1,chromaUv),
        ElSample(ElPlane2,chromaUv));
#endif
    const float3 centered=float3(elCode)-ElNlqOffset.xyz;
    float3 residualRaw=sign(centered) *
        ((abs(centered)-0.5) * ElNlqSlope.xyz + ElNlqThreshold.xyz);
    residualRaw*=float3(ElNlqValid.xyz);
    const float3 residual=clamp(residualRaw,-ElNlqInMax.xyz,ElNlqInMax.xyz);
    return float3(
        dot(ElYccToRgb0.xyz,residual),
        dot(ElYccToRgb1.xyz,residual),
        dot(ElYccToRgb2.xyz,residual));
}
float3 ReadSource(float2 uv) {
    if(InputLayout==0||InputLayout==3){
        // Kind-3 domain 0: the table replaces the component->RGB conversion, so
        // for RGB sources its input axes are the coded R/G/B themselves.
        float3 rgb=SampleVideo(Source,uv).rgb;
        if(TransformEnabled!=0&&(TransformDomain==0||TransformDomain==2))
            return TransformLut.SampleLevel(LinearSampler,rgb,0).rgb;
        return rgb;
    }
    float2 chromaUv=uv+ChromaOffset;
    float y=SampleVideo(Source,uv).r*SampleScale;
    float2 chroma=InputLayout==1
        ?float2(SampleChroma(ChromaU,chromaUv).r,SampleChroma(ChromaV,chromaUv).r)*SampleScale
        :SampleChroma(ChromaU,chromaUv).rg*SampleScale;
    // Kind-3 domain 0: the table replaces the YUV->RGB matrix below, and its
    // input axes are the three CODED components (Y, Cb, Cr) in [0,1] -- the
    // published payload contract (FFF.Player.Api.h: "Input axes span the coded
    // [0,1] domain"). It is sampled BEFORE the range expansion on purpose: the
    // expansion is calibrated for the matrix and drives chroma to
    // [-0.57, 0.57], which a clamped sampler cannot represent (every negative
    // chroma would land on the edge texel, i.e. lose half the colour plane). A
    // producer bakes against the coded domain and applies whatever levels its
    // own source needs. The table's output is coded RGB.
    if(TransformEnabled!=0&&(TransformDomain==0||TransformDomain==2))
        return TransformLut.SampleLevel(LinearSampler,float3(y,chroma),0).rgb;
    y=(y-YOffset)*YScale;
    chroma=(chroma-COffset)*CScale;
    return DecodeYuv(y,chroma);
}
float3 ReadSourceLinear(float2 uv) {
    uv*=VisibleToTextureUvScale(SourceDimensions(Source));
    if(InputLayout==0||InputLayout==3){
        float3 rgb=SourceSampleLevel(Source,LinearSampler,uv).rgb;
        if(TransformEnabled!=0&&(TransformDomain==0||TransformDomain==2))
            return TransformLut.SampleLevel(LinearSampler,rgb,0).rgb;
        return rgb;
    }
    float2 chromaUv=uv+ChromaOffset;
    float y=SourceSampleLevel(Source,LinearSampler,uv).r*SampleScale;
    float2 chroma=InputLayout==1
        ?float2(SourceSampleLevel(ChromaU,LinearSampler,chromaUv).r,
                SourceSampleLevel(ChromaV,LinearSampler,chromaUv).r)*SampleScale
        :SourceSampleLevel(ChromaU,LinearSampler,chromaUv).rg*SampleScale;
    if(TransformEnabled!=0&&(TransformDomain==0||TransformDomain==2))
        return TransformLut.SampleLevel(LinearSampler,float3(y,chroma),0).rgb;
    y=(y-YOffset)*YScale;
    chroma=(chroma-COffset)*CScale;
    return DecodeYuv(y,chroma);
}
float2 CoverFillUv(float2 uv) {
    float sourceAspect=SourceWidth/max(SourceHeight,1.0);
    float outputAspect=OutputWidth/max(OutputHeight,1.0);
    if(sourceAspect>outputAspect)
        uv.x=(uv.x-0.5)*(outputAspect/sourceAspect)+0.5;
    else
        uv.y=(uv.y-0.5)*(sourceAspect/outputAspect)+0.5;
    return uv;
}
float3 ReadCoverBackdrop(float2 uv) {
    return ReadSourceLinear(CoverFillUv(uv));
}
float3 ReadSourcePanorama(float2 uv) {
    if(InputLayout==0||InputLayout==3){
        float3 rgb=SamplePanorama(Source,uv).rgb;
        if(TransformEnabled!=0&&(TransformDomain==0||TransformDomain==2))
            return TransformLut.SampleLevel(LinearSampler,rgb,0).rgb;
        return rgb;
    }
    float2 chromaUv=uv+ChromaOffset;
    float y=SamplePanorama(Source,uv).r*SampleScale;
    float2 chroma=InputLayout==1
        ?float2(SampleChromaPanorama(ChromaU,chromaUv).r,
                SampleChromaPanorama(ChromaV,chromaUv).r)*SampleScale
        :SampleChromaPanorama(ChromaU,chromaUv).rg*SampleScale;
    if(TransformEnabled!=0&&(TransformDomain==0||TransformDomain==2))
        return TransformLut.SampleLevel(LinearSampler,float3(y,chroma),0).rgb;
    y=(y-YOffset)*YScale;
    chroma=(chroma-COffset)*CScale;
    return DecodeYuv(y,chroma);
}
float2 EquirectangularUv(float2 uv) {
    const float radiansPerDegree=0.0174532925199433;
    const float tangent=tan(ViewFovY*radiansPerDegree*0.5);
    float3 direction=normalize(float3(
        (uv.x*2.0-1.0)*tangent*ViewAspect,
        (1.0-uv.y*2.0)*tangent,
        1.0));
    const float pitch=ViewPitch*radiansPerDegree;
    const float pitchCos=cos(pitch),pitchSin=sin(pitch);
    direction=float3(direction.x,
        direction.y*pitchCos+direction.z*pitchSin,
        -direction.y*pitchSin+direction.z*pitchCos);
    const float yaw=ViewYaw*radiansPerDegree;
    const float yawCos=cos(yaw),yawSin=sin(yaw);
    direction=float3(direction.x*yawCos+direction.z*yawSin,
        direction.y,-direction.x*yawSin+direction.z*yawCos);
    const float longitude=atan2(direction.x,direction.z);
    const float latitude=asin(clamp(direction.y,-1.0,1.0));
    return float2(frac(longitude/6.283185307179586+0.5),
        saturate(0.5-latitude/3.141592653589793));
}
float4 main(float4 position:SV_Position,float2 uv:TEXCOORD0):SV_Target {
    // ViewRotation is quarter turns clockwise (0..3), applied by rotating the
    // sampling coordinate. Rotating the lookup rather than the quad keeps the
    // destination rect and the chroma layout untouched: every downstream stage
    // (chroma offsets, 360 projection, tone mapping) still sees a normal 0..1 uv.
    // The rotated value goes in a local: an HLSL pixel-shader input parameter
    // cannot be written (inout would turn TEXCOORD0 into an output semantic).
    float2 sampleUv=uv;
    if(ViewRotation>0.5){
        if(ViewRotation<1.5)      sampleUv=float2(1.0-uv.y,uv.x);      // 90 cw
        else if(ViewRotation<2.5) sampleUv=float2(1.0-uv.x,1.0-uv.y);  // 180
        else                      sampleUv=float2(uv.y,1.0-uv.x);      // 270 cw
    }
    float3 rgb=Reserved==1?ReadCoverBackdrop(sampleUv):
        (Projection360!=0?ReadSourcePanorama(EquirectangularUv(sampleUv)):ReadSource(sampleUv));
    // Version-2 auxiliary composition is defined in the signal domain.
    // ReadSource* has already sampled the kind-3 base-layer table, so add the
    // matrix-transformed residual here, before the source transfer decode. The
    // same UV selection is used for the base image: cover and panorama paths
    // must pair the EL with the pixels they actually sampled.
    if(TransformEnabled!=0&&TransformDomain==0&&ElComposeHeader.x!=0&&
       (InputLayout==1||InputLayout==2)){
        const float2 blLumaUv=Reserved==1?CoverFillUv(sampleUv):
            (Projection360!=0?EquirectangularUv(sampleUv):sampleUv);
        rgb+=SampleElResidual(AlignElLayerUv(blLumaUv),
            AlignElLayerUv(blLumaUv+ChromaOffset));
    }
    // Kind-3 domain 1: the table runs on the coded RGB the kernel's own
    // conversion just produced -- input and output both coded RGB.
    if(TransformEnabled!=0&&TransformDomain==1)
        rgb=TransformLut.SampleLevel(LinearSampler,rgb,0).rgb;
    // Kind-version 2 / domain 2 carries a complete display-referred BT.709
    // SDR result. Do not reinterpret it using the source PQ/HLG transfer or
    // primaries. SDR output is already encoded; HDR output decodes BT.709 at
    // the table's fixed 100-nit reference.
    if(TransformEnabled!=0&&TransformDomain==2){
        if(ColorMode==0||ColorMode==1)return float4(rgb,1);
        float3 rec709Nits=ToLinear709(rgb)*DynamicTargetPeak;
        if(ColorMode==2)return float4(rec709Nits/80.0,1);
        if(ColorMode==3)return float4(NitsToPq(max(To2020(rec709Nits),0.0)),1);
    }
    if(ColorMode==1)return float4(rgb,1);
    if(ColorMode==0 && Transfer!=1 && Transfer!=2){
        // Preserve the established ordinary Rec.709 passthrough. Alternate
        // transfer/gamut sources decode to linear light, convert primaries, and
        // re-encode with their own transfer: BT.709-tagged SDR (including
        // wide-gamut BT.2020 SDR) ends on the video OETF, not sRGB, so a
        // neutral grey stays identical to an ordinary Rec.709 stream. Other
        // alternate transfer curves keep the established sRGB surface encode.
        if(Transfer==0 && Gamut==0)return float4(rgb,1);
        float3 linearRgb=Transfer==3?rgb*(80.0/SdrPeak):DecodeSdr(rgb);
        if(TransformEnabled!=0)
            linearRgb=mul(float3x3(
                TransformMatrix0.x,TransformMatrix0.y,TransformMatrix0.z,
                TransformMatrix1.x,TransformMatrix1.y,TransformMatrix1.z,
                TransformMatrix2.x,TransformMatrix2.y,TransformMatrix2.z),linearRgb);
        const float3 rec709=SourceTo709(linearRgb);
        if(Transfer==0)
            return float4(Kr==-1.0?float3(ClEncode(saturate(rec709.r)),ClEncode(saturate(rec709.g)),ClEncode(saturate(rec709.b))):
                float3(Bt709EncodeOne(rec709.r),Bt709EncodeOne(rec709.g),Bt709EncodeOne(rec709.b)),1);
        return float4(ToSrgb(rec709),1);
    }
    // Plain SDR decodes to the configured paper white (EffectivePaperWhiteNits():
    // Windows SDRWhiteLevel, fallback 80 nits) -- never the display target peak.
    // The display-target peak belongs only to the HDR tone-mapping arms below.
    float3 nits=Transfer==1?PqToNits(rgb):(Transfer==2?HlgToNits(rgb):(Transfer==3?rgb*80.0:DecodeSdr(rgb)*PaperWhite));
    // Kind-3 output matrix: applied to the linear-light signal after transfer
    // decoding and before any gamut conversion, on both the scRGB and the
    // tone-mapped SDR paths below.
    if(TransformEnabled!=0) {
        nits=mul(float3x3(
            TransformMatrix0.x,TransformMatrix0.y,TransformMatrix0.z,
            TransformMatrix1.x,TransformMatrix1.y,TransformMatrix1.z,
            TransformMatrix2.x,TransformMatrix2.y,TransformMatrix2.z),nits);
    }
    // Dynamic path (CPU gate: DynamicEnabled != 0 only for PQ input, or HLG
    // input when the frame carries HDR Vivid metadata, and ShaderColorMode != 1,
    // covering SDR, MapToHdr scRGB and HDR10 PQ):
    //   Stage 1 (Annex B): per-window B.3/B.4/B.5 renderings combined per pixel
    //     by B.6.4 into linear BT.2020 nits on the targeted display.
    //   Stage 2 (B.4.1 display adaptation, left to the playback device): map
    //     from nominal targeted peak T to presentation peak D on maxRGB with
    //     BT.2390 PQ (identity whenever D >= T, since the window curve output
    //     peaks TP_w never exceed T).
    if(DynamicEnabled!=0) {
        float3 nits2020=Gamut!=1?To2020(SourceTo709(nits)):nits;
        if(DynamicLocalInfo.w>1.5) {
            // CUVA/T-UWA 005.1 HDR Vivid already renders for the actual
            // display target peak, so no stage-2 BT.2390 pass is applied.
            const float3 mappedVivid=MapHdrVivid(nits2020);
            if(ColorMode==2)return float4(To709(mappedVivid)/80.0,1);
            if(ColorMode==3)return float4(NitsToPq(max(mappedVivid,0.0)),1);
            return float4(ToSrgb(To709(mappedVivid)/max(SdrPeak,1.0)),1);
        }
        if(DynamicLocalInfo.w>0.5) {
            // ST 2094-50 already renders for the target display headroom
            // (6.2 / A.3-A.4), so no second stage-2 BT.2390 pass is applied.
            const float3 mappedApp5=MapSmpte2094App5(nits2020);
            if(ColorMode==2)return float4(To709(mappedApp5)/80.0,1);
            if(ColorMode==3)return float4(NitsToPq(max(mappedApp5,0.0)),1);
            return float4(ToSrgb(To709(mappedApp5)/max(SdrPeak,1.0)),1);
        }
        const float tNominal=max(WindowInputScale.w,1.0);
        const float dPeak=max(WindowTargetPeak.w,1.0);
        float3 targetNits=max(float3(0.0,0.0,0.0),MapHdr10PlusAnnexB(sampleUv,nits2020/10000.0));
        const float maxTarget=max(targetNits.r,max(targetNits.g,targetNits.b));
        float3 mappedNits2020=float3(0.0,0.0,0.0);
        if(maxTarget>0.00001) {
            const float pqIn=NitsToPq(float3(maxTarget,maxTarget,maxTarget)).x;
            const float pqOut=Bt2390HdrToSdrPq(pqIn,tNominal,dPeak);
            const float mappedMax=PqToNits(float3(pqOut,pqOut,pqOut)).x;
            mappedNits2020=targetNits*(mappedMax/maxTarget);
        }
        // scRGB swap-chain contract: linear Rec.709, 1.0 = 80 nits.
        if(ColorMode==2)return float4(To709(mappedNits2020)/80.0,1);
        // HDR10 PQ swap-chain contract: absolute PQ-encoded BT.2020.
        if(ColorMode==3)return float4(NitsToPq(max(mappedNits2020,0.0)),1);
        // SDR contract: sRGB-encoded Rec.709 anchored to SdrPeak, same as the
        // static tone-mapping tail below.
        return float4(ToSrgb(To709(mappedNits2020)/max(SdrPeak,1.0)),1);
    }
    if(ColorMode==2){
        // scRGB swap-chain contract: linear Rec.709 primaries, 1.0 = 80 nits.
        // Tone mapping is delegated to the display via the HDR metadata.
        // Gamut 2 (P3) uses its own matrix; both are pure linear maps whose
        // negative components FP16 carries as-is.
        float3 rec709Nits=SourceTo709(nits);
        return float4(rec709Nits/80.0,1);
    }
    if(Gamut!=1)nits=To2020(SourceTo709(nits));
    if(ColorMode==3){
        // Static HDR10 swap-chain contract: absolute PQ-encoded BT.2020. Unlike
        // the scRGB arm this does not divide by the 80-nit reference; the
        // display's HDR10 metadata carries the mastering/content peaks.
        return float4(NitsToPq(max(nits,0.0)),1);
    }
    float3 sdr=ToSrgb(To709(ToneHdrToSdr(nits,HdrPeak,SdrPeak))/SdrPeak);
    return float4(sdr,1);
})";

constexpr const char* ScalePixelShaderSource = R"(
cbuffer ScaleSettings : register(b0) {
    float2 SourceSize;
    float2 DestinationSize;
    uint Axis;
    uint Filter;
    // Padding.x carries the selected decoder array slice as a raw uint when
    // FFF_SCALE_SOURCE_ARRAY is defined; the 2D variant leaves it zero.
    float2 Padding;
};
#ifdef FFF_SCALE_SOURCE_ARRAY
Texture2DArray<float4> ScaleSource : register(t0);
#else
Texture2D<float4> ScaleSource : register(t0);
#endif
float Sinc(float value) {
    value=abs(value);
    if(value<0.00001)return 1.0;
    const float angle=3.14159265359*value;
    return sin(angle)/angle;
}
float ScaleWeight(float value) {
    value=abs(value);
    if(Filter==0)
        return value>=1.0?0.0:((2.0*value-3.0)*value*value+1.0);
    if(Filter==2)
        return value<0.5?1.0:0.0;
    return value>=3.0?0.0:Sinc(value)*Sinc(value/3.0);
}
float4 main(float4 position:SV_Position,float2 uv:TEXCOORD0):SV_Target {
    const int2 outputPixel=int2(position.xy);
    const float sourceExtent=Axis==0?SourceSize.x:SourceSize.y;
    const float destinationExtent=Axis==0?DestinationSize.x:DestinationSize.y;
    const float scale=min(destinationExtent/sourceExtent,1.0);
    const float radius=Filter==2?0.5:(Filter==0?1.0:3.0);
    const float support=radius/max(scale,0.000001);
    const float sourcePosition=((Axis==0?float(outputPixel.x):float(outputPixel.y))+0.5)
        *sourceExtent/destinationExtent-0.5;
    const int first=int(ceil(sourcePosition-support));
    const int last=int(floor(sourcePosition+support));
    const int2 maximum=int2(SourceSize)-1;
    float4 total=0.0;
    float weightTotal=0.0;
    [loop] for(int sampleIndex=first;sampleIndex<=last;++sampleIndex) {
        const float weight=ScaleWeight((float(sampleIndex)-sourcePosition)*scale);
        int2 coordinate=outputPixel;
        if(Axis==0)coordinate.x=sampleIndex;else coordinate.y=sampleIndex;
        #ifdef FFF_SCALE_SOURCE_ARRAY
        total+=ScaleSource.Load(int4(clamp(coordinate,int2(0,0),maximum),
            (uint)asuint(Padding.x),0))*weight;
#else
        total+=ScaleSource.Load(int3(clamp(coordinate,int2(0,0),maximum),0))*weight;
#endif
        weightTotal+=weight;
    }
    return total/max(abs(weightTotal),0.000001);
}
)";

constexpr const char* CoverBackdropPixelShaderSource = R"(
cbuffer Settings : register(b0) {
    uint ColorMode; uint Transfer; uint Source2020; uint TintArgb;
    float SdrPeak; float HdrPeak; float PaperWhite; float TargetPeak;
    float SourceWidth; float SourceHeight; float OutputWidth; float OutputHeight;
};
Texture2D<float4> Backdrop : register(t0);
SamplerState LinearSampler : register(s0);
float LinearOne(float v) { v=saturate(v); return v<0.081 ? v/4.5 : pow((v+0.099)/1.099,1.0/0.45); }
float3 ToLinear709(float3 v) { return float3(LinearOne(v.r),LinearOne(v.g),LinearOne(v.b)); }
float3 To2020(float3 c) {
    return float3(0.6274*c.r+0.3293*c.g+0.0433*c.b,
                  0.0691*c.r+0.9195*c.g+0.0114*c.b,
                  0.0164*c.r+0.0880*c.g+0.8956*c.b);
}
float3 NitsToPq(float3 v) {
    const float m1=2610.0/16384.0, m2=2523.0/32.0, c1=3424.0/4096.0, c2=2413.0/128.0, c3=2392.0/128.0;
    v=pow(saturate(v/10000.0),m1); return pow((c1+c2*v)/(1.0+c3*v),m2);
}
float2 CoverFillUv(float2 uv) {
    const float sourceAspect=SourceWidth/max(SourceHeight,1.0);
    const float outputAspect=OutputWidth/max(OutputHeight,1.0);
    if(sourceAspect>outputAspect)
        uv.x=(uv.x-0.5)*(outputAspect/sourceAspect)+0.5;
    else
        uv.y=(uv.y-0.5)*(sourceAspect/outputAspect)+0.5;
    return uv;
}
float4 main(float4 position:SV_Position,float2 uv:TEXCOORD0):SV_Target {
    float4 color=Backdrop.Sample(LinearSampler,CoverFillUv(uv));
    float4 tint=float4(float3((TintArgb>>16)&255u,(TintArgb>>8)&255u,TintArgb&255u),
                       float((TintArgb>>24)&255u))/255.0;
    if(ColorMode==2){
        // The FP16 backdrop is already scRGB (linear 709, 1.0 = 80 nits).
        // Convert only the sRGB tint before blending.
        float3 tintScRgb=ToLinear709(tint.rgb)*(PaperWhite/80.0);
        float3 result=lerp(color.rgb,tintScRgb,tint.a);
        return float4(result,color.a);
    }
    if(ColorMode==3){
        // HDR10 target: the FP16 backdrop is scRGB 80-nit units; the tint is
        // sRGB. Encode the blend in absolute PQ/BT.2020.
        float3 backdropNits=To2020(max(color.rgb,0.0)*80.0);
        float3 tintNits=To2020(ToLinear709(tint.rgb)*PaperWhite);
        return float4(NitsToPq(lerp(backdropNits,tintNits,tint.a)),color.a);
    }
    return float4(lerp(color.rgb,tint.rgb,tint.a),color.a);
})";

constexpr const char* TimedTextPixelShaderSource = R"(
cbuffer Settings : register(b0) {
    uint ColorMode; uint Transfer; uint Source2020; uint OverlayFlags;
    float SdrPeak; float HdrPeak; float PaperWhite; float TargetPeak;
};
Texture2D<float4> Overlay : register(t0);
SamplerState LinearSampler : register(s0);
float LinearOne(float v) { v=saturate(v); return v<0.081 ? v/4.5 : pow((v+0.099)/1.099,1.0/0.45); }
float3 ToLinear709(float3 v) { return float3(LinearOne(v.r),LinearOne(v.g),LinearOne(v.b)); }
float3 To2020(float3 c) {
    return float3(0.6274*c.r+0.3293*c.g+0.0433*c.b,
                  0.0691*c.r+0.9195*c.g+0.0114*c.b,
                  0.0164*c.r+0.0880*c.g+0.8956*c.b);
}
float3 NitsToPq(float3 v) {
    const float m1=2610.0/16384.0, m2=2523.0/32.0, c1=3424.0/4096.0, c2=2413.0/128.0, c3=2392.0/128.0;
    v=pow(saturate(v/10000.0),m1); return pow((c1+c2*v)/(1.0+c3*v),m2);
}
float4 main(float4 position:SV_Position,float2 uv:TEXCOORD0):SV_Target {
    float4 value=Overlay.Sample(LinearSampler,uv);
    if(value.a<=0.000001)return 0;
    float3 straight=value.rgb/value.a;
    if(ColorMode==2){
        float overlayPeak=(OverlayFlags&1u)!=0?TargetPeak:PaperWhite;
        // Bit 1 denotes an FP16 linear overlay surface.  When it is clear the
        // legacy premultiplied B8G8R8A8_UNORM surface needs an explicit
        // transfer decode; HDR FP16 layers are already linearized by D2D.
        if((OverlayFlags&2u)!=0)
            straight*=overlayPeak/80.0;
        else
            straight=ToLinear709(straight)*(overlayPeak/80.0);
    } else if(ColorMode==3){
        float overlayPeak=(OverlayFlags&1u)!=0?TargetPeak:PaperWhite;
        float3 nits=(OverlayFlags&2u)!=0
            ? straight*overlayPeak
            : ToLinear709(straight)*overlayPeak;
        float3 pq=NitsToPq(To2020(max(nits,0.0)));
        return float4(pq*value.a,value.a);
    }
    return float4(straight*value.a,value.a);
})";

constexpr const char* TimedTextSpriteVertexShaderSource = R"(
struct InstanceData { float4 destination; float4 uv; };
StructuredBuffer<InstanceData> Instances : register(t1);
struct Output {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation float4 bounds : TEXCOORD1;
};
Output main(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID) {
    static const float2 corners[6] = {
        float2(0,0), float2(1,0), float2(0,1),
        float2(0,1), float2(1,0), float2(1,1)
    };
    InstanceData instance = Instances[instanceId];
    float2 corner = corners[vertexId];
    Output output;
    output.position = float4(lerp(instance.destination.xy, instance.destination.zw, corner), 0, 1);
    output.uv = lerp(instance.uv.xy, instance.uv.zw, corner);
    output.bounds = instance.uv;
    return output;
})";

constexpr const char* TimedTextSpritePixelShaderSource = R"(
Texture2D<float4> Atlas : register(t0);
SamplerState LinearSampler : register(s0);
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0,
    nointerpolation float4 bounds : TEXCOORD1) : SV_Target {
    uint width, height;
    Atlas.GetDimensions(width, height);
    float2 halfTexel = 0.5 / float2(width, height);
    return Atlas.Sample(LinearSampler, clamp(uv, bounds.xy + halfTexel, bounds.zw - halfTexel));
})";

constexpr std::uint32_t InitialTimedTextAtlasSize = 1024;
constexpr std::uint32_t CoverBackdropEffect = 1;
// Start at 4 MiB and grow only when the visible text set cannot fit. The
// 4096 ceiling preserves the existing 100-item danmaku cache contract without
// making the 64 MiB allocation resident during ordinary subtitle playback.
constexpr std::uint32_t MaximumTimedTextAtlasSize = 4096;
constexpr std::uint32_t MaximumTimedTextSprites = 512;
// Danmaku-only sprite quota. The shared table used to have no eviction path at
// all: danmaku strings churned the table full, and the only remaining policy
// was a full atlas clear that destroyed every slot's sprites and re-rasterised
// from scratch a few frames later. Bounded LRU eviction keeps the dead strings
// recycling their rects instead. Non-danmaku entries never take part: a
// subtitle glyph set is small and precious.
constexpr std::uint32_t MaximumDanmakuSprites = 256;
// Bound on the free-rect list so the first-fit scan stays cheap. Small
// fragments are dropped when the list is full; the shelf cursor is the
// ultimate fallback and a full clear is the terminal fallback after that.
constexpr std::size_t MaximumTimedTextAtlasFreeRects = 128;
constexpr std::size_t MaximumTimedTextBrushes = 256;
constexpr float TimedTextSoftShadowExtentFactor = 3.0f;
constexpr std::size_t VideoConversionBufferSlackBytes = 32 * 1024 * 1024;
constexpr auto HdrSupportProbeCacheDuration = std::chrono::milliseconds(750);
// How long a *swap chain* that refused scRGB stays refused, even though the display
// capability probe says yes. Must be much longer than the probe cache: the two answer
// different questions, and re-asking a chain that already answered "no" costs a full
// chain re-creation each time (see OutputSupportsHdr).
constexpr auto ScRgbChainRejectionBackoff = std::chrono::seconds(10);

// Every staging buffer here is resized on the presentation path, inside Render(), which
// is noexcept: a std::bad_alloc escaping resize() is a std::terminate -- an 8K frame
// turning into a process exit instead of an error return. Report it instead of throwing,
// and keep the "shrink only when it really pays" policy the byte buffer always had.
// The slack comparison is expressed in elements so one constant serves both buffers.
template <class Element>
bool ResizeStagingBuffer(std::vector<Element>& buffer,
    const std::size_t requiredElements) noexcept {
    constexpr std::size_t slackElements = VideoConversionBufferSlackBytes / sizeof(Element) > 0 ?
        VideoConversionBufferSlackBytes / sizeof(Element) : 1;
    try {
        const auto capacity = buffer.capacity();
        if (requiredElements < capacity / 2 && capacity - requiredElements > slackElements) {
            std::vector<Element> replacement(requiredElements);
            buffer.swap(replacement);
            return true;
        }
        buffer.resize(requiredElements);
        return true;
    } catch (...) {
        return false;
    }
}

bool ResizeVideoConversionBuffer(std::vector<std::uint8_t>& buffer,
    const std::size_t requiredBytes) noexcept {
    return ResizeStagingBuffer(buffer, requiredBytes);
}

struct ScaleShaderSettings {
    float sourceWidth, sourceHeight, destinationWidth, destinationHeight;
    std::uint32_t axis, filter;
    float padding1, padding2;
};
static_assert(sizeof(ScaleShaderSettings) == 32);

// True when any HDR10 metadata field moved enough to be worth re-submitting.
//
// The luminance fields are the ones ST 2094 varies per scene. A threshold of
// ~2% keeps genuinely different scenes apart while ignoring the last-bit
// wigggle of a statically graded stream, so DWM is not asked to re-tone-map on
// every frame.
bool HdrMetadataChanged(const DXGI_HDR_METADATA_HDR10& previous,
    const DXGI_HDR_METADATA_HDR10& next) noexcept {
    const auto moved = [](const std::uint32_t a, const std::uint32_t b) noexcept {
        const auto high = std::max(a, b);
        if (high == 0) return false;
        const auto low = std::min(a, b);
        return (high - low) * 100u > high * 2u;
    };
    if (moved(previous.MaxContentLightLevel, next.MaxContentLightLevel)) return true;
    if (moved(previous.MaxFrameAverageLightLevel, next.MaxFrameAverageLightLevel)) return true;
    if (moved(previous.MaxMasteringLuminance, next.MaxMasteringLuminance)) return true;
    if (previous.MinMasteringLuminance != next.MinMasteringLuminance) return true;
    for (int index = 0; index < 2; ++index) {
        if (previous.RedPrimary[index] != next.RedPrimary[index] ||
            previous.GreenPrimary[index] != next.GreenPrimary[index] ||
            previous.BluePrimary[index] != next.BluePrimary[index] ||
            previous.WhitePoint[index] != next.WhitePoint[index])
            return true;
    }
    return false;
}

struct VideoDestination {
    // Zoom/pan may place the origin outside the back buffer. Keep it signed.
    std::int32_t x, y;
    std::uint32_t width, height;
};

constexpr VideoDestination CalculateVideoDestination(const std::uint32_t sourceWidth,
    const std::uint32_t sourceHeight, const std::uint32_t outputWidth,
    const std::uint32_t outputHeight, const bool limitToNativeSize = false) noexcept {
    if (sourceWidth == 0 || sourceHeight == 0 || outputWidth == 0 || outputHeight == 0)
        return {0, 0, 1, 1};
    if (limitToNativeSize && sourceWidth <= outputWidth && sourceHeight <= outputHeight)
        return {static_cast<std::int32_t>((outputWidth - sourceWidth) / 2),
            static_cast<std::int32_t>((outputHeight - sourceHeight) / 2),
            sourceWidth, sourceHeight};
    std::uint32_t width = outputWidth;
    std::uint32_t height = outputHeight;
    if (static_cast<std::uint64_t>(outputWidth) * sourceHeight <=
        static_cast<std::uint64_t>(outputHeight) * sourceWidth) {
        height = std::max(1u, static_cast<std::uint32_t>((
            static_cast<std::uint64_t>(outputWidth) * sourceHeight + sourceWidth / 2) / sourceWidth));
    } else {
        width = std::max(1u, static_cast<std::uint32_t>((
            static_cast<std::uint64_t>(outputHeight) * sourceWidth + sourceHeight / 2) / sourceHeight));
    }
    width = std::min(width, outputWidth);
    height = std::min(height, outputHeight);
    return {static_cast<std::int32_t>((outputWidth - width) / 2),
        static_cast<std::int32_t>((outputHeight - height) / 2), width, height};
}

constexpr VideoDestination CalculateLyricsCoverDestination(const std::uint32_t sourceWidth,
    const std::uint32_t sourceHeight, const std::uint32_t outputWidth,
    const std::uint32_t outputHeight, const float coverWidthPercentage,
    const float lyricsWidthPercentage, const float leftPaddingPercentage,
    const float rightPaddingPercentage,
    const float verticalPaddingPercentage) noexcept {
    const auto totalWidthPercentage = std::max(0.0001f,
        coverWidthPercentage + lyricsWidthPercentage);
    const auto regionWidth = std::max(1u, static_cast<std::uint32_t>(
        outputWidth * coverWidthPercentage / totalWidthPercentage + 0.5f));
    const auto leftPadding = std::min(regionWidth / 2,
        static_cast<std::uint32_t>(
            regionWidth * leftPaddingPercentage / 100.0f + 0.5f));
    const auto rightPadding = std::min(regionWidth / 2,
        static_cast<std::uint32_t>(
            regionWidth * rightPaddingPercentage / 100.0f + 0.5f));
    const auto verticalPadding = std::min(outputHeight / 2,
        static_cast<std::uint32_t>(
            outputHeight * verticalPaddingPercentage / 100.0f + 0.5f));
    const auto innerWidth = std::max(1u, regionWidth - leftPadding - rightPadding);
    const auto innerHeight = std::max(1u, outputHeight - verticalPadding * 2);
    const auto inner = CalculateVideoDestination(sourceWidth, sourceHeight,
        innerWidth, innerHeight, true);
    return {static_cast<std::int32_t>(regionWidth - rightPadding - inner.width),
        static_cast<std::int32_t>(verticalPadding) + inner.y,
        inner.width, inner.height};
}

struct CoverBackdropCacheSize {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// The backdrop is blurred once at a content-defined resolution.  Keeping a
// bounded source-relative size avoids making the blur depend on the current
// swap-chain or lyrics region, while preventing unusually large cover frames
// from allocating unbounded FP16 surfaces.
constexpr std::uint32_t MaximumCoverBackdropDimension = 2048;

constexpr CoverBackdropCacheSize CalculateCoverBackdropCacheSize(
    const std::uint32_t sourceWidth, const std::uint32_t sourceHeight,
    const std::uint32_t downsampleFactor) noexcept {
    if (sourceWidth == 0 || sourceHeight == 0) return {};
    const auto factor = std::max(1u, downsampleFactor);
    auto width = std::max(1u, static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(sourceWidth) + factor - 1) / factor));
    auto height = std::max(1u, static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(sourceHeight) + factor - 1) / factor));
    if (width <= MaximumCoverBackdropDimension && height <= MaximumCoverBackdropDimension)
        return {width, height};

    if (width >= height) {
        height = std::max(1u, static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(height) * MaximumCoverBackdropDimension +
                width / 2) / width));
        width = MaximumCoverBackdropDimension;
    } else {
        width = std::max(1u, static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(width) * MaximumCoverBackdropDimension +
                height / 2) / height));
        height = MaximumCoverBackdropDimension;
    }
    return {width, height};
}

static_assert(CalculateCoverBackdropCacheSize(1000, 1000, 4).width == 250 &&
    CalculateCoverBackdropCacheSize(1000, 1000, 4).height == 250);
static_assert(CalculateCoverBackdropCacheSize(8192, 4096, 1).width == 2048 &&
    CalculateCoverBackdropCacheSize(8192, 4096, 1).height == 1024);

static_assert(CalculateVideoDestination(1920, 1080, 1280, 1024).width == 1280 &&
    CalculateVideoDestination(1920, 1080, 1280, 1024).height == 720 &&
    CalculateVideoDestination(1920, 1080, 1280, 1024).y == 152);
static_assert(CalculateVideoDestination(1080, 1920, 1920, 1080).width == 608 &&
    CalculateVideoDestination(1080, 1920, 1920, 1080).x == 656);
static_assert(CalculateVideoDestination(640, 360, 1920, 1080, true).width == 640 &&
    CalculateVideoDestination(640, 360, 1920, 1080, true).height == 360 &&
    CalculateVideoDestination(640, 360, 1920, 1080, true).x == 640 &&
    CalculateVideoDestination(640, 360, 1920, 1080, true).y == 360);
static_assert(CalculateVideoDestination(2560, 1440, 1920, 1080, true).width == 1920 &&
    CalculateVideoDestination(2560, 1440, 1920, 1080, true).height == 1080);
static_assert(CalculateLyricsCoverDestination(512, 512, 800, 400,
    50.0f, 50.0f, 7.5f, 0.0f, 7.5f).x == 60 &&
    CalculateLyricsCoverDestination(512, 512, 800, 400,
    50.0f, 50.0f, 7.5f, 0.0f, 7.5f).width == 340);

// Filter identifiers understood by ScalePixelShader's ScaleWeight().
enum class ScaleKernel : std::uint32_t {
    Cubic = 0,      // Catmull-Rom cubic, radius 1 -- sharp, cheapest
    Lanczos3 = 1,   // radius 3 -- sharpest reconstruction, best anti-aliasing
    Block = 2,      // radius 0.5 -- enlarges by pixel blocks
};

constexpr std::uint32_t ToShaderFilter(const ScaleKernel kernel) noexcept {
    return static_cast<std::uint32_t>(kernel);
}
// Every snapshot timing field counts 100 ns units; this keeps the new split
// counters from repeating the duration_cast boilerplate at each site.
inline std::uint64_t To100ns(const std::chrono::steady_clock::duration& d) noexcept {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
    return static_cast<std::uint64_t>(ns > 0 ? ns / 100 : 0);
}

// ── 上传拷贝策略实验（默认不改变任何行为） ────────────────────────────────────
// 实机测量显示 8K 的上传几乎全是拷贝（Map 等待只占 0.1%），而拷贝带宽只有约
// 5 GB/s —— 远低于 4K 时同样的代码跑出的 13.6 GB/s。首要嫌疑是 Map 出来的是
// write-combining 内存，普通 store 到 WC 会退化成读-改-写。下面三种实现用来把
// 这个判断从猜测变成数据。
enum class UploadCopyMode { Row, Bulk, Streaming, UpdateSubresource };

inline UploadCopyMode ResolveUploadCopyMode() noexcept {
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, "FFF3FP_UPLOAD_COPY_MODE") != 0 || buffer == nullptr)
        return UploadCopyMode::Row;
    const std::string value(buffer);
    free(buffer);
    if (value == "bulk") return UploadCopyMode::Bulk;
    if (value == "stream") return UploadCopyMode::Streaming;
    if (value == "us") return UploadCopyMode::UpdateSubresource;
    return UploadCopyMode::Row;
}

// 每帧读环境变量没有必要，解析一次就缓存（static 局部量初始化本身是线程安全的）。
inline UploadCopyMode ResolveUploadCopyModeCached() noexcept {
    static const UploadCopyMode mode = ResolveUploadCopyMode();
    return mode;
}

// #25 的双槽环到底值不值：把深度做成可读的开关，1 = 不换纹理，直接把 staging
// CopyResource 进当前正被采样的纹理。深度 2 让上一次 DMA 有约两帧时间落地才需要
// 同一块 staging，深度 1 只有一帧——8K 的 PCIe 搬运正好落在这两种口径之间，
// 所以这个开关能把它从"注释里的说法"变成 mapwait / presentwait 上的读数。
inline unsigned ResolveUploadRingDepth() noexcept {
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, "FFF3FP_UPLOAD_RING") != 0 || buffer == nullptr)
        return 2u;                                  // 默认保持 #25 现网行为
    const std::string value(buffer);
    free(buffer);
    return value == "1" ? 1u : 2u;
}

inline unsigned UploadRingDepthCached() noexcept {
    static const unsigned depth = ResolveUploadRingDepth();
    return depth;
}

// 队列上限（MaxFrameLatency）与上传环深度是同一根绳上的两个数：环之所以能免掉
// Map 等待，是因为深度 2 的队列最多只有两帧在途，被复用的那块 staging 上一次被读
// 至少是两帧之前，按定义已经退完。把上限压到 1 理论上就不需要双槽——代价是渲染与
// Present 串行，正是上面注释里明确要买的那份重叠。做成 env 门，是为了把"谁付这笔钱"
// 从推理变成读数；默认保持现网值 2。
inline unsigned ResolveMaxFrameLatency() noexcept {
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, "FFF3FP_MAX_FRAME_LATENCY") != 0 || buffer == nullptr)
        return 2u;
    const std::string value(buffer);
    free(buffer);
    return value == "1" ? 1u : 2u;
}

// A flip chain with N buffers cannot have N frames in flight: one buffer is
// always being scanned out. In particular the 8K two-buffer path cannot honor
// the default latency 2; asking for it is ignored or clamped by the driver.
// Keep one buffer of headroom and never request zero.
inline unsigned EffectiveMaxFrameLatency(const unsigned bufferCount) noexcept {
    if (bufferCount <= 2) return 1u;
    return std::min(ResolveMaxFrameLatency(), bufferCount - 1);
}

// Test/engineering opt-in. A real host should call FFF3FP_SetVrrConfig() after
// the user explicitly enables VRR; there is no honest automatic display-side
// query in DXGI.
inline bool ResolveVrrRequested() noexcept {
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, "FFF3FP_PRESENT_VRR") != 0 || buffer == nullptr)
        return false;
    const std::string value(buffer);
    free(buffer);
    return value == "1";
}

// Test-only override: FFF3FP_VRR_FORCE_ACTIVE=1 pins the capability snapshot to Active so
// the watchdog health gate can be exercised against the driver's junk count stream. Never
// set in a shipping host; the real classification in ClassifyVrrState otherwise governs.
inline bool ResolveVrrForceActive() noexcept {
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, "FFF3FP_VRR_FORCE_ACTIVE") != 0 || buffer == nullptr)
        return false;
    const std::string value(buffer);
    free(buffer);
    return value == "1";
}

// Watchdog ships ON by default; FFF3FP_VRR_WATCHDOG=0 turns it off. Count-ratio health
// gating inside the watchdog keeps junk counts from ever triggering a downgrade.
inline bool ResolveVrrWatchdogEnabled() noexcept {
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, "FFF3FP_VRR_WATCHDOG") != 0 || buffer == nullptr)
        return true;
    const std::string value(buffer);
    free(buffer);
    return value != "0";
}

// ---- VRR capability probe (dynamic NVAPI, no hard link) ----
// nvapi64.dll exports only nvapi_QueryInterface; resolve each call by interface ID. The
// IDs below were verified against the official NVIDIA/nvapi repository. If any step
// fails the snapshot stays known=false and the renderer fails open (state Unknown).
struct VrrCapabilitySnapshot {
    bool known = false;
    bool possible = false;
    bool requested = false;
    bool enabled = false;
    bool inVrrMode = false;
    bool osVrrKnown = false;
    bool osVrrOn = false;
};

constexpr std::uint32_t kNvApiInitialize = 0x0150E828u;
constexpr std::uint32_t kNvApiGetDisplayIdByName = 0xae457190u;
constexpr std::uint32_t kNvApiGetVrrInfo = 0xdf8fda57u;

#pragma pack(push, 8)
struct NvVrrInfoBits {
    std::uint32_t version;
    std::uint32_t bIsVRREnabled : 1;
    std::uint32_t bIsVRRPossible : 1;
    std::uint32_t bIsVRRRequested : 1;
    std::uint32_t bIsVRRIndicatorEnabled : 1;
    std::uint32_t bIsDisplayInVRRMode : 1;
    std::uint32_t reserved : 27;
    std::uint32_t reservedEx[4];
};
#pragma pack(pop)
static_assert(sizeof(NvVrrInfoBits) == 24, "NV_GET_VRR_INFO_V1 layout drift");

inline VrrCapabilitySnapshot ProbeVrrCapability(const HWND window) noexcept {
    VrrCapabilitySnapshot snap;

    // OS variable-refresh toggle (read-only). The key is readable: a missing DWORD means
    // the Windows default, which is off; only an unreadable registry key leaves it unknown.
    HKEY driverKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
            L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", 0, KEY_READ, &driverKey) == ERROR_SUCCESS) {
        snap.osVrrKnown = true;
        DWORD type = 0, value = 0, size = sizeof(value);
        if (RegQueryValueExW(driverKey, L"VRROptimizeEnable", nullptr, &type,
                reinterpret_cast<BYTE*>(&value), &size) == ERROR_SUCCESS && type == REG_DWORD) {
            snap.osVrrOn = value != 0;
        }
        RegCloseKey(driverKey);
    }

    const HMODULE nv = LoadLibraryW(L"nvapi64.dll");
    if (nv == nullptr) return snap; // no NVAPI on this box -> Unknown, fail-open
    auto query = reinterpret_cast<void* (*)(std::uint32_t)>(GetProcAddress(nv, "nvapi_QueryInterface"));
    if (query == nullptr) return snap;
    auto initialize = reinterpret_cast<int (*)()>(query(kNvApiInitialize));
    auto getId = reinterpret_cast<int (*)(const char*, std::uint32_t*)>(query(kNvApiGetDisplayIdByName));
    auto getVrr = reinterpret_cast<int (*)(std::uint32_t, NvVrrInfoBits*)>(query(kNvApiGetVrrInfo));
    if (initialize == nullptr || getId == nullptr || getVrr == nullptr) return snap;
    if (initialize() != 0) return snap;

    char deviceName[32] = {};
    if (window != nullptr) {
        const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW monitorInfo{};
        monitorInfo.cbSize = sizeof(monitorInfo);
        if (monitor != nullptr && GetMonitorInfoW(monitor, &monitorInfo)) {
            WideCharToMultiByte(CP_UTF8, 0, monitorInfo.szDevice, -1,
                deviceName, sizeof(deviceName), nullptr, nullptr);
        }
    }
    std::uint32_t displayId = 0;
    if (deviceName[0] == '\0' || getId(deviceName, &displayId) != 0) return snap;

    NvVrrInfoBits info{};
    info.version = static_cast<std::uint32_t>(sizeof(info)) | (1u << 16);
    if (getVrr(displayId, &info) != 0) return snap;

    snap.known = true;
    snap.possible = info.bIsVRRPossible != 0;
    snap.requested = info.bIsVRRRequested != 0;
    snap.enabled = info.bIsVRREnabled != 0;
    snap.inVrrMode = info.bIsDisplayInVRRMode != 0;
    return snap;
}

// The third buffer is worth its 66 MB at 4K because it lets the next draw
// overlap DWM's present; at 8K one extra 16F surface is 265 MB, so keep two.
// FFF3FP_SWAPCHAIN_BUFFERS=2|3 is the A/B override.
inline unsigned SelectSwapChainBufferCount(const std::uint32_t width,
    const std::uint32_t height) noexcept {
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, "FFF3FP_SWAPCHAIN_BUFFERS") == 0 && buffer != nullptr) {
        const std::string value(buffer);
        free(buffer);
        if (value == "2") return 2u;
        if (value == "3") return 3u;
    }
    const auto pixels = static_cast<std::uint64_t>(width) * height;
    return pixels >= 7680ull * 4320ull ? 2u : 3u;
}

// 非临时存储：绕开 WC 内存的读-改-写。dst 需要 16 字节对齐，所以先对齐再批量。
inline void StreamingCopy(std::uint8_t* dst, const std::uint8_t* src, std::size_t bytes) noexcept {
    auto* d = dst;
    const auto* s = src;
    while (bytes > 0 && (reinterpret_cast<std::uintptr_t>(d) & 15u) != 0u) {
        *d++ = *s++;
        --bytes;
    }
    while (bytes >= 64) {
        _mm_stream_si128(reinterpret_cast<__m128i*>(d),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(s)));
        d += 16;
        s += 16;
        bytes -= 16;
    }
    while (bytes > 0) {
        *d++ = *s++;
        --bytes;
    }
    _mm_sfence();
}

// 把解码器的一路平面搬进映射出来的 staging / default 纹理。返回真正搬走的字节数：
// 只有把它记下来，uploadCopy100ns 才能变成一个带宽，否则任何 GB/s 都是从"理论帧
// 大小"倒推的，而不是量出来的。
inline std::size_t CopyUploadPlane(std::uint8_t* dst, const std::size_t dstPitch,
    const std::uint8_t* src, const std::size_t srcPitch,
    const std::size_t rowBytes, const unsigned rows, const UploadCopyMode mode) noexcept {
    if (mode == UploadCopyMode::Bulk && dstPitch == srcPitch) {
        // 两个 stride 相等时整行连续，可以一次搬完，省掉几千次函数调用。
        const std::size_t bytes = static_cast<std::size_t>(rows) * rowBytes;
        std::memcpy(dst, src, bytes);
        return bytes;
    }
    for (unsigned row = 0; row < rows; ++row) {
        auto* rowDst = dst + static_cast<std::size_t>(row) * dstPitch;
        const auto* rowSrc = src + static_cast<std::size_t>(row) * srcPitch;
        if (mode == UploadCopyMode::Streaming) StreamingCopy(rowDst, rowSrc, rowBytes);
        else std::memcpy(rowDst, rowSrc, rowBytes);
    }
    return static_cast<std::size_t>(rows) * rowBytes;
}

// Upload route policy for planar/semi-planar frames -- decision of 2026-10-20:
// every size goes through Map(WRITE_DISCARD) on a DYNAMIC texture (uploadPath 2).
// The >= 4K STAGING ring (uploadPath 1) is NOT the default any more, but it is not
// deleted either: FFF3FP_UPLOAD_FORCE_STAGING=1 restores it without a rebuild, and
// every line of code that builds and drives the ring is unchanged.
//
// Why the default moved: the ring moves every frame twice -- the CPU writes a
// STAGING texture, then CopyResource pulls the same bytes into video memory --
// while the Map path moves them once. Measured with the 16-knob A/B round plus the
// two high-pressure clips (interleaved passes, fullscreen viewport, witnessed
// quiet), the one-transfer route won on every material and nothing regressed:
//   8K HEVC      fps 52.5 -> 59.0 (+12.4%)   dropped 7.0 -> 0.0 /window
//                upload 17.08 -> 14.80 ms   presentwait -49.7%
//   Chou 8K AV1  presentwait -66%
//   OP 4K 444p12 presentwait -38%           upload +3.9% (inside the noise band)
// The CPU side only saves ~1.1 ms of copy; the win is the GPU CopyResource no
// longer serialising against present, which is why upload_ms barely moves while
// presentwait collapses.
//
// Evidence gaps that keep this from being called settled: the win is demonstrated
// on one 8K and one 4K source on this machine's GPU only. 8K AV1 full-length and a
// second GPU are still outstanding. Hence "default off, not deleted": a machine
// that measures the other way needs one environment variable, not a patch.
//
// --- historical record: why the ring existed and why it had two slots ----------
// (kept because the code is still here and FFF3FP_UPLOAD_FORCE_STAGING re-enables
// every word of it)
// Above this size, planar/semi-planar uploads used to go through the 2-deep
// STAGING -> DEFAULT ring (uploadPath 1) instead of Map(WRITE_DISCARD) on a
// DYNAMIC texture.
//
// Why two slots and not one: with a single staging buffer, Map(WRITE) has to wait
// for the previous frame's CopyResource to finish reading it. Measured with
// FFF3FP_UPLOAD_RING=1 vs 2, interleaved 2 passes per cell, fullscreen viewport,
// witnessed to no other player instance: uploadMapWait100ns goes from 0.0155 ms to
// 2.99 ms on the 8K AV1 clip and to 2.36-2.99 ms on the 8K HEVC clip, with dropped
// frames rising from ~4.5/s to ~6-7/s. The copy itself does not get faster
// (uploadCopy100ns is ~15 ms either way) -- the ring only removes the wait.
//
// The wait is NOT bounded by SetMaximumFrameLatency, so the cap cannot substitute
// for the second slot: latency 1 with one slot still waited 2.36 ms.
//
// Numbers previously quoted here ("at 8K the same copy costs 22.27 ms against
// 15.21 ms", "4K favours UpdateSubresource 2.886 vs 3.293") were not reproducible on
// this machine and described a route this function no longer takes; measured here,
// the staging ring moves 24.9 MB at 4K in 1.79 ms and 99.5 MB at 8K in 9.75-10.35 ms
// while the box is otherwise quiet.
// --- end historical record ----------------------------------------------------
constexpr std::uint32_t DefaultUploadWidthThreshold = 3840;
constexpr std::uint32_t DefaultUploadHeightThreshold = 2160;

// Reverse gate: FFF3FP_UPLOAD_FORCE_STAGING=1 puts the >= 4K ring back for this
// process. It is the A/B handle against the new default and the escape hatch for a
// machine where the Map route measures worse.
//
// FFF3FP_UPLOAD_FORCE_DYNAMIC=1 is kept working on purpose: it asks for the route
// that is now the default, so it is a documented no-op that keeps older scripts
// and CSV arms comparable instead of silently changing meaning.
//
// Both gates deliberately live INSIDE this one predicate rather than at the call
// sites: it is consulted by EnsurePipeline (which decides DYNAMIC vs DEFAULT when
// creating the textures) and by Render (which decides which upload branch to run).
// A gate that only moved the Render decision would make Map(WRITE_DISCARD) target
// a DEFAULT texture and fail, so the two decisions have to keep reading the same
// answer.
// 变量解析一次就缓存（同 ResolveUploadCopyModeCached 的写法）：上传路线在进程生命周期
// 内不应当变，A/B 脚本在启动前设好 env 即可。运行期再改这两个 env 不再生效是刻意的——
// 两条上传分支必须始终读同一个答案，半途换答案会让为旧路线创建的纹理走到新分支。
inline bool ForceStagingUploadCached() noexcept {
    static const bool enabled = [] {
        char* buffer = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&buffer, &length, "FFF3FP_UPLOAD_FORCE_STAGING") != 0 || buffer == nullptr)
            return false;
        const std::string value(buffer);
        free(buffer);
        return value == "1";
    }();
    return enabled;
}

inline bool ForceDynamicUploadCached() noexcept {
    static const bool enabled = [] {
        char* buffer = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&buffer, &length, "FFF3FP_UPLOAD_FORCE_DYNAMIC") != 0 || buffer == nullptr)
            return false;
        const std::string value(buffer);
        free(buffer);
        return value == "1";
    }();
    return enabled;
}

inline bool UseDefaultUploadForSize(const std::uint32_t width,
    const std::uint32_t height) noexcept {
    if (ForceDynamicUploadCached()) return false;
    if (ForceStagingUploadCached())
        return width >= DefaultUploadWidthThreshold && height >= DefaultUploadHeightThreshold;
    return false;
}

// The staging ring commits three frame-bytes' worth of memory on top of the decoded
// frame itself (the alternating DEFAULT ring the shader samples, plus the CPU-write
// STAGING pair), so a card that does not carry that much dedicated video memory should
// not be asked to allocate it. Measured here: 4K staging 24.9 MB, 8K 99.5 MB per
// picture, so an 8K media is committing roughly 0.3 GiB before the frame it decodes
// into. The floor is one adapter's worth of headroom, not a tuning number.
constexpr std::uint64_t UploadStagingVramFloor = 2ULL * 1024 * 1024 * 1024;

constexpr InputDescription DescribeInput(const AVPixelFormat format) noexcept {
    switch (format) {
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
        return {1, 8, 1.0f, 1, 1};
    case AV_PIX_FMT_YUV420P10LE:
        return {1, 10, 65535.0f / 1023.0f, 1, 1};
    case AV_PIX_FMT_YUV420P12LE:
        return {1, 12, 65535.0f / 4095.0f, 1, 1};
    case AV_PIX_FMT_YUV420P16LE:
        return {1, 16, 1.0f, 1, 1};
    case AV_PIX_FMT_YUV422P:
    case AV_PIX_FMT_YUVJ422P:
        return {1, 8, 1.0f, 1, 0};
    case AV_PIX_FMT_YUV422P10LE:
        return {1, 10, 65535.0f / 1023.0f, 1, 0};
    case AV_PIX_FMT_YUV422P12LE:
        return {1, 12, 65535.0f / 4095.0f, 1, 0};
    case AV_PIX_FMT_YUV422P16LE:
        return {1, 16, 1.0f, 1, 0};
    case AV_PIX_FMT_YUV444P: case AV_PIX_FMT_YUVJ444P:
        return {1, 8, 1.0f, 0, 0};
    case AV_PIX_FMT_YUV444P10LE:
        return {1, 10, 65535.0f / 1023.0f, 0, 0};
    case AV_PIX_FMT_YUV444P12LE:
        return {1, 12, 65535.0f / 4095.0f, 0, 0};
    // The FFmpeg CUDA hwframe pool hands 10/12-bit 4:4:4 back as the MSB-aligned
    // variants (yuv444p10msble / yuv444p12msble): the sample sits in the top bits of
    // the 16-bit word, so the texture is still R16_UNORM but the shader has to divide
    // by 65472 / 65520 rather than 1023 / 4095. Getting this wrong is a silent 64x
    // colour error, hence the pinned assertions below.
    case AV_PIX_FMT_YUV444P10MSBLE:
        return {1, 10, 65535.0f / 65472.0f, 0, 0};
    case AV_PIX_FMT_YUV444P12MSBLE:
        return {1, 12, 65535.0f / 65520.0f, 0, 0};
    case AV_PIX_FMT_YUV444P16LE:
        return {1, 16, 1.0f, 0, 0};
    case AV_PIX_FMT_NV12:
        return {2, 8, 1.0f, 1, 1};
    case AV_PIX_FMT_P010LE:
        return {2, 10, 65535.0f / 65472.0f, 1, 1};
    case AV_PIX_FMT_P012LE:
        return {2, 12, 65535.0f / 65520.0f, 1, 1};
    case AV_PIX_FMT_P016LE:
        return {2, 16, 1.0f, 1, 1};
    case AV_PIX_FMT_P210LE:
        return {2, 10, 65535.0f / 65472.0f, 1, 0};
    case AV_PIX_FMT_P212LE:
        return {2, 12, 65535.0f / 65520.0f, 1, 0};
    case AV_PIX_FMT_P216LE:
        return {2, 16, 1.0f, 1, 0};
    // Semi-planar 4:2:2 and 4:4:4. These were missing, so each of them fell through
    // `default:` to layout 0 and paid a full-frame CPU sws_scale to get pixels the
    // existing two-plane shader arm can already sample: texture format selection
    // reads only `layout` and `bitDepth > 8` (see EnsurePipeline), so no new sampling
    // path is required -- this is the same NV12/P010 machinery at different shifts.
    //
    // NV20 vs P210 is deliberately NOT the same sampleScale: the vendored pixfmt.h
    // documents P210/P410 as "data in the high bits" and NV16/NV20 without that note,
    // so NV20LE is LSB-aligned like planar yuv422p10le while P210LE is MSB-aligned
    // like P010LE. Getting this backwards is a silent 64x colour error, hence the
    // assertions below pin every entry rather than leaving it to review.
    case AV_PIX_FMT_NV16:
        return {2, 8, 1.0f, 1, 0};
    case AV_PIX_FMT_NV20LE:
        return {2, 10, 65535.0f / 1023.0f, 1, 0};
    case AV_PIX_FMT_NV24:
        return {2, 8, 1.0f, 0, 0};
    case AV_PIX_FMT_P410LE:
        return {2, 10, 65535.0f / 65472.0f, 0, 0};
    case AV_PIX_FMT_P416LE:
        return {2, 16, 1.0f, 0, 0};
    // Planar 4:1:0 and 4:4:0. 410P is "1 Cr & Cb sample per 4x4 Y", 440P "per 1x2 Y"
    // (pixfmt.h), i.e. shifts (2,2) and (0,1) -- neither is a variant of the other,
    // and both were previously landing on the CPU route.
    case AV_PIX_FMT_YUV410P:
        return {1, 8, 1.0f, 2, 2};
    case AV_PIX_FMT_YUV440P:
        return {1, 8, 1.0f, 0, 1};
    // Float RGB (JPEG XR decodes to rgbaf16le). This gets its OWN layout value
    // rather than only a bitDepth, because downstream picks the shader-visible
    // texture format from `layout`: layout 0 would give R16G16B16A16_UNORM, which
    // cannot represent the >1.0 and <0.0 components that float RGB legitimately
    // carries. See docs/65 (measured saturation 2.79%-10.73%) and docs/68.
    case AV_PIX_FMT_RGBAF16LE:
        return {3, 16, 1.0f, 0, 0};
    case AV_PIX_FMT_RGBAF32LE:
        return {3, 32, 1.0f, 0, 0};
    default:
        return {};
    }
}

static_assert(DescribeInput(AV_PIX_FMT_YUV420P).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV420P).bitDepth == 8 &&
    DescribeInput(AV_PIX_FMT_YUV420P).chromaWidthShift == 1 &&
    DescribeInput(AV_PIX_FMT_YUV420P).chromaHeightShift == 1);
static_assert(DescribeInput(AV_PIX_FMT_YUV420P10LE).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV420P10LE).bitDepth == 10);
static_assert(DescribeInput(AV_PIX_FMT_YUV422P).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV422P).bitDepth == 8 &&
    DescribeInput(AV_PIX_FMT_YUV422P).chromaWidthShift == 1 &&
    DescribeInput(AV_PIX_FMT_YUV422P).chromaHeightShift == 0);
static_assert(DescribeInput(AV_PIX_FMT_YUV422P10LE).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV422P10LE).bitDepth == 10);
static_assert(DescribeInput(AV_PIX_FMT_YUV444P).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV444P).bitDepth == 8 &&
    DescribeInput(AV_PIX_FMT_YUV444P).chromaWidthShift == 0 &&
    DescribeInput(AV_PIX_FMT_YUV444P).chromaHeightShift == 0);
static_assert(DescribeInput(AV_PIX_FMT_YUV444P10LE).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV444P10LE).bitDepth == 10);
static_assert(DescribeInput(AV_PIX_FMT_YUV444P10MSBLE).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV444P10MSBLE).bitDepth == 10 &&
    DescribeInput(AV_PIX_FMT_YUV444P10MSBLE).sampleScale == 65535.0f / 65472.0f);
static_assert(DescribeInput(AV_PIX_FMT_YUV444P12MSBLE).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV444P12MSBLE).bitDepth == 12 &&
    DescribeInput(AV_PIX_FMT_YUV444P12MSBLE).sampleScale == 65535.0f / 65520.0f);
static_assert(DescribeInput(AV_PIX_FMT_P010LE).sampleScale == 65535.0f / 65472.0f &&
    DescribeInput(AV_PIX_FMT_P012LE).sampleScale == 65535.0f / 65520.0f &&
    DescribeInput(AV_PIX_FMT_P210LE).sampleScale == 65535.0f / 65472.0f &&
    DescribeInput(AV_PIX_FMT_P212LE).sampleScale == 65535.0f / 65520.0f);
// Every format added to the table above is pinned here: layout, depth, both chroma
// shifts, and for the 10-bit ones the LSB-vs-MSB alignment that decides sampleScale.
static_assert(DescribeInput(AV_PIX_FMT_NV16).layout == 2 &&
    DescribeInput(AV_PIX_FMT_NV16).bitDepth == 8 &&
    DescribeInput(AV_PIX_FMT_NV16).chromaWidthShift == 1 &&
    DescribeInput(AV_PIX_FMT_NV16).chromaHeightShift == 0);
static_assert(DescribeInput(AV_PIX_FMT_NV20LE).layout == 2 &&
    DescribeInput(AV_PIX_FMT_NV20LE).bitDepth == 10 &&
    DescribeInput(AV_PIX_FMT_NV20LE).sampleScale == 65535.0f / 1023.0f &&   // LSB
    DescribeInput(AV_PIX_FMT_NV20LE).chromaWidthShift == 1 &&
    DescribeInput(AV_PIX_FMT_NV20LE).chromaHeightShift == 0);
static_assert(DescribeInput(AV_PIX_FMT_NV24).layout == 2 &&
    DescribeInput(AV_PIX_FMT_NV24).chromaWidthShift == 0 &&
    DescribeInput(AV_PIX_FMT_NV24).chromaHeightShift == 0);
static_assert(DescribeInput(AV_PIX_FMT_P410LE).layout == 2 &&
    DescribeInput(AV_PIX_FMT_P410LE).sampleScale == 65535.0f / 65472.0f &&   // MSB
    DescribeInput(AV_PIX_FMT_P410LE).chromaWidthShift == 0);
static_assert(DescribeInput(AV_PIX_FMT_P416LE).layout == 2 &&
    DescribeInput(AV_PIX_FMT_P416LE).bitDepth == 16 &&
    DescribeInput(AV_PIX_FMT_P416LE).chromaWidthShift == 0);
static_assert(DescribeInput(AV_PIX_FMT_YUV410P).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV410P).chromaWidthShift == 2 &&
    DescribeInput(AV_PIX_FMT_YUV410P).chromaHeightShift == 2);
static_assert(DescribeInput(AV_PIX_FMT_YUV440P).layout == 1 &&
    DescribeInput(AV_PIX_FMT_YUV440P).chromaWidthShift == 0 &&
    DescribeInput(AV_PIX_FMT_YUV440P).chromaHeightShift == 1);
// None of these may fall through to the CPU conversion route any more; this is the
// assertion that fails if someone re-introduces the `default:` capture for them.
static_assert(DescribeInput(AV_PIX_FMT_NV16).layout != 0 &&
    DescribeInput(AV_PIX_FMT_NV24).layout != 0 &&
    DescribeInput(AV_PIX_FMT_P410LE).layout != 0 &&
    DescribeInput(AV_PIX_FMT_YUV410P).layout != 0 &&
    DescribeInput(AV_PIX_FMT_YUV440P).layout != 0);

constexpr int ChromaOffsetNumerator256(const std::uint32_t shift,
    const int position256) noexcept {
    return shift == 0 ? 0 : static_cast<int>(((1u << shift) - 1u) * 128u) - position256;
}

static_assert(ChromaOffsetNumerator256(1, 0) == 128);
static_assert(ChromaOffsetNumerator256(1, 128) == 0);
static_assert(ChromaOffsetNumerator256(1, 256) == -128);

void ResolveChromaOffset(const AVFrame* frame, const InputDescription& input,
    const AVChromaLocation chromaLocation,
    float& offsetX, float& offsetY) noexcept {
    offsetX = offsetY = 0.0f;
    if (frame == nullptr || input.layout == 0 || chromaLocation == AVCHROMA_LOC_UNSPECIFIED)
        return;
    int positionX = 0;
    int positionY = 0;
    if (av_chroma_location_enum_to_pos(&positionX, &positionY, chromaLocation) < 0)
        return;
    if (input.chromaWidthShift != 0 && frame->width > 0) {
        offsetX = static_cast<float>(ChromaOffsetNumerator256(input.chromaWidthShift, positionX)) /
            (256.0f * static_cast<float>(frame->width));
    }
    if (input.chromaHeightShift != 0 && frame->height > 0) {
        offsetY = static_cast<float>(ChromaOffsetNumerator256(input.chromaHeightShift, positionY)) /
            (256.0f * static_cast<float>(frame->height));
    }
}

void YuvCoefficients(const AVFrame* frame, const bool rec2020Fallback,
    float& kr, float& kb) noexcept {
    const auto colorSpace = frame != nullptr ? frame->colorspace : AVCOL_SPC_UNSPECIFIED;
    const auto width = frame != nullptr ? frame->width : 0;
    if (colorSpace == AVCOL_SPC_BT2020_CL) {
        kr = -1.0f; kb = 0.0593f;
    } else if (colorSpace == AVCOL_SPC_YCGCO) {
        kr = -2.0f; kb = 0.0f;
    } else if (colorSpace == AVCOL_SPC_FCC) {
        kr = 0.30f; kb = 0.11f;
    } else if (colorSpace == AVCOL_SPC_SMPTE240M) {
        kr = 0.212f; kb = 0.087f;
    } else if (IsBt2020ColorSpace(colorSpace) ||
        (colorSpace == AVCOL_SPC_UNSPECIFIED && rec2020Fallback)) {
        kr = 0.2627f; kb = 0.0593f;
    } else if (colorSpace == AVCOL_SPC_BT709 || (colorSpace == AVCOL_SPC_UNSPECIFIED && width >= 1280)) {
        kr = 0.2126f; kb = 0.0722f;
    } else {
        kr = 0.2990f; kb = 0.1140f;
    }
}

D2D1_COLOR_F ToD2dColor(const std::uint32_t argb, const bool linear) noexcept {
    constexpr float scale = 1.0f / 255.0f;
    const auto red = static_cast<float>((argb >> 16) & 0xff) * scale;
    const auto green = static_cast<float>((argb >> 8) & 0xff) * scale;
    const auto blue = static_cast<float>(argb & 0xff) * scale;
    return D2D1::ColorF(linear ? Bt709ToLinear(red) : red,
        linear ? Bt709ToLinear(green) : green,
        linear ? Bt709ToLinear(blue) : blue,
        static_cast<float>((argb >> 24) & 0xff) * scale);
}

DWRITE_TEXT_ALIGNMENT ToTextAlignment(const FFF3FPTimedTextAlignment value) noexcept {
    switch (value) {
    case FFF3FPTimedTextAlignment::Center: return DWRITE_TEXT_ALIGNMENT_CENTER;
    case FFF3FPTimedTextAlignment::Far: return DWRITE_TEXT_ALIGNMENT_TRAILING;
    default: return DWRITE_TEXT_ALIGNMENT_LEADING;
    }
}

DWRITE_PARAGRAPH_ALIGNMENT ToParagraphAlignment(const FFF3FPTimedTextAlignment value) noexcept {
    switch (value) {
    case FFF3FPTimedTextAlignment::Center: return DWRITE_PARAGRAPH_ALIGNMENT_CENTER;
    case FFF3FPTimedTextAlignment::Far: return DWRITE_PARAGRAPH_ALIGNMENT_FAR;
    default: return DWRITE_PARAGRAPH_ALIGNMENT_NEAR;
    }
}

bool TimedTextUtf8ToWide(const char* value, std::wstring& result) noexcept {
    if (value == nullptr) return false;
    try {
        const auto bytes = std::strlen(value);
        if (bytes > INT_MAX) return false;
        if (bytes == 0) { result.clear(); return true; }
        const auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value,
            static_cast<int>(bytes), nullptr, 0);
        if (count <= 0) return false;
        result.resize(static_cast<std::size_t>(count));
        return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value,
            static_cast<int>(bytes), result.data(), count) == count;
    } catch (...) {
        return false;
    }
}

struct ResolvedTimedTextFont {
    std::wstring family;
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
    DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL;
    DWRITE_FONT_STRETCH stretch = DWRITE_FONT_STRETCH_NORMAL;
};

struct TimedTextFontResolveCacheEntry {
    std::wstring family;
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
    DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL;
    DWRITE_FONT_STRETCH stretch = DWRITE_FONT_STRETCH_NORMAL;
    ResolvedTimedTextFont resolved;
    std::uint64_t lastUsed = 0;
};

std::mutex g_timedTextFontResolveMutex;
std::vector<TimedTextFontResolveCacheEntry> g_timedTextFontResolveCache;
std::uint64_t g_timedTextFontResolveClock = 0;
constexpr std::size_t MaximumTimedTextFontResolveCacheEntries = 64;

ResolvedTimedTextFont CreateFallbackTimedTextFont(const std::wstring& family,
    DWRITE_FONT_WEIGHT weight, DWRITE_FONT_STYLE style,
    DWRITE_FONT_STRETCH stretch) {
    ResolvedTimedTextFont result;
    result.family = family;
    result.weight = static_cast<int>(weight) <= 0 ? DWRITE_FONT_WEIGHT_NORMAL : weight;
    result.style = style;
    result.stretch = stretch == DWRITE_FONT_STRETCH_UNDEFINED
        ? DWRITE_FONT_STRETCH_NORMAL : stretch;
    return result;
}

void TrimOuterWhitespace(std::wstring& value) noexcept {
    std::size_t first = 0;
    while (first < value.size() && std::iswspace(value[first])) ++first;
    std::size_t last = value.size();
    while (last > first && std::iswspace(value[last - 1])) --last;
    if (last < value.size()) value.erase(last);
    if (first > 0) value.erase(0, first);
}

void TrimTrailingFontSeparators(std::wstring& value) noexcept {
    while (!value.empty() && (value.back() == L' ' || value.back() == L'-'))
        value.pop_back();
}

bool EqualOrdinalIgnoreCase(const std::wstring& left,
    const std::wstring& right) noexcept {
    if (left.size() != right.size()) return false;
    if (left.size() > static_cast<std::size_t>(INT_MAX)) return false;
    return CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()),
        right.c_str(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool EndsWithOrdinalIgnoreCase(const std::wstring& value,
    const std::wstring& token) noexcept {
    if (token.empty() || value.size() < token.size() ||
        token.size() > static_cast<std::size_t>(INT_MAX)) return false;
    return CompareStringOrdinal(value.c_str() + value.size() - token.size(),
        static_cast<int>(token.size()), token.c_str(),
        static_cast<int>(token.size()), TRUE) == CSTR_EQUAL;
}

bool ConsumeSuffix(std::wstring& value, const std::wstring_view suffix) noexcept {
    try {
        std::wstring token;
        token.reserve(suffix.size() + 1);
        token.push_back(L' ');
        token.append(suffix.data(), suffix.size());
        if (!EndsWithOrdinalIgnoreCase(value, token)) {
            token[0] = L'-';
            if (!EndsWithOrdinalIgnoreCase(value, token)) return false;
        }
        value.erase(value.size() - token.size());
        TrimTrailingFontSeparators(value);
        return true;
    } catch (...) {
        return false;
    }
}

bool ConsumeKnownFontNameSuffix(std::wstring& familyName,
    ResolvedTimedTextFont& resolved) noexcept {
    if (ConsumeSuffix(familyName, L"ExtraBlack") || ConsumeSuffix(familyName, L"UltraBlack") ||
        ConsumeSuffix(familyName, L"Extra Black") || ConsumeSuffix(familyName, L"Ultra Black")) {
        resolved.weight = DWRITE_FONT_WEIGHT_EXTRA_BLACK;
        return true;
    }
    if (ConsumeSuffix(familyName, L"ExtraBold") || ConsumeSuffix(familyName, L"UltraBold") ||
        ConsumeSuffix(familyName, L"Extra Bold") || ConsumeSuffix(familyName, L"Ultra Bold")) {
        resolved.weight = DWRITE_FONT_WEIGHT_EXTRA_BOLD;
        return true;
    }
    if (ConsumeSuffix(familyName, L"DemiBold") || ConsumeSuffix(familyName, L"SemiBold") ||
        ConsumeSuffix(familyName, L"Demi Bold") || ConsumeSuffix(familyName, L"Semi Bold")) {
        resolved.weight = DWRITE_FONT_WEIGHT_DEMI_BOLD;
        return true;
    }
    if (ConsumeSuffix(familyName, L"ExtraLight") || ConsumeSuffix(familyName, L"UltraLight") ||
        ConsumeSuffix(familyName, L"Extra Light") || ConsumeSuffix(familyName, L"Ultra Light")) {
        resolved.weight = DWRITE_FONT_WEIGHT_EXTRA_LIGHT;
        return true;
    }
    if (ConsumeSuffix(familyName, L"SemiLight") || ConsumeSuffix(familyName, L"Semi Light")) {
        resolved.weight = DWRITE_FONT_WEIGHT_SEMI_LIGHT;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Bold")) {
        resolved.weight = DWRITE_FONT_WEIGHT_BOLD;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Medium")) {
        resolved.weight = DWRITE_FONT_WEIGHT_MEDIUM;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Regular") || ConsumeSuffix(familyName, L"Normal")) {
        resolved.weight = DWRITE_FONT_WEIGHT_NORMAL;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Light")) {
        resolved.weight = DWRITE_FONT_WEIGHT_LIGHT;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Thin")) {
        resolved.weight = DWRITE_FONT_WEIGHT_THIN;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Black") || ConsumeSuffix(familyName, L"Heavy")) {
        resolved.weight = DWRITE_FONT_WEIGHT_BLACK;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Italic")) {
        resolved.style = DWRITE_FONT_STYLE_ITALIC;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Oblique")) {
        resolved.style = DWRITE_FONT_STYLE_OBLIQUE;
        return true;
    }
    if (ConsumeSuffix(familyName, L"UltraCondensed") ||
        ConsumeSuffix(familyName, L"Ultra Condensed")) {
        resolved.stretch = DWRITE_FONT_STRETCH_ULTRA_CONDENSED;
        return true;
    }
    if (ConsumeSuffix(familyName, L"ExtraCondensed") ||
        ConsumeSuffix(familyName, L"Extra Condensed")) {
        resolved.stretch = DWRITE_FONT_STRETCH_EXTRA_CONDENSED;
        return true;
    }
    if (ConsumeSuffix(familyName, L"SemiCondensed") ||
        ConsumeSuffix(familyName, L"Semi Condensed")) {
        resolved.stretch = DWRITE_FONT_STRETCH_SEMI_CONDENSED;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Condensed")) {
        resolved.stretch = DWRITE_FONT_STRETCH_CONDENSED;
        return true;
    }
    if (ConsumeSuffix(familyName, L"UltraExpanded") ||
        ConsumeSuffix(familyName, L"Ultra Expanded")) {
        resolved.stretch = DWRITE_FONT_STRETCH_ULTRA_EXPANDED;
        return true;
    }
    if (ConsumeSuffix(familyName, L"ExtraExpanded") ||
        ConsumeSuffix(familyName, L"Extra Expanded")) {
        resolved.stretch = DWRITE_FONT_STRETCH_EXTRA_EXPANDED;
        return true;
    }
    if (ConsumeSuffix(familyName, L"SemiExpanded") ||
        ConsumeSuffix(familyName, L"Semi Expanded")) {
        resolved.stretch = DWRITE_FONT_STRETCH_SEMI_EXPANDED;
        return true;
    }
    if (ConsumeSuffix(familyName, L"Expanded")) {
        resolved.stretch = DWRITE_FONT_STRETCH_EXPANDED;
        return true;
    }
    return false;
}

bool DWriteFamilyExists(IDWriteFactory* factory, const std::wstring& familyName) noexcept {
    if (factory == nullptr || familyName.empty()) return false;
    try {
        ComPtr<IDWriteFontCollection> collection;
        if (FAILED(factory->GetSystemFontCollection(collection.GetAddressOf(), FALSE)) ||
            collection == nullptr)
            return false;
        UINT32 index = 0;
        BOOL exists = FALSE;
        return SUCCEEDED(collection->FindFamilyName(familyName.c_str(), &index, &exists)) &&
            exists != FALSE;
    } catch (...) {
        return false;
    }
}

ResolvedTimedTextFont ResolveTimedTextFontNameUncached(IDWriteFactory* factory,
    const ResolvedTimedTextFont& fallback) {
    if (fallback.family.empty() || DWriteFamilyExists(factory, fallback.family))
        return fallback;

    auto candidate = fallback;
    auto familyName = fallback.family;
    TrimOuterWhitespace(familyName);

    bool changed = false;
    do {
        changed = ConsumeKnownFontNameSuffix(familyName, candidate);
    } while (changed && !familyName.empty());

    if (!familyName.empty() && !EqualOrdinalIgnoreCase(familyName, fallback.family) &&
        DWriteFamilyExists(factory, familyName)) {
        candidate.family = std::move(familyName);
        return candidate;
    }
    return fallback;
}

ResolvedTimedTextFont ResolveTimedTextFont(IDWriteFactory* factory,
    const std::wstring& family, const DWRITE_FONT_WEIGHT weight,
    const DWRITE_FONT_STYLE style, const DWRITE_FONT_STRETCH stretch) noexcept {
    try {
        const auto fallback = CreateFallbackTimedTextFont(family, weight, style, stretch);
        {
            std::lock_guard lock(g_timedTextFontResolveMutex);
            for (auto& entry : g_timedTextFontResolveCache) {
                if (entry.weight == fallback.weight && entry.style == fallback.style &&
                    entry.stretch == fallback.stretch &&
                    EqualOrdinalIgnoreCase(entry.family, fallback.family)) {
                    entry.lastUsed = ++g_timedTextFontResolveClock;
                    return entry.resolved;
                }
            }
        }

        const auto resolved = ResolveTimedTextFontNameUncached(factory, fallback);
        {
            std::lock_guard lock(g_timedTextFontResolveMutex);
            if (g_timedTextFontResolveCache.size() >= MaximumTimedTextFontResolveCacheEntries &&
                !g_timedTextFontResolveCache.empty()) {
                const auto oldest = std::min_element(g_timedTextFontResolveCache.begin(),
                    g_timedTextFontResolveCache.end(),
                    [](const auto& left, const auto& right) {
                        return left.lastUsed < right.lastUsed;
                    });
                g_timedTextFontResolveCache.erase(oldest);
            }
            g_timedTextFontResolveCache.push_back({fallback.family, fallback.weight,
                fallback.style, fallback.stretch, resolved, ++g_timedTextFontResolveClock});
        }
        return resolved;
    } catch (...) {
        return CreateFallbackTimedTextFont(family, weight, style, stretch);
    }
}

HRESULT CreateTimedTextLayout(IDWriteFactory* factory, const std::wstring& text,
    const std::wstring& fontFamily, const float fontSize,
    const FFF3FPTimedTextFlags flags, const FFF3FPTimedTextAlignment horizontalAlignment,
    const FFF3FPTimedTextAlignment verticalAlignment, const float width,
    const float height, IDWriteTextLayout** output) noexcept {
    if (factory == nullptr || output == nullptr || fontFamily.empty() ||
        !std::isfinite(fontSize) || fontSize <= 0.0f || !std::isfinite(width) ||
        width <= 0.0f || !std::isfinite(height) || height <= 0.0f)
        return E_INVALIDARG;
    *output = nullptr;
    const auto flagBits = static_cast<std::uint32_t>(flags);
    const auto weight = (flagBits & static_cast<std::uint32_t>(FFF3FPTimedTextFlags::Bold)) != 0
        ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    const auto style = (flagBits & static_cast<std::uint32_t>(FFF3FPTimedTextFlags::Italic)) != 0
        ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
    const auto resolvedFont = ResolveTimedTextFont(factory, fontFamily, weight, style,
        DWRITE_FONT_STRETCH_NORMAL);
    ComPtr<IDWriteTextFormat> format;
    auto result = factory->CreateTextFormat(resolvedFont.family.c_str(), nullptr,
        resolvedFont.weight, resolvedFont.style, resolvedFont.stretch, fontSize, L"", &format);
    if (FAILED(result)) return result;
    if (FAILED(result = format->SetTextAlignment(ToTextAlignment(horizontalAlignment))) ||
        FAILED(result = format->SetParagraphAlignment(ToParagraphAlignment(verticalAlignment))) ||
        // Managed code owns wrapping and line splitting. Measurement and drawing
        // must never make independent wrapping decisions for the same command.
        FAILED(result = format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP))) return result;
    ComPtr<IDWriteTextLayout> layout;
    result = factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
        format.Get(), width, height, &layout);
    if (FAILED(result)) return result;
    const DWRITE_TEXT_RANGE range{0, static_cast<UINT32>(text.size())};
    if ((flagBits & static_cast<std::uint32_t>(FFF3FPTimedTextFlags::Underline)) != 0 &&
        FAILED(result = layout->SetUnderline(TRUE, range))) return result;
    if ((flagBits & static_cast<std::uint32_t>(FFF3FPTimedTextFlags::Strikeout)) != 0 &&
        FAILED(result = layout->SetStrikethrough(TRUE, range))) return result;
    *output = layout.Detach();
    return S_OK;
}

template <typename T>
void HashTimedText(std::uint64_t& hash, const T& value) noexcept {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    for (std::size_t index = 0; index < sizeof(T); ++index) {
        hash ^= bytes[index];
        hash *= 1099511628211ull;
    }
}

std::uint64_t TimedTextLayoutKey(const TimedTextRenderCommand& command,
    const float width, const float height, const float fontSize) noexcept {
    std::uint64_t hash = 1469598103934665603ull;
    // The managed producer may assign a new content id while a scrolling item
    // is rebuilt. Cache the immutable glyph inputs instead of that transport id;
    // otherwise every animation tick rasterizes the same text again.
    if (command.content) {
        for (const auto value : command.content->text) HashTimedText(hash, value);
        for (const auto value : command.content->fontFamily) HashTimedText(hash, value);
    }
    HashTimedText(hash, std::bit_cast<std::uint32_t>(fontSize));
    HashTimedText(hash, std::bit_cast<std::uint32_t>(width));
    HashTimedText(hash, std::bit_cast<std::uint32_t>(height));
    HashTimedText(hash, static_cast<std::uint32_t>(command.flags));
    HashTimedText(hash, static_cast<std::uint32_t>(command.horizontalAlignment));
    HashTimedText(hash, static_cast<std::uint32_t>(command.verticalAlignment));
    return hash == 0 ? 1 : hash;
}

std::uint64_t TimedTextSpriteKey(const TimedTextRenderCommand& command,
    const float width, const float height, const float fontSize, const float outline,
    const float shadowX, const float shadowY) noexcept {
    auto hash = TimedTextLayoutKey(command, width, height, fontSize);
    HashTimedText(hash, command.foregroundArgb);
    HashTimedText(hash, command.outlineArgb);
    HashTimedText(hash, command.shadowArgb);
    HashTimedText(hash, std::bit_cast<std::uint32_t>(outline));
    HashTimedText(hash, std::bit_cast<std::uint32_t>(shadowX));
    HashTimedText(hash, std::bit_cast<std::uint32_t>(shadowY));
    return hash == 0 ? 1 : hash;
}

struct TimedTextEffectExtents {
    float left = 0, top = 0, right = 0, bottom = 0;
};

TimedTextEffectExtents DescribeTimedTextEffects(const float outline,
    const float shadowX, const float shadowY, const bool hasShadow,
    const bool softShadow = false) noexcept {
    TimedTextEffectExtents result{outline, outline, outline, outline};
    if (hasShadow) {
        if (softShadow) {
            const auto spread = std::max(std::abs(shadowX), std::abs(shadowY)) *
                TimedTextSoftShadowExtentFactor;
            result.left += spread; result.top += spread;
            result.right += spread; result.bottom += spread;
        } else {
            result.left += std::max(-shadowX, 0.0f);
            result.top += std::max(-shadowY, 0.0f);
            result.right += std::max(shadowX, 0.0f);
            result.bottom += std::max(shadowY, 0.0f);
        }
    }
    return result;
}

class TimedTextEffectRenderer final : public IDWriteTextRenderer {
public:
    TimedTextEffectRenderer(ID2D1Factory1* factory, ID2D1DeviceContext* context,
        ID2D1StrokeStyle* strokeStyle, ID2D1Brush* outlineBrush,
        ID2D1Brush* shadowBrush, const float outline,
        const float shadowX, const float shadowY, D2D1_RECT_F* inkBounds = nullptr) noexcept
        : factory_(factory), context_(context), strokeStyle_(strokeStyle),
          outlineBrush_(outlineBrush),
          shadowBrush_(shadowBrush), outline_(outline), shadowX_(shadowX), shadowY_(shadowY),
          inkBounds_(inkBounds) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (object == nullptr) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWritePixelSnapping) ||
            iid == __uuidof(IDWriteTextRenderer)) {
            *object = static_cast<IDWriteTextRenderer*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (remaining == 0) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* disabled) override {
        if (disabled == nullptr) return E_POINTER;
        *disabled = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* transform) override {
        if (transform == nullptr) return E_POINTER;
        D2D1_MATRIX_3X2_F value{};
        context_->GetTransform(&value);
        transform->m11 = value._11; transform->m12 = value._12;
        transform->m21 = value._21; transform->m22 = value._22;
        transform->dx = value._31; transform->dy = value._32;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixelsPerDip) override {
        if (pixelsPerDip == nullptr) return E_POINTER;
        *pixelsPerDip = 1.0f;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT baselineX, FLOAT baselineY,
        DWRITE_MEASURING_MODE measuringMode, const DWRITE_GLYPH_RUN* glyphRun,
        const DWRITE_GLYPH_RUN_DESCRIPTION* description, IUnknown*) override {
        if (glyphRun == nullptr || glyphRun->fontFace == nullptr || glyphRun->glyphCount == 0)
            return S_OK;
        if (shadowBrush_ != nullptr) {
            // Use the same glyph coverage path as text fill for the body of
            // the shadow, including fallback fonts and complex CJK contours.
            context_->DrawGlyphRun(D2D1::Point2F(baselineX + shadowX_, baselineY + shadowY_),
                glyphRun, description, shadowBrush_, measuringMode);
        }
        if (inkBounds_ == nullptr && (outline_ <= 0.0f || (shadowBrush_ == nullptr && outlineBrush_ == nullptr)))
            return S_OK;
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory_->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return E_FAIL;
        const auto outlineResult = glyphRun->fontFace->GetGlyphRunOutline(glyphRun->fontEmSize,
            glyphRun->glyphIndices, glyphRun->glyphAdvances, glyphRun->glyphOffsets,
            glyphRun->glyphCount, glyphRun->isSideways,
            (glyphRun->bidiLevel & 1u) != 0, sink.Get());
        const auto closeResult = sink->Close();
        if (FAILED(outlineResult) || FAILED(closeResult)) return E_FAIL;
        if (inkBounds_ != nullptr) {
            D2D1_RECT_F bounds{};
            const auto result = path->GetWidenedBounds(outline_ * 2.0f, strokeStyle_,
                D2D1::Matrix3x2F::Translation(baselineX, baselineY), &bounds);
            if (FAILED(result)) return result;
            inkBounds_->left = std::min(inkBounds_->left, bounds.left);
            inkBounds_->top = std::min(inkBounds_->top, bounds.top);
            inkBounds_->right = std::max(inkBounds_->right, bounds.right);
            inkBounds_->bottom = std::max(inkBounds_->bottom, bounds.bottom);
            return S_OK;
        }
        if (shadowBrush_ != nullptr) {
            DrawStroke(path.Get(), baselineX + shadowX_, baselineY + shadowY_, shadowBrush_);
        }
        if (outlineBrush_ != nullptr) {
            DrawStroke(path.Get(), baselineX, baselineY, outlineBrush_);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT,
        const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT,
        const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*,
        BOOL, BOOL, IUnknown*) override { return S_OK; }

private:
    void DrawStroke(ID2D1Geometry* path, const float x, const float y, ID2D1Brush* brush) noexcept {
        ComPtr<ID2D1TransformedGeometry> transformed;
        if (FAILED(factory_->CreateTransformedGeometry(path,
            D2D1::Matrix3x2F::Translation(x, y), &transformed))) return;
        // A centered 2x stroke leaves outline_ pixels visible outside the glyph.
        context_->DrawGeometry(transformed.Get(), brush, outline_ * 2.0f, strokeStyle_);
    }

    std::atomic<ULONG> references_{1};
    ID2D1Factory1* factory_;
    ID2D1DeviceContext* context_;
    ID2D1StrokeStyle* strokeStyle_;
    ID2D1Brush* outlineBrush_;
    ID2D1Brush* shadowBrush_;
    float outline_;
    float shadowX_;
    float shadowY_;
    D2D1_RECT_F* inkBounds_;
};
}

FFFResult EvaluateVideoColorTransform(FFF3FPColorTransform& transform) noexcept {
    if (transform.size < sizeof(transform) || transform.version != 20 ||
        transform.colorMode > FFF3FPColorMode::MapToHdr ||
        // source2020 is a gamut switch: 0 = Rec.709, 1 = Rec.2020, 2 = P3.
        transform.transfer > FFF3FPColorTransfer::Hlg || transform.source2020 > 2 ||
        !std::isfinite(transform.inputRed) || !std::isfinite(transform.inputGreen) ||
        !std::isfinite(transform.inputBlue) || !std::isfinite(transform.sdrPeakNits) ||
        transform.sdrPeakNits <= 0.0f || !std::isfinite(transform.sourcePeakNits) ||
        transform.sourcePeakNits <= 0.0f || transform.sourcePeakNits > 10000.0f ||
        !std::isfinite(transform.paperWhiteNits) || transform.paperWhiteNits <= 0.0f)
        return FFFResult::InvalidArgument;

    Float3 rgb{transform.inputRed, transform.inputGreen, transform.inputBlue};
    if (transform.colorMode != FFF3FPColorMode::RawHdrAsSdr) {
        if (transform.colorMode == FFF3FPColorMode::MapToSdr &&
            transform.transfer == FFF3FPColorTransfer::SdrBt709) {
            // Only Rec.2020 is folded here. A P3 source keeps its current
            // Rec.709 passthrough on the SDR chain: folding P3 into Rec.709 is a
            // separate decision, not something this switch silently enables.
            if (transform.source2020 == 1) {
                rgb = {Bt709ToLinear(rgb.r), Bt709ToLinear(rgb.g), Bt709ToLinear(rgb.b)};
                Convert2020To709(rgb.r, rgb.g, rgb.b);
                rgb = {LinearToBt709(rgb.r), LinearToBt709(rgb.g), LinearToBt709(rgb.b)};
            }
        } else {
            Float3 nits{};
            if (transform.transfer == FFF3FPColorTransfer::Pq)
                nits = {PqToNits(rgb.r), PqToNits(rgb.g), PqToNits(rgb.b)};
            else if (transform.transfer == FFF3FPColorTransfer::Hlg)
                nits = HlgToNits(rgb);
            else
                nits = {Bt709ToLinear(rgb.r) * transform.paperWhiteNits,
                    Bt709ToLinear(rgb.g) * transform.paperWhiteNits,
                    Bt709ToLinear(rgb.b) * transform.paperWhiteNits};

            if (transform.colorMode == FFF3FPColorMode::MapToHdr) {
                // The HDR swap chain is FP16 scRGB (linear Rec.709, 1.0 =
                // 80 nits). Keep this diagnostic in the same contract as the
                // production shader instead of returning the legacy PQ code.
                if (transform.source2020 == 1)
                    Convert2020To709(nits.r, nits.g, nits.b);
                else if (transform.source2020 == 2)
                    ConvertP3To709(nits.r, nits.g, nits.b);
                // No clamping - same contract as the production shader: P3
                // sources legitimately produce negative components and the FP16
                // scRGB swap chain carries them.
                rgb = {nits.r / 80.0f, nits.g / 80.0f, nits.b / 80.0f};
            } else {
                if (transform.source2020 == 0) Convert709To2020(nits.r, nits.g, nits.b);
                nits = MapHdrToSdr(nits, transform.sourcePeakNits,
                    transform.sdrPeakNits);
                Convert2020To709(nits.r, nits.g, nits.b);
                rgb = {LinearToBt709(nits.r / transform.sdrPeakNits),
                    LinearToBt709(nits.g / transform.sdrPeakNits),
                    LinearToBt709(nits.b / transform.sdrPeakNits)};
            }
        }
    }
    if (transform.colorMode == FFF3FPColorMode::MapToHdr) {
        transform.outputRed = rgb.r;
        transform.outputGreen = rgb.g;
        transform.outputBlue = rgb.b;
    } else {
        transform.outputRed = Clamp01(rgb.r);
        transform.outputGreen = Clamp01(rgb.g);
        transform.outputBlue = Clamp01(rgb.b);
    }
    return FFFResult::Success;
}

FFFResult EvaluateTimedTextRasterization(FFF3FPTimedTextRasterizationProbe& probe) noexcept {
    if (probe.size < sizeof(probe) || probe.version != 20 ||
        !std::isfinite(probe.outlineWidth) || probe.outlineWidth < 0.0f ||
        !std::isfinite(probe.shadowOffsetX) || !std::isfinite(probe.shadowOffsetY))
        return FFFResult::InvalidArgument;
    const auto extents = DescribeTimedTextEffects(probe.outlineWidth,
        probe.shadowOffsetX, probe.shadowOffsetY, true);
    probe.geometryStrokeWidth = probe.outlineWidth * 2.0f;
    probe.effectLeft = extents.left; probe.effectTop = extents.top;
    probe.effectRight = extents.right; probe.effectBottom = extents.bottom;
    constexpr float radiansToDegrees = 57.29577951308232f;
    probe.shadowAngleDegrees = std::atan2(probe.shadowOffsetY,
        probe.shadowOffsetX) * radiansToDegrees;
    probe.naturalSymmetricRendering = 1;
    probe.grayscaleAntialiasing = 1;
    probe.pixelSnappingDisabled = 1;
    probe.outlineIsExternal = 1;
    return FFFResult::Success;
}

// DirectWrite factory shared by the timed-text measurement entry points. Both of
// them used to call DWriteCreateFactory per invocation: the danmaku scheduler
// measures every item as it enters the screen, so a busy stream built one
// factory -- and with it a system font collection -- per danmaku, per frame,
// on the host's single danmaku worker thread. Shared factories are documented
// as safe to use from any thread for layout objects, which is all this does.
// The instance is process-lifetime on purpose: releasing it from a static
// destructor would race the render thread during shutdown.
IDWriteFactory* SharedTimedTextWriteFactory() noexcept {
    static std::once_flag onceFlag;
    static IDWriteFactory* factory = nullptr;
    std::call_once(onceFlag, []() noexcept {
        ComPtr<IDWriteFactory> created;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(created.GetAddressOf())))) return;
        factory = created.Detach();
    });
    return factory;
}

FFFResult MeasureTimedText(const char* textUtf8, const char* fontFamilyUtf8,
    const float fontSize, const FFF3FPTimedTextFlags flags, const float maxWidth,
    const float outlineWidth, const float shadowOffsetX, const float shadowOffsetY,
    const bool shadowEnabled, FFF3FPTimedTextMeasurement& measurement) noexcept {
    if (measurement.size < sizeof(measurement) || measurement.version != 20 ||
        textUtf8 == nullptr || fontFamilyUtf8 == nullptr ||
        !std::isfinite(fontSize) || fontSize <= 0.0f ||
        !std::isfinite(maxWidth) || maxWidth <= 0.0f ||
        !std::isfinite(outlineWidth) || outlineWidth < 0.0f ||
        !std::isfinite(shadowOffsetX) || !std::isfinite(shadowOffsetY))
        return FFFResult::InvalidArgument;
    std::wstring text, fontFamily;
    if (!TimedTextUtf8ToWide(textUtf8, text) || !TimedTextUtf8ToWide(fontFamilyUtf8, fontFamily) ||
        fontFamily.empty()) return FFFResult::InvalidArgument;
    try {
        auto* const factory = SharedTimedTextWriteFactory();
        if (factory == nullptr) return FFFResult::DeviceFailure;
        ComPtr<IDWriteTextLayout> layout;
        // First discover DirectWrite's natural single-line box, then constrain
        // the production-equivalent layout to that exact height before reading
        // overhangs. A large arbitrary layout height would make bottom overhang
        // relative to the wrong box and recreate the subtitle clipping bug.
        if (FAILED(CreateTimedTextLayout(factory, text, fontFamily, fontSize, flags,
            FFF3FPTimedTextAlignment::Center, FFF3FPTimedTextAlignment::Near,
            maxWidth, 65536.0f, &layout))) return FFFResult::DeviceFailure;
        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(layout->GetMetrics(&metrics)) || !std::isfinite(metrics.height) ||
            metrics.height <= 0.0f || FAILED(layout->SetMaxHeight(metrics.height)) ||
            FAILED(layout->GetMetrics(&metrics))) return FFFResult::DeviceFailure;
        DWRITE_OVERHANG_METRICS overhang{};
        if (FAILED(layout->GetOverhangMetrics(&overhang))) return FFFResult::DeviceFailure;
        const auto flagBits = static_cast<std::uint32_t>(flags);
        const auto softShadow = (flagBits &
            static_cast<std::uint32_t>(FFF3FPTimedTextFlags::SoftShadow)) != 0;
        const auto extents = DescribeTimedTextEffects(outlineWidth, shadowOffsetX,
            shadowOffsetY, shadowEnabled, softShadow);
        measurement.layoutHeight = metrics.height;
        measurement.visibleTop = metrics.top - std::max(overhang.top, 0.0f) - extents.top;
        measurement.visibleBottom = metrics.top + metrics.height +
            std::max(overhang.bottom, 0.0f) + extents.bottom;
        return FFFResult::Success;
    } catch (...) {
        return FFFResult::NativeFailure;
    }
}

FFFResult MeasureTimedTextWidth(const char* textUtf8, const char* fontFamilyUtf8,
    const float fontSize, const FFF3FPTimedTextFlags flags, float& width) noexcept {
    if (textUtf8 == nullptr || fontFamilyUtf8 == nullptr ||
        !std::isfinite(fontSize) || fontSize <= 0.0f) return FFFResult::InvalidArgument;
    std::wstring text, fontFamily;
    if (!TimedTextUtf8ToWide(textUtf8, text) || !TimedTextUtf8ToWide(fontFamilyUtf8, fontFamily) ||
        fontFamily.empty()) return FFFResult::InvalidArgument;
    try {
        auto* const factory = SharedTimedTextWriteFactory();
        if (factory == nullptr) return FFFResult::DeviceFailure;
        ComPtr<IDWriteTextLayout> layout;
        // No wrapping is used by all timed-text commands. A finite oversized
        // layout keeps DirectWrite's natural advance width available without
        // allowing a long information line to create a second line.
        if (FAILED(CreateTimedTextLayout(factory, text, fontFamily, fontSize, flags,
            FFF3FPTimedTextAlignment::Near, FFF3FPTimedTextAlignment::Near,
            65536.0f, 65536.0f, &layout))) return FFFResult::DeviceFailure;
        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(layout->GetMetrics(&metrics)))
            return FFFResult::DeviceFailure;
        const auto naturalWidth = std::max(metrics.width, metrics.widthIncludingTrailingWhitespace);
        if (!std::isfinite(naturalWidth) || naturalWidth < 0.0f)
            return FFFResult::NativeFailure;
        if (naturalWidth == 0.0f) {
            width = 0.0f;
            return FFFResult::Success;
        }
        // Overhang metrics are relative to the layout box. Read them once more
        // after constraining that box to the natural no-wrap width; querying a
        // 65536 DIP box makes an ordinary right overhang look like empty space.
        if (FAILED(layout->SetMaxWidth(naturalWidth))) return FFFResult::DeviceFailure;
        if (FAILED(layout->GetMetrics(&metrics))) return FFFResult::DeviceFailure;
        DWRITE_OVERHANG_METRICS overhang{};
        if (FAILED(layout->GetOverhangMetrics(&overhang)))
            return FFFResult::DeviceFailure;
        const auto advance = std::max(metrics.width, metrics.widthIncludingTrailingWhitespace);
        const auto left = std::max(0.0f, overhang.left);
        const auto right = std::max(0.0f, overhang.right);
        const auto measured = advance + left + right;
        if (!std::isfinite(measured) || measured < 0.0f) return FFFResult::NativeFailure;
        width = measured;
        return FFFResult::Success;
    } catch (...) {
        return FFFResult::NativeFailure;
    }
}

// Process log sink, defined in 3FP/Api/PlayerApi.cpp and forwarded to the callback
// installed through FFF3FP_SetLogCallback. Declared here rather than included so the
// renderer keeps no dependency on the API translation unit; it is a plain C++ symbol
// instead of FFF3FP_API, so referencing it adds nothing to the DLL's export table.

PlayerVideoRenderer::PlayerVideoRenderer(std::function<void()> recoveryCallback) noexcept
    : window_(nullptr), device_(nullptr), context_(nullptr), swapChain_(nullptr),
      vertexShader_(nullptr), pixelShader_(nullptr), coverBackdropPixelShader_(nullptr),
      timedTextPixelShader_(nullptr), scalePixelShader_(nullptr), sampler_(nullptr),
      pointSampler_(nullptr), panoramaSampler_(nullptr), constants_(nullptr), scaleConstants_(nullptr),
      sourceTextures_{nullptr, nullptr, nullptr}, sourceViews_{nullptr, nullptr, nullptr},
      scaledVideoGeneration_(UINT64_MAX), scaledOutputWidth_(0), scaledOutputHeight_(0),
      scaledVideoSuperResolution_(false), scaledVideoTrueHdr_(false),
      scaledSourceViews_{nullptr, nullptr, nullptr},
      videoDevice_(nullptr), videoContext_(nullptr), videoProcessorEnumerator_(nullptr),
      videoProcessor_(nullptr), videoProcessorRenderTexture_(nullptr),
      superResolutionTexture_(nullptr), superResolutionViews_{nullptr, nullptr, nullptr},
      trueHdrTexture_(nullptr), trueHdrView_(nullptr),
      effectiveSourceViews_{nullptr, nullptr, nullptr},
      videoProcessorRenderTarget_(nullptr),
      coverBackdropTexture_(nullptr), coverBackdropView_(nullptr),
      coverBackdropSourceTexture_(nullptr), coverBackdropSourceTarget_(nullptr),
      timedTextTextures_{nullptr, nullptr, nullptr, nullptr},
      timedTextTargets_{nullptr, nullptr, nullptr, nullptr},
      timedTextViews_{nullptr, nullptr, nullptr, nullptr},
      timedTextPipelineQueries_{nullptr, nullptr, nullptr, nullptr},
      timedTextBlend_(nullptr),
      timedTextAtlasTexture_(nullptr), timedTextAtlasView_(nullptr),
      timedTextResourcesHdr_(false), timedTextAtlasHdr_(false),
      timedTextSpriteVertexShader_(nullptr), timedTextSpritePixelShader_(nullptr),
      timedTextSpriteInstanceBuffer_(nullptr), timedTextSpriteInstanceView_(nullptr),
      timedTextStrokeStyle_(nullptr),
      d2dFactory_(nullptr), d2dDevice_(nullptr), d2dContext_(nullptr),
      d2dCoverBackdropSource_(nullptr), d2dCoverBackdropTarget_(nullptr),
      coverBackdropBlurEffect_(nullptr),
      d2dTargets_{nullptr, nullptr, nullptr, nullptr},
      d2dAtlasTarget_(nullptr), d2dTimedTextShadowTarget_(nullptr),
      timedTextShadowBlurEffect_(nullptr),
      writeFactory_(nullptr), timedTextRenderingParams_(nullptr), scaler_(nullptr),
      swapWidth_(0), swapHeight_(0), swapHdr_(false), swapAllowTearing_(false), swapOutputBits_(8), sourceWidth_(0), sourceHeight_(0),
      sourceInputLayout_(UINT32_MAX), sourceBitDepth_(0),
      sourceChromaWidthShift_(0), sourceChromaHeightShift_(0),
      sourceExternal_(false), sourceCudaInterop_(false), sourceLimitedToNativeSize_(false),
      sourceCoverArt_(false),
      coverBackdropWidth_(0), coverBackdropHeight_(0),
      coverBackdropVideoGeneration_(0),
      coverBackdropAppliedBlurSettingsGeneration_(0),
      videoProcessorInputFormat_(DXGI_FORMAT_UNKNOWN),
      videoProcessorOutputFormat_(DXGI_FORMAT_UNKNOWN),
      videoProcessorInputColorSpace_(DXGI_COLOR_SPACE_CUSTOM),
      videoProcessorOutputColorSpace_(DXGI_COLOR_SPACE_CUSTOM), videoProcessorInputWidth_(0),
      videoProcessorInputHeight_(0), videoProcessorOutputWidth_(0),
      videoProcessorOutputHeight_(0), videoProcessorConfigurationFailed_(false),
      sourceColorSpace_(AVCOL_SPC_UNSPECIFIED), sourceChromaLocation_(AVCHROMA_LOC_UNSPECIFIED),
      sourceFullRange_(false), sourceInterlaced_(false),
      // The D3D11 VideoProcessor path has no caller in this tree, so the readout must
      // not start out claiming it: before the first draw the only mechanism that can
      // have run is the shader path, which is what DrawCachedVideo records.
      actualVideoScalingMode_(FFF3FPVideoScalingMode::Shader),
      scalingQuality_(FFF3FPVideoScalingQuality::HighQuality),
      requestedMode_(FFF3FPColorMode::MapToSdr), actualMode_(FFF3FPColorMode::MapToSdr),
      hdr10FallbackAllowed_(Hdr10FallbackRequested()),
      hdr10Output_(false),
      sdrPeakNits_(203.0f), hdrPeakNits_(0.0f),
      paperWhiteNits_(203.0f), sdrWhiteLevelNits_(0.0f), sourcePeakNits_(100.0f),
      viewZoomBits_(std::bit_cast<float>(1.0f)),
      sourceWideGamut_(false),
      viewPanXBits_(std::bit_cast<float>(0.0f)),
      viewPanYBits_(std::bit_cast<float>(0.0f)),
      projection360Enabled_(0),
      view360RedrawPending_(false),
      view360YawBits_(std::bit_cast<float>(0.0f)),
      view360PitchBits_(std::bit_cast<float>(0.0f)),
      view360FovYBits_(std::bit_cast<float>(90.0f)),
      timedTextThreadStop_(false), timedTextThreadRunning_(false),
      coverBackdropThreadStop_(false), coverBackdropRequestPending_(false),
      coverBackdropRequestGeneration_(0),
      presentationGeneration_(0), presentationFrameRate_(60.0f),
      timedTextRenderedSequences_{0, 0, 0, 0}, timedTextRenderedCommandCounts_{0, 0, 0, 0},
      timedTextRenderedHdrHighlights_{false, false, false, false},
      timedTextWidths_{0, 0, 0, 0}, timedTextHeights_{0, 0, 0, 0},
      timedTextPresentCounts_{0, 0, 0, 0},
      backBufferAcquisitionCount_(0),
      timedTextPipelineQueryInFlight_{false, false, false, false},
      timedTextCompositePixelInvocations_{0, 0, 0, 0},
      hasCachedVideo_(false), videoGeneration_(0), presentedVideoGeneration_(0), countedVideoGeneration_(0),
      presentedVideoFrames_(0), coalescedVideoFrames_(0), swapChainPresents_(0),
      presentWait100ns_(0), deviceLockWait100ns_(0), softwareConvert100ns_(0), upload100ns_(0),
      uploadMapWait100ns_(0), uploadCopy100ns_(0), downscaleResample100ns_(0), scalePassCount_(0),
      uploadCount_(0), uploadCopyBytes_(0), uploadPath_(0),
      playbackWorkPending_(0),
      interactiveMove_(false),
      lyricsLayoutEnabled_(false),
      subtitleOverlayEnabled_(false),
      subtitleOverlayCanvasWidth_(0),
      subtitleOverlayCanvasHeight_(0),
      coverBackdropBlurRadiusBits_(std::bit_cast<std::uint32_t>(30.0f)),
      coverBackdropBlurPasses_(3), coverBackdropDownsampleFactor_(4),
      coverBackdropTintArgb_(0x78000000u),
      coverRegionWidthPercentageBits_(std::bit_cast<std::uint32_t>(50.0f)),
      lyricsRegionWidthPercentageBits_(std::bit_cast<std::uint32_t>(50.0f)),
      coverLeftPaddingPercentageBits_(std::bit_cast<std::uint32_t>(7.5f)),
      coverRightPaddingPercentageBits_(std::bit_cast<std::uint32_t>(0.0f)),
      coverVerticalPaddingPercentageBits_(std::bit_cast<std::uint32_t>(7.5f)),
      coverBackdropBlurSettingsGeneration_(1),
      deviceRecoveryRequested_(false), recoveryCallback_(std::move(recoveryCallback)),
       hdrMonitor_(nullptr), hdrSupportValid_(false), hdrSupported_(false),
      forceHdrOutput_(false), sdrScRgbMode_(0),
      hdrSupportCheckedAt_(std::chrono::steady_clock::time_point::min()),
      hdrSwapChainRejected_(false),
      timedTextAtlasX_(0), timedTextAtlasY_(0), timedTextAtlasRowHeight_(0),
      timedTextAtlasSize_(0), timedTextSpriteInstanceCapacity_(0),
      timedTextSpriteCacheHits_(0), timedTextSpriteCacheMisses_(0) {
    vrrRequested_.store(ResolveVrrRequested(), std::memory_order_release);
    vrrWatchdogEnabled_.store(ResolveVrrWatchdogEnabled(), std::memory_order_release);
}

PlayerVideoRenderer::~PlayerVideoRenderer() { Close(); }

FFFResult PlayerVideoRenderer::SetWindow(const HWND window) noexcept {
    std::lock_guard deviceLock(deviceMutex_);
    if (window != nullptr && !IsWindow(window)) return FFFResult::InvalidArgument;
    const auto monitor = window != nullptr
        ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;
    if (window == window_ && (swapChain_ != nullptr || window == nullptr) &&
        monitor == outputMonitor_.load(std::memory_order_acquire)) {
        // The same HWND can move between monitors while the player remains
        // open. Refresh the pacing contract and wake the presenter so a
        // 120 Hz monitor is picked up without rebuilding the media session.
        // A missing chain is NOT the same-HWND fast path: device-loss recovery
        // (ReleaseDeviceObjects) and renderer teardown release the swap chain
        // while keeping window_, so re-binding that same HWND must fall through
        // and rebuild it -- otherwise the session is stranded headless with a
        // window handle it believes is bound (black video, dead text layers).
        const auto detectedRefresh = DetectDisplayRefreshRate(window_);
        {
            std::lock_guard lock(timedTextMutex_);
            presentationFrameRate_.store(detectedRefresh, std::memory_order_release);
            ++presentationGeneration_;
        }
        timedTextCondition_.notify_one();
        return FFFResult::Success;
    }
    {
        std::lock_guard presentLock(presentMutex_);
        RebindSwapChainToMonitor(monitor);
    }
    window_ = window;
    const auto detectedRefresh = DetectDisplayRefreshRate(window_);
    presentationFrameRate_.store(detectedRefresh, std::memory_order_release);
    // Probe output capability lazily on the worker. HDR, wide gamut and
    // high-bit-depth Auto SDR use the same gate as SetColorMode/EnsureSwapChain.
    if (requestedMode_ == FFF3FPColorMode::MapToHdr) {
        const auto wantsHdrPath = WantsScRgbPresentationPath(sourceBitDepth_);
        actualMode_ = wantsHdrPath ? FFF3FPColorMode::MapToHdr :
            FFF3FPColorMode::MapToSdr;
        try { std::lock_guard fallbackLock(fallbackMutex_);
            fallbackReason_ = wantsHdrPath ? std::string{} :
                "True HDR output is only available for HDR or wide-gamut sources.";
        } catch (...) {}
        if (!wantsHdrPath)
            NoteRendererDiagnostic(RendererNoticeHdrDemoted,
                "HDR 输出降级：当前片源不是 HDR/广色域，改用 SDR 输出");
    }
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::SetPreferredAdapterIndex(const std::int32_t index) noexcept {
    if (index < -1 || index > 15) return FFFResult::InvalidArgument;
    std::lock_guard deviceLock(deviceMutex_);
    preferredAdapterIndex_.store(index, std::memory_order_release);
    // Adapter preference takes effect at the next device creation.
    return FFFResult::Success;
}

void PlayerVideoRenderer::SetRenderBackend(const std::uint32_t backend) noexcept {
    // Only called from Idle. A new explicit selection clears a prior fallback.
    std::lock_guard lock(deviceMutex_);
    if (requestedBackend_.load() != backend || (backend == 1 && d3d12Rejected_))
        ReleaseDeviceObjects();
    requestedBackend_.store(backend);
    d3d12Rejected_.store(false);
    d3d12FallbackReason_.store(0, std::memory_order_release);
}

void PlayerVideoRenderer::SetInteractiveMove(const bool enabled) noexcept {
    interactiveMove_.store(enabled, std::memory_order_release);
}

FFFResult PlayerVideoRenderer::SetScalingQuality(
    const FFF3FPVideoScalingQuality quality) noexcept {
    if (quality > FFF3FPVideoScalingQuality::HighQuality)
        return FFFResult::InvalidArgument;
    std::lock_guard deviceLock(deviceMutex_);
    if (scalingQuality_ == quality) return FFFResult::Success;
    scalingQuality_ = quality;
    scaledVideoGeneration_.store(UINT64_MAX, std::memory_order_release);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::SetViewTransform(const float zoom,
    const float panX, const float panY) noexcept {
    if (!std::isfinite(zoom) || zoom <= 0.0f || !std::isfinite(panX) || !std::isfinite(panY))
        return FFFResult::InvalidArgument;
    std::lock_guard viewLock(viewMutex_);
    const auto imageMode = publishedSourceImageMode_.load(std::memory_order_acquire);
    const auto zoomClamped = std::clamp(zoom, imageMode ? 1.0f : 0.05f,
        imageMode ? 32.0f : 64.0f);
    const auto panXClamped = zoomClamped == 1.0f ? 0.0f : std::clamp(panX, -1.0f, 1.0f);
    const auto panYClamped = zoomClamped == 1.0f ? 0.0f : std::clamp(panY, -1.0f, 1.0f);
    viewZoomBits_.store(std::bit_cast<float>(zoomClamped), std::memory_order_relaxed);
    viewPanXBits_.store(std::bit_cast<float>(panXClamped), std::memory_order_relaxed);
    viewPanYBits_.store(std::bit_cast<float>(panYClamped), std::memory_order_relaxed);
    return FFFResult::Success;
}

void PlayerVideoRenderer::ViewTransform(float& zoom, float& panX, float& panY) const noexcept {
    // Read back in one place so a host that zooms through ZoomViewAt can keep its own
    // cached zoom in step without a second API to query the anchor result.
    zoom = std::bit_cast<float>(viewZoomBits_.load(std::memory_order_relaxed));
    panX = std::bit_cast<float>(viewPanXBits_.load(std::memory_order_relaxed));
    panY = std::bit_cast<float>(viewPanYBits_.load(std::memory_order_relaxed));
}

FFFResult PlayerVideoRenderer::ImageZoom(float& zoom, float& minimum,
    float& maximum) const noexcept {
    std::lock_guard viewLock(viewMutex_);
    const auto sourceExtent = publishedSourceExtent_.load(std::memory_order_acquire);
    const auto sourceWidth = static_cast<std::uint32_t>(sourceExtent >> 32);
    const auto sourceHeight = static_cast<std::uint32_t>(sourceExtent);
    if (!publishedSourceImageMode_.load(std::memory_order_acquire) ||
        sourceWidth == 0 || sourceHeight == 0)
        return FFFResult::InvalidState;
    const auto swapAxes = (viewRotation_.load(std::memory_order_acquire) & 1u) != 0;
    const auto width = swapAxes ? sourceHeight : sourceWidth;
    const auto height = swapAxes ? sourceWidth : sourceHeight;
    const auto swapExtent = publishedSwapExtent_.load(std::memory_order_acquire);
    const auto swapWidth = std::max(1u, static_cast<std::uint32_t>(swapExtent >> 32));
    const auto swapHeight = std::max(1u, static_cast<std::uint32_t>(swapExtent));
    const auto fitted = CalculateVideoDestination(width, height,
        swapWidth, swapHeight, true);
    minimum = static_cast<float>(fitted.width) / static_cast<float>(width);
    maximum = minimum * 32.0f;
    zoom = minimum * viewZoomBits_.load(std::memory_order_relaxed);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::ZoomViewAt(const float factor,
    const float anchorX, const float anchorY, float* const resultingZoom) noexcept {
    if (!std::isfinite(factor) || factor <= 0.0f ||
        !std::isfinite(anchorX) || !std::isfinite(anchorY) ||
        anchorX < 0.0f || anchorX > 1.0f || anchorY < 0.0f || anchorY > 1.0f)
        return FFFResult::InvalidArgument;
    std::lock_guard viewLock(viewMutex_);

    // Keep the point under the cursor fixed while the scale changes. A host doing this
    // itself would have to reconstruct the fitted box, the zoomed box and the pan
    // mapping, all of which live here -- and getting the arithmetic subtly wrong is what
    // makes wheel zoom feel like it drifts. The work is the same computation the draw
    // path already performs, so the result stays consistent with what is on screen.
    const auto sourceExtent = publishedSourceExtent_.load(std::memory_order_acquire);
    const auto sourceWidth = static_cast<std::uint32_t>(sourceExtent >> 32);
    const auto sourceHeight = static_cast<std::uint32_t>(sourceExtent);
    const auto swapExtent = publishedSwapExtent_.load(std::memory_order_acquire);
    const auto previousZoom = std::bit_cast<float>(viewZoomBits_.load(std::memory_order_relaxed));
    const auto previousPanX = std::bit_cast<float>(viewPanXBits_.load(std::memory_order_relaxed));
    const auto previousPanY = std::bit_cast<float>(viewPanYBits_.load(std::memory_order_relaxed));
    const auto nextZoom = std::clamp(previousZoom * factor, 0.05f, 64.0f);
    if (resultingZoom != nullptr) *resultingZoom = previousZoom;
    if (nextZoom == previousZoom) return FFFResult::Success;

    // The anchor is expressed in viewport space; convert it to a point in the source
    // picture using the geometry the last frame was drawn with.
    const auto swapWidth = std::max(1u, static_cast<std::uint32_t>(swapExtent >> 32));
    const auto swapHeight = std::max(1u, static_cast<std::uint32_t>(swapExtent));
    const auto layoutWidth = (viewRotation_.load(std::memory_order_acquire) & 1u) != 0
        ? sourceHeight : sourceWidth;
    const auto layoutHeight = (viewRotation_.load(std::memory_order_acquire) & 1u) != 0
        ? sourceWidth : sourceHeight;
    if (resultingZoom != nullptr) *resultingZoom = nextZoom;
    if (layoutWidth == 0 || layoutHeight == 0) return FFFResult::Success;
    const auto fitted = CalculateVideoDestination(
        layoutWidth, layoutHeight, swapWidth, swapHeight,
        publishedSourceLimitedToNativeSize_.load(std::memory_order_acquire) ||
            fitLimitToNative_.load(std::memory_order_acquire));
    const auto fittedWidth = static_cast<float>(fitted.width);
    const auto fittedHeight = static_cast<float>(fitted.height);
    if (resultingZoom != nullptr) *resultingZoom = nextZoom;
    if (fittedWidth <= 0.0f || fittedHeight <= 0.0f) return FFFResult::Success;

    const auto zoomedWidth = std::max(1.0f, fittedWidth * previousZoom);
    const auto zoomedHeight = std::max(1.0f, fittedHeight * previousZoom);
    const auto travelX = std::abs(zoomedWidth - fittedWidth);
    const auto travelY = std::abs(zoomedHeight - fittedHeight);
    if (travelX < 0.5f && travelY < 0.5f) {
        // Nothing to anchor against: the box does not move at this size.
        viewZoomBits_.store(std::bit_cast<float>(nextZoom), std::memory_order_relaxed);
        if (resultingZoom != nullptr) *resultingZoom = nextZoom;
        return FFFResult::Success;
    }

    // Where the anchor sits relative to the box centre *as currently drawn*. The box is
    // not at its fitted centre once pan is applied, so measuring from the fitted centre
    // alone misses the existing pan offset and the anchor slides on every step.
    const auto currentOffsetX = previousPanX * travelX * 0.5f;
    const auto currentOffsetY = previousPanY * travelY * 0.5f;
    const auto anchorPixelsX = anchorX * static_cast<float>(swapWidth);
    const auto anchorPixelsY = anchorY * static_cast<float>(swapHeight);
    const auto boxCentreX = static_cast<float>(fitted.x) + fittedWidth * 0.5f;
    const auto boxCentreY = static_cast<float>(fitted.y) + fittedHeight * 0.5f;
    // Displacement of the cursor from the drawn box centre, in screen pixels.
    const auto cursorFromDrawnCentreX = anchorPixelsX - (boxCentreX + currentOffsetX);
    const auto cursorFromDrawnCentreY = anchorPixelsY - (boxCentreY + currentOffsetY);

    // In the drawn box's own coordinates that same point is cursorFromDrawnCentre
    // regardless of scale, so after scaling the box by nextZoom / previousZoom the
    // required new pan follows directly.
    const auto scaleRatio = nextZoom / previousZoom;
    const auto nextZoomedWidth = std::max(1.0f, fittedWidth * nextZoom);
    const auto nextZoomedHeight = std::max(1.0f, fittedHeight * nextZoom);
    const auto nextTravelX = std::abs(nextZoomedWidth - fittedWidth);
    const auto nextTravelY = std::abs(nextZoomedHeight - fittedHeight);

    auto nextPanX = 0.0f;
    auto nextPanY = 0.0f;
    // 没有平移余量时归零，否则把中心补偿换算为归一化平移。
    if (nextTravelX > 0.5f)
        nextPanX = std::clamp((currentOffsetX + cursorFromDrawnCentreX * (1.0f - scaleRatio)) /
            (nextTravelX * 0.5f), -1.0f, 1.0f);
    if (nextTravelY > 0.5f)
        nextPanY = std::clamp((currentOffsetY + cursorFromDrawnCentreY * (1.0f - scaleRatio)) /
            (nextTravelY * 0.5f), -1.0f, 1.0f);

    viewZoomBits_.store(std::bit_cast<float>(nextZoom), std::memory_order_relaxed);
    viewPanXBits_.store(std::bit_cast<float>(nextPanX), std::memory_order_relaxed);
    viewPanYBits_.store(std::bit_cast<float>(nextPanY), std::memory_order_relaxed);
    if (resultingZoom != nullptr) *resultingZoom = nextZoom;
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::PanView(const float deltaX, const float deltaY) noexcept {
    if (!std::isfinite(deltaX) || !std::isfinite(deltaY))
        return FFFResult::InvalidArgument;
    std::lock_guard viewLock(viewMutex_);
    const auto zoom = viewZoomBits_.load(std::memory_order_relaxed);
    if (zoom <= 1.0f) return FFFResult::Success;
    const auto sourceExtent = publishedSourceExtent_.load(std::memory_order_acquire);
    const auto sourceWidth = static_cast<std::uint32_t>(sourceExtent >> 32);
    const auto sourceHeight = static_cast<std::uint32_t>(sourceExtent);
    const auto swapExtent = publishedSwapExtent_.load(std::memory_order_acquire);
    const auto swapAxes = (viewRotation_.load(std::memory_order_acquire) & 1u) != 0;
    const auto fitted = CalculateVideoDestination(
        swapAxes ? sourceHeight : sourceWidth, swapAxes ? sourceWidth : sourceHeight,
        std::max(1u, static_cast<std::uint32_t>(swapExtent >> 32)),
        std::max(1u, static_cast<std::uint32_t>(swapExtent)),
        publishedSourceLimitedToNativeSize_.load(std::memory_order_acquire) ||
            fitLimitToNative_.load(std::memory_order_acquire));
    // 使用缩放后的实际平移值及图片拟合尺寸，避免宿主覆盖光标缩放产生的偏移。
    const auto move = [zoom](std::atomic<float>& pan, const float delta,
        const std::uint32_t fittedSize) {
        const auto travel = static_cast<float>(fittedSize) * (zoom - 1.0f) * 0.5f;
        if (travel > 0.0f)
            pan.store(std::clamp(pan.load(std::memory_order_relaxed) + delta / travel,
                -1.0f, 1.0f), std::memory_order_relaxed);
    };
    move(viewPanXBits_, deltaX, fitted.width);
    move(viewPanYBits_, deltaY, fitted.height);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::SetViewRotation(
    const std::uint32_t quarterTurnsClockwise) noexcept {
    if (quarterTurnsClockwise > 3) return FFFResult::InvalidArgument;
    std::lock_guard viewLock(viewMutex_);
    if (viewRotation_.exchange(quarterTurnsClockwise, std::memory_order_acq_rel) ==
        quarterTurnsClockwise)
        return FFFResult::Success;
    // The fit box depends on the rotated aspect ratio, so the scaled-video cache
    // keyed on the old output size must be invalidated.
    scaledVideoGeneration_.store(UINT64_MAX, std::memory_order_release);
    return FFFResult::Success;
}

std::uint32_t PlayerVideoRenderer::ViewRotation() const noexcept {
    return viewRotation_.load(std::memory_order_acquire);
}

FFFResult PlayerVideoRenderer::SetFitLimitToNative(const bool enable) noexcept {
    // Opt in to "the fit box never exceeds the source's native size". With it on,
    // zoom == 1 is pixel-exact 1:1 and the zoom factor *is* the screen:video pixel
    // ratio; by default the picture is fitted to the window, so zoom is relative to
    // that box and carries no absolute meaning.
    // Separate from Render()'s per-frame limitToNativeSize on purpose: that one is
    // only refreshed by the decode thread, so a paused session would keep the old
    // geometry until the next frame. This flips on the next present.
    // Trivial atomic publish; no device geometry is touched here. Redraw() (the
    // caller's follow-up) decides whether a present is needed.
    fitLimitToNative_.store(enable, std::memory_order_release);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::SetSdrScRgbMode(const std::uint32_t mode) noexcept {
    if (mode > 1) return FFFResult::InvalidArgument;
    std::lock_guard deviceLock(deviceMutex_);
    // Changing the policy re-evaluates the gate on the next present: the mode is
    // recomputed by EnsureSwapChain, so no swap chain is torn down here.
    auto effective = mode;
    // Measurement gate: FFF3FP_SDR_SCRGB=0/1 overrides the caller's policy so both
    // output tiers run against one binary. Unset (or anything else) means no override,
    // so the shipped default decides.
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, "FFF3FP_SDR_SCRGB") == 0 && buffer != nullptr) {
        const std::string value(buffer);
        free(buffer);
        if (value == "0") effective = 0;
        else if (value == "1") effective = 1;
    }
    sdrScRgbMode_ = effective;
    hdrSupportCheckedAt_ = std::chrono::steady_clock::time_point::min();
    hdrSwapChainRejected_ = false;
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::SetColorMode(const FFF3FPColorMode mode, const float sdrPeakNits,
    const float hdrPeakNits, const float paperWhiteNits, const bool forceHdrOutput) noexcept {
    std::lock_guard deviceLock(deviceMutex_);
    if (mode > FFF3FPColorMode::MapToHdr || !std::isfinite(sdrPeakNits) || sdrPeakNits <= 0.0f ||
        !std::isfinite(hdrPeakNits) || hdrPeakNits < 0.0f || hdrPeakNits > 10000.0f ||
        !std::isfinite(paperWhiteNits) || paperWhiteNits <= 0.0f) return FFFResult::InvalidArgument;
    requestedMode_ = mode;
    ReleaseScaleResources();
    sdrPeakNits_ = sdrPeakNits;
    // Zero selects the current display's reported peak. Positive values are a
    // future user setting and intentionally override the monitor descriptor.
    hdrPeakNits_ = hdrPeakNits;
    paperWhiteNits_ = paperWhiteNits;
    forceHdrOutput_ = forceHdrOutput;
    try { std::lock_guard fallbackLock(fallbackMutex_); fallbackReason_.clear(); } catch (...) {}
    actualMode_ = requestedMode_;
    hdrSupportCheckedAt_ = std::chrono::steady_clock::time_point::min();
    hdrSwapChainRejected_ = false;
    // Probe capability at swap-chain creation. HDR, wide gamut and high-bit-depth
    // Auto SDR need scRGB; the SDR swap chain cannot retain their range.
    if (requestedMode_ == FFF3FPColorMode::MapToHdr && !WantsScRgbPresentationPath(sourceBitDepth_)) {
        actualMode_ = FFF3FPColorMode::MapToSdr;
        try { std::lock_guard fallbackLock(fallbackMutex_);
            fallbackReason_ = "True HDR output is only available for HDR or wide-gamut sources.";
        } catch (...) {}
        NoteRendererDiagnostic(RendererNoticeHdrDemoted,
            "HDR 输出降级：当前片源不是 HDR/广色域，改用 SDR 输出");
    } else if (requestedMode_ == FFF3FPColorMode::MapToHdr && !OutputSupportsHdr()) {
        // The request is valid in principle, but this window's current output
        // cannot carry an HDR swap chain. Demote at the same point the SDR-only
        // source policy does, instead of letting ActualColorMode() claim HDR
        // until the first Present fails.
        actualMode_ = FFF3FPColorMode::MapToSdr;
        try { std::lock_guard fallbackLock(fallbackMutex_);
            fallbackReason_ = "The target display or Windows Advanced Color mode does not support true HDR output.";
        } catch (...) {}
        NoteRendererDiagnostic(RendererNoticeHdrDemoted,
            "HDR 输出降级：显示器或系统未开启高级色彩模式，改用 SDR 输出");
    }
    // hdrPeakNits_ is an output-display override, never the source mastering
    // peak. SDR callers pass zero; source peak metadata is configured per frame.
    hdrProcessor_.SetTargetPeakOverride(hdrPeakNits_);
    if (hasCachedVideo_) {
        cachedVideoSettings_.sdrPeak = sdrPeakNits_;
        cachedVideoSettings_.paperWhite = EffectivePaperWhiteNits();
        cachedVideoSettings_.targetPeak = hdrProcessor_.State().targetPeakNits;
        if (d3d12_) hdrInputsDirty_.store(true, std::memory_order_release);
    }
    const bool hdr = actualMode_ == FFF3FPColorMode::MapToHdr;
    const auto outputBits = PreferredOutputBitDepth(sourceBitDepth_, hdr);
    if (swapChain_ != nullptr && (swapHdr_ != hdr || swapOutputBits_ != outputBits)) {
        // Present and swap-chain reconfiguration must never overlap; hold
        // presentMutex_ across the rewrite like the render paths do.
        std::lock_guard presentLock(presentMutex_);
        const auto result = ReconfigureSwapChain(hdr, outputBits, sourceBitDepth_);
        if (result != FFFResult::Success) return result;
    }
    if (swapHdr_) SetHdrMetadata();
    return FFFResult::Success;
}

void PlayerVideoRenderer::ConfigureHdrStream(const AVCodecParameters* parameters) noexcept {
    // Widened primaries are a property of the stream, not of the transfer
    // function, and they decide whether an SDR swap chain can hold the picture
    // at all. Record them here: the colour mode may be selected before any
    // frame has been decoded.
    const auto primaries = parameters != nullptr ?
        parameters->color_primaries : AVCOL_PRI_UNSPECIFIED;
    sourceWideGamut_.store(primaries == AVCOL_PRI_BT2020 ||
        primaries == AVCOL_PRI_SMPTE431 || primaries == AVCOL_PRI_SMPTE432,
        std::memory_order_release);
    hdrProcessor_.ConfigureStream(parameters);
}

FFFResult PlayerVideoRenderer::ForceSdrOutputForSdrSource() noexcept {
    std::lock_guard deviceLock(deviceMutex_);
    requestedMode_ = FFF3FPColorMode::MapToSdr;
    actualMode_ = FFF3FPColorMode::MapToSdr;
    if (swapChain_ != nullptr && swapHdr_) {
        // Same invariant as SetColorMode: hold presentMutex_ across the rewrite.
        std::lock_guard presentLock(presentMutex_);
        const auto result = ReconfigureSwapChain(false,
            PreferredOutputBitDepth(sourceBitDepth_, false), sourceBitDepth_);
        if (result != FFFResult::Success) return result;
    }
    try { std::lock_guard fallbackLock(fallbackMutex_); fallbackReason_.clear(); } catch (...) {}
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::PrewarmDevice() noexcept {
    std::lock_guard deviceLock(deviceMutex_);
    return EnsureDevice();
}

namespace {
void ForwardD3D12DiagnosticNotice(void* const context, const char* const message) noexcept {
    static_cast<PlayerVideoRenderer*>(context)->AppendDiagnosticNotice(message);
}
}

FFFResult PlayerVideoRenderer::EnsureDevice() noexcept {
    if (d3d12_ || device_) return FFFResult::Success;
    if (!renderAdapter_) {
        ComPtr<IDXGIFactory6> factory;
        ComPtr<IDXGIAdapter1> selected;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            const auto preferred = preferredAdapterIndex_.load(std::memory_order_acquire);
            if (preferred >= 0) factory->EnumAdapters1(static_cast<UINT>(preferred), &selected);
            if (!selected && window_ && IsWindow(window_)) {
                const auto monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
                for (UINT i = 0; !selected; ++i) {
                    ComPtr<IDXGIAdapter1> adapter;
                    if (FAILED(factory->EnumAdapters1(i, &adapter))) break;
                    for (UINT j = 0;; ++j) {
                        ComPtr<IDXGIOutput> output;
                        if (FAILED(adapter->EnumOutputs(j, &output))) break;
                        DXGI_OUTPUT_DESC desc{};
                        if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
                            selected = std::move(adapter);
                            break;
                        }
                    }
                }
            }
            if (!selected) factory->EnumAdapters1(0, &selected);
        }
        renderAdapter_ = selected.Detach();
    }
    DXGI_ADAPTER_DESC1 desc{};
    if (renderAdapter_ && SUCCEEDED(renderAdapter_->GetDesc1(&desc))) {
        dedicatedVideoMemoryBytes_.store(desc.DedicatedVideoMemory, std::memory_order_release);
        nvidiaAdapter_.store(desc.VendorId == FFF3FP::NvidiaVideo::NvidiaVendorId, std::memory_order_release);
    }
    uploadRingUnavailable_.store(false, std::memory_order_release);
    if (WantsD3D12()) {
        auto dx12 = std::unique_ptr<D3D12VideoRenderer>(new (std::nothrow) D3D12VideoRenderer);
        const HRESULT hr = dx12 ? dx12->Initialize(renderAdapter_) : E_OUTOFMEMORY;
        if (SUCCEEDED(hr)) {
            dx12->SetDiagnosticSink(&ForwardD3D12DiagnosticNotice, this);
            d3d12_ = std::move(dx12);
            return FFFResult::Success;
        }
        // The host explicitly selected the D3D12 backend: report the D3D12
        // failure instead of silently falling back to D3D11, so the user sees
        // that the error is a D3D12 one and can retry or choose D3D11 themselves.
        d3d12Rejected_.store(true, std::memory_order_release);
        d3d12FallbackReason_.store(hr, std::memory_order_release);
        std::ostringstream message;
        message << "D3D12 playback device initialization failed (HRESULT 0x"
                << std::hex << static_cast<std::uint32_t>(hr)
                << "). D3D11 fallback is disabled; select the D3D11 backend to compare.";
        SetError(message.str());
        return FFFResult::DeviceFailure;
    }
    return EnsureD3D11Device();
}

// A D3D11 device owns one immediate context, so two renderers must not use the
// same device at the same time: their bindings would interleave.  Keep one idle
// device instead and hand it to the next renderer only after the previous owner
// has released every resource.  This removes the driver's 200-330 ms device
// creation from a second PlayerSession (the common "new session per file" host
// flow) without serializing nine concurrent routes.
struct IdleD3D11Device {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    LUID luid{};
};

std::mutex IdleD3D11Mutex;
std::vector<IdleD3D11Device> IdleD3D11Devices;
constexpr std::size_t MaxIdleD3D11Devices = 1;

bool DeviceAdapterLuid(ID3D11Device* device, LUID* out) noexcept {
    if (device == nullptr || out == nullptr) return false;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || !dxgi) return false;
    if (FAILED(dxgi->GetAdapter(&adapter)) || !adapter) return false;
    if (FAILED(adapter->GetDesc(&desc))) return false;
    *out = desc.AdapterLuid;
    return true;
}

bool AcquireIdleD3D11Device(const LUID& luid,
    ID3D11Device** device, ID3D11DeviceContext** context) noexcept {
    if (device == nullptr || context == nullptr) return false;
    *device = nullptr;
    *context = nullptr;
    std::lock_guard lock(IdleD3D11Mutex);
    for (auto it = IdleD3D11Devices.begin(); it != IdleD3D11Devices.end();) {
        if (it->luid.HighPart != luid.HighPart || it->luid.LowPart != luid.LowPart ||
            it->device == nullptr || it->context == nullptr ||
            FAILED(it->device->GetDeviceRemovedReason())) {
            ReleaseCom(it->device);
            ReleaseCom(it->context);
            it = IdleD3D11Devices.erase(it);
            continue;
        }
        *device = it->device;
        *context = it->context;
        (*device)->AddRef();
        (*context)->AddRef();
        ReleaseCom(it->device);
        ReleaseCom(it->context);
        IdleD3D11Devices.erase(it);
        return true;
    }
    return false;
}

// Called after the renderer has released its swap chain, views and textures.
// The caller still owns its reference; only the pool's reference is added here.
void ReturnD3D11DeviceToPool(ID3D11Device* device, ID3D11DeviceContext* context) noexcept {
    if (device == nullptr || context == nullptr ||
        FAILED(device->GetDeviceRemovedReason())) return;
    LUID luid{};
    if (!DeviceAdapterLuid(device, &luid)) return;
    std::lock_guard lock(IdleD3D11Mutex);
    if (IdleD3D11Devices.size() >= MaxIdleD3D11Devices) return;
    IdleD3D11Device entry{};
    entry.device = device;
    entry.context = context;
    entry.luid = luid;
    device->AddRef();
    context->AddRef();
    IdleD3D11Devices.push_back(entry);
}

FFFResult PlayerVideoRenderer::EnsureD3D11Device() noexcept {
    if (device_) return FFFResult::Success;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    const bool hasAdapterLuid = renderAdapter_ != nullptr &&
        SUCCEEDED(renderAdapter_->GetDesc1(&adapterDesc));
    if (hasAdapterLuid &&
        AcquireIdleD3D11Device(adapterDesc.AdapterLuid, &device_, &context_)) {
        ComPtr<ID3D11Multithread> multithread;
        if (SUCCEEDED(context_->QueryInterface(IID_PPV_ARGS(&multithread))))
            multithread->SetMultithreadProtected(TRUE);
        return FFFResult::Success;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const auto hr = D3D11CreateDevice(renderAdapter_, renderAdapter_ ? D3D_DRIVER_TYPE_UNKNOWN :
        D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
        D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (FAILED(hr)) {
        SetError("Could not create the D3D11 playback device.");
        return FFFResult::DeviceFailure;
    }
    if (!renderAdapter_) {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)))
            (void)adapter->QueryInterface(IID_PPV_ARGS(&renderAdapter_));
    }
    ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(context_->QueryInterface(IID_PPV_ARGS(&multithread)))) multithread->SetMultithreadProtected(TRUE);
    return FFFResult::Success;
}

std::uint32_t PlayerVideoRenderer::PreferredOutputBitDepth(
    const std::uint32_t sourceBitDepth, const bool hdr) noexcept {
    // 16F scRGB is the preferred HDR contract whenever it can be established.
    // HDR10 is only entered by the explicit fallback path below, never here.
    return OutputBitDepthForSource(sourceBitDepth, hdr);
}

std::uint32_t PlayerVideoRenderer::ShaderColorMode() const noexcept {
    // A scoped screenshot re-render must use the SDR shader arm even when the
    // live swap chain is HDR. The request never changes the presentation mode.
    if (sdrReadback_) return 0u;
    // hdr10Output_ is the active-chain flag, not the fallback permission.
    return hdr10Output_ && actualMode_ == FFF3FPColorMode::MapToHdr
        ? 3u : static_cast<std::uint32_t>(actualMode_);
}

bool PlayerVideoRenderer::OutputSupportsHdr() noexcept {
    if (window_ == nullptr || !IsWindow(window_)) {
        hdrSupportValid_ = false;
        hdrMonitor_ = nullptr;
        hdrSupportCheckedAt_ = std::chrono::steady_clock::time_point::min();
        hdrSwapChainRejected_ = false;
        hdrSupported_ = false;
        hdrProcessor_.SetDisplayCapabilities({});
        return false;
    }
    const auto monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    const auto now = std::chrono::steady_clock::now();
    const auto previousMonitor = hdrMonitor_;
    const auto previousCapabilities = hdrProcessor_.State().display;
    const auto preservePrevious = hdrSupportValid_ && previousMonitor == monitor;
    const auto cachedUsable = [this](const HdrDisplayCapabilities&) noexcept {
        return forceHdrOutput_ || hdrSupported_;
    };
    if (!preservePrevious) hdrSwapChainRejected_ = false;
    // Display capability is re-probed periodically. Swap-chain rejection uses
    // longer backoff to avoid repeated rebuilds; policy/device/monitor changes reset it.
    if (preservePrevious && hdrSwapChainRejected_ &&
        now - hdrSupportCheckedAt_ < ScRgbChainRejectionBackoff)
        return false;
    hdrSwapChainRejected_ = false;
    if (preservePrevious && now - hdrSupportCheckedAt_ < HdrSupportProbeCacheDuration)
        return cachedUsable(previousCapabilities);
    hdrMonitor_ = monitor;
    hdrSupportValid_ = true;
    hdrSupportCheckedAt_ = now;
    hdrSupported_ = false;
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        if (preservePrevious) {
            hdrSupported_ = previousCapabilities.supported;
            hdrProcessor_.SetDisplayCapabilities(previousCapabilities);
            return cachedUsable(previousCapabilities);
        }
        hdrProcessor_.SetDisplayCapabilities({});
        return forceHdrOutput_;
    }
    for (UINT adapterIndex = 0;; ++adapterIndex) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(adapterIndex, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT outputIndex = 0;; ++outputIndex) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(outputIndex, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC description{};
            if (FAILED(output->GetDesc(&description)) || description.Monitor != monitor) continue;
            ComPtr<IDXGIOutput6> output6;
            DXGI_OUTPUT_DESC1 description1{};
            if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&description1))) {
                if (preservePrevious) {
                    hdrSupported_ = previousCapabilities.supported;
                    hdrProcessor_.SetDisplayCapabilities(previousCapabilities);
                    return cachedUsable(previousCapabilities);
                }
                hdrProcessor_.SetDisplayCapabilities({});
                return forceHdrOutput_;
            }
            hdrSupported_ = description1.BitsPerColor >= 10 &&
                (description1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                 description1.ColorSpace == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020);
            HdrDisplayCapabilities capabilities{hdrSupported_, description1.MinLuminance,
                description1.MaxLuminance, description1.MaxFullFrameLuminance};
            // AdvancedColorInfo reflects the active Windows HDR calibration
            // shown in Settings. Some drivers leave the DXGI luminance fields
            // empty even though Advanced Color is active.
            if (!ReadWindowsDisplayLuminance(monitor, capabilities) && preservePrevious &&
                previousCapabilities.maximumNits > 0.0f) {
                // AdvancedColorInfo can briefly fail while Windows reapplies HDR
                // calibration. Keep the last value for this same monitor instead
                // of dropping to the generic 1000-nit fallback.
                capabilities.minimumNits = previousCapabilities.minimumNits;
                capabilities.maximumNits = previousCapabilities.maximumNits;
                capabilities.maximumFullFrameNits = previousCapabilities.maximumFullFrameNits;
                capabilities.sdrWhiteLevelNits = previousCapabilities.sdrWhiteLevelNits;
            }
            // Partial success: WinRT luminance read fine but the SDR white level
            // came back 0/failed (driver transient). Keep the last known value
            // instead of dropping EffectivePaperWhiteNits() to the 80-nit
            // fallback mid-playback (visible brightness jump).
            if (capabilities.sdrWhiteLevelNits <= 0.0f && preservePrevious)
                capabilities.sdrWhiteLevelNits = previousCapabilities.sdrWhiteLevelNits;
            hdrProcessor_.SetDisplayCapabilities(capabilities);
            // SDR content brightness anchors an SDR picture presented on the
            // scRGB chain, so keep it in step with the capability probe.
            sdrWhiteLevelNits_ = capabilities.sdrWhiteLevelNits;
            if (sdrWhiteLevelNits_ <= 0.0f) {
                // The WinRT path did not report it (older Windows, brief
                // re-init): DISPLAYCONFIG carries the same value.
                float displayConfigNits = 0.0f;
                if (ReadSdrWhiteLevelDisplayConfig(monitor, displayConfigNits))
                    sdrWhiteLevelNits_ = displayConfigNits;
            }
            // Several TVs correctly expose the active 10-bit/PQ desktop but
            // leave every luminance field at zero. The HDR processor already
            // owns a conservative 1000-nit fallback for that case, so missing
            // luminance must not block the actual scRGB swap-chain attempt.
            return forceHdrOutput_ || hdrSupported_;
        }
    }
    if (preservePrevious) {
        hdrSupported_ = previousCapabilities.supported;
        hdrProcessor_.SetDisplayCapabilities(previousCapabilities);
        return cachedUsable(previousCapabilities);
    }
    hdrProcessor_.SetDisplayCapabilities({});
    return forceHdrOutput_;
}

bool PlayerVideoRenderer::OwnsD3D11Texture(ID3D11Texture2D* const texture) const noexcept {
    if (!texture) return false;
    ComPtr<ID3D11Device> source;
    texture->GetDevice(&source);
    std::lock_guard deviceLock(deviceMutex_);
    return source.Get() == device_;
}

bool PlayerVideoRenderer::OwnsD3D11TextureLocked(ID3D11Texture2D* const texture) const noexcept {
    if (!texture) return false;
    ComPtr<ID3D11Device> source;
    texture->GetDevice(&source);
    return source.Get() == device_;
}

std::int32_t PlayerVideoRenderer::DeviceAdapterIndex() const noexcept {
    std::lock_guard deviceLock(deviceMutex_);
    if (renderAdapter_ != nullptr) {
        DXGI_ADAPTER_DESC1 own{};
        if (FAILED(renderAdapter_->GetDesc1(&own))) return -1;
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return -1;
        for (UINT index = 0; index < 16; ++index) {
            ComPtr<IDXGIAdapter1> candidate;
            if (factory->EnumAdapters1(index, &candidate) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 description{};
            if (FAILED(candidate->GetDesc1(&description))) continue;
            if (description.AdapterLuid.HighPart == own.AdapterLuid.HighPart &&
                description.AdapterLuid.LowPart == own.AdapterLuid.LowPart)
                return static_cast<std::int32_t>(index);
        }
        return -1;
    }
    // No device yet: the host binds the final HWND after it opens a session, and
    // creating a device here would select the default adapter before the monitor
    // match could run. Resolve EnsureDevice's policy read-only instead. -1 means
    // unknown, which only costs a redundant candidate, never a wrong decision.
    const auto preferred = preferredAdapterIndex_.load(std::memory_order_acquire);
    if (preferred >= 0) return preferred;
    if (window_ == nullptr || !IsWindow(window_)) return -1;
    const auto monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return -1;
    for (UINT adapterIndex = 0; adapterIndex < 16; ++adapterIndex) {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(adapterIndex, &candidate) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT outputIndex = 0;; ++outputIndex) {
            ComPtr<IDXGIOutput> output;
            if (candidate->EnumOutputs(outputIndex, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC description{};
            if (SUCCEEDED(output->GetDesc(&description)) && description.Monitor == monitor)
                return static_cast<std::int32_t>(adapterIndex);
        }
    }
    return -1;
}

FFFResult PlayerVideoRenderer::CreateD3D11HardwareDeviceContext(AVBufferRef** output) noexcept {
    if (output == nullptr) return FFFResult::InvalidArgument;
    *output = nullptr;
    std::lock_guard deviceLock(deviceMutex_);
    const auto result = EnsureDevice();
    if (result != FFFResult::Success) return result;
    if (d3d12_) return FFFResult::NotSupported;
    auto* reference = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (reference == nullptr) return FFFResult::NativeFailure;
    auto* hardware = reinterpret_cast<AVHWDeviceContext*>(reference->data);
    auto* d3d = static_cast<AVD3D11VADeviceContext*>(hardware->hwctx);
    device_->AddRef();
    d3d->device = device_;
    d3d->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    if (av_hwdevice_ctx_init(reference) < 0) {
        av_buffer_unref(&reference);
        SetError("FFmpeg could not bind hardware decoding to the playback D3D11 device.");
        return FFFResult::NotSupported;
    }
    *output = reference;
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::CreateD3D12HardwareDeviceContext(AVBufferRef** output) noexcept {
    if (!output) return FFFResult::InvalidArgument;
    *output = nullptr;
    std::lock_guard lock(deviceMutex_);
    if (!WantsD3D12() || EnsureDevice() != FFFResult::Success || !d3d12_)
        return FFFResult::NotSupported;
    auto* reference = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D12VA);
    if (!reference) return FFFResult::NotSupported;
    auto* context = reinterpret_cast<AVHWDeviceContext*>(reference->data);
    auto* decode = static_cast<AVD3D12VADeviceContext*>(context->hwctx);
    decode->device = d3d12_->Device();
    decode->device->AddRef();
    // FFmpeg installs its device-release callback only in av_hwdevice_ctx_create.
    // This context wraps our device with alloc/init, so own that reference until
    // the last decoder/frame reference releases the hardware context. The temporary
    // callback below covers av_hwdevice_ctx_init failure; the count-aware callback
    // is installed only after the context is known to be live.
    context->free = [](AVHWDeviceContext* hardware) noexcept {
        ReleaseCom(static_cast<AVD3D12VADeviceContext*>(hardware->hwctx)->device);
    };
    // Allow concurrent reference reads on the video queue and source-copy
    // reads on the native graphics queue without sharing a writable state.
    // The exclusive override is a diagnostic for the VP direct-input contract:
    // it removes ALLOW_SIMULTANEOUS_ACCESS so the VP can see real barriers.
    wchar_t exclusive[8]{};
    const auto exclusiveLength = GetEnvironmentVariableW(
        L"FFF3FP_D3D12_DECODER_EXCLUSIVE", exclusive, 8);
    decode->resource_flags = exclusiveLength > 0 && exclusiveLength < 8 && exclusive[0] == L'1'
        ? D3D12_RESOURCE_FLAG_NONE
        : D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    if (av_hwdevice_ctx_init(reference) < 0) {
        av_buffer_unref(&reference);
        return FFFResult::NotSupported;
    }
    const auto bindings = d3d12DecoderBindings_;
    if (bindings) {
        auto* binding = new (std::nothrow) D3D12DecoderBinding{bindings};
        if (binding == nullptr) {
            av_buffer_unref(&reference);
            return FFFResult::NativeFailure;
        }
        bindings->fetch_add(1, std::memory_order_release);
        context->user_opaque = binding;
        context->free = [](AVHWDeviceContext* hardware) noexcept {
            ReleaseCom(static_cast<AVD3D12VADeviceContext*>(hardware->hwctx)->device);
            auto* binding = static_cast<D3D12DecoderBinding*>(hardware->user_opaque);
            if (binding != nullptr) {
                binding->count->fetch_sub(1, std::memory_order_release);
                delete binding;
                hardware->user_opaque = nullptr;
            }
        };
    }
    *output = reference;
    return FFFResult::Success;
}

bool PlayerVideoRenderer::CanImportD3D12Frame(const AVFrame* frame) const noexcept {
    if (!frame || frame->format != AV_PIX_FMT_D3D12) return false;
    std::lock_guard lock(deviceMutex_);
    return d3d12_ && d3d12_->CanImport(frame);
}

bool PlayerVideoRenderer::CanComposeAuxiliaryFromSurfaceLocked(const AVFrame* frame) const noexcept {
    if (frame == nullptr) return false;
    // Escape hatch and A/B control: FFF3FP_EL_SURFACE=0 puts the layer back on the
    // CPU path (readback + repack + upload) without touching the decoders, which is
    // what makes "the surface path is faster" a measurable claim rather than a
    // belief. Absent or non-zero keeps the surface path on.
    static const bool surfacePathEnabled = [] {
        wchar_t value[8] = {};
        const auto length = GetEnvironmentVariableW(L"FFF3FP_EL_SURFACE", value, 8);
        return length == 0 || value[0] != L'0';
    }();
    if (!surfacePathEnabled) return false;
    // D3D11 backend: the decoder shares this renderer's device, so its surface can be
    // copied GPU-to-GPU. P010 only -- the packed shader reads the layer's 10 valid
    // bits out of the top of each 16-bit word, which is the P010 layout and nothing
    // else. An 8-bit NV12 layer keeps the CPU path.
    if (frame->format == AV_PIX_FMT_D3D11) {
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        if (texture == nullptr || !OwnsD3D11TextureLocked(texture)) return false;
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        return desc.Format == DXGI_FORMAT_P010 && desc.MipLevels == 1 &&
            frame->width > 0 && frame->height > 0 &&
            static_cast<UINT>(frame->width) <= desc.Width &&
            static_cast<UINT>(frame->height) <= desc.Height &&
            reinterpret_cast<std::uintptr_t>(frame->data[1]) < desc.ArraySize &&
            elPackedPixelShader_ != nullptr;
    }
    // D3D12 backend: same question the base layer asks of a decoded picture -- the
    // resource must belong to this device, be a simultaneous-access surface with a
    // signalled decoder fence -- plus the layer's own requirement: P010. CanImport
    // also accepts NV12 for the base picture, and reading NV12 through the packed
    // shader's R16 views would take 8-bit samples for ten-bit codes (and the import
    // itself refuses it), so the two questions must not be conflated.
    if (frame->format == AV_PIX_FMT_D3D12)
        return d3d12_ && d3d12_->CanImportAuxiliary(frame);
    return false;
}

bool PlayerVideoRenderer::CanComposeAuxiliaryFromSurface(const AVFrame* frame) const noexcept {
    std::lock_guard lock(deviceMutex_);
    return CanComposeAuxiliaryFromSurfaceLocked(frame);
}

void PlayerVideoRenderer::PublishVideoRenderDiagnostics(const bool force) noexcept {
    if (!d3d12_) {
        publishedNativeVideoDraws_.store(0, std::memory_order_relaxed);
        publishedNativeScalePasses_.store(0, std::memory_order_relaxed);
        publishedNativeOverlayDraws_.store(0, std::memory_order_relaxed);
        publishedGpuDraw100ns_.store(0, std::memory_order_relaxed);
        publishedGpuDrawSamples_.store(0, std::memory_order_relaxed);
        publishedFenceWait100ns_.store(0, std::memory_order_relaxed);
        publishedLocalBytes_.store(0, std::memory_order_relaxed);
        publishedUploadHeapBytes_.store(0, std::memory_order_relaxed);
        publishedReadbackHeapBytes_.store(0, std::memory_order_relaxed);
        publishedScaleBudgetSkips_.store(0, std::memory_order_relaxed);
        publishedBridgeFrames_.store(0, std::memory_order_relaxed);
        publishedBridgeSourceWaits_.store(0, std::memory_order_relaxed);
        publishedBridgeConsumedWaits_.store(0, std::memory_order_relaxed);
        publishedBridgeRingWaits_.store(0, std::memory_order_relaxed);
        publishedBridgeProcess100ns_.store(0, std::memory_order_relaxed);
        publishedBridgeSourceWait100ns_.store(0, std::memory_order_relaxed);
        publishedBridgeConsumedWait100ns_.store(0, std::memory_order_relaxed);
        publishedBridgeBltCall100ns_.store(0, std::memory_order_relaxed);
        publishedBridgeReadySignal100ns_.store(0, std::memory_order_relaxed);
        publishedBridgeFlush100ns_.store(0, std::memory_order_relaxed);
        publishedD3D12DirectTelemetry_.store(0, std::memory_order_relaxed);
        diagnosticsPublishQpc_ = 0;
        return;
    }
    const auto now = QpcNowValue();
    if (!force && diagnosticsPublishQpc_ != 0 &&
        static_cast<std::uint64_t>(now - diagnosticsPublishQpc_) <
            static_cast<std::uint64_t>(QpcTicks() / 10))
        return;
    diagnosticsPublishQpc_ = now;
    const auto stats = d3d12_->GetStats();
    // Release the scalar counters one by one; a concurrent diagnostics read is
    // allowed to see a one-frame mix of two adjacent samples. The values are
    // monotonic except after a reset, where the caller already sees the reset.
    publishedNativeVideoDraws_.store(stats.draws, std::memory_order_release);
    publishedNativeScalePasses_.store(stats.scalePasses, std::memory_order_release);
    publishedNativeOverlayDraws_.store(stats.overlayDraws, std::memory_order_release);
    publishedGpuDraw100ns_.store(stats.gpu100ns, std::memory_order_release);
    publishedGpuDrawSamples_.store(stats.gpuSamples, std::memory_order_release);
    publishedFenceWait100ns_.store(stats.wait100ns, std::memory_order_release);
    publishedLocalBytes_.store(stats.localBytes, std::memory_order_release);
    publishedUploadHeapBytes_.store(stats.uploadBytes, std::memory_order_release);
    publishedReadbackHeapBytes_.store(stats.readbackBytes, std::memory_order_release);
    publishedScaleBudgetSkips_.store(stats.scaleBudgetSkips, std::memory_order_release);
    publishedBridgeFrames_.store(stats.bridgeFrames, std::memory_order_release);
    publishedBridgeSourceWaits_.store(stats.bridgeSourceWaits, std::memory_order_release);
    publishedBridgeConsumedWaits_.store(stats.bridgeConsumedWaits, std::memory_order_release);
    publishedBridgeRingWaits_.store(stats.bridgeRingWaits, std::memory_order_release);
    publishedBridgeProcess100ns_.store(stats.bridgeProcessCpu100ns, std::memory_order_release);
    publishedBridgeSourceWait100ns_.store(stats.bridgeSourceWait100ns, std::memory_order_release);
    publishedBridgeConsumedWait100ns_.store(stats.bridgeConsumedWait100ns, std::memory_order_release);
    publishedBridgeBltCall100ns_.store(stats.bridgeBltCall100ns, std::memory_order_release);
    publishedBridgeReadySignal100ns_.store(stats.bridgeReadySignal100ns, std::memory_order_release);
    publishedBridgeFlush100ns_.store(stats.bridgeFlush100ns, std::memory_order_release);
    publishedD3D12DirectTelemetry_.store(d3d12_->DirectTelemetry(), std::memory_order_release);
}

void PlayerVideoRenderer::GetVideoRenderDiagnostics(FFF3FPVideoRenderDiagnostics& status) noexcept {
    status = {};
    status.size = sizeof(status);
    status.version = 21;
    status.requestedBackend = requestedBackend_.load(std::memory_order_acquire);
    status.activeBackend = activeBackend_.load(std::memory_order_acquire);
    status.backendFallbackHresult = d3d12FallbackReason_.load(std::memory_order_acquire);
    status.nativeVideoDraws = publishedNativeVideoDraws_.load(std::memory_order_acquire);
    status.nativeScalePasses = publishedNativeScalePasses_.load(std::memory_order_acquire);
    status.nativeOverlayDraws = publishedNativeOverlayDraws_.load(std::memory_order_acquire);
    status.gpuDraw100ns = publishedGpuDraw100ns_.load(std::memory_order_acquire);
    status.gpuDrawSamples = publishedGpuDrawSamples_.load(std::memory_order_acquire);
    status.fenceWait100ns = publishedFenceWait100ns_.load(std::memory_order_acquire);
    status.localBytes = publishedLocalBytes_.load(std::memory_order_acquire);
    status.uploadHeapBytes = publishedUploadHeapBytes_.load(std::memory_order_acquire);
    status.readbackHeapBytes = publishedReadbackHeapBytes_.load(std::memory_order_acquire);
    status.scaleBudgetSkips = publishedScaleBudgetSkips_.load(std::memory_order_acquire);
    status.bridgeFrames = publishedBridgeFrames_.load(std::memory_order_acquire);
    status.bridgeSourceWaits = publishedBridgeSourceWaits_.load(std::memory_order_acquire);
    status.bridgeConsumedWaits = publishedBridgeConsumedWaits_.load(std::memory_order_acquire);
    status.bridgeRingWaits = publishedBridgeRingWaits_.load(std::memory_order_acquire);
    status.bridgeProcess100ns = publishedBridgeProcess100ns_.load(std::memory_order_acquire);
    status.bridgeSourceWait100ns = publishedBridgeSourceWait100ns_.load(std::memory_order_acquire);
    status.bridgeConsumedWait100ns = publishedBridgeConsumedWait100ns_.load(std::memory_order_acquire);
    status.bridgeBltCall100ns = publishedBridgeBltCall100ns_.load(std::memory_order_acquire);
    status.bridgeReadySignal100ns = publishedBridgeReadySignal100ns_.load(std::memory_order_acquire);
    status.bridgeFlush100ns = publishedBridgeFlush100ns_.load(std::memory_order_acquire);
    status.reserved = publishedD3D12DirectTelemetry_.load(std::memory_order_acquire);
}

namespace {

struct D3D11DecoderSurface {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int bitDepth = 8;
};

// FFmpeg's d3d11va frame pool only ever allocates NV12, P010 or P016, so a decoder
// surface cannot carry 4:2:2 or 4:4:4 samples. That is a property of the hwaccel
// itself, not of this machine, so refusing those pixel formats here is exact and
// costs nothing -- and it removes the preroll-then-fall-back round trip that
// measured -15%..-30% fps on a 4:4:4 source (op_4k_444p12).
bool D3D11DecoderSurfaceFormat(const std::int32_t pixelFormat,
    D3D11DecoderSurface* output) noexcept {
    switch (pixelFormat) {
    case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_NV12: case AV_PIX_FMT_NV21:
        *output = { DXGI_FORMAT_NV12, 8 }; return true;
    case AV_PIX_FMT_YUV420P9LE: case AV_PIX_FMT_YUV420P10LE: case AV_PIX_FMT_P010:
        *output = { DXGI_FORMAT_P010, 10 }; return true;
    case AV_PIX_FMT_YUV420P12LE: case AV_PIX_FMT_YUV420P14LE:
    case AV_PIX_FMT_YUV420P16LE: case AV_PIX_FMT_P016:
        *output = { DXGI_FORMAT_P016, 12 }; return true;
    default: return false;
    }
}

// DXVA / D3D11 decoder profile GUIDs are specification constants, not a description
// of any one GPU: spelling them out carries no device-specific assumption. What is
// device-specific -- whether this driver exposes a configuration for them at this
// resolution and output format -- is answered at run time by
// GetVideoDecoderConfigCount. That split is the whole point of this probe.
int D3D11DecoderProfiles(const std::int32_t codecId, const int bitDepth,
    GUID* profiles, const int capacity) noexcept {
    int count = 0;
    const auto add = [profiles, capacity, &count](const GUID& guid) noexcept {
        if (count < capacity) profiles[count++] = guid;
    };
    switch (codecId) {
    case AV_CODEC_ID_H264:
        add(D3D11_DECODER_PROFILE_H264_VLD_NOFGT);
        add(D3D11_DECODER_PROFILE_H264_VLD_FGT);
        break;
    case AV_CODEC_ID_HEVC:
        // Main10 also decodes 8-bit on every driver measured, so it is always a
        // candidate; it is simply tried second at 8-bit where Main is the match.
        if (bitDepth <= 8) {
            add(D3D11_DECODER_PROFILE_HEVC_VLD_MAIN);
            add(D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10);
        } else {
            add(D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10);
            add(D3D11_DECODER_PROFILE_HEVC_VLD_MAIN);
        }
        break;
    case AV_CODEC_ID_AV1:
        if (bitDepth <= 8) {
            add(D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0);
            add(D3D11_DECODER_PROFILE_AV1_VLD_PROFILE2);
        } else if (bitDepth <= 10) {
            add(D3D11_DECODER_PROFILE_AV1_VLD_PROFILE2);
            add(D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0);
        } else {
            add(D3D11_DECODER_PROFILE_AV1_VLD_12BIT_PROFILE2_420);
            add(D3D11_DECODER_PROFILE_AV1_VLD_PROFILE2);
        }
        break;
    case AV_CODEC_ID_VP9:
        add(D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0);
        if (bitDepth > 8) add(D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2);
        break;
    case AV_CODEC_ID_VP8:
        add(D3D11_DECODER_PROFILE_VP8_VLD);
        break;
    case AV_CODEC_ID_MPEG2VIDEO:
        add(D3D11_DECODER_PROFILE_MPEG2_VLD);
        break;
    case AV_CODEC_ID_VC1:
        add(D3D11_DECODER_PROFILE_VC1_VLD);
        break;
    default: break;
    }
    return count;
}

} // namespace

PlayerVideoRenderer::D3D11DecodeSupport PlayerVideoRenderer::QueryD3D11DecodeSupport(
    const std::int32_t codecId, const std::int32_t profile, const std::int32_t pixelFormat,
    const std::int32_t width, const std::int32_t height) noexcept {
    // The stream profile is not consulted yet: the surface bit depth already selects
    // the decoder profile GUID (Main vs Main10, AV1 profile 0 vs 2), and adding a
    // per-codec profile table would reintroduce exactly the kind of hand-maintained
    // mapping this probe exists to avoid.
    (void)profile;
    // A stream whose pixel format FFmpeg has not resolved yet must not be refused:
    // "unknown format" is missing information, not a driver verdict.
    if (pixelFormat == AV_PIX_FMT_NONE || width <= 0 || height <= 0)
        return D3D11DecodeSupport::Unknown;
    D3D11DecoderSurface surface{};
    if (!D3D11DecoderSurfaceFormat(pixelFormat, &surface))
        return D3D11DecodeSupport::Unsupported;
    std::lock_guard deviceLock(deviceMutex_);
    if (EnsureDevice() != FFFResult::Success || device_ == nullptr)
        return D3D11DecodeSupport::Unknown;
    ComPtr<ID3D11VideoDevice> videoDevice;
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&videoDevice))))
        return D3D11DecodeSupport::Unknown;
    // A codec this probe does not model returns Unknown: keeping hardware decoding
    // for it preserves the existing behaviour rather than silently regressing it.
    GUID profiles[4]{};
    const auto profileCount = D3D11DecoderProfiles(codecId, surface.bitDepth, profiles, 4);
    if (profileCount == 0) return D3D11DecodeSupport::Unknown;
    D3D11_VIDEO_DECODER_DESC descriptor{};
    descriptor.SampleWidth = static_cast<UINT>(width);
    descriptor.SampleHeight = static_cast<UINT>(height);
    descriptor.OutputFormat = surface.format;
    for (int index = 0; index < profileCount; ++index) {
        descriptor.Guid = profiles[index];
        UINT configurationCount = 0;
        if (FAILED(videoDevice->GetVideoDecoderConfigCount(&descriptor, &configurationCount)))
            continue;
        if (configurationCount > 0) return D3D11DecodeSupport::Supported;
    }
    return D3D11DecodeSupport::Unsupported;
}

FFFResult PlayerVideoRenderer::EnsureSwapChain(std::uint32_t width, std::uint32_t height,
    const std::uint32_t sourceBitDepth) noexcept {
    if (window_ == nullptr) return FFFResult::Success;
    // MonitorFromWindow is cheap enough to run on every chain decision, and it
    // catches a same-HWND move even when no present has published a pacing
    // sample yet. A null result is a transient/teardown state, not a move.
    const auto monitorNow = IsWindow(window_)
        ? MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST) : nullptr;
    if (monitorNow != nullptr &&
        monitorNow != outputMonitor_.load(std::memory_order_acquire)) {
        // A same-HWND move between monitors must not be answered with the old
        // chain: tearing/VRR/HDR capability and refresh rate belong to the old
        // output. Callers hold presentMutex_ for the whole chain decision.
        RebindSwapChainToMonitor(monitorNow);
    }
    // The Auto policy applies to a plain MapToSdr caller too. The tier ladder prefers
    // the 16-bit scRGB chain for anything deeper than 8 bits, so a session that only
    // asked for SDR is still promoted when the display can carry scRGB -- which is what
    // FFF3FPConfiguration.sdrScRgbMode documents. Keeping this whole block inside
    // `requestedMode_ == MapToHdr` made the policy a no-op for the normal SDR caller,
    // measured: a 10-bit HEVC source stayed at outBits=10 with FFF3FP_SDR_SCRGB=1.
    // The policy is documented for *SDR* sources only (FFF.Player.Api.h
    // sdrScRgbMode: "Presentation policy for SDR sources on an Advanced Color
    // display"): an HDR source whose caller picked MapToSdr or RawHdrAsSdr must
    // keep that tier, or an explicit SDR pick on an HDR display snaps back to
    // HDR on the next frame. A host that wants Auto-HDR asks for MapToHdr,
    // which keeps its demotion path below unchanged.
    if (requestedMode_ == FFF3FPColorMode::MapToHdr || sdrScRgbMode_ != 0) {
        // Wide-gamut SDR also needs scRGB to retain colors outside Rec.709.
        const auto wantsHdrPath = WantsScRgbPresentationPath(sourceBitDepth);
        // An explicit SDR tier is authoritative only for an HDR source. For an SDR
        // source the same pick is just the Auto policy's starting point, so a >8-bit
        // SDR source is still promoted to the scRGB chain when the display can take it.
        const auto preserveExplicitSdrTier = hdrProcessor_.IsHdrSourceStream() &&
            (requestedMode_ == FFF3FPColorMode::MapToSdr ||
                requestedMode_ == FFF3FPColorMode::RawHdrAsSdr);
        const auto nextMode =
            requestedMode_ == FFF3FPColorMode::MapToHdr ?
                (wantsHdrPath && OutputSupportsHdr() ?
                    FFF3FPColorMode::MapToHdr : FFF3FPColorMode::MapToSdr) :
            preserveExplicitSdrTier ?
                requestedMode_ :
                (wantsHdrPath && OutputSupportsHdr() ?
                    FFF3FPColorMode::MapToHdr : requestedMode_);
        // Distinguish "this source does not need scRGB" from "the display cannot
        // give it scRGB": with the Auto SDR policy a 10-bit SDR source reaches
        // the second branch without being HDR or wide gamut at all. Only a caller
        // that actually asked for HDR can be *demoted*, so a promotion out of
        // MapToSdr must not write a fallback reason.
        const auto reason = !wantsHdrPath ?
            "True HDR output is only available for HDR or wide-gamut sources." :
            (hdrProcessor_.IsHdrSourceStream() || IsWideGamutSource() ?
                "The target display or Windows Advanced Color mode does not support true HDR output." :
                "Advanced Color output is not active, so this SDR source stays on the classic SDR swap chain.");
        const auto demoted = requestedMode_ == FFF3FPColorMode::MapToHdr &&
            nextMode != requestedMode_;
        try { std::lock_guard fallbackLock(fallbackMutex_);
            fallbackReason_ = demoted ? reason : std::string{};
        } catch (...) {}
        if (demoted)
            NoteRendererDiagnostic(RendererNoticeHdrDemoted,
                !wantsHdrPath ? "HDR 输出降级：当前片源不是 HDR/广色域，改用 SDR 输出" :
                (hdrProcessor_.IsHdrSourceStream() || IsWideGamutSource() ?
                    "HDR 输出降级：显示器或系统未启用高级色彩模式，改用 SDR 输出" :
                    "HDR 输出降级：系统未启用高级色彩模式，SDR 片源保持 SDR 输出"));
        if (nextMode != actualMode_) {
            actualMode_ = nextMode;
            if (d3d12_ && hasCachedVideo_) hdrInputsDirty_.store(true, std::memory_order_release);
            if (swapChain_ != nullptr) {
                const auto modeResult = ReconfigureSwapChain(
                    nextMode == FFF3FPColorMode::MapToHdr,
                    PreferredOutputBitDepth(sourceBitDepth, nextMode == FFF3FPColorMode::MapToHdr),
                    sourceBitDepth);
                if (modeResult != FFFResult::Success) return modeResult;
            }
        }
    }
    const auto deviceResult = EnsureDevice();
    if (deviceResult != FFFResult::Success) return deviceResult;
    RECT client{};
    if (!GetClientRect(window_, &client)) return FFFResult::DeviceFailure;
    const auto clientWidth = client.right - client.left;
    const auto clientHeight = client.bottom - client.top;
    // A minimized window and some WM_SIZE/WM_WINDOWPOSCHANGED transitions
    // temporarily expose a zero-sized client area. Flip-model swap chains do
    // not need a 1x1 resize here; defer it until the window has a real size.
    if (clientWidth <= 0 || clientHeight <= 0) return FFFResult::Success;
    width = static_cast<std::uint32_t>(clientWidth);
    height = static_cast<std::uint32_t>(clientHeight);
    const bool hdr = actualMode_ == FFF3FPColorMode::MapToHdr;
    const auto outputBits = PreferredOutputBitDepth(sourceBitDepth, hdr);
    if (swapChain_ != nullptr && (hdr != swapHdr_ || outputBits != swapOutputBits_)) {
        const auto modeResult = ReconfigureSwapChain(hdr, outputBits, sourceBitDepth);
        if (modeResult != FFFResult::Success) return modeResult;
    }
    if (swapChain_ != nullptr && width == swapWidth_ && height == swapHeight_ &&
        hdr == swapHdr_ && outputBits == swapOutputBits_) return FFFResult::Success;
    if (swapChain_ != nullptr && hdr == swapHdr_ && outputBits == swapOutputBits_) {
        if (context_) context_->ClearState();
        const auto resizeFlags = swapAllowTearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
        const auto resize = ResizeSwapChain(width, height, DXGI_FORMAT_UNKNOWN, resizeFlags);
        if (SUCCEEDED(resize)) {
            swapWidth_ = width; swapHeight_ = height;
            PublishSwapGeometry();
            ReleaseTimedTextResources();
            return FFFResult::Success;
        }
        if (RequestRecoveryIfDeviceLostLocked()) return FFFResult::DeviceFailure;
        std::ostringstream message;
        message << "Could not resize the playback swap chain (HRESULT 0x" << std::hex
                << static_cast<std::uint32_t>(resize) << ").";
        SetError(message.str());
        return FFFResult::DeviceFailure;
    }
    return CreateSwapChain(width, height, hdr, outputBits, sourceBitDepth);
}

FFFResult PlayerVideoRenderer::CreateSwapChain(const std::uint32_t width,
    const std::uint32_t height, const bool hdr, const std::uint32_t outputBits,
    const std::uint32_t sourceBitDepth) noexcept {
    ComPtr<IDXGIFactory2> factory;
    if (!renderAdapter_ || FAILED(renderAdapter_->GetParent(IID_PPV_ARGS(&factory)))) {
        if (RequestRecoveryIfDeviceLostLocked()) return FFFResult::DeviceFailure;
        SetError("Could not obtain the DXGI playback factory.");
        return FFFResult::DeviceFailure;
    }
    BOOL allowTearing = FALSE;
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory.As(&factory5)))
        factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
            &allowTearing, sizeof(allowTearing));
    // Never infer HDR10 from the fallback permission. A normal HDR request
    // arrives with outputBits == 16 and must get the scRGB FP16 format first.
    const bool hdr10Chain = hdr && outputBits == 10;
    const auto formatBits = hdr ? (hdr10Chain ? 10u : 16u) : outputBits;
    DXGI_SWAP_CHAIN_DESC1 description{};
    description.Width = width; description.Height = height;
    description.Format = SwapChainFormatForOutputBits(formatBits);
    description.SampleDesc.Count = 1; description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = SelectSwapChainBufferCount(width, height);
    baseMaxFrameLatency_ = EffectiveMaxFrameLatency(description.BufferCount);
    auto maxFrameLatency = (vrrRequested_.load(std::memory_order_acquire) && allowTearing != FALSE)
        ? 1u : baseMaxFrameLatency_;
    maxFrameLatency_ = maxFrameLatency;
    appliedFrameLatency_ = 0;
    description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    description.AlphaMode = DXGI_ALPHA_MODE_IGNORE; description.Scaling = DXGI_SCALING_NONE;
    description.Flags = allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    if (d3d12_) d3d12_->SetSwapChainBufferCount(description.BufferCount);
    const auto create = [&](IUnknown* presenter) {
        ComPtr<IDXGISwapChain1> chain;
        const auto result = factory->CreateSwapChainForHwnd(presenter, window_, &description, nullptr, nullptr, &chain);
        return FAILED(result) ? result : chain->QueryInterface(IID_PPV_ARGS(&swapChain_));
    };
    auto result = E_FAIL;
    if (d3d12_) {
        description.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        result = create(d3d12_->Queue());
        if (SUCCEEDED(result)) result = d3d12_->PrepareBuffers(swapChain_);
        if (SUCCEEDED(result)) {
            if (FAILED(swapChain_->SetMaximumFrameLatency(maxFrameLatency))) {
                // A driver can reject the requested depth (historically around
                // the two-buffer/8K edge). Fall back to one in-flight frame and
                // remember that this chain cannot honor the larger value.
                maxFrameLatency = 1;
                baseMaxFrameLatency_ = 1;
                maxFrameLatency_ = 1;
                (void)swapChain_->SetMaximumFrameLatency(1);
            }
            ComPtr<IDXGISwapChain2> waitable;
            if (SUCCEEDED(swapChain_->QueryInterface(IID_PPV_ARGS(&waitable))))
                swapChainWaitable_ = waitable->GetFrameLatencyWaitableObject();
            activeBackend_.store(1);
        } else {
            if (hasCachedVideo_ || HasD3D12DecoderBinding()) {
                // PrepareBuffers() now releases its partial array on failure, but
                // the chain itself is still unusable. Drop it before entering
                // recovery; otherwise EnsureSwapChain() would reuse a chain with
                // no back buffers on the next present.
                ReleaseSwapChain();
                return HandleD3D12Error(result, "D3D12 swap chain");
            }
            ReleaseSwapChain();
            // D3D12 was explicitly selected: do not drop to D3D11 here. Report
            // the D3D12 swap-chain failure so the user is told it is D3D12 and
            // can retry or switch backend deliberately.
            PublishVideoRenderDiagnostics(true);
            d3d12FallbackReason_.store(result, std::memory_order_release);
            std::ostringstream message;
            message << "D3D12 playback swap chain creation failed (HRESULT 0x"
                    << std::hex << static_cast<std::uint32_t>(result)
                    << "). D3D11 fallback is disabled.";
            SetError(message.str());
            return FFFResult::DeviceFailure;
        }
    }
    if (swapChain_ == nullptr) {
        if (EnsureD3D11Device() != FFFResult::Success) return FFFResult::DeviceFailure;
        result = create(device_);
    }
    if (FAILED(result)) {
        if (RequestRecoveryIfDeviceLostLocked()) return FFFResult::DeviceFailure;
        if (hdr && outputBits != 10 && hdr10FallbackAllowed_) {
            // The driver could not create the FP16 scRGB chain at all. This is
            // the one remaining case where the 10-bit HDR10 contract may be
            // attempted, and only when the fallback was explicitly permitted.
            hdr10Output_ = false;
            try { std::lock_guard fallbackLock(fallbackMutex_);
                fallbackReason_ = "The scRGB swap chain could not be created; trying HDR10 fallback.";
            } catch (...) {}
            NoteRendererDiagnostic(RendererNoticeHdr10Fallback,
                "HDR 输出降级：scRGB 交换链创建失败，尝试改用 HDR10");
            ReleaseSwapChain();
            swapWidth_ = swapHeight_ = 0;
            swapHdr_ = false;
            swapOutputBits_ = 8;
            return CreateSwapChain(width, height, true, 10, sourceBitDepth);
        }
        std::ostringstream message;
        message << "Could not create the playback swap chain (HRESULT 0x" << std::hex
                << static_cast<std::uint32_t>(result) << ").";
        SetError(message.str()); return FFFResult::DeviceFailure;
    }
    swapWidth_ = width; swapHeight_ = height; swapHdr_ = hdr; swapOutputBits_ = formatBits;
    PublishSwapGeometry();
    InvalidateHdrMetadataCache();
    // Refresh the capability view on chain creation (covers monitor move / mode change).
    ProbeVrrCapabilityLocked();
    swapAllowTearing_ = allowTearing != FALSE;
    ReleaseTimedTextResources();
    if (hdr) {
        const auto colorSpace = hdr10Chain ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                                           : DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        UINT support = 0;
        const auto supportResult = swapChain_->CheckColorSpaceSupport(colorSpace, &support);
        if ((!forceHdrOutput_ && (FAILED(supportResult) ||
             (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == 0)) ||
            FAILED(swapChain_->SetColorSpace1(colorSpace))) {
            if (!hdr10Chain && hdr10FallbackAllowed_) {
                // scRGB is unavailable on this chain. Only now is the 10-bit
                // HDR10 contract considered, and only as a fallback.
                hdr10Output_ = false;
                try { std::lock_guard fallbackLock(fallbackMutex_);
                    fallbackReason_ = "The scRGB color space was rejected; trying HDR10 fallback.";
                } catch (...) {}
                NoteRendererDiagnostic(RendererNoticeHdr10Fallback,
                    "HDR 输出降级：scRGB 色彩空间被拒绝，尝试改用 HDR10");
                ReleaseSwapChain();
                swapWidth_ = swapHeight_ = 0;
                swapHdr_ = false;
                swapOutputBits_ = 8;
                return CreateSwapChain(width, height, true, 10, sourceBitDepth);
            }
            if (hdr10Chain) {
                try { std::lock_guard fallbackLock(fallbackMutex_);
                    fallbackReason_ = "The HDR10 PQ color space was rejected; using SDR.";
                } catch (...) {}
                NoteRendererDiagnostic(RendererNoticeSdrFallback,
                    "HDR 输出降级：HDR10 色彩空间被拒绝，改用 SDR 输出");
            } else {
                try { std::lock_guard fallbackLock(fallbackMutex_);
                    fallbackReason_ = "The swap chain rejected the scRGB color space.";
                } catch (...) {}
                NoteRendererDiagnostic(RendererNoticeSdrFallback,
                    "HDR 输出降级：交换链拒绝 scRGB 色彩空间，改用 SDR 输出");
            }
            hdr10Output_ = false;
            actualMode_ = FFF3FPColorMode::MapToSdr;
            hdrSwapChainRejected_ = true;
            hdrSupportCheckedAt_ = std::chrono::steady_clock::now();
            swapChain_->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
            ReleaseSwapChain();
            swapWidth_ = swapHeight_ = 0;
            swapHdr_ = false;
            swapOutputBits_ = 8;
            return CreateSwapChain(width, height, false,
                PreferredOutputBitDepth(sourceBitDepth, false), sourceBitDepth);
        }
        hdrSwapChainRejected_ = false;
        hdr10Output_ = hdr10Chain;
        SetHdrMetadata();
    } else {
        hdr10Output_ = false;
        // Keep a newly-created SDR swap chain on DXGI's default SDR contract.
        // Do not call SetColorSpace1 or SetHDRMetaData, even with NONE: either
        // call opts the window into an explicit Advanced Color presentation
        // contract instead of the ordinary SDR desktop path.
    }
    // This chain has no FRAME_LATENCY_WAITABLE_OBJECT flag, so IDXGISwapChain2's
    // latency API is invalid here (that call was silently failing before). The
    // device-level API has no such precondition.
    //
    // The value is 2 rather than the previous *intended* 1 or DXGI's default 3:
    // two permits one frame rendering while another waits on Present, which is the
    // overlap this path wants, and it stays strictly below the 3-deep buffer count
    // so the queue cannot outrun the chain. Measured via the queue-depth effect on
    // dropped frames; see docs/45.
    ComPtr<IDXGIDevice1> latencyDevice;
    if (!d3d12_ && SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&latencyDevice)))) {
        if (FAILED(latencyDevice->SetMaximumFrameLatency(maxFrameLatency_))) {
            maxFrameLatency_ = 1;
            baseMaxFrameLatency_ = 1;
            (void)latencyDevice->SetMaximumFrameLatency(1);
        }
    }
    // The declared rate can be refreshed without timedTextMutex_: it is an atomic
    // now, and DetectDisplayRefreshRate() must never make GetTimedTextStatus queue
    // behind EnumDisplaySettingsExW.
    presentationFrameRate_.store(DetectDisplayRefreshRate(window_), std::memory_order_release);
    // A new chain restarts the frame-statistics sequence, so the panel-period estimate has to
    // be re-derived from scratch. Requested here and cleared on the presenter thread, which is
    // the only thread that owns that state -- a delta taken across the chain swap is not a
    // refresh interval.
    gridResetRequested_.store(true, std::memory_order_release);
    swapChainValid_.store(true, std::memory_order_release);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::ReconfigureSwapChain(const bool hdr,
    const std::uint32_t outputBits, const std::uint32_t sourceBitDepth) noexcept {
    // The preferred HDR target is always 16F scRGB. A 10-bit target here is
    // only the explicit HDR10 fallback after scRGB was rejected.
    const bool hdr10Chain = hdr && outputBits == 10;
    const auto formatBits = hdr ? (hdr10Chain ? 10u : 16u) : outputBits;
    if (swapChain_ == nullptr || (hdr == swapHdr_ && formatBits == swapOutputBits_)) return FFFResult::Success;
    if (context_ != nullptr) { context_->ClearState(); context_->Flush(); }
    ReleaseTimedTextResources();
    // The cache stores the main shader's encoded contract.  A mode/format
    // switch therefore requires one fresh render even when the video
    // generation itself did not change.
    coverBackdropVideoGeneration_ = 0;
    // Enter HDR by resizing the existing flip chain. Replacing an actively
    // presented HWND chain can leave the first PQ Present waiting indefinitely
    // in DWM. Leaving HDR still requires a fresh chain so the window returns to
    // DXGI's implicit SDR desktop contract instead of retaining Advanced Color.
    if (!hdr && swapHdr_) {
        const auto width = std::max(1u, swapWidth_);
        const auto height = std::max(1u, swapHeight_);
        // The caller holds presentMutex_ for the entire rewrite (see
        // EnsureSwapChain/SetColorMode); do not relock it here.
        swapChain_->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
        ReleaseSwapChain();
        swapWidth_ = swapHeight_ = 0;
        swapHdr_ = false;
        swapOutputBits_ = 8;
        return CreateSwapChain(width, height, hdr, formatBits, sourceBitDepth);
    }
    const auto format = SwapChainFormatForOutputBits(formatBits);
    const auto resizeFlags = swapAllowTearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
    const auto resize = ResizeSwapChain(std::max(1u, swapWidth_),
        std::max(1u, swapHeight_), format, resizeFlags);
    if (FAILED(resize)) {
        if (RequestRecoveryIfDeviceLostLocked()) return FFFResult::DeviceFailure;
        if (hdr && !hdr10Chain && hdr10FallbackAllowed_) {
            hdr10Output_ = false;
            try { std::lock_guard fallbackLock(fallbackMutex_);
                fallbackReason_ = "The scRGB swap chain could not be resized; trying HDR10 fallback.";
            } catch (...) {}
            NoteRendererDiagnostic(RendererNoticeHdr10Fallback,
                "HDR 输出降级：scRGB 交换链缩放失败，尝试改用 HDR10");
            return ReconfigureSwapChain(true, 10, sourceBitDepth);
        }
        std::ostringstream message;
        message << "Could not reconfigure the playback swap chain (HRESULT 0x" << std::hex
                << static_cast<std::uint32_t>(resize) << ").";
        SetError(message.str());
        return FFFResult::DeviceFailure;
    }
    swapHdr_ = hdr; swapOutputBits_ = formatBits;
    PublishSwapGeometry();
    InvalidateHdrMetadataCache();
    if (hdr) {
        const auto colorSpace = hdr10Chain ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                                           : DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        UINT support = 0;
        const auto supportResult = swapChain_->CheckColorSpaceSupport(colorSpace, &support);
        if ((!forceHdrOutput_ && (FAILED(supportResult) ||
             (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == 0)) ||
            FAILED(swapChain_->SetColorSpace1(colorSpace))) {
            if (!hdr10Chain && hdr10FallbackAllowed_) {
                hdr10Output_ = false;
                try { std::lock_guard fallbackLock(fallbackMutex_);
                    fallbackReason_ = "The reconfigured scRGB chain was rejected; trying HDR10 fallback.";
                } catch (...) {}
                NoteRendererDiagnostic(RendererNoticeHdr10Fallback,
                    "HDR 输出降级：重配后的 scRGB 色彩空间被拒绝，尝试改用 HDR10");
                return ReconfigureSwapChain(true, 10, sourceBitDepth);
            }
            if (hdr10Chain) {
                try { std::lock_guard fallbackLock(fallbackMutex_);
                    fallbackReason_ = "The reconfigured HDR10 PQ chain was rejected; using SDR.";
                } catch (...) {}
                NoteRendererDiagnostic(RendererNoticeSdrFallback,
                    "HDR 输出降级：重配后的 HDR10 色彩空间被拒绝，改用 SDR 输出");
            } else {
                try { std::lock_guard fallbackLock(fallbackMutex_);
                    fallbackReason_ = "The reconfigured swap chain rejected the scRGB color space.";
                } catch (...) {}
                NoteRendererDiagnostic(RendererNoticeSdrFallback,
                    "HDR 输出降级：重配后的交换链拒绝 scRGB 色彩空间，改用 SDR 输出");
            }
            hdr10Output_ = false;
            actualMode_ = FFF3FPColorMode::MapToSdr;
            hdrSwapChainRejected_ = true;
            hdrSupportCheckedAt_ = std::chrono::steady_clock::now();
            swapChain_->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
            ReleaseSwapChain();
            const auto width = std::max(1u, swapWidth_);
            const auto height = std::max(1u, swapHeight_);
            swapWidth_ = swapHeight_ = 0;
            swapHdr_ = false;
            swapOutputBits_ = 8;
            return CreateSwapChain(width, height, false,
                PreferredOutputBitDepth(sourceBitDepth, false), sourceBitDepth);
        }
        hdrSwapChainRejected_ = false;
        hdr10Output_ = hdr10Chain;
        SetHdrMetadata();
    } else {
        hdr10Output_ = false;
        // This branch only changes precision within an already-SDR chain. Keep
        // the implicit SDR contract untouched.
    }
    return FFFResult::Success;
}

void PlayerVideoRenderer::PublishSwapGeometry() noexcept {
    const auto packed = (static_cast<std::uint64_t>(swapWidth_) << 32) |
        static_cast<std::uint64_t>(swapHeight_);
    publishedSwapExtent_.store(packed, std::memory_order_release);
    // Release the HDR/validity word last so a lock-free reader that observes a
    // consistent header also observes the packed dimensions written above.
    publishedSwapHdr_.store(swapHdr_ ? 1u : 0u, std::memory_order_release);
}

void PlayerVideoRenderer::PublishSourceGeometry() noexcept {
    const auto packed = (static_cast<std::uint64_t>(sourceWidth_) << 32) |
        static_cast<std::uint64_t>(sourceHeight_);
    // Extent first: width/height are one atomic pair. Flags are release-published
    // afterwards; a view call that sees a new flag always sees the matching extent.
    publishedSourceExtent_.store(packed, std::memory_order_release);
    publishedSourceImageMode_.store(sourceImageMode_, std::memory_order_release);
    publishedSourceLimitedToNativeSize_.store(sourceLimitedToNativeSize_,
        std::memory_order_release);
}

void PlayerVideoRenderer::ReleaseSwapChain() noexcept {
    swapChainValid_.store(false, std::memory_order_release);
    if (swapChainWaitable_ != nullptr) {
        CloseHandle(swapChainWaitable_);
        swapChainWaitable_ = nullptr;
    }
    if (d3d12_ && swapChain_) (void)d3d12_->ReleaseBuffers();
    ReleaseCom(swapChain_);
    hdr10Output_ = false;
    swapAllowTearing_ = false;
    appliedFrameLatency_ = 0;
    activeBackend_.store(0);
}

void PlayerVideoRenderer::RebindSwapChainToMonitor(const HMONITOR monitor) noexcept {
    if (swapChain_ != nullptr) ReleaseSwapChain();
    outputMonitor_.store(monitor, std::memory_order_release);
    // The old acknowledgement belongs to the old output. The cached video is
    // deliberately kept: the next present redraws it into the new chain.
    presentedVideoGeneration_.store(0, std::memory_order_release);
    hdrSupportValid_ = false;
    hdrMonitor_ = nullptr;
    hdrSupportCheckedAt_ = std::chrono::steady_clock::time_point::min();
    hdrSwapChainRejected_ = false;
    swapWidth_ = swapHeight_ = 0;
    swapHdr_ = false;
    swapOutputBits_ = 8;
}

HRESULT PlayerVideoRenderer::ResizeSwapChain(const std::uint32_t width, const std::uint32_t height,
    const std::uint32_t format, std::uint32_t flags) noexcept {
    if (d3d12_) {
        flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        const auto drain = d3d12_->ReleaseBuffers();
        if (FAILED(drain)) {
            HandleD3D12Error(drain, "D3D12 resize fence");
            return drain;
        }
    }
    const auto resized = swapChain_->ResizeBuffers(0, width, height, static_cast<DXGI_FORMAT>(format), flags);
    if (FAILED(resized)) return resized;
    baseMaxFrameLatency_ = EffectiveMaxFrameLatency(SelectSwapChainBufferCount(width, height));
    auto latency = (vrrRequested_.load(std::memory_order_acquire) && swapAllowTearing_)
        ? 1u : baseMaxFrameLatency_;
    if (d3d12_) {
        if (FAILED(swapChain_->SetMaximumFrameLatency(latency))) {
            latency = 1;
            baseMaxFrameLatency_ = 1;
            (void)swapChain_->SetMaximumFrameLatency(1);
        }
    } else {
        ComPtr<IDXGIDevice1> latencyDevice;
        if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&latencyDevice))) &&
            FAILED(latencyDevice->SetMaximumFrameLatency(latency))) {
            latency = 1;
            baseMaxFrameLatency_ = 1;
            (void)latencyDevice->SetMaximumFrameLatency(1);
        }
    }
    maxFrameLatency_ = latency;
    appliedFrameLatency_ = 0;
    if (!d3d12_) return resized;
    const auto result = d3d12_->PrepareBuffers(swapChain_);
    if (FAILED(result)) {
        HandleD3D12Error(result, "D3D12 frame targets");
        return result;
    }
    return resized;
}

FFFResult PlayerVideoRenderer::HandleD3D12Error(const long result, const char* operation) noexcept {
    if (SUCCEEDED(result)) return FFFResult::Success;
    // Do not latch d3d12Rejected_ here: the D3D12 backend stays the selected
    // backend and recovery retries D3D12. If re-creation fails, EnsureDevice()
    // reports the D3D12 HRESULT to the host instead of falling back to D3D11.
    d3d12FallbackReason_.store(result, std::memory_order_release);
    RequestDeviceRecovery(result, operation);
    return FFFResult::DeviceFailure;
}

void PlayerVideoRenderer::BuildD3D12Picture(FFF3FPD3D12Picture& picture,
    const std::uint32_t width, const std::uint32_t height) noexcept {
    if (hdrInputsDirty_.exchange(false)) RefreshHdrShaderInputs();
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
    FFF_ZCWhitePoint(sdrWhiteLevelNits_, paperWhiteNits_, EffectivePaperWhiteNits(),
        hdrProcessor_.State().targetPeakNits);
#endif
    const auto destination = LayoutPicture(width, height);
    const bool vsrRequested =
        requestedVideoSuperResolution_.load(std::memory_order_acquire) !=
            FFF3FPVideoSuperResolution::Off;
    const bool hdrRequestedBase = EffectiveVideoAutoHdrRequest() != FFF3FPVideoAutoHdr::Off;
    const bool hdrRequested = hdrRequestedBase;
    // Do not clear the active bits here. The host polls the status block from
    // another thread while this frame is being built; clearing them before the
    // bridge has processed the frame exposed a transient "inactive + no reason"
    // reading on every presented frame. SubmitD3D12Frame() republishes both bits
    // from the bridge's per-frame status after the blit, which is the only
    // authoritative point.
    if (!vsrRequested || !hdrRequested) {
        std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
        if (!vsrRequested) {
            videoSuperResolutionReason_.store(FFF3FPVideoSuperResolutionReason::NotRequested,
                std::memory_order_release);
            videoSuperResolutionActive_.store(false, std::memory_order_release);
        }
        if (!hdrRequested) {
            videoTrueHdrReason_.store(FFF3FPVideoAutoHdrReason::NotRequested,
                std::memory_order_release);
            videoTrueHdrActive_.store(false, std::memory_order_release);
        }
    }
    if (d3d12_) {
        NvidiaD3D12VideoBridge::Request request;
        request.vsrRequested = vsrRequested;
        request.hdrRequested = hdrRequested;
        // At 1:1 there is no resampling to protect, so the video processor can
        // take the SDR YUV->RGB conversion for HighQuality too. The size gate
        // below keeps that trade above 1440p: the RGB intermediate and Blt are
        // full-resolution costs, while the shader path already has the planes.
        const bool oneToOne = destination.drawWidth == sourceWidth_ &&
            destination.drawHeight == sourceHeight_;
        const auto targetWidth = static_cast<UINT>(std::max(destination.drawWidth, 1.0f));
        const auto targetHeight = static_cast<UINT>(std::max(destination.drawHeight, 1.0f));
        // HDR10 -> linear scRGB is a color conversion, not an AutoHDR request:
        // it must remain available even when the user has AutoHDR off. The
        // bridge's HDR-RGB path feeds the same R16F picture shader that the
        // three-plane path uses, so this only changes who performs YUV/PQ
        // conversion, not the output encoding.
        // HDR10 defaults to decoder-surface direct sampling + three-plane shader.
        // The hdrRgb bridge arm is an explicit fallback only (FFF3FP_HDR_BRIDGE=1),
        // for A/B against the direct path; it is not requested by default.
        request.hdrRgbRequested = HdrRgbBridgeForced() &&
            d3d12_->HdrVpSizeEligible(targetWidth, targetHeight) &&
            d3d12_->HdrVpEnabled() &&
            decodedTransfer_.load(std::memory_order_acquire) == 1 &&
            actualMode_ == FFF3FPColorMode::MapToHdr && swapHdr_ &&
            !sourceInterlaced_ && sourceBitDepth_ >= 10 &&
            (sourceColorSpace_ == AVCOL_SPC_BT2020_NCL ||
             sourceColorSpace_ == AVCOL_SPC_BT2020_CL) &&
            (scalingQuality_ == FFF3FPVideoScalingQuality::Balanced || oneToOne) &&
            viewRotation_.load(std::memory_order_acquire) == 0;
        request.hdrOutputAvailable = actualMode_ == FFF3FPColorMode::MapToHdr && swapHdr_;
        request.sourceSdr = decodedTransfer_.load(std::memory_order_acquire) == 0;
        request.sourceWidth = sourceWidth_;
        request.sourceHeight = sourceHeight_;
        request.targetWidth = targetWidth;
        request.targetHeight = targetHeight;
        const auto frameRate = FrameRateRational(MediaFrameRateCeilingHz());
        request.sourceFrameRateNum = frameRate.Numerator;
        request.sourceFrameRateDen = frameRate.Denominator;
        // TrueHDR at 4K is the dominant cost. Above 60 fps, cap the pass at
        // 1080p (or the source size, whichever is smaller) and let the picture
        // shader upscale. 24/30 fps film keeps the full-resolution pass.
        if (hdrRequested && MediaFrameRateCeilingHz() > 60.0) {
            const UINT cap = TrueHdrMaxDimension();
            if (cap != 0) {
                UINT maxWidth = targetWidth;
                UINT maxHeight = targetHeight;
                if (cap == 1u) {
                    maxWidth = sourceWidth_;
                    maxHeight = sourceHeight_;
                } else {
                    // The cap names the output height; keep a 16:9 width budget
                    // so 1080 means 1920x1080 rather than 1080x541 on a 2:1
                    // target.
                    const UINT capWidth = cap >= 1440u ? 2560u : 1920u;
                    maxWidth = std::min(maxWidth, capWidth);
                    maxHeight = std::min(maxHeight, cap);
                }
                if (maxWidth > 0 && maxHeight > 0 &&
                    (maxWidth < targetWidth || maxHeight < targetHeight)) {
                    const auto scale = std::min({
                        1.0f,
                        static_cast<float>(maxWidth) / static_cast<float>(targetWidth),
                        static_cast<float>(maxHeight) / static_cast<float>(targetHeight)});
                    request.processingWidth = std::max(2u,
                        static_cast<UINT>(std::lround(targetWidth * scale)) & ~1u);
                    request.processingHeight = std::max(2u,
                        static_cast<UINT>(std::lround(targetHeight * scale)) & ~1u);
                }
            }
        }
        request.rotation = viewRotation_.load(std::memory_order_acquire);
        d3d12_->SetNvidiaRequests(request);
    }
    SetDrawSettings(destination.drawWidth, destination.drawHeight, 0);
    picture.video = cachedVideoSettings_;
    picture.dynamic = cachedD3D12Dynamic_;
    picture.auxiliary = cachedD3D12Auxiliary_;
    picture.viewport = {destination.left, destination.top, destination.drawWidth, destination.drawHeight, 0, 1};
    picture.planeCount = sourceInputLayout_ == 1 ? 3u : sourceInputLayout_ == 2 ? 2u : 1u;
    picture.fullRange = sourceFullRange_;
    picture.colorSpace = VideoProcessorInputColorSpace(sourceColorSpace_,
        sourceFullRange_, sourceCodedWidth_);
    picture.interlaced = sourceInterlaced_;
    picture.allowScale = cachedVideoSettings_.projection360 == 0;
    // Balanced asks for the low-overhead D3D12 path: one picture pass samples the
    // source directly, while HighQuality keeps the separable Lanczos chain.
    picture.fastScale = scalingQuality_ == FFF3FPVideoScalingQuality::Balanced;
    const auto swap = (viewRotation_.load(std::memory_order_acquire) & 1u) != 0;
    picture.scaleFilter = SelectScaleFilter(static_cast<float>(swap ? destination.height : destination.width) / sourceWidth_,
        static_cast<float>(swap ? destination.width : destination.height) / sourceHeight_);
    picture.coverBackdrop = sourceCoverArt_;
    if (picture.coverBackdrop) {
        picture.backdropTint = coverBackdropTintArgb_.load(std::memory_order_acquire);
        picture.backdropRadius = std::bit_cast<float>(coverBackdropBlurRadiusBits_.load(std::memory_order_acquire));
        picture.backdropPasses = coverBackdropBlurPasses_.load(std::memory_order_acquire);
        picture.backdropDownsample = coverBackdropDownsampleFactor_.load(std::memory_order_acquire);
    }
}

std::size_t PlayerVideoRenderer::CollectD3D12Overlays(FFF3FPD3D12Overlay* overlays,
    const bool discOnly) noexcept {
    static_assert(D3D12VideoRenderer::OverlayCount == static_cast<UINT>(TimedTextLayerSlot::Disc) + 1);
    std::size_t count = 0;
    for (const auto slot : {TimedTextLayerSlot::Danmaku, TimedTextLayerSlot::Subtitle,
        TimedTextLayerSlot::Lyrics, TimedTextLayerSlot::Disc, TimedTextLayerSlot::PlayerInformation}) {
        if (discOnly && slot != TimedTextLayerSlot::Disc) continue;
        const auto index = static_cast<UINT>(slot);
        if (!timedTextTextures_[index] || !timedTextRenderedCommandCounts_[index]) continue;
        auto& overlay = overlays[count++];
        overlay.index = index;
        overlay.viewport = {0, 0, static_cast<float>(swapWidth_), static_cast<float>(swapHeight_), 0, 1};
        if (slot == TimedTextLayerSlot::Disc) {
            const auto aspect = discAspect_.load();
            const auto rect = CalculateVideoDestination(aspect > 0 ? static_cast<unsigned>(aspect * 10000) : sourceWidth_,
                aspect > 0 ? 10000u : sourceHeight_, swapWidth_, swapHeight_);
            overlay.viewport = {static_cast<float>(rect.x), static_cast<float>(rect.y),
                static_cast<float>(rect.width), static_cast<float>(rect.height), 0, 1};
        }
        const auto hdrLinear = !sdrReadback_ && swapHdr_;
        const auto flags = (timedTextRenderedHdrHighlights_[index] ? 1u : 0u) |
            (hdrLinear ? 2u : 0u);
        overlay.constants = {sdrReadback_ ? 0u : static_cast<std::uint32_t>(actualMode_),
            0, 0, flags, 0, 0,
            std::bit_cast<std::uint32_t>(cachedVideoSettings_.paperWhite),
            std::bit_cast<std::uint32_t>(cachedVideoSettings_.targetPeak)};
    }
    return count;
}

void PlayerVideoRenderer::PublishD3D12NvidiaStatus() noexcept {
    if (!d3d12_) return;
    std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
    const auto& bridge = d3d12_->NvidiaStatus();
    const auto nvidia = nvidiaAdapter_.load(std::memory_order_acquire);
    const auto vsrRequested =
        requestedVideoSuperResolution_.load(std::memory_order_acquire) !=
            FFF3FPVideoSuperResolution::Off;
    const auto hdrRequested = EffectiveVideoAutoHdrRequest() != FFF3FPVideoAutoHdr::Off;
    const auto vsrCadenceWarning =
        videoSuperResolutionCadenceWarning_.load(std::memory_order_acquire);
    const auto hdrCadenceWarning =
        videoAutoHdrCadenceWarning_.load(std::memory_order_acquire);
    const auto stageContains = [&](const char* text) noexcept {
        return bridge.lastStage != nullptr && std::strstr(bridge.lastStage, text) != nullptr;
    };

    if (!vsrRequested) {
        videoSuperResolutionReason_.store(FFF3FPVideoSuperResolutionReason::NotRequested,
            std::memory_order_release);
        videoSuperResolutionActive_.store(false, std::memory_order_release);
        videoSuperResolutionRejected_.store(false, std::memory_order_release);
        videoSuperResolutionSourceWidth_.store(0, std::memory_order_release);
        videoSuperResolutionSourceHeight_.store(0, std::memory_order_release);
        videoSuperResolutionTargetWidth_.store(0, std::memory_order_release);
        videoSuperResolutionTargetHeight_.store(0, std::memory_order_release);
    } else {
        auto reason = FFF3FPVideoSuperResolutionReason::DriverRejected;
        const auto sourceW = bridge.sourceWidth != 0 ? bridge.sourceWidth : sourceWidth_;
        const auto sourceH = bridge.sourceHeight != 0 ? bridge.sourceHeight : sourceHeight_;
        const auto targetW = bridge.targetWidth;
        const auto targetH = bridge.targetHeight;
        if (bridge.vsrActive) {
            reason = vsrCadenceWarning
                ? FFF3FPVideoSuperResolutionReason::CadenceWarning
                : FFF3FPVideoSuperResolutionReason::None;
        } else if (bridge.vsrYieldedToHdr) reason = FFF3FPVideoSuperResolutionReason::YieldedToAutoHdr;
        else if (!nvidia || stageContains("not NVIDIA")) reason = FFF3FPVideoSuperResolutionReason::NotNvidiaAdapter;
        // Source-format/mode bypass must be checked before bridge.initialized:
        // a skipped frame never initialized the bridge and is not a backend issue.
        else if (stageContains("frame bypassed") || stageContains("not NV12") ||
            stageContains("no shared source"))
            reason = FFF3FPVideoSuperResolutionReason::UnsupportedSourceFormat;
        else if (bridge.vsrResolutionOutOfRange ||
            (sourceH != 0 && (sourceH < 360 || sourceH > 1440)))
            reason = FFF3FPVideoSuperResolutionReason::SourceResolutionOutOfRange;
        else if (bridge.vsrNotUpscaling || stageContains("VSR target is not an upscale") ||
            (sourceW != 0 && targetW != 0 && targetW <= sourceW && targetH <= sourceH))
            reason = FFF3FPVideoSuperResolutionReason::NotUpscaling;
        else if (bridge.vsrRejected || stageContains("previously rejected"))
            reason = FFF3FPVideoSuperResolutionReason::DriverRejected;
        else if (!bridge.initialized) {
            // D3D12 has its own NVIDIA bridge and must never report
            // UnsupportedRenderBackend here. Not-yet-attempted / prerequisite
            // wait -> NotRequested (host shows "not yet evaluated"); an actual
            // init failure (lastHr failed) -> DriverRejected.
            reason = FAILED(bridge.lastHr)
                ? FFF3FPVideoSuperResolutionReason::DriverRejected
                : FFF3FPVideoSuperResolutionReason::NotRequested;
        } else if (stageContains("target size") || stageContains("geometry")) {
            reason = targetW <= sourceW && targetH <= sourceH ?
                FFF3FPVideoSuperResolutionReason::NotUpscaling :
                FFF3FPVideoSuperResolutionReason::SourceResolutionOutOfRange;
        }
        // Write the reason before the active bit so a concurrent status poll can
        // never observe "inactive + None" (which reads as "no reason reported").
        videoSuperResolutionReason_.store(reason, std::memory_order_release);
        videoSuperResolutionActive_.store(bridge.vsrActive, std::memory_order_release);
        videoSuperResolutionRejected_.store(bridge.vsrRejected, std::memory_order_release);
        videoSuperResolutionSourceWidth_.store(bridge.sourceWidth, std::memory_order_release);
        videoSuperResolutionSourceHeight_.store(bridge.sourceHeight, std::memory_order_release);
        videoSuperResolutionTargetWidth_.store(bridge.targetWidth, std::memory_order_release);
        videoSuperResolutionTargetHeight_.store(bridge.targetHeight, std::memory_order_release);
    }

    if (!hdrRequested) {
        videoTrueHdrReason_.store(FFF3FPVideoAutoHdrReason::NotRequested,
            std::memory_order_release);
        videoTrueHdrActive_.store(false, std::memory_order_release);
        videoTrueHdrRejected_.store(false, std::memory_order_release);
        videoTrueHdrSourceWidth_.store(0, std::memory_order_release);
        videoTrueHdrSourceHeight_.store(0, std::memory_order_release);
        videoTrueHdrOutputWidth_.store(0, std::memory_order_release);
        videoTrueHdrOutputHeight_.store(0, std::memory_order_release);
    } else {
        auto reason = FFF3FPVideoAutoHdrReason::DriverRejected;
        if (bridge.hdrActive) {
            reason = hdrCadenceWarning
                ? FFF3FPVideoAutoHdrReason::CadenceWarning
                : FFF3FPVideoAutoHdrReason::None;
        } else if (!nvidia || stageContains("not NVIDIA")) reason = FFF3FPVideoAutoHdrReason::NotNvidiaAdapter;
        else if (decodedTransfer_.load(std::memory_order_acquire) != 0)
            reason = FFF3FPVideoAutoHdrReason::NotSdrSource;
        else if (!(actualMode_ == FFF3FPColorMode::MapToHdr && swapHdr_) ||
            !bridge.hdrOutputAvailable)
            reason = FFF3FPVideoAutoHdrReason::OutputPathNotHdr;
        else if (stageContains("frame bypassed") || stageContains("not NV12") ||
            stageContains("no shared source"))
            reason = FFF3FPVideoAutoHdrReason::UnsupportedSourceFormat;
        else if (bridge.hdrRejected || stageContains("TrueHDR)") ||
            stageContains("TrueHDR previously rejected")) {
            // RebuildProcessor(TrueHDR) is the capability probe/set stage.
            reason = FFF3FPVideoAutoHdrReason::NotSupportedByDriver;
        } else if (!bridge.initialized) {
            // Same rule as VSR: D3D12 owns a bridge path and never reports
            // UnsupportedRenderBackend; distinguish pre-init wait from failure.
            reason = FAILED(bridge.lastHr)
                ? FFF3FPVideoAutoHdrReason::DriverRejected
                : FFF3FPVideoAutoHdrReason::NotRequested;
        }
        // Same publication order as VSR: reason first, active bit second.
        videoTrueHdrReason_.store(reason, std::memory_order_release);
        videoTrueHdrActive_.store(bridge.hdrActive, std::memory_order_release);
        videoTrueHdrRejected_.store(bridge.hdrRejected, std::memory_order_release);
        videoTrueHdrSourceWidth_.store(bridge.sourceWidth, std::memory_order_release);
        videoTrueHdrSourceHeight_.store(bridge.sourceHeight, std::memory_order_release);
        videoTrueHdrOutputWidth_.store(bridge.hdrActive ? bridge.outputWidth : 0,
            std::memory_order_release);
        videoTrueHdrOutputHeight_.store(bridge.hdrActive ? bridge.outputHeight : 0,
            std::memory_order_release);
    }
}

FFFResult PlayerVideoRenderer::SubmitD3D12Frame(const bool compositesTimedText,
    const bool drawVideo) noexcept {
    if (!d3d12_) return FFFResult::InvalidState;
    const auto start = std::chrono::steady_clock::now();
    const bool video = drawVideo && hasCachedVideo_;
    // The waitable object is the real backpressure point for a flip chain. Wait
    // before building/recording this frame, and only for a video picture: an
    // overlay-only repaint or ClearSurface() must not be throttled to the video
    // queue's latency, or a 120 Hz danmaku layer is capped to the video cadence.
    if (video && swapChainWaitable_ != nullptr && !SkipPresentRequested())
        (void)WaitForSingleObjectEx(swapChainWaitable_, 100, FALSE);
    FFF3FPD3D12Picture picture{};
    if (video) BuildD3D12Picture(picture, swapWidth_, swapHeight_);
    if (deviceRecoveryRequested_.load()) return FFFResult::DeviceFailure;
    std::array<FFF3FPD3D12Overlay, D3D12VideoRenderer::OverlayCount> overlays{};
    const auto count = compositesTimedText ? CollectD3D12Overlays(overlays.data(), false) : 0;
    // Diff only the inexpensive counters; timestamp reads belong to the diagnostic API.
    const auto previous = d3d12_->ScaleStats();
    const auto hr = d3d12_->Submit(swapChain_, video ? &picture : nullptr, std::span(overlays.data(), count));
    if (FAILED(hr)) {
        // A rejected present must not leave the previous frame's VSR/HDR bits
        // readable as if this frame had been enhanced.
        d3d12_->MarkNvidiaBridgeFailed(hr);
        PublishD3D12NvidiaStatus();
        return HandleD3D12Error(hr, "D3D12 video/overlay submission");
    }
    ++backBufferAcquisitionCount_;
    if (video) {
        const auto scale = d3d12_->ScaleStats();
        scalePassCount_.fetch_add(scale.first - previous.first, std::memory_order_relaxed);
        scalePass100ns_.fetch_add(scale.second - previous.second, std::memory_order_relaxed);
        mainDraw100ns_.fetch_add(To100ns(std::chrono::steady_clock::now() - start), std::memory_order_relaxed);
        PublishD3D12NvidiaStatus();
        // P4 cadence probe: TrueHDR's GPU cost can exceed the source cadence by
        // a wide margin. If a >60 fps source is presented below 80% of its
        // cadence for one second, latch a user-visible warning on the original
        // NV HDR line. AutoHDR itself stays active: the user decides whether to
        // turn it off. The warning clears as soon as the cadence returns to
        // 80%, so the prompt follows the stated condition.
        // FFF3FP_TRUEHDR_FORCE=1 suppresses the probe for tests.
        if (videoTrueHdrActive_.load(std::memory_order_acquire)) {
            static const bool force = [] {
                wchar_t value[8]{};
                const auto written = GetEnvironmentVariableW(L"FFF3FP_TRUEHDR_FORCE", value,
                    ARRAYSIZE(value));
                return written > 0 && value[0] == L'1';
            }();
            const auto sourceHz = MediaFrameRateCeilingHz();
            if (!force && sourceHz > 60.0) {
                const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                const auto startMs = autoHdrWindowStartMs_.load(std::memory_order_acquire);
                if (startMs == 0) {
                    autoHdrWindowStartMs_.store(nowMs, std::memory_order_release);
                    autoHdrWindowFrames_.store(0, std::memory_order_release);
                }
                const auto frames = autoHdrWindowFrames_.fetch_add(1,
                    std::memory_order_acq_rel) + 1;
                if (startMs != 0 && nowMs - startMs >= 1000) {
                    const auto presented = static_cast<double>(frames) * 1000.0 /
                        static_cast<double>(nowMs - startMs);
                    if (presented < sourceHz * 0.8) {
                        // Do not disable the user's AutoHDR. Latch a warning
                        // that the host renders on the original NV HDR line;
                        // the user chooses whether to trade quality for rate.
                        if (!videoAutoHdrCadenceWarning_.exchange(true,
                                std::memory_order_acq_rel)) {
                            std::fprintf(stderr,
                                "[truehdr] cadence warning: source=%.1ffps presented=%.1ffps\n",
                                sourceHz, presented);
                        }
                    } else if (videoAutoHdrCadenceWarning_.exchange(false,
                                   std::memory_order_acq_rel)) {
                        std::fprintf(stderr,
                            "[truehdr] cadence warning cleared: source=%.1ffps presented=%.1ffps\n",
                            sourceHz, presented);
                    }
                    autoHdrWindowStartMs_.store(0, std::memory_order_release);
                    autoHdrWindowFrames_.store(0, std::memory_order_release);
                }
            } else {
                videoAutoHdrCadenceWarning_.store(false, std::memory_order_release);
            }
        } else {
            autoHdrWindowStartMs_.store(0, std::memory_order_release);
            autoHdrWindowFrames_.store(0, std::memory_order_release);
        }
        // P5 cadence probe for VSR. HDR has its own window above; while AutoHDR
        // is off, a 4K VSR pass can still cap a 120 fps source near 100 fps.
        // Same policy: keep VSR active and warn on the original RTX VSR line.
        if (videoSuperResolutionActive_.load(std::memory_order_acquire) &&
            !videoTrueHdrActive_.load(std::memory_order_acquire)) {
            static const bool forceVsr = [] {
                wchar_t value[8]{};
                const auto written = GetEnvironmentVariableW(L"FFF3FP_VSR_FORCE", value,
                    ARRAYSIZE(value));
                return written > 0 && value[0] == L'1';
            }();
            const auto sourceHz = MediaFrameRateCeilingHz();
            if (!forceVsr && sourceHz > 60.0) {
                const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                const auto startMs = vsrWindowStartMs_.load(std::memory_order_acquire);
                if (startMs == 0) {
                    vsrWindowStartMs_.store(nowMs, std::memory_order_release);
                    vsrWindowFrames_.store(0, std::memory_order_release);
                }
                const auto frames = vsrWindowFrames_.fetch_add(1,
                    std::memory_order_acq_rel) + 1;
                if (startMs != 0 && nowMs - startMs >= 1000) {
                    const auto presented = static_cast<double>(frames) * 1000.0 /
                        static_cast<double>(nowMs - startMs);
                    if (presented < sourceHz * 0.8) {
                        // VSR stays on. The host shows the warning next to the
                        // original RTX VSR control; no silent downgrade.
                        if (!videoSuperResolutionCadenceWarning_.exchange(true,
                                std::memory_order_acq_rel)) {
                            std::fprintf(stderr,
                                "[vsr] cadence warning: source=%.1ffps presented=%.1ffps\n",
                                sourceHz, presented);
                        }
                    } else if (videoSuperResolutionCadenceWarning_.exchange(false,
                                   std::memory_order_acq_rel)) {
                        std::fprintf(stderr,
                            "[vsr] cadence warning cleared: source=%.1ffps presented=%.1ffps\n",
                            sourceHz, presented);
                    }
                    vsrWindowStartMs_.store(0, std::memory_order_release);
                    vsrWindowFrames_.store(0, std::memory_order_release);
                }
            } else {
                videoSuperResolutionCadenceWarning_.store(false, std::memory_order_release);
            }
        } else {
            vsrWindowStartMs_.store(0, std::memory_order_release);
            vsrWindowFrames_.store(0, std::memory_order_release);
        }
        actualVideoScalingMode_.store(
            videoSuperResolutionActive_.load(std::memory_order_acquire) ||
            videoTrueHdrActive_.load(std::memory_order_acquire)
                ? FFF3FPVideoScalingMode::D3D11VideoProcessor
                : FFF3FPVideoScalingMode::Shader);
        PublishPictureLayout(LayoutPicture(swapWidth_, swapHeight_));
    } else {
        d3d12_->MarkNvidiaBridgeSkipped();
        PublishD3D12NvidiaStatus();
        actualVideoScalingMode_.store(FFF3FPVideoScalingMode::Shader);
    }
    PublishVideoRenderDiagnostics();
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::ReadD3D12Picture(const std::uint32_t width, const std::uint32_t height,
    const std::uint32_t format, const std::uint32_t x, const std::uint32_t y,
    const std::uint32_t regionWidth, const std::uint32_t regionHeight, void* pixels,
    const std::uint64_t capacity, const bool withOverlays, const bool discOnly) noexcept {
    if (!d3d12_) return FFFResult::InvalidState;
    const auto rowBytes = static_cast<std::uint64_t>(regionWidth) *
        (format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u);
    if (!pixels || rowBytes * regionHeight > capacity) return FFFResult::BufferTooSmall;
    FFF3FPD3D12Picture picture{};
    if (!discOnly) BuildD3D12Picture(picture, width, height);
    std::array<FFF3FPD3D12Overlay, D3D12VideoRenderer::OverlayCount> overlays{};
    std::size_t count = 0;
    if (withOverlays) {
        for (const auto slot : {TimedTextLayerSlot::Danmaku, TimedTextLayerSlot::Subtitle,
            TimedTextLayerSlot::Lyrics, TimedTextLayerSlot::Disc, TimedTextLayerSlot::PlayerInformation}) {
            if (discOnly && slot != TimedTextLayerSlot::Disc) continue;
            const auto result = DrawTimedText(slot);
            if (result != FFFResult::Success) return result;
        }
        count = CollectD3D12Overlays(overlays.data(), discOnly);
    }
    const D3D12_BOX box{x, y, 0, x + regionWidth, y + regionHeight, 1};
    const auto hr = d3d12_->ReadPicture(width, height, static_cast<DXGI_FORMAT>(format),
        discOnly ? nullptr : &picture, std::span(overlays.data(), count), box, pixels, capacity);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[d3d12] ReadPicture failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        if (RequestRecoveryIfDeviceLostLocked()) return FFFResult::DeviceFailure;
        return hr == E_OUTOFMEMORY ? FFFResult::NotSupported : FFFResult::DeviceFailure;
    }
    if (!discOnly) PublishD3D12NvidiaStatus();
    PublishVideoRenderDiagnostics();
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::AcquireBackBufferTarget(ID3D11Texture2D** buffer,
    ID3D11RenderTargetView** target) noexcept {
    if (!buffer || !target) return FFFResult::InvalidArgument;
    *buffer = nullptr;
    *target = nullptr;
    if (!swapChain_ || !device_ || d3d12_) return FFFResult::InvalidState;
    // D3D11 flip-model exposes the current writable buffer through logical
    // index 0; neither this texture nor its RTV may be cached across flips.
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(buffer))) ||
        FAILED(device_->CreateRenderTargetView(*buffer, nullptr, target))) {
        ReleaseCom(*target);
        ReleaseCom(*buffer);
        SetError("Could not acquire the current D3D11 playback back buffer.");
        return FFFResult::DeviceFailure;
    }
    ++backBufferAcquisitionCount_;
    return FFFResult::Success;
}

void PlayerVideoRenderer::ReleaseOffscreenTarget() noexcept {
    if (offscreenTarget_ != nullptr) { offscreenTarget_->Release(); offscreenTarget_ = nullptr; }
    if (offscreenTexture_ != nullptr) { offscreenTexture_->Release(); offscreenTexture_ = nullptr; }
    offscreenWidth_ = offscreenHeight_ = offscreenFormat_ = 0;
}

FFFResult PlayerVideoRenderer::AcquireOffscreenTarget(const std::uint32_t width,
    const std::uint32_t height, const std::uint32_t format,
    ID3D11Texture2D** texture, ID3D11RenderTargetView** target) noexcept {
    if (texture == nullptr || target == nullptr || device_ == nullptr)
        return FFFResult::InvalidArgument;
    *texture = nullptr; *target = nullptr;
    if (width == 0 || height == 0) return FFFResult::InvalidArgument;
    // 0 = BGRA8 (SDR), 1 = RGBA16F (linear scRGB, for HDR and wide-gamut SDR).
    const auto dxgiFormat = format == 1 ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                        : DXGI_FORMAT_B8G8R8A8_UNORM;
    if (offscreenTexture_ != nullptr && offscreenWidth_ == width &&
        offscreenHeight_ == height && offscreenFormat_ == format) {
        *texture = offscreenTexture_;
        *target = offscreenTarget_;
        return FFFResult::Success;
    }
    ReleaseOffscreenTarget();
    D3D11_TEXTURE2D_DESC description{};
    description.Width = width;
    description.Height = height;
    description.MipLevels = description.ArraySize = 1;
    description.Format = dxgiFormat;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device_->CreateTexture2D(&description, nullptr,
            &offscreenTexture_)) ||
        FAILED(device_->CreateRenderTargetView(offscreenTexture_, nullptr,
            &offscreenTarget_))) {
        ReleaseOffscreenTarget();
        SetError("Could not create the screenshot readback surface.");
        return FFFResult::DeviceFailure;
    }
    offscreenWidth_ = width;
    offscreenHeight_ = height;
    offscreenFormat_ = format;
    *texture = offscreenTexture_;
    *target = offscreenTarget_;
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::ReadbackTexture(ID3D11Texture2D* const source,
    void* const pixels, const std::uint32_t capacity, const std::uint32_t width,
    const std::uint32_t height, const std::uint32_t format) noexcept {
    if (source == nullptr || pixels == nullptr || device_ == nullptr || context_ == nullptr)
        return FFFResult::InvalidArgument;
    // BGRA8 is 4 bytes per pixel, RGBA16F is 8. The byte count is what the host
    // sized its buffer with, so it is the contract that matters here.
    const std::uint64_t bytesPerPixel = format == 1 ? 8u : 4u;
    const std::uint64_t bytes =
        static_cast<std::uint64_t>(width) * height * bytesPerPixel;
    if (bytes > capacity) return FFFResult::BufferTooSmall;

    D3D11_TEXTURE2D_DESC description{};
    source->GetDesc(&description);
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    description.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device_->CreateTexture2D(&description, nullptr, &staging)))
        return FFFResult::DeviceFailure;
    context_->CopyResource(staging.Get(), source);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        return FFFResult::DeviceFailure;
    const auto* rows = static_cast<const std::uint8_t*>(mapped.pData);
    auto* out = static_cast<std::uint8_t*>(pixels);
    if (format == 1) {
        // Source is DXGI_FORMAT_R16G16B16A16_FLOAT: HALF per channel, already in the
        // scRGB linear contract (1.0 = 80 nits), so this is a pure copy with the
        // RowPitch removed. Callers must NOT treat these as 8-bit code values.
        const auto rowBytes = static_cast<std::size_t>(width) * 8u;
        for (std::uint32_t row = 0; row < height; ++row)
            std::memcpy(out + static_cast<std::size_t>(row) * rowBytes,
                rows + static_cast<std::size_t>(row) * mapped.RowPitch, rowBytes);
    } else {
        // Source is DXGI_FORMAT_B8G8R8A8_UNORM. Emit BGRA byte order so the caller
        // can wrap it as 32bpp with no per-pixel work (Windows bitmaps are BGRA).
        const auto rowBytes = static_cast<std::size_t>(width) * 4u;
        for (std::uint32_t row = 0; row < height; ++row)
            std::memcpy(out + static_cast<std::size_t>(row) * rowBytes,
                rows + static_cast<std::size_t>(row) * mapped.RowPitch, rowBytes);
    }
    context_->Unmap(staging.Get(), 0);
    return FFFResult::Success;
}

FFFScreenshotToneMap::DownMapParams
PlayerVideoRenderer::ScreenshotDownMapParams() const noexcept {
    FFFScreenshotToneMap::DownMapParams params{};
    params.paperWhiteNits = EffectivePaperWhiteNits();
    params.sdrPeakNits = sdrPeakNits_;
    // TrueHDR retags the frame to a 1000-nit PQ/2020 contract; an ordinary
    // stream reports its own mastering/HLG peak (floored at the paper white
    // so a mislabelled SDR stream cannot open a brighter-than-input window).
    params.sourcePeakNits = videoTrueHdrActive_.load(std::memory_order_acquire)
        ? 1000.0f
        : std::max(hdrProcessor_.State().sourcePeakNits, params.paperWhiteNits);
    params.hdrSource = videoTrueHdrActive_.load(std::memory_order_acquire) ||
        hdrProcessor_.IsHdrSourceStream();
    // BT.709 transfer keeps the video OETF on the SDR output even when the
    // source primaries need a gamut matrix; other transfer curves keep sRGB.
    params.sdrBt709Encode = cachedVideoSettings_.transfer == 0;
    params.sdrConstantLuminance = cachedVideoSettings_.kr == -1.0f;
    return params;
}

FFFResult PlayerVideoRenderer::CopyFrame(void* const pixels,
    const std::uint32_t capacity, std::uint32_t& width, std::uint32_t& height,
    const std::uint32_t layout, const std::uint32_t format) noexcept {
    if (layout > 1 || format > 1) return FFFResult::InvalidArgument;
    std::lock_guard deviceLock(deviceMutex_);
    if (!hasCachedVideo_ || (!d3d12_ && (!device_ || !context_)))
        return FFFResult::InvalidState;
    std::lock_guard presentLock(presentMutex_);
    return CopyFrameLocked(pixels, capacity, width, height, layout, format);
}

FFFResult PlayerVideoRenderer::CopyFrameLocked(void* const pixels,
    const std::uint32_t capacity, std::uint32_t& width, std::uint32_t& height,
    const std::uint32_t layout, const std::uint32_t format) noexcept {
    // Source resolution honours the view rotation: an odd quarter turn presents the
    // picture with its axes swapped, and a screenshot of a rotated photo must come
    // out portrait rather than letterboxed into a landscape frame.
    const auto rotated = (viewRotation_.load(std::memory_order_acquire) & 1u) != 0;
    const auto sourceLayoutWidth = rotated ? sourceHeight_ : sourceWidth_;
    const auto sourceLayoutHeight = rotated ? sourceWidth_ : sourceHeight_;
    const auto targetWidth = layout == 1 ? swapWidth_ : sourceLayoutWidth;
    const auto targetHeight = layout == 1 ? swapHeight_ : sourceLayoutHeight;
    if (targetWidth == 0 || targetHeight == 0) return FFFResult::InvalidState;

    width = targetWidth;
    height = targetHeight;
    if (pixels == nullptr)
        return FFFResult::BufferTooSmall;   // size query: caller re-calls with a buffer

    // Reject short buffers before drawing or changing any temporary state.
    if (capacity < static_cast<std::uint64_t>(targetWidth) * targetHeight * (format == 1 ? 8u : 4u))
        return FFFResult::BufferTooSmall;
    // PNG 8-bit SDR product on the 16-bit HDR / wide-gamut chains: read the
    // rendered FP16 frame and down-map it on the CPU with the shared
    // TrueToneCap-style kernel (paper-white-anchored segmented curve; see
    // ScreenshotToneMap.h). The classification-free kernel covers SDR sources,
    // static HDR10/HLG and TrueHDR frames; a per-window ST 2094 curve or an
    // external colour transform cannot be reproduced from the rendered frame,
    // so those keep the scoped SDR re-render below.
    const bool sixteenBitChain = format == 0 && ShaderColorMode() >= 2u;
    bool scopedSdrRender = false;
    if (sixteenBitChain) {
        // The path decision below depends on which timed-text layers actually
        // rendered. Refresh the current layer generation first; the ordinary
        // presenter may not have drawn a newly submitted subtitle yet.
        for (const auto slot : {TimedTextLayerSlot::Danmaku, TimedTextLayerSlot::Subtitle,
            TimedTextLayerSlot::Lyrics, TimedTextLayerSlot::Disc,
            TimedTextLayerSlot::PlayerInformation}) {
            const auto result = DrawTimedText(slot);
            if (result != FFFResult::Success) return result;
        }
        const auto hdrState = hdrProcessor_.State();
        DynamicShaderSettings dynamicProbe{};
        std::array<float, kDynamicCurveLutWidth * kDynamicCurveLutRows> curveProbe{};
        if (hdrState.dynamic.externalTransform ||
            BuildDynamicToneSettings(hdrState.dynamic, dynamicProbe, curveProbe))
            scopedSdrRender = true;
        // D2D rasterises overlay layers into the FP16 surface in linear scRGB
        // (it applies the sRGB decode to the 8-bit source pixels), while the
        // video underneath carries the 709 paper-white raise. No single CPU
        // kernel can invert both transfers, so any rendered layer keeps the
        // scoped SDR re-render, which re-rasterises text and bitmaps in the
        // coded SDR domain the 8-bit product expects.
        for (const auto count : timedTextRenderedCommandCounts_)
            if (count != 0) { scopedSdrRender = true; break; }
    }
    const bool overrideSdr = scopedSdrRender;
    if (overrideSdr && hdrInputsDirty_.exchange(false)) RefreshHdrShaderInputs();
    const auto savedSettings = cachedVideoSettings_;
    const auto restoreOutput = [this, overrideSdr, savedSettings](PlayerVideoRenderer*) noexcept {
        if (!overrideSdr) return;
        sdrReadback_ = false;
        RefreshHdrShaderInputs();
        cachedVideoSettings_ = savedSettings;
        // Rebuild the presentation overlays before unlocking. SDR readback
        // re-rasterises text AND bitmaps rather than guessing which transfer
        // function produced a linear FP16 overlay pixel.
        ReleaseTimedTextResources(true);
        for (const auto slot : {TimedTextLayerSlot::Danmaku, TimedTextLayerSlot::Subtitle,
            TimedTextLayerSlot::Lyrics, TimedTextLayerSlot::Disc, TimedTextLayerSlot::PlayerInformation}) {
            if (DrawTimedText(slot) != FFFResult::Success) ReleaseTimedTextSlotResources(slot);
        }
        if (!d3d12_ && sourceCoverArt_) {
            coverBackdropVideoGeneration_ = UINT64_MAX;
            // A screenshot must not leave its SDR backdrop in the live HDR cache.
            if (RenderCoverBackdropCache() != FFFResult::Success)
                ReleaseCoverBackdropResources();
            cachedVideoSettings_ = savedSettings;
        }
    };
    std::unique_ptr<PlayerVideoRenderer, decltype(restoreOutput)> outputScope(this, restoreOutput);
    if (overrideSdr) {
        sdrReadback_ = true;
        RefreshHdrShaderInputs();
        ReleaseTimedTextResources(true);
        if (!d3d12_ && sourceCoverArt_) {
            coverBackdropVideoGeneration_ = UINT64_MAX;
            const auto backdrop = RenderCoverBackdropCache();
            if (backdrop != FFFResult::Success) return backdrop;
        }
    }

    if (d3d12_) {
        if (sixteenBitChain && !scopedSdrRender) {
            try {
                std::vector<std::uint16_t> half(
                    static_cast<std::size_t>(width) * height * 4u);
                const auto read = ReadD3D12Picture(width, height,
                    DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 0, width, height, half.data(),
                    static_cast<std::uint64_t>(half.size()) * sizeof(std::uint16_t), true);
                if (read != FFFResult::Success) return read;
                const auto params = ScreenshotDownMapParams();
                if (ShaderColorMode() == 3u)
                    FFFScreenshotToneMap::PqHalfToBgra8(half.data(),
                        static_cast<std::uint8_t*>(pixels),
                        static_cast<std::size_t>(width) * height, params);
                else
                    FFFScreenshotToneMap::ScRgbHalfToBgra8(half.data(),
                        static_cast<std::uint8_t*>(pixels),
                        static_cast<std::size_t>(width) * height, params);
            } catch (...) {
                return FFFResult::NativeFailure;
            }
            finalReadbackFormat_ = 8u;
            return FFFResult::Success;
        }
        const auto result = ReadD3D12Picture(width, height, format == 1 ? DXGI_FORMAT_R16G16B16A16_FLOAT :
            DXGI_FORMAT_B8G8R8A8_UNORM, 0, 0, width, height, pixels, capacity, true);
        if (result == FFFResult::Success) finalReadbackFormat_ = format == 1 ? 16u : 8u;
        return result;
    }

    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> target;
    const auto readFormat = (sixteenBitChain && !scopedSdrRender) ? 1u : format;
    const auto acquired = AcquireOffscreenTarget(targetWidth, targetHeight, readFormat,
        texture.GetAddressOf(), target.GetAddressOf());
    if (acquired != FFFResult::Success) return acquired;
    // AcquireOffscreenTarget hands back *borrowed* references to members it owns, and
    // those ComPtr locals would release them on scope exit -- dropping the refcount to
    // zero and leaving dangling members for the next call (measured as an access
    // violation on the second screenshot). Take our own reference for the duration.
    texture->AddRef();
    target->AddRef();

    constexpr float black[] = {0, 0, 0, 1};
    context_->ClearRenderTargetView(target.Get(), black);
    // Readback, not present: this blit feeds a CPU screenshot, so it wants the current
    // texture's pixels regardless of the presentation epoch -- no stale-epoch gating.
    const auto drawn = DrawCachedVideo(target.Get(), targetWidth, targetHeight, /*forPresent=*/false);
    if (drawn != FFFResult::Success) return drawn;
    // Subtitle/danmaku/lyrics layers are composited in the same order the presenter
    // uses, so the screenshot matches what the user sees rather than video only.
    const TimedTextLayerSlot slots[] = {TimedTextLayerSlot::Danmaku,
        TimedTextLayerSlot::Subtitle, TimedTextLayerSlot::Lyrics,
        TimedTextLayerSlot::Disc, TimedTextLayerSlot::PlayerInformation};
    for (const auto slot : slots) {
        const auto layerDrawn = DrawTimedText(slot);
        if (layerDrawn != FFFResult::Success) return layerDrawn;
        CompositeTimedText(target.Get(), slot);
    }
    context_->OMSetRenderTargets(0, nullptr, nullptr);

    if (sixteenBitChain && !scopedSdrRender) {
        try {
            std::vector<std::uint16_t> half(
                static_cast<std::size_t>(targetWidth) * targetHeight * 4u);
            const auto halfRead = ReadbackTexture(texture.Get(), half.data(),
                static_cast<std::uint32_t>(half.size() * sizeof(std::uint16_t)),
                targetWidth, targetHeight, 1);
            if (halfRead != FFFResult::Success) return halfRead;
            const auto params = ScreenshotDownMapParams();
            if (ShaderColorMode() == 3u)
                FFFScreenshotToneMap::PqHalfToBgra8(half.data(),
                    static_cast<std::uint8_t*>(pixels),
                    static_cast<std::size_t>(targetWidth) * targetHeight, params);
            else
                FFFScreenshotToneMap::ScRgbHalfToBgra8(half.data(),
                    static_cast<std::uint8_t*>(pixels),
                    static_cast<std::size_t>(targetWidth) * targetHeight, params);
        } catch (...) {
            return FFFResult::NativeFailure;
        }
        finalReadbackFormat_ = 8u;
        return FFFResult::Success;
    }
    const auto read = ReadbackTexture(texture.Get(), pixels, capacity, targetWidth,
        targetHeight, format);
    if (read != FFFResult::Success) return read;
    finalReadbackFormat_ = format == 1 ? 16u : 8u;
    return FFFResult::Success;
}

// JPEG XL 10-bit HDR screenshot product: the raw shader FP16 output and shared
// PQ quantization kernel. The paired PNG keeps CopyFrame's SDR compositor path.
FFFResult PlayerVideoRenderer::SaveScreenshotJxl(const char* pathUtf8) noexcept {
    std::uint32_t width = 0, height = 0;
    return SaveScreenshotJxlCore(pathUtf8, nullptr, 0, width, height, false);
}

FFFResult PlayerVideoRenderer::SaveScreenshotJxlWithPng(const char* pathUtf8,
    void* const pngPixels, const std::uint32_t pngCapacity,
    std::uint32_t& width, std::uint32_t& height) noexcept {
    return SaveScreenshotJxlCore(pathUtf8, pngPixels, pngCapacity, width, height, true);
}

FFFResult PlayerVideoRenderer::SaveScreenshotJxlCore(const char* pathUtf8,
    void* const pngPixels, const std::uint32_t pngCapacity,
    std::uint32_t& width, std::uint32_t& height, const bool requirePng) noexcept {
    width = 0;
    height = 0;
    if (!FFFScreenshotJxl::RuntimeAvailable()) return FFFResult::NotSupported;
    if (pathUtf8 == nullptr) return FFFResult::InvalidArgument;

    // The size query and both product renders stay under the same device/present
    // locks. The video cache and its color/overlay state cannot advance between
    // the raw FP16 JXL capture and the normal SDR CopyFrame path for PNG.
    std::lock_guard deviceLock(deviceMutex_);
    if (!hasCachedVideo_ || (!d3d12_ && (!device_ || !context_)))
        return FFFResult::InvalidState;
    std::lock_guard presentLock(presentMutex_);
    const auto captureColorMode = ShaderColorMode();
    if (captureColorMode < 2u) return FFFResult::NotSupported;

    auto result = CopyFrameLocked(nullptr, 0, width, height, 0, 1);
    if (result != FFFResult::BufferTooSmall || width == 0 || height == 0)
        return result == FFFResult::Success ? FFFResult::InvalidState : result;

    constexpr auto maxCapacity = std::numeric_limits<std::uint32_t>::max();
    const auto pixels64 = static_cast<std::uint64_t>(width) * height;
    if (pixels64 > maxCapacity / 8u) return FFFResult::BufferTooSmall;
    const auto halfBytes = pixels64 * 8u;
    const auto pngBytes = pixels64 * 4u;
    if (requirePng && (pngPixels == nullptr || pngBytes > pngCapacity))
        return FFFResult::BufferTooSmall;

    try {
        const auto pixels = static_cast<std::size_t>(pixels64);
        std::vector<std::uint16_t> capture(pixels * 4u);
        result = CopyFrameLocked(capture.data(), static_cast<std::uint32_t>(halfBytes),
            width, height, 0, 1);
        if (result != FFFResult::Success) return result;

        if (requirePng) {
            auto pngWidth = width;
            auto pngHeight = height;
            // Preserve CopyFrame(Bgra8)'s established SDR path. It may need a
            // scoped SDR re-render to reproduce timed text/bitmap overlays,
            // external transforms, or dynamic ST 2094; CPU down-mapping the
            // JXL FP16 capture cannot faithfully reconstruct those cases.
            result = CopyFrameLocked(pngPixels, pngCapacity, pngWidth, pngHeight, 0, 0);
            if (result != FFFResult::Success) return result;
            if (pngWidth != width || pngHeight != height) return FFFResult::InvalidState;
        }

        std::vector<std::uint16_t> pq10(pixels * 4u);
        if (captureColorMode == 3u)
            FFFScreenshotToneMap::PqHalfToJxlPq10(capture.data(), pq10.data(), pixels);
        else
            FFFScreenshotToneMap::ScRgbHalfToJxlPq10(capture.data(), pq10.data(), pixels);

        result = FFFScreenshotJxl::EncodePq10(pq10.data(), width, height, pathUtf8);
        if (result != FFFResult::Success) return result;
        return FFFResult::Success;
    } catch (...) {
        return FFFResult::NativeFailure;
    }
}

// The single place that answers "does this frame upload through the staging ring".
// Since 2026-10-20 the size table answers "no" by default (see the policy block
// above) and the ring only comes back through FFF3FP_UPLOAD_FORCE_STAGING=1; the
// two extra clauses are the parts worth having from upstream's measured ladder --
// the capacity gate, and a refusal that is remembered for the life of the device
// instead of retried every settlement window.
bool PlayerVideoRenderer::WantsStagingUpload(const std::uint32_t width,
    const std::uint32_t height) const noexcept {
    if (uploadRingUnavailable_.load(std::memory_order_acquire)) return false;
    const auto dedicated = dedicatedVideoMemoryBytes_.load(std::memory_order_acquire);
    if (dedicated != 0 && dedicated < UploadStagingVramFloor) return false;
    return UseDefaultUploadForSize(width, height);
}

FFFResult PlayerVideoRenderer::EnsurePipeline(const std::uint32_t sourceWidth,
    const std::uint32_t sourceHeight, const std::uint32_t inputLayout,
    const std::uint32_t bitDepth, const std::uint32_t chromaWidthShift,
    const std::uint32_t chromaHeightShift, const bool externalSource,
    const bool cudaInteropSource) noexcept {
    if (vertexShader_ == nullptr || pixelShader_ == nullptr || scalePixelShader_ == nullptr ||
        coverBackdropPixelShader_ == nullptr || timedTextPixelShader_ == nullptr ||
        sampler_ == nullptr || pointSampler_ == nullptr || panoramaSampler_ == nullptr ||
        constants_ == nullptr || scaleConstants_ == nullptr) {
        if (FAILED(device_->CreateVertexShader(FFFVertexShaderBytecode,
                sizeof(FFFVertexShaderBytecode), nullptr, &vertexShader_)) ||
            FAILED(device_->CreatePixelShader(FFFPixelShaderBytecode,
                sizeof(FFFPixelShaderBytecode), nullptr, &pixelShader_)) ||
            FAILED(device_->CreatePixelShader(FFFScalePixelShaderBytecode,
                sizeof(FFFScalePixelShaderBytecode), nullptr, &scalePixelShader_)) ||
            FAILED(device_->CreatePixelShader(FFFCoverBackdropPixelShaderBytecode,
                sizeof(FFFCoverBackdropPixelShaderBytecode), nullptr,
                &coverBackdropPixelShader_)) ||
            FAILED(device_->CreatePixelShader(FFFTimedTextPixelShaderBytecode,
                sizeof(FFFTimedTextPixelShaderBytecode), nullptr,
                &timedTextPixelShader_))) {
            SetError("Could not create the precompiled playback presentation shaders.");
            return FFFResult::DeviceFailure;
        }
        // Packed auxiliary-layer variant. Optional by construction: it is one extra
        // compile of the same source with FFF_EL_PACKED, and if the device refuses it
        // the layer simply keeps the planar upload path (CanComposeAuxiliaryFromSurface
        // answers no while this is null). Failing the whole pipeline here would turn a
        // missing optimisation into a playback failure.
        if (elPackedPixelShader_ == nullptr)
            (void)device_->CreatePixelShader(FFFPixelPackedShaderBytecode,
                sizeof(FFFPixelPackedShaderBytecode), nullptr, &elPackedPixelShader_);
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        D3D11_SAMPLER_DESC pointSampler = sampler;
        pointSampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        D3D11_SAMPLER_DESC panoramaSampler = sampler;
        panoramaSampler.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = sizeof(VideoShaderSettings); buffer.Usage = D3D11_USAGE_DEFAULT; buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_BUFFER_DESC scaleBuffer = buffer;
        scaleBuffer.ByteWidth = sizeof(ScaleShaderSettings);
        if (FAILED(device_->CreateSamplerState(&sampler, &sampler_)) ||
            FAILED(device_->CreateSamplerState(&pointSampler, &pointSampler_)) ||
            FAILED(device_->CreateSamplerState(&panoramaSampler, &panoramaSampler_)) ||
            FAILED(device_->CreateBuffer(&buffer, nullptr, &constants_)) ||
            FAILED(device_->CreateBuffer(&scaleBuffer, nullptr, &scaleConstants_))) {
            SetError("Could not create the presentation shader resources."); return FFFResult::DeviceFailure;
        }
        // The ST 2094 resources are optional: if either fails, dynamicCurveBuilt_
        // stays false and the shader takes its original path. Creating them is
        // therefore deliberately outside the hard-failure check above.
        D3D11_BUFFER_DESC dynamicBuffer = buffer;
        dynamicBuffer.ByteWidth = sizeof(DynamicShaderSettings);
        if (SUCCEEDED(device_->CreateBuffer(&dynamicBuffer, nullptr, &dynamicConstants_))) {
            D3D11_TEXTURE2D_DESC curve{};
            curve.Width = kDynamicCurveLutWidth;
            curve.Height = kDynamicCurveLutRows;
            curve.MipLevels = curve.ArraySize = 1;
            curve.Format = DXGI_FORMAT_R32_FLOAT;
            curve.SampleDesc.Count = 1;
            curve.Usage = D3D11_USAGE_DEFAULT;
            curve.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(device_->CreateTexture2D(&curve, nullptr, &dynamicCurveTexture_)) &&
                SUCCEEDED(device_->CreateShaderResourceView(
                    dynamicCurveTexture_, nullptr, &dynamicCurveView_))) {
                dynamicCurveBuilt_ = true;
            }
        }
        // Kind-3 colour transform: one 33^3 RGBA32_FLOAT table, uploaded per
        // installed table and sampled trilinearly. The payload's RGB is padded
        // with alpha=1 on upload: R32G32B32_FLOAT is not a samplable format on
        // this hardware (CheckFormatSupport lists no SHADER_SAMPLE bit).
        // Equivalent optionality to the ST 2094 resources -- without it
        // transformLutBuilt_ stays false and the kind-3 rows of b2 stay zero.
        {
            D3D11_TEXTURE3D_DESC lut{};
            lut.Width = lut.Height = lut.Depth = kColorTransformLutResolution;
            lut.MipLevels = 1;
            lut.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            // D3D11_TEXTURE3D_DESC has no SampleDesc member: a 3-D texture
            // cannot be multisampled, so there is nothing to declare here.
            lut.Usage = D3D11_USAGE_DEFAULT;
            lut.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(device_->CreateTexture3D(&lut, nullptr, &transformLutTexture_))) {
                D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format = lut.Format;
                view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
                view.Texture3D.MipLevels = 1;
                if (SUCCEEDED(device_->CreateShaderResourceView(
                        transformLutTexture_, &view, &transformLutView_)))
                    transformLutBuilt_ = true;
            }
            if (!transformLutBuilt_) {
                // Half-created state would leave the kind-3 rows claimable while
                // the shader sampled a released (or absent) texture.
                ReleaseCom(transformLutView_);
                ReleaseCom(transformLutTexture_);
            }
        }
        // Auxiliary-layer parameters. Optional like the two blocks above: a null
        // buffer reads as zeros in the shader, which is exactly "no composition".
        D3D11_BUFFER_DESC elBuffer = buffer;
        elBuffer.ByteWidth = sizeof(ElCompositionSettings);
        if (FAILED(device_->CreateBuffer(&elBuffer, nullptr, &elCompositionBuffer_)))
            elCompositionBuffer_ = nullptr;
    }
    if (sourceTextures_[0] != nullptr && sourceExternal_ == externalSource &&
        sourceCudaInterop_ == cudaInteropSource &&
        sourceWidth_ == sourceWidth && sourceHeight_ == sourceHeight &&
        sourceInputLayout_ == inputLayout && sourceBitDepth_ == bitDepth &&
        sourceChromaWidthShift_ == chromaWidthShift &&
        sourceChromaHeightShift_ == chromaHeightShift)
        return FFFResult::Success;
    // The CUDA driver holds a reference to every registered plane, so the binding has
    // to go first -- releasing the textures underneath it would leave dangling handles.
    cudaInterop_.Reset();
    for (std::size_t plane = 0; plane < ARRAYSIZE(sourceTextures_); ++plane) {
        ReleaseCom(sourceViews_[plane]);
        ReleaseCom(sourceTextures_[plane]);
        ReleaseCom(uploadViews_[plane]);
        ReleaseCom(uploadTextures_[plane]);
        for (auto& slot : uploadStaging_) ReleaseCom(slot[plane]);
    }
    ReleaseScaleResources();
    const auto planeCount = inputLayout == 1 ? 3u : (inputLayout == 2 ? 2u : 1u);
    if (externalSource) {
        if (inputLayout != 2) {
            SetError("The D3D11 decoder output is not a supported semiplanar surface.");
            return FFFResult::NotSupported;
        }
        D3D11_TEXTURE2D_DESC texture{};
        texture.Width = sourceWidth; texture.Height = sourceHeight;
        texture.MipLevels = texture.ArraySize = 1;
        texture.Format = bitDepth <= 8 ? DXGI_FORMAT_NV12 :
            (bitDepth <= 10 ? DXGI_FORMAT_P010 : DXGI_FORMAT_P016);
        texture.SampleDesc.Count = 1; texture.Usage = D3D11_USAGE_DEFAULT;
        D3D11_SHADER_RESOURCE_VIEW_DESC luma{};
        luma.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        luma.Texture2D.MipLevels = 1;
        luma.Format = bitDepth > 8 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
        auto chroma = luma;
        chroma.Format = bitDepth > 8 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
        const auto createRetainedSurface = [&](const UINT bindFlags) noexcept {
            texture.BindFlags = bindFlags;
            if (FAILED(device_->CreateTexture2D(&texture, nullptr, &sourceTextures_[0])) ||
                FAILED(device_->CreateShaderResourceView(
                    sourceTextures_[0], &luma, &sourceViews_[0])) ||
                FAILED(device_->CreateShaderResourceView(
                    sourceTextures_[0], &chroma, &sourceViews_[1]))) {
                        ReleaseCom(sourceViews_[1]);
                        ReleaseCom(sourceViews_[0]);
                        ReleaseCom(sourceTextures_[0]);
                return false;
            }
            return true;
        };
        if (!createRetainedSurface(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DECODER) &&
            !createRetainedSurface(D3D11_BIND_SHADER_RESOURCE)) {
            SetError("The retained D3D11 video surface is not shader-readable.");
            return FFFResult::NotSupported;
        }
    }
    // The two shapes of the planar upload need different textures, and which one is
    // used is chosen by the upload policy block above (Map by default since
    // 2026-10-20, the ring only under FFF3FP_UPLOAD_FORCE_STAGING=1): the staging
    // ring costs extra memory the Map path does not, so WantsStagingUpload also
    // answers for the adapter. Both resource sets are built by these two helpers
    // because a refused ring allocation has to rebuild the frame textures DYNAMIC
    // -- the size table alone cannot express that, and it is exactly the step that
    // used to end playback with DeviceFailure.
    const auto buildSourceTextures = [&](const bool dynamicPlanes) noexcept {
        for (std::uint32_t plane = 0; plane < (externalSource ? 0u : planeCount); ++plane) {
            D3D11_TEXTURE2D_DESC texture{};
            texture.Width = plane == 0 ? sourceWidth :
                (sourceWidth + (1u << chromaWidthShift) - 1) >> chromaWidthShift;
            texture.Height = plane == 0 ? sourceHeight :
                (sourceHeight + (1u << chromaHeightShift) - 1) >> chromaHeightShift;
            texture.MipLevels = texture.ArraySize = 1;
            if (inputLayout == 3)
                // Fully general floating-point range: negatives and super-whites survive.
                // Half-float is bit-compatible with rgba f16, so no swscale is involved.
                texture.Format = bitDepth == 32 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
            else if (inputLayout == 0) texture.Format = bitDepth <= 8 ?
                DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R16G16B16A16_UNORM;
            else if (inputLayout == 2 && plane == 1)
                texture.Format = bitDepth > 8 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
            else texture.Format = bitDepth > 8 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
            texture.SampleDesc.Count = 1;
            texture.Usage = D3D11_USAGE_DEFAULT; texture.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            // Every size uploads through Map(WRITE_DISCARD) by default since
            // 2026-10-20, which needs a CPU-writable dynamic texture. The ring route
            // (FF3FP_UPLOAD_FORCE_STAGING=1, >= 4K) must NOT: it needs a DEFAULT
            // texture for the staging copies below.
            //
            // The old size table that used to justify the DEFAULT usage choice is
            // superseded: the 2026-10-20 round DID create DYNAMIC textures at 8K (via
            // the then-measurement gate) and measured that route better at every size,
            // so it is no longer a claim this code has to respect. What is still
            // measured in the round that added uploadCopyBytes/uploadCount/uploadPath:
            // the staging route moves 24.9 MB at 4K in 1.79 ms and 99.5 MB at 8K in
            // 9.75-10.35 ms on a quiet box, and a planar UpdateSubresource arm
            // measured 4.6% slower at 4K.
            //   1920x1080  Map 0.582 ms vs UpdateSubresource 0.546 ms  (1.06x)
            //   3840x2160  Map 3.293 ms vs 2.886 ms                    (1.14x)
            //   7680x4320  Map 22.266 ms vs 15.213 ms                  (1.46x)
            if (dynamicPlanes) {
                texture.Usage = D3D11_USAGE_DYNAMIC;
                texture.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            }
            if (FAILED(device_->CreateTexture2D(&texture, nullptr, &sourceTextures_[plane])) ||
                FAILED(device_->CreateShaderResourceView(sourceTextures_[plane], nullptr, &sourceViews_[plane]))) {
                SetError("Could not create the decoded frame textures."); return false;
            }
        }
        return true;
    };
    const auto buildUploadRing = [&]() noexcept {
            for (unsigned plane = 0; plane < planeCount; ++plane) {
                D3D11_TEXTURE2D_DESC desc{};
                sourceTextures_[plane]->GetDesc(&desc);
                if (FAILED(device_->CreateTexture2D(&desc, nullptr, &uploadTextures_[plane])) ||
                    FAILED(device_->CreateShaderResourceView(uploadTextures_[plane], nullptr, &uploadViews_[plane]))) {
                    SetError("Could not create the upload texture ring.");
                    return false;
                }
                desc.Usage = D3D11_USAGE_STAGING;
                desc.BindFlags = 0;
                desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                for (auto& slot : uploadStaging_) {
                    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &slot[plane]))) {
                        SetError("Could not create the upload staging textures.");
                        return false;
                    }
                }
            }
        return true;
    };
    const auto planarInput = inputLayout == 1 || inputLayout == 2;
    // A CUDA surface is pasted into these textures on the GPU, and the CUDA driver can
    // only adopt DEFAULT storage -- so the interop arm rules out both the dynamic
    // (Map) shape and the staging ring, exactly like externalSource does.
    const auto wantsRing = !externalSource && !cudaInteropSource && planarInput &&
        WantsStagingUpload(sourceWidth, sourceHeight);
    // Same predicate the upload branch reads: DEFAULT only when the ring is really
    // going to exist, because Map(WRITE_DISCARD) cannot target a DEFAULT texture.
    const auto dynamicPlanes = !externalSource && !cudaInteropSource && planarInput && !wantsRing;
    if (!buildSourceTextures(dynamicPlanes)) return FFFResult::DeviceFailure;
    uploadSlot_ = 0;
    if (wantsRing && !buildUploadRing()) {
        // The card could not pay for the ring even though the adapter report said it
        // should. Fall back to the one-transfer Map path instead of taking playback
        // down with it: release everything the attempt left behind, remember the
        // refusal for this device, and rebuild the frame textures CPU-writable.
        cudaInterop_.Reset();
        for (std::size_t plane = 0; plane < ARRAYSIZE(sourceTextures_); ++plane) {
            ReleaseCom(sourceViews_[plane]);
            ReleaseCom(sourceTextures_[plane]);
            ReleaseCom(uploadViews_[plane]);
            ReleaseCom(uploadTextures_[plane]);
            for (auto& slot : uploadStaging_) ReleaseCom(slot[plane]);
        }
        uploadRingUnavailable_.store(true, std::memory_order_release);
        if (!buildSourceTextures(true)) return FFFResult::DeviceFailure;
    }
    if (cudaInteropSource && !RegisterCudaInteropPlanes(planeCount)) {
        // The driver would not take the planes. Keep the picture: rebuild them
        // CPU-writable and let the ordinary planar upload (`UploadPlanarFrames`,
        // called from Render's CUDA fallback) carry the frame, and latch
        // the refusal so the session stops handing CUDA frames over for this stream.
        cudaInteropRefused_.store(true, std::memory_order_relaxed);
        for (std::size_t plane = 0; plane < ARRAYSIZE(sourceTextures_); ++plane) {
            ReleaseCom(sourceViews_[plane]);
            ReleaseCom(sourceTextures_[plane]);
            ReleaseCom(uploadViews_[plane]);
            ReleaseCom(uploadTextures_[plane]);
            for (auto& slot : uploadStaging_) ReleaseCom(slot[plane]);
        }
        if (!buildSourceTextures(true)) return FFFResult::DeviceFailure;
    }
    sourceWidth_ = sourceWidth; sourceHeight_ = sourceHeight;
    sourceInputLayout_ = inputLayout; sourceBitDepth_ = bitDepth;
    sourceExternal_ = externalSource;
    // What the textures really are, not what was asked for: the refusal above leaves
    // them CPU-writable, and the next call has to agree or it would return early on a
    // pipeline that no longer matches.
    sourceCudaInterop_ = cudaInteropSource && cudaInterop_.Bound();
    sourceChromaWidthShift_ = chromaWidthShift;
    sourceChromaHeightShift_ = chromaHeightShift;
    PublishSourceGeometry();
    return FFFResult::Success;
}

bool PlayerVideoRenderer::RegisterCudaInteropPlanes(const std::uint32_t planeCount) noexcept {
    if (planeCount == 0 || planeCount > ARRAYSIZE(sourceTextures_)) return false;
    const auto status = cudaInterop_.Bind(sourceTextures_, planeCount);
    if (status != CudaD3D11Interop::Status::Success) {
    }
    return status == CudaD3D11Interop::Status::Success;
}

bool PlayerVideoRenderer::CanImportCudaFrame(const AVFrame* const frame) const noexcept {
    if (frame == nullptr) return false;
    // Called for every frame, including D3D11 and software ones: those are the normal
    // answer "no" and must not turn the trace switch into per-frame spam.
    if (frame->format != AV_PIX_FMT_CUDA) return false;
    if (WantsD3D12() && !d3d12Rejected_.load(std::memory_order_relaxed)) return false;
    if (frame->hw_frames_ctx == nullptr) return false;
    if (!CudaD3D11Interop::Enabled()) return false;
    if (cudaInteropRefused_.load(std::memory_order_relaxed)) return false;
    const auto* const frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
    if (frames == nullptr || frames->device_ref == nullptr) return false;
    const auto* const device = reinterpret_cast<const AVHWDeviceContext*>(frames->device_ref->data);
    if (device == nullptr || device->type != AV_HWDEVICE_TYPE_CUDA) return false;
    // The interop hands the planes to the three-plane shader arm as one R8/R16 texture
    // per plane; a semi-planar surface would need a second sampling layout and is left
    // on the download route.
    if (!CudaD3D11Interop::SupportsPixelFormat(static_cast<std::int32_t>(frames->sw_format))) {
        return false;
    }
    return true;
}

bool PlayerVideoRenderer::CanUseDirectVideoProcessor() const noexcept {
    if (hdrProcessor_.RequiresMetadataAwareShader()) return false;
    if (!sourceExternal_ || sourceInputLayout_ != 2 || sourceTextures_[0] == nullptr ||
        sourceBitDepth_ > 10 || sourceInterlaced_ ||
        sourceChromaLocation_ != AVCHROMA_LOC_LEFT ||
        cachedVideoSettings_.transfer != 0 || actualMode_ != FFF3FPColorMode::MapToSdr ||
        swapOutputBits_ > 10)
        return false;
    D3D11_TEXTURE2D_DESC inputDescription{};
    sourceTextures_[0]->GetDesc(&inputDescription);
    return (inputDescription.BindFlags & D3D11_BIND_DECODER) != 0;
}

bool PlayerVideoRenderer::CanUseVideoProcessorForUpscale() const noexcept {
    // A dedicated, colour-agnostic precondition test for the VP upscale step.
    // It intentionally drops four tests that the older CanUseDirectVideoProcessor
    // applied, each for a measured reason:
    //   * sourceExternal_    - software decode uploaded to a D3D11 texture feeds
    //                          a video processor just as well (Chromium uploads a
    //                          staging texture this way).
    //   * transfer / MapToSdr - VSR is spatial; it enhances HDR sources too
    //                          (NVIDIA: "VSR now also upscales HDR video").
    //   * swapOutputBits_     - unrelated to VSR, and gating on it would wrongly
    //                          disable VSR on the 16-bit scRGB path.
    // Chroma location is relaxed to accept UNSPECIFIED and TOPLEFT as well as LEFT:
    // all three are legitimate 4:2:0 sitings and do not change the VP input contract.
    if (sourceInputLayout_ != 2 || sourceTextures_[0] == nullptr) return false;
    if (sourceInterlaced_ || sourceBitDepth_ > 10) return false;
    if (sourceCoverArt_) return false;
    if (projection360Enabled_.load(std::memory_order_acquire) != 0) return false;
    // Chroma siting is a shader-sampling property, not a property of the video
    // processor's NV12/P010 input. LEFT and UNSPECIFIED cover the common cases,
    // and TOPLEFT is the standard 4:2:0 siting used by many 4K HDR masters (the
    // Dune UHD disc, for example). Rejecting TOPLEFT here disabled VSR for those
    // files before the driver was ever asked; accept it and let the VP do the
    // upscale. CENTER/TOP/BOTTOM are not legal 4:2:0 sitings and stay rejected.
    if (sourceChromaLocation_ != AVCHROMA_LOC_LEFT &&
        sourceChromaLocation_ != AVCHROMA_LOC_TOPLEFT &&
        sourceChromaLocation_ != AVCHROMA_LOC_UNSPECIFIED) return false;
    D3D11_TEXTURE2D_DESC inputDescription{};
    sourceTextures_[0]->GetDesc(&inputDescription);
    // The VP extension consumes an NV12/P010 input view. D3D11_BIND_DECODER is
    // NOT part of that contract: the software-decode upload path creates a
    // shader-resource texture with the same NV12/P010 layout, and Chromium feeds
    // VSR from exactly such an upload. Requiring the decoder flag silently
    // disabled VSR for every CPU-decoded source even though the format gate above
    // had already accepted it.
    return inputDescription.Format == DXGI_FORMAT_NV12 ||
        inputDescription.Format == DXGI_FORMAT_P010;
}

bool PlayerVideoRenderer::CreateYuvPlaneViews(ID3D11Texture2D* const texture,
    const std::uint32_t format, ID3D11ShaderResourceView** const views) noexcept {
    if (texture == nullptr || views == nullptr || device_ == nullptr) return false;
    // P010 carries 10-bit samples; NV12 carries 8-bit. The plane view formats
    // MUST match EnsurePipeline's (R16/R16G16 vs R8/R8G8), otherwise the shader
    // reads the wrong width and the picture shifts.
    const bool tenBit = format == DXGI_FORMAT_P010;
    D3D11_SHADER_RESOURCE_VIEW_DESC luma{};
    luma.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    luma.Texture2D.MipLevels = 1;
    luma.Format = tenBit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    auto chroma = luma;
    chroma.Format = tenBit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    // One resource, two views: NV12/P010 interleave chroma as a second plane.
    if (FAILED(device_->CreateShaderResourceView(texture, &luma, &views[0])) ||
        FAILED(device_->CreateShaderResourceView(texture, &chroma, &views[1]))) {
        if (views[0] != nullptr) { views[0]->Release(); views[0] = nullptr; }
        if (views[1] != nullptr) { views[1]->Release(); views[1] = nullptr; }
        return false;
    }
    views[2] = nullptr;
    return true;
}

void PlayerVideoRenderer::ReleaseSuperResolutionResources() noexcept {
    std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
    for (std::size_t plane = 0; plane < ARRAYSIZE(superResolutionViews_); ++plane) {
        if (superResolutionViews_[plane] != nullptr) {
            superResolutionViews_[plane]->Release();
            superResolutionViews_[plane] = nullptr;
        }
    }
    if (superResolutionTexture_ != nullptr) {
        superResolutionTexture_->Release();
        superResolutionTexture_ = nullptr;
    }
    // Every cached video-processor object dies with the surface it feeds, so no
    // frame can keep blitting into a released target.
    if (superResolutionInputView_ != nullptr) {
        superResolutionInputView_->Release();
        superResolutionInputView_ = nullptr;
    }
    if (superResolutionOutputView_ != nullptr) {
        superResolutionOutputView_->Release();
        superResolutionOutputView_ = nullptr;
    }
    if (superResolutionProcessor_ != nullptr) {
        superResolutionProcessor_->Release();
        superResolutionProcessor_ = nullptr;
    }
    if (superResolutionEnumerator_ != nullptr) {
        superResolutionEnumerator_->Release();
        superResolutionEnumerator_ = nullptr;
    }
    if (superResolutionVideoContext_ != nullptr) {
        superResolutionVideoContext_->Release();
        superResolutionVideoContext_ = nullptr;
    }
    if (superResolutionVideoDevice_ != nullptr) {
        superResolutionVideoDevice_->Release();
        superResolutionVideoDevice_ = nullptr;
    }
    if (superResolutionInputTexture_ != nullptr) {
        superResolutionInputTexture_->Release();
        superResolutionInputTexture_ = nullptr;
    }
    superResolutionSourceFormat_ = 0;
    superResolutionPassSourceWidth_ = superResolutionPassSourceHeight_ = 0;
    superResolutionPassTargetWidth_ = superResolutionPassTargetHeight_ = 0;
    videoSuperResolutionSourceWidth_ = videoSuperResolutionSourceHeight_ = 0;
    videoSuperResolutionTargetWidth_ = videoSuperResolutionTargetHeight_ = 0;
    // Never leave an inactive snapshot with reason=None ("no reason reported").
    // Reject paths overwrite this with their specific reason while the caller
    // still holds the status lock.
    videoSuperResolutionReason_.store(FFF3FPVideoSuperResolutionReason::NotRequested,
        std::memory_order_release);
    videoSuperResolutionActive_.store(false, std::memory_order_release);
    videoSuperResolutionCadenceWarning_.store(false, std::memory_order_release);
    vsrWindowStartMs_.store(0, std::memory_order_release);
    vsrWindowFrames_.store(0, std::memory_order_release);
}

void PlayerVideoRenderer::ReleaseTrueHdrResources() noexcept {
    std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
    if (trueHdrView_ != nullptr) {
        trueHdrView_->Release();
        trueHdrView_ = nullptr;
    }
    if (trueHdrTexture_ != nullptr) {
        trueHdrTexture_->Release();
        trueHdrTexture_ = nullptr;
    }
    // The cached pass dies with the surface it writes into: its output view
    // references that texture, so no frame can keep blitting into a released one.
    if (trueHdrInputView_ != nullptr) {
        trueHdrInputView_->Release();
        trueHdrInputView_ = nullptr;
    }
    if (trueHdrOutputView_ != nullptr) {
        trueHdrOutputView_->Release();
        trueHdrOutputView_ = nullptr;
    }
    if (trueHdrProcessor_ != nullptr) {
        trueHdrProcessor_->Release();
        trueHdrProcessor_ = nullptr;
    }
    if (trueHdrEnumerator_ != nullptr) {
        trueHdrEnumerator_->Release();
        trueHdrEnumerator_ = nullptr;
    }
    if (trueHdrVideoContext_ != nullptr) {
        trueHdrVideoContext_->Release();
        trueHdrVideoContext_ = nullptr;
    }
    if (trueHdrVideoDevice_ != nullptr) {
        trueHdrVideoDevice_->Release();
        trueHdrVideoDevice_ = nullptr;
    }
    if (trueHdrInputTexture_ != nullptr) {
        trueHdrInputTexture_->Release();
        trueHdrInputTexture_ = nullptr;
    }
    trueHdrPpeRequested_ = false;
    videoTrueHdrSourceWidth_ = videoTrueHdrSourceHeight_ = 0;
    videoTrueHdrOutputWidth_ = videoTrueHdrOutputHeight_ = 0;
    videoTrueHdrReason_.store(FFF3FPVideoAutoHdrReason::NotRequested,
        std::memory_order_release);
    videoTrueHdrActive_.store(false, std::memory_order_release);
    videoAutoHdrCadenceWarning_.store(false, std::memory_order_release);
    autoHdrWindowStartMs_.store(0, std::memory_order_release);
    autoHdrWindowFrames_.store(0, std::memory_order_release);
}

// A video processor always consumes the decoded planes in their native
// (unrotated) axes, but the destination box handed to ApplySuperResolution is
// expressed in view axes, whose axes a quarter-turn rotation has already swapped
// (DrawCachedVideo computes the fit box from the swapped layout). This converts
// such a view box back to the picture's axes so it can be compared with, and
// used to size a surface from, the decoded source dimensions.
struct SourceAxisTarget {
    std::uint32_t width;
    std::uint32_t height;
};
constexpr SourceAxisTarget ToSourceAxisTarget(const std::uint32_t targetWidth,
    const std::uint32_t targetHeight, const std::uint32_t rotation) noexcept {
    return (rotation & 1u) != 0
        ? SourceAxisTarget{ targetHeight, targetWidth }
        : SourceAxisTarget{ targetWidth, targetHeight };
}
// "The video requires upscaling" (NVIDIA's wording): more output pixels than
// source pixels on at least one axis, judged in the picture's own axes.
constexpr bool IsUpscaleTarget(const std::uint32_t sourceWidth,
    const std::uint32_t sourceHeight, const SourceAxisTarget target) noexcept {
    return target.width > sourceWidth || target.height > sourceHeight;
}

// Teeth for the P1 rotation fix. The first case is the actual defect: a 90°
// rotated view of a 1920x1080 source fitted into a 788x1400 portrait box is a
// *downscale*, but judged in view axes it read as an upscale (1400 > 1080) and
// engaged VSR, which then stretched the picture. Converted to picture axes the
// target is 1400x788 and is correctly rejected. The rest pin the swap and the
// untouched unrotated behaviour.
static_assert(!IsUpscaleTarget(1920, 1080, ToSourceAxisTarget(788, 1400, 1)));
static_assert(IsUpscaleTarget(640, 360, ToSourceAxisTarget(800, 3000, 1)));
static_assert(IsUpscaleTarget(640, 360, ToSourceAxisTarget(1280, 720, 0)));
static_assert(!IsUpscaleTarget(1920, 1080, ToSourceAxisTarget(1280, 720, 0)));
static_assert(ToSourceAxisTarget(1080, 1920, 2).width == 1080 &&
    ToSourceAxisTarget(1080, 1920, 2).height == 1920);   // 180°: no swap
static_assert(ToSourceAxisTarget(1080, 1920, 3).width == 1920 &&
    ToSourceAxisTarget(1080, 1920, 3).height == 1080);   // 270°: swap

FFFResult PlayerVideoRenderer::ApplySuperResolution(const std::uint32_t targetWidth,
    const std::uint32_t targetHeight) noexcept {
    std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
    // Latch the feature off on any driver-side failure: the extension has no
    // capability query, so a failed attempt is the only evidence available
    // (Chromium does the same, and mpv/VLC behave likewise). The latch is kept
    // until the host issues a fresh Auto request in SetVideoSuperResolution,
    // which re-probes in case VSR was just enabled in the NVIDIA panel.
    const auto reject = [this](const FFF3FPVideoSuperResolutionReason reason) noexcept {
        videoSuperResolutionRejected_.store(true, std::memory_order_release);
        videoSuperResolutionReason_.store(reason, std::memory_order_release);
        videoSuperResolutionActive_.store(false, std::memory_order_release);
        SetError("NVIDIA RTX Super Resolution was rejected; using shader scaling.");
        return FFFResult::NotSupported;
    };
    // Same latch, but records which step failed. Kept separate so the caller can
    // tell "the driver has no such feature" apart from "our view setup is wrong"
    // -- both used to collapse into one opaque DriverRejected.
    const auto rejectAt = [this](const char* stage) noexcept {
        videoSuperResolutionRejected_.store(true, std::memory_order_release);
        videoSuperResolutionReason_.store(FFF3FPVideoSuperResolutionReason::DriverRejected,
            std::memory_order_release);
        videoSuperResolutionActive_.store(false, std::memory_order_release);
        std::string message = "NVIDIA RTX Super Resolution step failed: ";
        message += stage;
        SetError(message);
        return FFFResult::NotSupported;
    };

    // Every early exit must clear `active`, otherwise a frame that ran with VSR
    // leaves the flag latched and the status block would claim VSR is on while
    // the shader path is actually in use.
    const auto skip = [this](const FFF3FPVideoSuperResolutionReason reason) noexcept {
        videoSuperResolutionReason_.store(reason, std::memory_order_release);
        videoSuperResolutionActive_.store(false, std::memory_order_release);
        return FFFResult::NotSupported;
    };

    if (requestedVideoSuperResolution_.load(std::memory_order_acquire) ==
        FFF3FPVideoSuperResolution::Off)
        return skip(FFF3FPVideoSuperResolutionReason::NotRequested);

    if (!nvidiaAdapter_.load(std::memory_order_acquire))
        return skip(FFF3FPVideoSuperResolutionReason::NotNvidiaAdapter);
    if (!CanUseVideoProcessorForUpscale())
        return skip(FFF3FPVideoSuperResolutionReason::UnsupportedSourceFormat);

    // Convert the view target box back to the picture's axes before judging
    // upscaling or sizing the output surface. Otherwise a rotated view compares
    // a portrait box against a landscape source, wrongly engages VSR on a
    // downscaled frame, and lets the VP stretch the picture by roughly (h/w)^2.
    // The HLSL rotates only the sampling coordinate, so a surface laid out in
    // picture axes is correct once sampled (see ViewRotation in the pixel
    // shader); see ToSourceAxisTarget for the static_assert-backed reasoning.
    const auto rotation = viewRotation_.load(std::memory_order_acquire);
    const auto targetSource = ToSourceAxisTarget(targetWidth, targetHeight, rotation);
    // NV12/P010 are 4:2:0 formats: a video processor cannot write an odd-sized
    // surface. The target box can be odd (it is a fit-to-window box), so round
    // the intermediate surface up to even and keep the box separate.
    const auto surfaceWidth = (targetSource.width + 1u) & ~1u;
    const auto surfaceHeight = (targetSource.height + 1u) & ~1u;
    // Publish the geometry this frame *would* have used before any geometry gate
    // can skip: the host's diagnostic line reads these four, and 0x0 told you
    // nothing about why NotUpscaling fired. Diagnostic only -- the cache key is
    // the separate superResolutionPass* set below, written when the pass is
    // built. Using these fields for both made every sameGeometry comparison a
    // value against itself, so a resize reused the previous surface.
    videoSuperResolutionSourceWidth_ = sourceWidth_;
    videoSuperResolutionSourceHeight_ = sourceHeight_;
    videoSuperResolutionTargetWidth_ = surfaceWidth;
    videoSuperResolutionTargetHeight_ = surfaceHeight;
    if (sourceHeight_ < 360 || sourceHeight_ > 1440)
        return skip(FFF3FPVideoSuperResolutionReason::SourceResolutionOutOfRange);
    if (!IsUpscaleTarget(sourceWidth_, sourceHeight_, targetSource))
        return skip(FFF3FPVideoSuperResolutionReason::NotUpscaling);
    if (videoSuperResolutionRejected_.load(std::memory_order_acquire))
        return skip(FFF3FPVideoSuperResolutionReason::DriverRejected);

    // A video processor is configured for a fixed in/out geometry, so the whole
    // upscaled pass -- surface, processor, views -- is rebuilt whenever the
    // geometry, the decoded format or the decoded texture changes, and only the
    // blit below stays in the per-frame path. Rebuilding the processor every
    // frame measured 60fps -> 1-4fps: the driver re-negotiates its AI scaler on
    // each fresh processor. Compare against the geometry the pass was built
    // with, not against this frame's values.
    D3D11_TEXTURE2D_DESC sourceDescription{};
    sourceTextures_[0]->GetDesc(&sourceDescription);
    const auto sourceFormat = static_cast<std::uint32_t>(sourceDescription.Format);
    ID3D11Texture2D* const inputTexture = sourceTextures_[0];
    const bool sameGeometry = superResolutionTexture_ != nullptr &&
        superResolutionProcessor_ != nullptr && superResolutionVideoContext_ != nullptr &&
        superResolutionInputView_ != nullptr && superResolutionOutputView_ != nullptr &&
        superResolutionInputTexture_ == inputTexture &&
        superResolutionPassSourceWidth_ == sourceWidth_ &&
        superResolutionPassSourceHeight_ == sourceHeight_ &&
        superResolutionPassTargetWidth_ == surfaceWidth &&
        superResolutionPassTargetHeight_ == surfaceHeight &&
        superResolutionSourceFormat_ == sourceFormat;
    bool rebuilt = false;
    if (!sameGeometry) {
        ReleaseSuperResolutionResources();
        superResolutionPassSourceWidth_ = sourceWidth_;
        superResolutionPassSourceHeight_ = sourceHeight_;
        superResolutionPassTargetWidth_ = surfaceWidth;
        superResolutionPassTargetHeight_ = surfaceHeight;
        D3D11_TEXTURE2D_DESC description{};
        description.Width = surfaceWidth;
        description.Height = surfaceHeight;
        description.MipLevels = description.ArraySize = 1;
        // Same format in and out: the video processor must not perform the
        // YUV->RGB conversion, because that would bypass this renderer's entire
        // colour pipeline (tone mapping, scRGB, wide gamut).
        description.Format = sourceDescription.Format;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&description, nullptr,
                &superResolutionTexture_)) ||
            !CreateYuvPlaneViews(superResolutionTexture_, sourceFormat,
                superResolutionViews_)) {
            ReleaseSuperResolutionResources();
            return rejectAt("CreateTexture2D/plane views for the upscaled surface");
        }
        superResolutionSourceFormat_ = sourceFormat;

        ComPtr<ID3D11VideoDevice> videoDevice;
        ComPtr<ID3D11VideoContext> videoContext;
        if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&videoDevice))) ||
            FAILED(context_->QueryInterface(IID_PPV_ARGS(&videoContext)))) {
            ReleaseSuperResolutionResources();
            return rejectAt("QueryInterface: no ID3D11VideoDevice/ID3D11VideoContext");
        }

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = { 60, 1 };
        content.InputWidth = sourceWidth_;
        content.InputHeight = sourceHeight_;
        content.OutputFrameRate = content.InputFrameRate;
        // The processor writes the even-sized surface, not the possibly-odd rect.
        content.OutputWidth = surfaceWidth;
        content.OutputHeight = surfaceHeight;
        content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
        ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
        ComPtr<ID3D11VideoProcessor> processor;
        if (FAILED(videoDevice->CreateVideoProcessorEnumerator(&content, &enumerator)) ||
            FAILED(videoDevice->CreateVideoProcessor(enumerator.Get(), 0, &processor))) {
            ReleaseSuperResolutionResources();
            return rejectAt("CreateVideoProcessorEnumerator/Processor");
        }

        UINT inputSupport = 0;
        UINT outputSupport = 0;
        if (FAILED(enumerator->CheckVideoProcessorFormat(sourceDescription.Format,
                &inputSupport)) ||
            FAILED(enumerator->CheckVideoProcessorFormat(sourceDescription.Format,
                &outputSupport)) ||
            (inputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) == 0 ||
            (outputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) == 0) {
            ReleaseSuperResolutionResources();
            return reject(FFF3FPVideoSuperResolutionReason::UnsupportedSourceFormat);
        }

        videoContext->VideoProcessorSetStreamFrameFormat(processor.Get(), 0,
            D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        // Keep the driver's implicit enhancements off for a reproducible result;
        // VSR itself is requested explicitly below and is unaffected by this flag
        // (mpv and VLC both disable auto-processing and still use VSR).
        videoContext->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        const RECT source{ 0, 0, static_cast<LONG>(sourceWidth_),
            static_cast<LONG>(sourceHeight_) };
        videoContext->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &source);
        // Fill the whole even-sized surface; the renderer then samples it into the
        // real destination rect, so the extra row/column is never shown.
        const RECT destination{ 0, 0, static_cast<LONG>(surfaceWidth),
            static_cast<LONG>(surfaceHeight) };
        videoContext->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &destination);

        // The one call that turns the driver's AI upscaler on. It is stream state
        // on this processor, so issuing it once here is what makes the cache worth
        // having; a fresh processor would otherwise re-negotiate it every frame.
        if (FAILED(FFF3FP::NvidiaVideo::SetSuperResolution(videoContext.Get(),
                processor.Get(), true))) {
            ReleaseSuperResolutionResources();
            return rejectAt("SetStreamExtension(NVIDIA PPE) rejected");
        }

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDescription{};
        inputDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> inputView;
        if (FAILED(videoDevice->CreateVideoProcessorInputView(inputTexture,
                enumerator.Get(), &inputDescription, &inputView))) {
            ReleaseSuperResolutionResources();
            return rejectAt("CreateVideoProcessorInputView");
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDescription{};
        outputDescription.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorOutputView> outputView;
        if (FAILED(videoDevice->CreateVideoProcessorOutputView(superResolutionTexture_,
                enumerator.Get(), &outputDescription, &outputView))) {
            ReleaseSuperResolutionResources();
            return rejectAt("CreateVideoProcessorOutputView");
        }

        // Publish only a fully built pass, and keep a reference on the decoded
        // texture so its address cannot be reused by a new texture behind the
        // cached input view.
        superResolutionVideoDevice_ = videoDevice.Detach();
        superResolutionVideoContext_ = videoContext.Detach();
        superResolutionEnumerator_ = enumerator.Detach();
        superResolutionProcessor_ = processor.Detach();
        superResolutionInputView_ = inputView.Detach();
        superResolutionOutputView_ = outputView.Detach();
        superResolutionInputTexture_ = inputTexture;
        superResolutionInputTexture_->AddRef();
        rebuilt = true;
    }

    if (rebuilt) {
        videoSuperResolutionSourceWidth_ = sourceWidth_;
        videoSuperResolutionSourceHeight_ = sourceHeight_;
        videoSuperResolutionTargetWidth_ = surfaceWidth;
        videoSuperResolutionTargetHeight_ = surfaceHeight;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.pInputSurface = superResolutionInputView_;
    if (FAILED(superResolutionVideoContext_->VideoProcessorBlt(superResolutionProcessor_,
            superResolutionOutputView_, 0, 1, &stream))) {
        ReleaseSuperResolutionResources();
        return rejectAt("VideoProcessorBlt");
    }

    videoSuperResolutionReason_.store(FFF3FPVideoSuperResolutionReason::None,
        std::memory_order_release);
    videoSuperResolutionActive_.store(true, std::memory_order_release);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::ApplyTrueHdr(const std::uint32_t targetWidth,
    const std::uint32_t targetHeight) noexcept {
    std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
    // Latches and skip/reject plumbing mirror ApplySuperResolution one-for-one,
    // on their own members. Every early exit clears `active` so the status
    // block can never claim TrueHDR is on while the shader path is in use.
    // Both reject paths also drop the pass: the latch below means no later frame
    // rebuilds it, so this is the only thing that frees the 10-bit surface and
    // the decoded-texture reference the rebuild block had already taken. The VSR
    // path has released on every one of its failure returns all along.
    const auto reject = [this](const FFF3FPVideoAutoHdrReason reason) noexcept {
        ReleaseTrueHdrResources();
        videoTrueHdrRejected_.store(true, std::memory_order_release);
        videoTrueHdrReason_.store(reason, std::memory_order_release);
        videoTrueHdrActive_.store(false, std::memory_order_release);
        SetError("NVIDIA automatic HDR was rejected; the SDR path is unchanged.");
        return FFFResult::NotSupported;
    };
    const auto rejectAt = [this](const char* stage) noexcept {
        ReleaseTrueHdrResources();
        videoTrueHdrRejected_.store(true, std::memory_order_release);
        videoTrueHdrReason_.store(FFF3FPVideoAutoHdrReason::DriverRejected,
            std::memory_order_release);
        videoTrueHdrActive_.store(false, std::memory_order_release);
        std::string message = "NVIDIA automatic HDR step failed: ";
        message += stage;
        SetError(message);
        return FFFResult::NotSupported;
    };
    const auto skip = [this](const FFF3FPVideoAutoHdrReason reason) noexcept {
        videoTrueHdrReason_.store(reason, std::memory_order_release);
        videoTrueHdrActive_.store(false, std::memory_order_release);
        return FFFResult::NotSupported;
    };

    bool rebuilt = false;

    if (EffectiveVideoAutoHdrRequest() == FFF3FPVideoAutoHdr::Off)
        return skip(FFF3FPVideoAutoHdrReason::NotRequested);
    if (!nvidiaAdapter_.load(std::memory_order_acquire))
        return skip(FFF3FPVideoAutoHdrReason::NotNvidiaAdapter);
    // TrueHDR's contract is SDR input: an HDR signal (PQ/HLG/linear) would have
    // the driver generate what the frame already carries, double-mapping the
    // picture. The gate reads the stashed decode transfer, NOT
    // cachedVideoSettings_.transfer: the TrueHDR re-tag in DrawWithShader
    // writes 1 into that field for the shader's PQ decode, and a repeated draw
    // of the SAME frame (pause, redraw, pixel readback) has no new frame
    // prepare to restore it -- reading the retagged field there made a TrueHDR
    // frame self-block every subsequent draw of itself (skip: source is not
    // SDR) and leaked transfer=1 into the shader constants of those draws.
    if (decodedTransfer_.load(std::memory_order_acquire) != 0)
        return skip(FFF3FPVideoAutoHdrReason::NotSdrSource);
    // Dolby Vision and external colour-transform streams can carry an SDR
    // base-layer label (P5 / P7 base layer) while the final picture comes from
    // the external module's kind-3 domain-2 output. Letting TrueHDR convert the
    // base layer first would feed the composition path already-converted pixels
    // and fight the module's authoritative output (observed as unstable frames
    // and zero/negative readbacks on the D3D12 path). They are not SDR sources
    // for TrueHDR's purpose even when the tag says SDR.
    {
        std::shared_ptr<const FFF3FPColorTransformPayload> activeTransform;
        if (hdrProcessor_.State().dolbyVision ||
            hdrProcessor_.ActiveColorTransform(activeTransform))
            return skip(FFF3FPVideoAutoHdrReason::NotSdrSource);
    }
    // The pass writes PQ/BT.2020 samples; presenting them through the SDR path
    // would decode them as sRGB and show a wrong (crushed/dark) picture. Both
    // halves of the HDR-output equivalence are checked: actualMode_ is the
    // mode in force, swapHdr_ the chain that was actually created.
    if (actualMode_ != FFF3FPColorMode::MapToHdr || !swapHdr_)
        return skip(FFF3FPVideoAutoHdrReason::OutputPathNotHdr);
    if (!CanUseVideoProcessorForUpscale())
        return skip(FFF3FPVideoAutoHdrReason::UnsupportedSourceFormat);
    if (videoTrueHdrRejected_.load(std::memory_order_acquire))
        return skip(FFF3FPVideoAutoHdrReason::DriverRejected);

    // Picture axes, same rotation handling as the VSR path: the processor
    // consumes unrotated planes while the destination box arrives in view axes.
    const auto rotation = viewRotation_.load(std::memory_order_acquire);
    const auto targetSource = ToSourceAxisTarget(targetWidth, targetHeight, rotation);
    // Even-rounded for the same driver-facing reason as the VSR surface (a
    // video processor destination is not reliable at odd sizes). The extra
    // row/column is never shown: PrepareScaledVideo samples the surface into
    // the real destination rect.
    const auto surfaceWidth = (targetSource.width + 1u) & ~1u;
    const auto surfaceHeight = (targetSource.height + 1u) & ~1u;

    D3D11_TEXTURE2D_DESC sourceDescription{};
    sourceTextures_[0]->GetDesc(&sourceDescription);

    // Whether this pass must also carry the super-resolution extension: it is
    // stream state on the processor, so it belongs to the cached pass identity.
    // The extension is only meaningful for an actual upscale in the supported
    // source-height band; requesting it on a downscale makes the status look
    // like a driver rejection when the pass is owned by TrueHDR.
    const bool vsrHeightInRange = sourceHeight_ >= 360 && sourceHeight_ <= 1440;
    const bool vsrUpscale = surfaceWidth > sourceWidth_ || surfaceHeight > sourceHeight_;
    const bool ppeRequested =
        requestedVideoSuperResolution_.load(std::memory_order_acquire) !=
            FFF3FPVideoSuperResolution::Off &&
        !videoSuperResolutionRejected_.load(std::memory_order_acquire) &&
        vsrHeightInRange && vsrUpscale;
    ID3D11Texture2D* const inputTexture = sourceTextures_[0];
    // One key and one rebuild path for the whole pass. The earlier shape split
    // surface identity (output size) from pass identity (source size, texture,
    // PPE flag): when only the source moved, the surface stayed, the release was
    // skipped, and the tail publish overwrote seven raw pointers anyway -- one
    // leaked interface set plus one leaked decoded-texture reference per pass,
    // and the key never settled because the source fields were written in the
    // surface branch only, so this rebuilt every frame instead of once.
    const bool samePass = trueHdrTexture_ != nullptr && trueHdrView_ != nullptr &&
        trueHdrProcessor_ != nullptr && trueHdrVideoContext_ != nullptr &&
        trueHdrInputView_ != nullptr && trueHdrOutputView_ != nullptr &&
        trueHdrInputTexture_ == inputTexture && trueHdrPpeRequested_ == ppeRequested &&
        videoTrueHdrSourceWidth_ == sourceWidth_ &&
        videoTrueHdrSourceHeight_ == sourceHeight_ &&
        videoTrueHdrOutputWidth_ == surfaceWidth &&
        videoTrueHdrOutputHeight_ == surfaceHeight;
    if (!samePass) {
        ReleaseTrueHdrResources();
        videoTrueHdrSourceWidth_ = sourceWidth_;
        videoTrueHdrSourceHeight_ = sourceHeight_;
        videoTrueHdrOutputWidth_ = surfaceWidth;
        videoTrueHdrOutputHeight_ = surfaceHeight;
        D3D11_TEXTURE2D_DESC description{};
        description.Width = surfaceWidth;
        description.Height = surfaceHeight;
        description.MipLevels = description.ArraySize = 1;
        // The extension's output contract, verbatim: 10-bit RGB samples that
        // the shader decodes as PQ on BT.2020 primaries. Both bind flags are
        // required: RENDER_TARGET because CreateVideoProcessorOutputView
        // (D3D11_VPOV_DIMENSION_TEXTURE2D) refuses a texture without it --
        // the processor writes through that view -- and SHADER_RESOURCE
        // because the presentation shader then samples it as a plain SRV.
        // Same combination as the VSR surface.
        description.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&description, nullptr, &trueHdrTexture_))) {
            return rejectAt("CreateTexture2D for the HDR surface");
        }
        if (FAILED(device_->CreateShaderResourceView(trueHdrTexture_, nullptr,
                &trueHdrView_))) {
            return rejectAt("CreateShaderResourceView for the HDR surface");
        }

        ComPtr<ID3D11VideoDevice> videoDevice;
        ComPtr<ID3D11VideoContext> videoContext;
        if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&videoDevice))) ||
            FAILED(context_->QueryInterface(IID_PPV_ARGS(&videoContext))))
            return rejectAt("QueryInterface: no ID3D11VideoDevice/ID3D11VideoContext");

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = { 60, 1 };
        content.InputWidth = sourceWidth_;
        content.InputHeight = sourceHeight_;
        content.OutputFrameRate = content.InputFrameRate;
        content.OutputWidth = surfaceWidth;
        content.OutputHeight = surfaceHeight;
        content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
        ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
        ComPtr<ID3D11VideoProcessor> processor;
        if (FAILED(videoDevice->CreateVideoProcessorEnumerator(&content, &enumerator)) ||
            FAILED(videoDevice->CreateVideoProcessor(enumerator.Get(), 0, &processor)))
            return rejectAt("CreateVideoProcessorEnumerator/Processor");

        UINT inputSupport = 0;
        UINT outputSupport = 0;
        if (FAILED(enumerator->CheckVideoProcessorFormat(sourceDescription.Format,
                &inputSupport)) ||
            (inputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) == 0 ||
            FAILED(enumerator->CheckVideoProcessorFormat(DXGI_FORMAT_R10G10B10A2_UNORM,
                &outputSupport)) ||
            (outputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) == 0)
            return reject(FFF3FPVideoAutoHdrReason::UnsupportedSourceFormat);

        // Capability probe. Only this GUID answers one, and the answer is the
        // read-back payload rather than the HRESULT (see NvidiaVideoExtensions.h);
        // it needs a live processor, so it runs here, once per Auto request.
        if (!videoTrueHdrProbed_.load(std::memory_order_acquire)) {
            const auto supported = FFF3FP::NvidiaVideo::IsTrueHdrSupported(
                videoContext.Get(), processor.Get());
            videoTrueHdrSupported_.store(supported, std::memory_order_release);
            videoTrueHdrProbed_.store(true, std::memory_order_release);
            if (!supported)
                return reject(FFF3FPVideoAutoHdrReason::NotSupportedByDriver);
        } else if (!videoTrueHdrSupported_.load(std::memory_order_acquire)) {
            return reject(FFF3FPVideoAutoHdrReason::NotSupportedByDriver);
        }

        videoContext->VideoProcessorSetStreamFrameFormat(processor.Get(), 0,
            D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        // Same reproducible-result flag as the VSR path: the driver's implicit
        // enhancements stay off and only the extension we set explicitly applies.
        videoContext->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        const RECT source{ 0, 0, static_cast<LONG>(sourceWidth_),
            static_cast<LONG>(sourceHeight_) };
        videoContext->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &source);
        const RECT destination{ 0, 0, static_cast<LONG>(surfaceWidth),
            static_cast<LONG>(surfaceHeight) };
        videoContext->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &destination);

        // The calls that turn the driver's automatic HDR on -- and, when the host
        // asked for it, the super-resolution scaler riding the same blit, since the
        // two are separate GUIDs on one processor and NVIDIA documents them as
        // composable. They are stream state on this processor, so issuing them once
        // per pass is what makes the cache worth having. If the driver disagrees with
        // the combination the blit fails below, TrueHDR latches off, and the next
        // frame takes the VSR-only path -- a working picture either way.
        if (ppeRequested &&
            FAILED(FFF3FP::NvidiaVideo::SetSuperResolution(videoContext.Get(),
                processor.Get(), true)))
            return rejectAt("SetStreamExtension(NVIDIA PPE) rejected");
        if (FAILED(FFF3FP::NvidiaVideo::SetTrueHdr(videoContext.Get(),
                processor.Get(), true)))
            return rejectAt("SetStreamExtension(NVIDIA TrueHDR) rejected");

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDescription{};
        inputDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> inputView;
        if (FAILED(videoDevice->CreateVideoProcessorInputView(inputTexture,
                enumerator.Get(), &inputDescription, &inputView)))
            return rejectAt("CreateVideoProcessorInputView");

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDescription{};
        outputDescription.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorOutputView> outputView;
        if (FAILED(videoDevice->CreateVideoProcessorOutputView(trueHdrTexture_,
                enumerator.Get(), &outputDescription, &outputView)))
            return rejectAt("CreateVideoProcessorOutputView");

        // Publish only a fully built pass, and hold a reference on the decoded
        // texture so its address cannot be reused by a new texture behind the
        // cached input view.
        trueHdrVideoDevice_ = videoDevice.Detach();
        trueHdrVideoContext_ = videoContext.Detach();
        trueHdrEnumerator_ = enumerator.Detach();
        trueHdrProcessor_ = processor.Detach();
        trueHdrInputView_ = inputView.Detach();
        trueHdrOutputView_ = outputView.Detach();
        trueHdrInputTexture_ = inputTexture;
        trueHdrInputTexture_->AddRef();
        trueHdrPpeRequested_ = ppeRequested;
        rebuilt = true;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.pInputSurface = trueHdrInputView_;
    if (FAILED(trueHdrVideoContext_->VideoProcessorBlt(trueHdrProcessor_,
            trueHdrOutputView_, 0, 1, &stream))) {
        return rejectAt("VideoProcessorBlt");
    }

    videoTrueHdrReason_.store(FFF3FPVideoAutoHdrReason::None,
        std::memory_order_release);
    videoTrueHdrActive_.store(true, std::memory_order_release);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::EnsureVideoProcessor(ID3D11Texture2D* inputTexture,
    ID3D11Texture2D* outputTexture, const std::uint32_t inputColorSpace,
    const std::uint32_t outputColorSpace) noexcept {
    if (inputTexture == nullptr || outputTexture == nullptr ||
        device_ == nullptr || context_ == nullptr)
        return FFFResult::NotSupported;
    D3D11_TEXTURE2D_DESC inputDescription{};
    D3D11_TEXTURE2D_DESC outputDescription{};
    inputTexture->GetDesc(&inputDescription);
    outputTexture->GetDesc(&outputDescription);
    if (inputDescription.ArraySize != 1 || outputDescription.ArraySize != 1)
        return FFFResult::NotSupported;
    const auto sameConfiguration = videoProcessorInputFormat_ == inputDescription.Format &&
        videoProcessorOutputFormat_ == outputDescription.Format &&
        videoProcessorInputColorSpace_ == inputColorSpace &&
        videoProcessorOutputColorSpace_ == outputColorSpace &&
        videoProcessorInputWidth_ == inputDescription.Width &&
        videoProcessorInputHeight_ == inputDescription.Height &&
        videoProcessorOutputWidth_ == outputDescription.Width &&
        videoProcessorOutputHeight_ == outputDescription.Height;
    if (sameConfiguration) {
        if (videoProcessorConfigurationFailed_) return FFFResult::NotSupported;
        if (videoProcessor_ != nullptr && videoProcessorEnumerator_ != nullptr &&
            videoDevice_ != nullptr && videoContext_ != nullptr)
            return FFFResult::Success;
    }

    ReleaseVideoProcessor();
    videoProcessorInputFormat_ = inputDescription.Format;
    videoProcessorOutputFormat_ = outputDescription.Format;
    videoProcessorInputColorSpace_ = inputColorSpace;
    videoProcessorOutputColorSpace_ = outputColorSpace;
    videoProcessorInputWidth_ = inputDescription.Width;
    videoProcessorInputHeight_ = inputDescription.Height;
    videoProcessorOutputWidth_ = outputDescription.Width;
    videoProcessorOutputHeight_ = outputDescription.Height;
    const auto fail = [this]() noexcept {
        videoProcessorConfigurationFailed_ = true;
        return FFFResult::NotSupported;
    };

    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoContext1> videoContext1;
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&videoDevice))) ||
        FAILED(context_->QueryInterface(IID_PPV_ARGS(&videoContext))) ||
        FAILED(context_->QueryInterface(IID_PPV_ARGS(&videoContext1))))
        return fail();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputFrameRate = {60, 1};
    content.InputWidth = inputDescription.Width;
    content.InputHeight = inputDescription.Height;
    content.OutputFrameRate = content.InputFrameRate;
    content.OutputWidth = outputDescription.Width;
    content.OutputHeight = outputDescription.Height;
    content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    if (FAILED(videoDevice->CreateVideoProcessorEnumerator(&content, &enumerator)))
        return fail();

    UINT inputSupport = 0;
    UINT outputSupport = 0;
    if (FAILED(enumerator->CheckVideoProcessorFormat(inputDescription.Format, &inputSupport)) ||
        FAILED(enumerator->CheckVideoProcessorFormat(outputDescription.Format, &outputSupport)) ||
        (inputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) == 0 ||
        (outputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) == 0)
        return fail();
    ComPtr<ID3D11VideoProcessorEnumerator1> enumerator1;
    BOOL conversionSupported = FALSE;
    if (FAILED(enumerator.As(&enumerator1)) ||
        FAILED(enumerator1->CheckVideoProcessorFormatConversion(inputDescription.Format,
            static_cast<DXGI_COLOR_SPACE_TYPE>(inputColorSpace), outputDescription.Format,
            static_cast<DXGI_COLOR_SPACE_TYPE>(outputColorSpace), &conversionSupported)) ||
        !conversionSupported)
        return fail();

    ComPtr<ID3D11VideoProcessor> processor;
    if (FAILED(videoDevice->CreateVideoProcessor(enumerator.Get(), 0, &processor)))
        return fail();
    videoContext->VideoProcessorSetStreamFrameFormat(processor.Get(), 0,
        D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    // Driver auto-processing may silently add sharpening, noise reduction or
    // skin-tone changes. Keep only the explicitly configured scaler and color
    // conversion so VP output remains a reproducible rendering contract.
    videoContext->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
    videoContext1->VideoProcessorSetStreamColorSpace1(processor.Get(), 0,
        static_cast<DXGI_COLOR_SPACE_TYPE>(inputColorSpace));
    videoContext1->VideoProcessorSetOutputColorSpace1(processor.Get(),
        static_cast<DXGI_COLOR_SPACE_TYPE>(outputColorSpace));
    D3D11_VIDEO_COLOR background{};
    background.RGBA.A = 1.0f;
    videoContext->VideoProcessorSetOutputBackgroundColor(processor.Get(), FALSE, &background);

    videoDevice_ = videoDevice.Detach();
    videoContext_ = videoContext.Detach();
    videoProcessorEnumerator_ = enumerator.Detach();
    videoProcessor_ = processor.Detach();
    videoProcessorConfigurationFailed_ = false;
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::EnsureVideoProcessorInputSurface(
    const std::uint32_t format) noexcept {
    if (device_ == nullptr || sourceWidth_ == 0 || sourceHeight_ == 0)
        return FFFResult::InvalidState;
    if (videoProcessorRenderTexture_ != nullptr && videoProcessorRenderTarget_ != nullptr) {
        D3D11_TEXTURE2D_DESC retained{};
        videoProcessorRenderTexture_->GetDesc(&retained);
        if (retained.Width == sourceWidth_ && retained.Height == sourceHeight_ &&
            retained.Format == static_cast<DXGI_FORMAT>(format))
            return FFFResult::Success;
    }

    ReleaseVideoProcessorInputSurface();
    D3D11_TEXTURE2D_DESC description{};
    description.Width = sourceWidth_;
    description.Height = sourceHeight_;
    description.MipLevels = description.ArraySize = 1;
    description.Format = static_cast<DXGI_FORMAT>(format);
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device_->CreateTexture2D(&description, nullptr,
            &videoProcessorRenderTexture_)) ||
        FAILED(device_->CreateRenderTargetView(videoProcessorRenderTexture_, nullptr,
            &videoProcessorRenderTarget_))) {
        ReleaseVideoProcessorInputSurface();
        SetError("Could not create the source-size video conversion surface.");
        return FFFResult::DeviceFailure;
    }

    return FFFResult::Success;
}

void PlayerVideoRenderer::SetDrawSettings(const float width, const float height,
    const std::uint32_t effect) noexcept {
    cachedVideoSettings_.colorMode = ShaderColorMode();
    cachedVideoSettings_.inputLayout = cachedOriginalInputLayout_;
    cachedVideoSettings_.sampleScale = cachedOriginalSampleScale_;
    // Baseline the decode transfer before the re-tag below (see
    // decodedTransfer_ in the header): the re-tag may set it to 1 for THIS
    // draw, and without this line nothing restores it for the next draw when
    // no new frame is prepared (overlay draws and skipped TrueHDR draws
    // included -- both used to inherit the stale 1 and decode the decoded SDR
    // picture as PQ).
    cachedVideoSettings_.transfer = decodedTransfer_.load(std::memory_order_acquire);
    // TrueHDR re-tag. When the NVIDIA automatic-HDR pass produced this frame the
    // samples are no longer the decoded SDR picture: the video processor wrote
    // PQ-encoded BT.2020 values into an R10G10B10A2 surface. The shader must
    // therefore decode them as an HDR10 frame -- layout 0 (interleaved RGB,
    // normalized samples so sampleScale 1.0), transfer 1 (PQ), gamut 1
    // (BT.2020), 1000-nit peak per the extension's output contract -- and the
    // rest of the pipeline treats it exactly like a decoded HDR10 stream.
    // This is applied here rather than in the frame prepare because it
    // describes what THIS draw consumes, and it must never leak into the
    // effect != 0 draws (cover backdrop / overlays), which keep the decoded
    // picture's constants. The SDR-shader specialisation below is excluded
    // automatically: transfer is 1, not 0.
    if (effect == 0 && videoTrueHdrActive_.load(std::memory_order_acquire)) {
        cachedVideoSettings_.inputLayout = 0;
        cachedVideoSettings_.sampleScale = 1.0f;
        cachedVideoSettings_.transfer = 1;
        cachedVideoSettings_.gamut = 1;
        cachedVideoSettings_.hdrPeak = 1000.0f;
    }
    cachedVideoSettings_.reserved = effect;
    cachedVideoSettings_.outputWidth = width;
    cachedVideoSettings_.outputHeight = height;
    const auto projection360 = effect == 0 ?
        projection360Enabled_.load(std::memory_order_acquire) : 0u;
    cachedVideoSettings_.projection360 = projection360;
    cachedVideoSettings_.viewYaw = std::bit_cast<float>(
        view360YawBits_.load(std::memory_order_acquire));
    cachedVideoSettings_.viewPitch = std::bit_cast<float>(
        view360PitchBits_.load(std::memory_order_acquire));
    cachedVideoSettings_.viewFovY = std::bit_cast<float>(
        view360FovYBits_.load(std::memory_order_acquire));
    cachedVideoSettings_.viewAspect = width / height;
    cachedVideoSettings_.viewRotation = static_cast<float>(
        viewRotation_.load(std::memory_order_acquire));
    // Image pixel-block sampling applies only while enlarging. The destination rect
    // passed in is the final fitted box, so comparing it with the cached source size
    // is the authoritative test -- the earlier size-based checks cannot see the fit.
    cachedVideoSettings_.imageModeX = sourceImageMode_ &&
        (width > cachedVideoSettings_.sourceWidth || height > cachedVideoSettings_.sourceHeight)
        ? 1.0f : 0.0f;
}

FFFResult PlayerVideoRenderer::DrawWithShader(ID3D11RenderTargetView* target,
    const float x, const float y, const float width, const float height,
    const std::uint32_t effect, ID3D11ShaderResourceView* const* sourceViews) noexcept {
    if (!target || !context_ || width <= 0.0f || height <= 0.0f) return FFFResult::InvalidArgument;
    if (hdrInputsDirty_.exchange(false)) RefreshHdrShaderInputs();
    SetDrawSettings(width, height, effect);
    const auto projection360 = cachedVideoSettings_.projection360;
    context_->UpdateSubresource(constants_, 0, nullptr, &cachedVideoSettings_, 0, 0);
    context_->OMSetRenderTargets(1, &target, nullptr);
    const D3D11_VIEWPORT viewport{x, y, width, height, 0.0f, 1.0f};
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_, nullptr, 0);
    auto* shader = pixelShader_;
    // A hardware auxiliary layer enters through the packed variant: P010 interleaves
    // U and V, so its chroma is one R16G16 view instead of two R16 planes. The SDR
    // specialisations below are separate compiles of the planar layout and would
    // sample the interleaved plane as if it were luma-only chroma, so they stay out
    // while a packed layer is on screen.
    const bool packedEl = cachedElComposeEnabled_ && cachedElPacked_ &&
        elPackedPixelShader_ != nullptr;
    // SDR layout specialization: the bytecode has InputLayout fixed at compile time
    // and the colour/projection constants forced to zero, so it is only valid when
    // the frame really is plain SDR. `effect` must stay excluded -- effect 1 is the
    // cover-backdrop composite, which shades differently.
    //
    // Measured on the RTX 5080: this changes nothing (median 173 vs 173 frames on 8K
    // hardware decode, 66 vs 66 on 720p software). The branches it removes are all
    // uniform, which modern GPUs effectively execute for free, and every available
    // source is decode- or refresh-bound anyway. Kept because it is already written
    // and passes pixel-equivalence, but it is not an optimization to rely on.
    // A kind-3 colour transform disables the specialisation outright: those
    // variants fix InputLayout/ColorMode/Transfer/Gamut at compile time and would
    // drop the transform's compile-time-unknown branches from the picture.
    if (!packedEl && effect == 0 && projection360 == 0 && !cachedTransformEnabled_ &&
        cachedVideoSettings_.colorMode == 0 && cachedVideoSettings_.transfer == 0 &&
        cachedVideoSettings_.gamut == 0 && cachedVideoSettings_.inputLayout < 3) {
        auto*& specialized = sdrPixelShaders_[cachedVideoSettings_.inputLayout];
        if (specialized == nullptr) {
            const BYTE* bytecode[] = {FFFSdrRgbShaderBytecode,
                FFFSdrPlanarShaderBytecode, FFFSdrSemiPlanarShaderBytecode};
            const SIZE_T sizes[] = {sizeof(FFFSdrRgbShaderBytecode),
                sizeof(FFFSdrPlanarShaderBytecode), sizeof(FFFSdrSemiPlanarShaderBytecode)};
            device_->CreatePixelShader(bytecode[cachedVideoSettings_.inputLayout],
                sizes[cachedVideoSettings_.inputLayout], nullptr, &specialized);
        }
        if (specialized != nullptr) shader = specialized;
    }
    if (packedEl) shader = elPackedPixelShader_;
    context_->PSSetShader(shader, nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &constants_);
    // ST 2094 curve state at b2 / t3. Both are always bound so the shader's
    // declared registers are never left holding a released object; with
    // DynamicEnabled == 0 the values are inert.
    if (dynamicConstants_ != nullptr)
        context_->PSSetConstantBuffers(2, 1, &dynamicConstants_);
    ID3D11SamplerState* samplers[] = {sampler_, pointSampler_, panoramaSampler_};
    context_->PSSetSamplers(0, ARRAYSIZE(samplers), samplers);
    auto* views = sourceViews != nullptr ? sourceViews : sourceViews_;
    context_->PSSetShaderResources(0, ARRAYSIZE(sourceViews_), views);
    if (dynamicCurveView_ != nullptr)
        context_->PSSetShaderResources(3, 1, &dynamicCurveView_);
    // Kind-3 colour transform at t4, same always-bound contract as the curve LUT:
    // the shader declares the register, so it must never hold a released object.
    // With TransformEnabled == 0 the table is inert.
    if (transformLutView_ != nullptr)
        context_->PSSetShaderResources(4, 1, &transformLutView_);
    // Auxiliary-layer composition at b3 / t5..t7. The planes are bound only while
    // this frame actually composed them; an all-null set with ElComposeHeader.x == 0
    // is the single-stream path.
    if (elCompositionBuffer_ != nullptr)
        context_->PSSetConstantBuffers(3, 1, &elCompositionBuffer_);
    ID3D11ShaderResourceView* elViews[] = {nullptr, nullptr, nullptr};
    if (cachedElComposeEnabled_) {
        if (cachedElPacked_) {
            // t5 = luma plane, t6 = interleaved chroma; t7 stays unbound and the
            // packed variant never declares it.
            elViews[0] = elSurface_.views[0];
            elViews[1] = elSurface_.views[1];
        } else {
            for (std::size_t plane = 0; plane < ARRAYSIZE(elPlanes_); ++plane)
                elViews[plane] = elPlanes_[plane].view;
        }
    }
    context_->PSSetShaderResources(5, ARRAYSIZE(elViews), elViews);
    context_->Draw(3, 0);
    ID3D11ShaderResourceView* nullViews[] = {nullptr, nullptr, nullptr};
    context_->PSSetShaderResources(0, ARRAYSIZE(nullViews), nullViews);
    ID3D11ShaderResourceView* nullCurve = nullptr;
    context_->PSSetShaderResources(3, 1, &nullCurve);
    ID3D11ShaderResourceView* nullTransformLut = nullptr;
    context_->PSSetShaderResources(4, 1, &nullTransformLut);
    context_->PSSetShaderResources(5, ARRAYSIZE(nullViews), nullViews);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    return FFFResult::Success;
}

void PlayerVideoRenderer::ReleaseScaleResources() noexcept {
    for (auto& chain : planeScaleChains_) {
        for (auto& pass : chain.passes) {
            ReleaseCom(pass.view);
            ReleaseCom(pass.target);
            ReleaseCom(pass.texture);
        }
        chain = {};
    }
    scaledVideoGeneration_.store(UINT64_MAX, std::memory_order_release);
    scaledOutputWidth_ = scaledOutputHeight_ = 0;
    for (auto& view : scaledSourceViews_) view = nullptr;
}

FFFResult PlayerVideoRenderer::EnsurePlaneScaleChain(const std::size_t plane,
    const std::uint32_t sourceWidth, const std::uint32_t sourceHeight,
    const std::uint32_t targetWidth, const std::uint32_t targetHeight,
    const std::uint32_t format) noexcept {
    if (plane >= ARRAYSIZE(planeScaleChains_) || sourceWidth == 0 || sourceHeight == 0 ||
        targetWidth == 0 || targetHeight == 0 || targetWidth > sourceWidth ||
        targetHeight > sourceHeight)
        return FFFResult::InvalidArgument;
    auto& chain = planeScaleChains_[plane];
    if (chain.sourceWidth == sourceWidth && chain.sourceHeight == sourceHeight &&
        chain.targetWidth == targetWidth && chain.targetHeight == targetHeight &&
        chain.format == format)
        return FFFResult::Success;

    for (auto& pass : chain.passes) {
        if (pass.view != nullptr) pass.view->Release();
        if (pass.target != nullptr) pass.target->Release();
        if (pass.texture != nullptr) pass.texture->Release();
    }
    chain = {};
    chain.sourceWidth = sourceWidth;
    chain.sourceHeight = sourceHeight;
    chain.targetWidth = targetWidth;
    chain.targetHeight = targetHeight;
    chain.format = format;

    const auto addPass = [&](const std::uint32_t width, const std::uint32_t height,
        const std::uint32_t axis) noexcept -> bool {
        ScalePassResource pass{};
        pass.width = width;
        pass.height = height;
        pass.axis = axis;
        D3D11_TEXTURE2D_DESC description{};
        description.Width = width;
        description.Height = height;
        description.MipLevels = description.ArraySize = 1;
        description.Format = static_cast<DXGI_FORMAT>(format);
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&description, nullptr, &pass.texture)) ||
            FAILED(device_->CreateRenderTargetView(pass.texture, nullptr, &pass.target)) ||
            FAILED(device_->CreateShaderResourceView(pass.texture, nullptr, &pass.view))) {
            if (pass.view != nullptr) pass.view->Release();
            if (pass.target != nullptr) pass.target->Release();
            if (pass.texture != nullptr) pass.texture->Release();
            return false;
        }
        chain.passes.push_back(pass);
        return true;
    };

    auto width = sourceWidth;
    auto height = sourceHeight;
    while (width > targetWidth || height > targetHeight) {
        const auto nextWidth = width > targetWidth ?
            std::max(targetWidth, (width + 1) / 2) : width;
        const auto nextHeight = height > targetHeight ?
            std::max(targetHeight, (height + 1) / 2) : height;
        const auto horizontalFirst =
            static_cast<std::uint64_t>(nextWidth) * height <=
            static_cast<std::uint64_t>(width) * nextHeight;
        if (horizontalFirst) {
            if (nextWidth != width && !addPass(nextWidth, height, 0)) {
                ReleaseScaleResources();
                return FFFResult::DeviceFailure;
            }
            width = nextWidth;
            if (nextHeight != height && !addPass(width, nextHeight, 1)) {
                ReleaseScaleResources();
                return FFFResult::DeviceFailure;
            }
            height = nextHeight;
        } else {
            if (nextHeight != height && !addPass(width, nextHeight, 1)) {
                ReleaseScaleResources();
                return FFFResult::DeviceFailure;
            }
            height = nextHeight;
            if (nextWidth != width && !addPass(nextWidth, height, 0)) {
                ReleaseScaleResources();
                return FFFResult::DeviceFailure;
            }
            width = nextWidth;
        }
    }
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::ExecuteScalePass(ID3D11ShaderResourceView* source,
    const std::uint32_t sourceWidth, const std::uint32_t sourceHeight,
    const ScalePassResource& pass, const std::uint32_t filter) noexcept {
    scalePassCount_.fetch_add(1, std::memory_order_relaxed);
    if (source == nullptr || pass.target == nullptr || context_ == nullptr ||
        scalePixelShader_ == nullptr || scaleConstants_ == nullptr)
        return FFFResult::InvalidState;
    // Whole pass, setup and Draw included. The early InvalidState return above
    // drew nothing and deliberately records nothing.
    const auto scalePassStart = std::chrono::steady_clock::now();
    const ScaleShaderSettings settings{
        static_cast<float>(sourceWidth), static_cast<float>(sourceHeight),
        static_cast<float>(pass.width), static_cast<float>(pass.height),
        pass.axis, filter,
        0.0f, 0.0f};
    context_->UpdateSubresource(scaleConstants_, 0, nullptr, &settings, 0, 0);
    context_->OMSetRenderTargets(1, &pass.target, nullptr);
    const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(pass.width),
        static_cast<float>(pass.height), 0.0f, 1.0f};
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_, nullptr, 0);
    context_->PSSetShader(scalePixelShader_, nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &scaleConstants_);
    context_->PSSetShaderResources(0, 1, &source);
    context_->Draw(3, 0);
    ID3D11ShaderResourceView* nullView = nullptr;
    context_->PSSetShaderResources(0, 1, &nullView);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    scalePass100ns_.fetch_add(To100ns(std::chrono::steady_clock::now() - scalePassStart),
        std::memory_order_relaxed);
    return FFFResult::Success;
}

std::uint32_t PlayerVideoRenderer::SelectScaleFilter(const float scaleX,
    const float scaleY) const noexcept {
    const auto upscaling = scaleX > 1.0f || scaleY > 1.0f;
    const auto downscaling = scaleX < 1.0f || scaleY < 1.0f;

    if (sourceImageMode_) {
        // A photograph or drawing is enlarged by whole pixel blocks: each source pixel
        // becomes a square of output pixels, so the picture keeps its own pixel grid
        // and reads as a crisp enlargement rather than a smeared one. Only upscaling
        // can do this -- reducing a picture still has to average detail away, so a
        // downscale keeps the smoothing kernel below.
        if (upscaling && !downscaling) return ToShaderFilter(ScaleKernel::Block);
    } else if (upscaling && !downscaling) {
        // Video upscaling: reconstruct sharply. Lanczos-3 on the high-quality setting,
        // the cubic otherwise, which is the cheaper sharp kernel.
        return ToShaderFilter(scalingQuality_ == FFF3FPVideoScalingQuality::HighQuality
            ? ScaleKernel::Lanczos3 : ScaleKernel::Cubic);
    }

    if (downscaling) {
        // Every downscale uses Lanczos-3. Its support widens with the ratio
        // (support = radius/scale), so it anti-aliases properly at any reduction,
        // including the severe ones that previously fell back to the equal-weight
        // Box. Measured on a stripe sweep it had the lowest residual of the separable
        // kernels, and it costs only ~15% more than bilinear.
        return ToShaderFilter(ScaleKernel::Lanczos3);
    }

    // Pure 1:1 pass (a chain step that changes only one axis): keep it exact.
    return ToShaderFilter(ScaleKernel::Block);
}

void PlayerVideoRenderer::ConfigureAdaptiveDownscale(const bool enabled,
    const std::uint32_t dropPercent) noexcept {
    adaptiveDownscaleEnabled_.store(enabled, std::memory_order_release);
    adaptiveDownscaleDropPercent_.store(std::clamp(dropPercent, 1u, 99u),
        std::memory_order_release);
    if (!enabled) {
        adaptiveDownscaleActive_.store(false, std::memory_order_release);
        adaptiveWindowFrames_ = 0;
        adaptiveWindowDrops_ = 0;
    }
}

void PlayerVideoRenderer::ObserveFrameForAdaptiveDownscale(const bool dropped) noexcept {
    if (!adaptiveDownscaleEnabled_.load(std::memory_order_acquire)) return;
    ++adaptiveWindowFrames_;
    if (dropped) ++adaptiveWindowDrops_;
    // A window long enough that one stall cannot flip the policy, short enough that a
    // genuinely overloaded session switches within a fraction of a second at 60 fps.
    constexpr std::uint64_t WindowFrames = 30;
    if (adaptiveWindowFrames_ < WindowFrames) return;
    const auto percent = static_cast<std::uint32_t>(
        adaptiveWindowDrops_ * 100 / std::max<std::uint64_t>(adaptiveWindowFrames_, 1));
    const auto threshold = adaptiveDownscaleDropPercent_.load(std::memory_order_acquire);
    const auto nowActive = percent >= threshold;
    const auto wasActive = adaptiveDownscaleActive_.exchange(nowActive, std::memory_order_acq_rel);
    adaptiveWindowFrames_ = 0;
    adaptiveWindowDrops_ = 0;
    // Log only the edges: the policy is meant to be invisible until it matters.
}

bool PlayerVideoRenderer::PrepareAdaptiveDownscale(const AVFrame* frame,
    const std::uint32_t width, const std::uint32_t height,
    const std::uint32_t outputWidth, const std::uint32_t outputHeight) noexcept {
    if (frame == nullptr) return false;
    // The policy exists to save the CPU upload of a software-decoded frame; a hardware
    // frame has no CPU planes to resize and its data[] entries are device addresses.
    // The session never feeds a hardware frame to the policy, but the active flag can
    // still be latched from an earlier software file, and resampling a CUDA surface
    // with sws_scale would dereference those device addresses as host memory.
    const auto* descriptor = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
    if (descriptor != nullptr && (descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0) return false;
    if (!adaptiveDownscaleEnabled_.load(std::memory_order_acquire)) return false;
    if (!adaptiveDownscaleActive_.load(std::memory_order_acquire)) return false;
    if (outputWidth == 0 || outputHeight == 0) return false;
    // Only meaningful when the frame really is larger than its destination.
    if (width <= outputWidth && height <= outputHeight) return false;

    const auto pixelFormat = static_cast<AVPixelFormat>(frame->format);
    adaptiveScaler_ = sws_getCachedContext(adaptiveScaler_, frame->width, frame->height,
        pixelFormat, static_cast<int>(outputWidth), static_cast<int>(outputHeight),
        pixelFormat, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (adaptiveScaler_ == nullptr) return false;
    // Match the main path's colour handling so the resample does not shift colours.
    const auto* sourceCoefficients = sws_getCoefficients(ToSwsColorSpace(frame, false));
    const auto* destinationCoefficients = sws_getCoefficients(SWS_CS_ITU709);
    if (sourceCoefficients != nullptr && destinationCoefficients != nullptr)
        (void)sws_setColorspaceDetails(adaptiveScaler_, sourceCoefficients,
            IsFullRange(frame) ? 1 : 0, destinationCoefficients, 1, 0, 1 << 16, 1 << 16);

    const auto bytes = static_cast<std::size_t>(av_image_get_buffer_size(pixelFormat,
        static_cast<int>(outputWidth), static_cast<int>(outputHeight), 1));
    if (bytes == 0) return false;
    if (adaptiveBuffer_.size() < bytes) {
        try { adaptiveBuffer_.resize(bytes); }
        catch (...) { return false; }
    }
    std::uint8_t* destinationData[4]{};
    int destinationLines[4]{};
    if (av_image_fill_arrays(destinationData, destinationLines, adaptiveBuffer_.data(),
            pixelFormat, static_cast<int>(outputWidth), static_cast<int>(outputHeight), 1) < 0)
        return false;
    const auto resampleStart = std::chrono::steady_clock::now();
    if (sws_scale(adaptiveScaler_, frame->data, frame->linesize, 0, frame->height,
            destinationData, destinationLines) <= 0)
        return false;
    downscaleResample100ns_.fetch_add(To100ns(
        std::chrono::steady_clock::now() - resampleStart), std::memory_order_relaxed);
    adaptiveSourceWidth_ = outputWidth;
    adaptiveSourceHeight_ = outputHeight;
    // The caller uploads these planes instead of the original frame's.
    for (int plane = 0; plane < 4; ++plane) {
        adaptivePlanes_[plane] = destinationData[plane];
        adaptiveLines_[plane] = destinationLines[plane];
    }
    return true;
}

FFFResult PlayerVideoRenderer::PrepareScaledVideo(const std::uint32_t outputWidth,
    const std::uint32_t outputHeight, ID3D11ShaderResourceView** views,
    const bool rgbSource) noexcept {
    if (views == nullptr || outputWidth == 0 || outputHeight == 0)
        return FFFResult::InvalidArgument;
    const auto generation = videoGeneration_.load(std::memory_order_acquire);
    // The cache key includes the VSR state: VSR swaps the effective source for an
    // upscaled surface of a different size, and that changes the result even
    // though the decoded generation is unchanged. TrueHDR gets its own key bit
    // for the same reason plus a layout change (single RGB plane, not planes).
    const auto superResolutionActive = videoSuperResolutionActive_.load(std::memory_order_acquire);
    if (scaledVideoGeneration_.load(std::memory_order_acquire) == generation &&
        scaledOutputWidth_ == outputWidth &&
        scaledOutputHeight_ == outputHeight &&
        scaledVideoSuperResolution_ == superResolutionActive &&
        scaledVideoTrueHdr_ == rgbSource) {
        std::copy(std::begin(scaledSourceViews_), std::end(scaledSourceViews_), views);
        return FFFResult::Success;
    }

    // A TrueHDR frame carries one RGB plane (R10G10B10A2, PQ/BT.2020) instead
    // of the decoded NV12/P010 planes, so the planar arm must see layout 0 --
    // the same arm an interleaved RGB source takes -- while the shader's
    // colour constants are re-tagged in DrawWithShader.
    const auto layout = rgbSource ? 0u : sourceInputLayout_;
    auto* inputViews = effectiveSourceViews_;
    const auto planeCount = layout == 1 ? 3u : (layout == 2 ? 2u : 1u);
    for (std::size_t plane = 0; plane < ARRAYSIZE(effectiveSourceViews_); ++plane) {
        if (plane >= planeCount || inputViews[plane] == nullptr) {
            scaledSourceViews_[plane] = nullptr;
            continue;
        }
        // With VSR active the effective source is already at the target size, so
        // these denominators describe the upscaled surface, not the decoded one.
        // TrueHDR's surface is the target size by construction, so it takes the
        // same special case.
        const auto superResolutionPlane =
            superResolutionActive && superResolutionViews_[plane] != nullptr;
        const auto trueHdrPlane = rgbSource && plane == 0;
        const auto planeSourceWidth = superResolutionPlane || trueHdrPlane ? outputWidth : sourceWidth_;
        const auto planeSourceHeight = superResolutionPlane || trueHdrPlane ? outputHeight : sourceHeight_;
        const auto planeWidth = plane == 0 ? planeSourceWidth :
            (planeSourceWidth + (1u << sourceChromaWidthShift_) - 1) >> sourceChromaWidthShift_;
        const auto planeHeight = plane == 0 ? planeSourceHeight :
            (planeSourceHeight + (1u << sourceChromaHeightShift_) - 1) >> sourceChromaHeightShift_;
        const auto targetWidth = std::min(planeWidth, outputWidth);
        const auto targetHeight = std::min(planeHeight, outputHeight);
        // Layout 3 (float RGB) is interleaved RGBA in a single plane, exactly like
        // layout 0, so it must use the same 4-channel float format. Without this the
        // `else` arm below degrades it to R16_FLOAT and only the red channel survives.
        const auto format = layout == 3 && sourceBitDepth_ == 32 ? DXGI_FORMAT_R32G32B32A32_FLOAT :
            (layout == 0 || layout == 3 ? DXGI_FORMAT_R16G16B16A16_FLOAT :
            (layout == 2 && plane == 1 ? DXGI_FORMAT_R16G16_FLOAT :
                DXGI_FORMAT_R16_FLOAT));
        const auto ensure = EnsurePlaneScaleChain(plane, planeWidth, planeHeight,
            targetWidth, targetHeight, static_cast<std::uint32_t>(format));
        if (ensure != FFFResult::Success) return ensure;

        // Select the filter from the overall ratio, not each halving pass.
        //
        // Upscaling and downscaling want opposite things, so they no longer share one
        // kernel:
        //   - Upscaling wants a sharp reconstruction. Lanczos-3 keeps the most detail;
        //     the Catmull-Rom cubic is the cheaper sharp option.
        //   - Downscaling wants a smooth, wide kernel to suppress aliasing. Lanczos-3
        //     already widens its support with the ratio (support = radius/scale), and
        //     measured best on a stripe sweep, so it is used for every downscale
        //     instead of dropping to the equal-weight Box below 0.25x. That Box
        //     shortcut only equals a true area average at integer ratios, which the
        //     common video sizes happen to be but an arbitrary window size is not.
        //   - Still images enlarge by pixel blocks instead, so a picture keeps its
        //     source pixel grid and reads as a crisp magnification rather than a
        //     smooth interpolation. See SelectScaleFilter.
        const float scaleX = static_cast<float>(targetWidth) / static_cast<float>(planeWidth);
        const float scaleY = static_cast<float>(targetHeight) / static_cast<float>(planeHeight);
        const std::uint32_t filter = SelectScaleFilter(scaleX, scaleY);

        auto* currentView = inputViews[plane];
        auto currentWidth = planeWidth;
        auto currentHeight = planeHeight;
        for (const auto& pass : planeScaleChains_[plane].passes) {
            const auto execute = ExecuteScalePass(currentView, currentWidth, currentHeight,
                pass, filter);
            if (execute != FFFResult::Success) return execute;
            currentView = pass.view;
            currentWidth = pass.width;
            currentHeight = pass.height;
        }
        scaledSourceViews_[plane] = currentView;
    }
    scaledVideoGeneration_.store(generation, std::memory_order_release);
    scaledOutputWidth_ = outputWidth;
    scaledOutputHeight_ = outputHeight;
    scaledVideoSuperResolution_ = superResolutionActive;
    scaledVideoTrueHdr_ = rgbSource;
    std::copy(std::begin(scaledSourceViews_), std::end(scaledSourceViews_), views);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::RenderVideoProcessorInput() noexcept {
    if (videoProcessorRenderTexture_ == nullptr || videoProcessorRenderTarget_ == nullptr ||
        context_ == nullptr)
        return FFFResult::InvalidState;
    return DrawWithShader(videoProcessorRenderTarget_, 0.0f, 0.0f,
        static_cast<float>(sourceWidth_), static_cast<float>(sourceHeight_));
}

FFFResult PlayerVideoRenderer::DrawWithVideoProcessor(ID3D11Texture2D* inputTexture,
    ID3D11Texture2D* outputTexture, const RECT& destination,
    const std::uint32_t inputColorSpace, const std::uint32_t outputColorSpace) noexcept {
    const auto ensure = EnsureVideoProcessor(inputTexture, outputTexture,
        inputColorSpace, outputColorSpace);
    if (ensure != FFFResult::Success) return ensure;

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDescription{};
    inputDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputDescription.Texture2D.MipSlice = 0;
    inputDescription.Texture2D.ArraySlice = 0;
    ComPtr<ID3D11VideoProcessorInputView> inputView;
    if (FAILED(videoDevice_->CreateVideoProcessorInputView(inputTexture,
        videoProcessorEnumerator_, &inputDescription, &inputView))) {
        videoProcessorConfigurationFailed_ = true;
        return FFFResult::NotSupported;
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDescription{};
    outputDescription.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outputDescription.Texture2D.MipSlice = 0;
    ComPtr<ID3D11VideoProcessorOutputView> outputView;
    if (FAILED(videoDevice_->CreateVideoProcessorOutputView(outputTexture,
        videoProcessorEnumerator_, &outputDescription, &outputView))) {
        videoProcessorConfigurationFailed_ = true;
        return FFFResult::NotSupported;
    }

    D3D11_TEXTURE2D_DESC inputTextureDescription{};
    inputTexture->GetDesc(&inputTextureDescription);
    const RECT source{0, 0, static_cast<LONG>(inputTextureDescription.Width),
        static_cast<LONG>(inputTextureDescription.Height)};
    videoContext_->VideoProcessorSetStreamSourceRect(videoProcessor_, 0, TRUE, &source);
    videoContext_->VideoProcessorSetStreamDestRect(videoProcessor_, 0, TRUE, &destination);
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.pInputSurface = inputView.Get();
    if (FAILED(videoContext_->VideoProcessorBlt(
        videoProcessor_, outputView.Get(), 0, 1, &stream))) {
        videoProcessorConfigurationFailed_ = true;
        return FFFResult::NotSupported;
    }
    return FFFResult::Success;
}

void PlayerVideoRenderer::ReleaseVideoProcessor() noexcept {
    ReleaseCom(videoProcessor_);
    ReleaseCom(videoProcessorEnumerator_);
    ReleaseCom(videoContext_);
    ReleaseCom(videoDevice_);
    videoProcessorInputFormat_ = videoProcessorOutputFormat_ = DXGI_FORMAT_UNKNOWN;
    videoProcessorInputColorSpace_ = videoProcessorOutputColorSpace_ = DXGI_COLOR_SPACE_CUSTOM;
    videoProcessorInputWidth_ = videoProcessorInputHeight_ = 0;
    videoProcessorOutputWidth_ = videoProcessorOutputHeight_ = 0;
    videoProcessorConfigurationFailed_ = false;
}

void PlayerVideoRenderer::ReleaseVideoProcessorInputSurface() noexcept {
    ReleaseCom(videoProcessorRenderTarget_);
    ReleaseCom(videoProcessorRenderTexture_);
}

FFFResult PlayerVideoRenderer::SetTimedTextLayer(TimedTextRenderLayer layer,
    const TimedTextLayerSlot slot) noexcept {
    try {
        const auto slotIndex = static_cast<std::size_t>(slot);
        if (slotIndex >= ARRAYSIZE(timedTextLayers_)) return FFFResult::InvalidArgument;
        auto retained = std::make_shared<TimedTextRenderLayer>(std::move(layer));
        if (slot == TimedTextLayerSlot::Lyrics) {
            lyricsLayoutEnabled_.store(!retained->commands.empty(), std::memory_order_release);
            bool blurSettingsChanged = false;
            const auto publishBlurSetting = [&blurSettingsChanged](auto& destination,
                const auto value) noexcept {
                if (destination.exchange(value, std::memory_order_acq_rel) != value)
                    blurSettingsChanged = true;
            };
            publishBlurSetting(coverBackdropBlurRadiusBits_,
                std::bit_cast<std::uint32_t>(retained->coverBackdropBlurRadius));
            publishBlurSetting(coverBackdropBlurPasses_, retained->coverBackdropBlurPasses);
            publishBlurSetting(coverBackdropDownsampleFactor_, retained->coverBackdropDownsampleFactor);
            coverBackdropTintArgb_.store(retained->coverBackdropTintArgb,
                std::memory_order_release);
            coverRegionWidthPercentageBits_.store(
                std::bit_cast<std::uint32_t>(retained->coverRegionWidthPercentage),
                std::memory_order_release);
            lyricsRegionWidthPercentageBits_.store(
                std::bit_cast<std::uint32_t>(retained->lyricsRegionWidthPercentage),
                std::memory_order_release);
            coverLeftPaddingPercentageBits_.store(
                std::bit_cast<std::uint32_t>(retained->coverLeftPaddingPercentage),
                std::memory_order_release);
            coverRightPaddingPercentageBits_.store(
                std::bit_cast<std::uint32_t>(retained->coverRightPaddingPercentage),
                std::memory_order_release);
            coverVerticalPaddingPercentageBits_.store(
                std::bit_cast<std::uint32_t>(retained->coverVerticalPaddingPercentage),
                std::memory_order_release);
            if (blurSettingsChanged)
                coverBackdropBlurSettingsGeneration_.fetch_add(1, std::memory_order_acq_rel);
            if (blurSettingsChanged) RequestCoverBackdropRender(true);
        } else if (slot == TimedTextLayerSlot::Subtitle) {
        }
        {
            std::lock_guard lock(timedTextMutex_);
            if (retained->sequence == 0)
                retained->sequence = timedTextLayers_[slotIndex]
                    ? timedTextLayers_[slotIndex]->sequence + 1 : 1;
            if (slot == TimedTextLayerSlot::Subtitle) {
                // Publish the pure-audio overlay state before the move: an
                // audio-only session never draws a video frame, so without this
                // PresentTimedText's early-return gate would keep subtitles off
                // the screen forever. The lyrics slot's flag covers music-mode
                // layouts only; AI subtitles ride the subtitle slot.
                subtitleOverlayEnabled_.store(!retained->commands.empty(),
                    std::memory_order_release);
                subtitleOverlayCanvasWidth_.store(retained->canvasWidth,
                    std::memory_order_release);
                subtitleOverlayCanvasHeight_.store(retained->canvasHeight,
                    std::memory_order_release);
            }
            timedTextLayers_[slotIndex] = std::move(retained);
            // Do not re-enumerate the display mode here. The host submits timed-text
            // layers from its UI timer, so this path can run at frame rate; calling
            // EnumDisplaySettingsExW under timedTextMutex_ stalls the presenter behind
            // a display query (observed as playback freezing a few seconds in while
            // the native probe, which submits no layers, keeps running). SetWindow
            // seeds the panel rate, and PublishPacingStatus refreshes it on the
            // presenter at most once per second when the measured cadence drifts.
            bool hasVisibleLayer = false;
            float layerTargetHz = 0.0f;
            for (const auto& item : timedTextLayers_) {
                if (item != nullptr && !item->commands.empty()) {
                    hasVisibleLayer = true;
                    layerTargetHz = std::max(layerTargetHz,
                        std::clamp(item->targetFrameRate, 1.0f, 240.0f));
                }
            }
            // presentationFrameRate_ is the declared panel rate and nothing else. The
            // layer target deliberately does NOT raise it: it is a request for overlay
            // flips, not a claim about how fast the display can scan out. Folding the two
            // together (the old behaviour) let a 125 Hz layer target make a 60 Hz panel
            // advertise 125 Hz here, which then raised FrameRateBoundHz above the panel
            // and misfiled panel-limited discards as pipeline lateness. FrameRateBoundHz
            // raises against this value, so the cap stays the real panel.
            timedTextLayerTargetHz_.store(layerTargetHz, std::memory_order_release);
            if (hasVisibleLayer) {
                timedTextThreadRunning_ = true;
                if (!timedTextThread_.joinable()) {
                    timedTextThreadStop_ = false;
                    timedTextThread_ = std::thread(&PlayerVideoRenderer::TimedTextThread, this);
                }
            }
            ++presentationGeneration_;
        }
        // Submission is intentionally publish-and-wake only. The UI timer must
        // never wait for 4K conversion, the D3D immediate-context lock or DXGI.
        timedTextCondition_.notify_one();
        return FFFResult::Success;
    } catch (...) {
        SetError("Could not retain the timed-text command layer.");
        return FFFResult::NativeFailure;
    }
}

void PlayerVideoRenderer::TimedTextThread() noexcept {
    FFFThreadNaming::SetCurrentThreadName("FFF.Player.Present");
    // docs/111 D-03: the presenter works against flip deadlines. Task "Games" is the
    // registered MMCSS name whose category is un-throttled, which is what a present
    // loop needs; "Pro Audio" is deliberately left to the WASAPI thread, because a
    // render hiccup must not outrank audio. Failure is ignored on purpose: the
    // thread then runs exactly as before, just unprivileged.
    MmcssThreadScope mmcssTask(L"Games");
    timedTextThreadId_.store(GetCurrentThreadId(), std::memory_order_relaxed);
    // Owns the presentation cadence while it is presenting; its waits are what hold the flip
    // rate down to the ceiling. The 1 ms request is released again on idle polls and on every
    // exit path (P2-8), so a parked presenter no longer holds it for the whole thread life.
    PresenterTimerResolution timerResolution;
    std::uint64_t observedPresentationGeneration = 0;
    std::uint64_t observedVideoGeneration = 0;
    auto nextPresentation = std::chrono::steady_clock::time_point::min();
    for (;;) {
        float frameRate = 60.0f;
        bool videoChanged = false;
        bool devicePollOnly = false;
        bool publishPacing = false;
        {
            std::unique_lock lock(timedTextMutex_);
            const auto signaled = timedTextCondition_.wait_for(lock,
                std::chrono::milliseconds(500), [this, &observedPresentationGeneration,
                    &observedVideoGeneration] {
                return timedTextThreadStop_ ||
                    presentationGeneration_ != observedPresentationGeneration ||
                    (timedTextThreadRunning_ &&
                        videoGeneration_.load() != observedVideoGeneration);
            });
            if (timedTextThreadStop_) return;
            if (!signaled) {
                devicePollOnly = true;
            }
            if (!timedTextThreadRunning_) {
                // Defensive arm: today running_ only drops after the join in
                // StopTimedTextThread, so this is not observable here. Release anyway
                // rather than hold a process-wide 1 ms request for a thread that has
                // nothing left to present.
                timerResolution.Release();
                observedPresentationGeneration = presentationGeneration_;
                observedVideoGeneration = videoGeneration_.load();
                continue;
            }
            // P2-8: the 1 ms request is only worth its interrupt rate while this wake-up
            // is going to pace or present a flip. Raise it before the cadence wait_until /
            // PresentTimedText below; a pure device-poll tick releases it. Both calls are
            // idempotent, so a steady 60 Hz stream does not re-count the request.
            if (devicePollOnly) timerResolution.Release();
            else timerResolution.Raise();
            if (!devicePollOnly) {
                videoChanged = videoGeneration_.load() != observedVideoGeneration;
                const auto cameraLive = projection360Enabled_.load(std::memory_order_acquire) != 0;
                // While the adaptive pacer holds a floor, a new picture must NOT
                // bypass the schedule: presenting on arrival is what would flip at
                // the delivery rate, and the floor only slows the cadence if the
                // wait applies to new pictures too. The wake predicate drops the
                // video-generation clause for the same reason -- a newly decoded
                // frame must not cut the hold short.
                const auto paceEngaged = paceFloorHz_.load(std::memory_order_acquire) > 0.0;
                const auto interactiveView = InteractiveViewActive();
                // Decode and 360-view updates present immediately; overlay-only
                // updates obey their cadence. The swap chain paces the display.
                // A still-image gesture is the exception: its intermediate view
                // states are only useful inside their own timer tick, so skip the
                // cadence hold while the low-latency window is live.
                if (const auto now = std::chrono::steady_clock::now();
                    !cameraLive && (paceEngaged || !videoChanged) && !interactiveView &&
                    nextPresentation != std::chrono::steady_clock::time_point::min() &&
                    now < nextPresentation) {
                    if (paceEngaged)
                        timedTextCondition_.wait_until(lock, nextPresentation,
                            [this] { return timedTextThreadStop_; });
                    else
                        timedTextCondition_.wait_until(lock, nextPresentation,
                            [this, &observedVideoGeneration] {
                                return timedTextThreadStop_ ||
                                    videoGeneration_.load() != observedVideoGeneration;
                            });
                    if (timedTextThreadStop_) return;
                }
                observedPresentationGeneration = presentationGeneration_;
                observedVideoGeneration = videoGeneration_.load();
                // Publishes the readouts and, when the calibrated panel period has drifted
                // from the declared rate, re-reads the declared rate. Deliberately done after
                // the lock below is released: DetectDisplayRefreshRate() can block, and a
                // status query must not wait on EnumDisplaySettingsExW.
                publishPacing = true;
            }
        }
        if (publishPacing) {
            PublishPacingStatus();
            frameRate = presentationFrameRate_.load(std::memory_order_acquire);
        }
        if (devicePollOnly) {
            RequestRecoveryIfDeviceLost();
            continue;
        }
        // The cadence is this loop's own schedule plus the vblank clamp inside
        // PresentCurrentFrame: on a fixed-refresh panel Present(1,0) already pins every flip
        // to a vblank, so the only thing left to enforce here is "no faster than the ceiling".
        // Nothing aims at a refresh slot any more -- see FrameRateBoundHz for why that layer
        // was measured to be dead weight.
        const auto presentationStart = std::chrono::steady_clock::now();
        lastSubmitQpc_ = QpcNowValue();
        const auto result = PresentTimedText();
        if (result != FFFResult::Success) {
            if (result == FFFResult::DeviceFailure && RequestRecoveryIfDeviceLost()) continue;
            SetError("The independent timed-text presenter could not compose the latest layer.");
        }
        // The ceiling is the executor: the next flip is scheduled one ceiling period out,
        // falling back to the panel's declared rate only when no ceiling is available (no
        // output window, or no declared value) -- the same rule FrameRateBoundHz states, so
        // the wait and the reported bound cannot disagree. Clamped to the range the old
        // schedule used, which keeps a bogus input from parking the presenter.
        const auto boundHz = FrameRateBoundHz();
        const auto paceHz = boundHz > 0.0 ? boundHz : static_cast<double>(frameRate);
        nextPresentation = presentationStart + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(1.0 / std::clamp(paceHz, 1.0, 240.0)));
    }
}

void PlayerVideoRenderer::StopTimedTextThread() noexcept {
    {
        std::lock_guard lock(timedTextMutex_);
        timedTextThreadStop_ = true;
    }
    timedTextCondition_.notify_all();
    if (timedTextThread_.joinable()) timedTextThread_.join();
    timedTextThreadId_.store(0, std::memory_order_relaxed);
    std::lock_guard lock(timedTextMutex_);
    timedTextThreadRunning_ = false;
}

void PlayerVideoRenderer::GetSubtitlePresentation(std::uint64_t& sequence, std::int64_t& qpc) noexcept {
    std::lock_guard lock(timedTextMutex_);
    sequence = presentedSubtitleSequence_;
    qpc = presentedSubtitleQpc_;
}

FFFResult PlayerVideoRenderer::GetTimedTextStatus(FFF3FPTimedTextStatus& status,
    const TimedTextLayerSlot slot) noexcept {
    const auto slotIndex = static_cast<std::size_t>(slot);
    if (slotIndex >= ARRAYSIZE(timedTextLayers_)) return FFFResult::InvalidArgument;
    if (status.size < sizeof(FFF3FPTimedTextStatus) || status.version != 20)
        return FFFResult::InvalidArgument;
    const auto fillLocked = [&] {
        status.size = sizeof(status); status.version = 20;
        status.submittedSequence = timedTextLayers_[slotIndex] ? timedTextLayers_[slotIndex]->sequence : 0;
        status.renderedSequence = timedTextRenderedSequences_[slotIndex];
        status.commandCount = timedTextRenderedCommandCounts_[slotIndex];
        status.canvasWidth = timedTextWidths_[slotIndex]; status.canvasHeight = timedTextHeights_[slotIndex];
        status.reserved = timedTextPresentCounts_[slotIndex]; status.visiblePixelCount = 0;
        status.spriteCacheHits = timedTextSpriteCacheHits_;
        status.spriteCacheMisses = timedTextSpriteCacheMisses_;
        status.backBufferAcquisitionCount = backBufferAcquisitionCount_.load(
            std::memory_order_acquire);
        status.compositePixelShaderInvocations =
            timedTextCompositePixelInvocations_[slotIndex];
    };
    // The common path is metadata-only. Do not take deviceMutex_ (the renderer
    // holds it for the whole frame) unless an actual alpha readback is needed.
    std::uint64_t renderedSequence = 0;
    {
        std::lock_guard lock(timedTextMutex_);
        fillLocked();
        if (status.submittedSequence != status.renderedSequence || status.commandCount == 0)
            return FFFResult::Success;
        renderedSequence = status.renderedSequence;
        if (timedTextVisiblePixelCacheValid_[slotIndex].load(std::memory_order_acquire) &&
            timedTextVisiblePixelCacheSequence_[slotIndex] == renderedSequence) {
            status.visiblePixelCount = timedTextVisiblePixelCacheCount_[slotIndex];
            return FFFResult::Success;
        }
    }
    std::lock_guard deviceLock(deviceMutex_);
    {
        std::lock_guard lock(timedTextMutex_);
        fillLocked();
        if (status.submittedSequence != status.renderedSequence || status.commandCount == 0)
            return FFFResult::Success;
        renderedSequence = status.renderedSequence;
    }
    if (timedTextTextures_[slotIndex] == nullptr)
        return FFFResult::Success;
    if (d3d12_) {
        const auto hr = d3d12_->ReadOverlayAlpha(static_cast<UINT>(slotIndex), status.visiblePixelCount);
        if (FAILED(hr)) return FFFResult::DeviceFailure;
        std::lock_guard lock(timedTextMutex_);
        timedTextVisiblePixelCacheSequence_[slotIndex] = renderedSequence;
        timedTextVisiblePixelCacheCount_[slotIndex] = status.visiblePixelCount;
        timedTextVisiblePixelCacheValid_[slotIndex].store(true, std::memory_order_release);
        return FFFResult::Success;
    }
    if (!device_ || !context_) return FFFResult::InvalidState;
    if (timedTextPipelineQueries_[slotIndex] == nullptr) {
        D3D11_QUERY_DESC query{}; query.Query = D3D11_QUERY_PIPELINE_STATISTICS;
        // Pipeline statistics are diagnostic-only. Do not allocate or poll them
        // during ordinary playback unless a caller explicitly requests status.
        device_->CreateQuery(&query, &timedTextPipelineQueries_[slotIndex]);
    }
    D3D11_TEXTURE2D_DESC description{};
    timedTextTextures_[slotIndex]->GetDesc(&description);
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0; description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    description.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device_->CreateTexture2D(&description, nullptr, &staging))) return FFFResult::DeviceFailure;
    context_->CopyResource(staging.Get(), timedTextTextures_[slotIndex]);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return FFFResult::DeviceFailure;
    std::uint64_t visible = 0;
    const bool half = description.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    for (std::uint32_t y = 0; y < description.Height; ++y) {
        const auto* row = static_cast<const std::uint8_t*>(mapped.pData) +
            static_cast<std::size_t>(mapped.RowPitch) * y;
        for (std::uint32_t x = 0; x < description.Width; ++x)
            visible += half ? (reinterpret_cast<const std::uint16_t*>(row)[x * 4u + 3u] & 0x7fffu) != 0 :
                row[static_cast<std::size_t>(x) * 4 + 3] != 0;
    }
    context_->Unmap(staging.Get(), 0);
    status.visiblePixelCount = visible;
    {
        std::lock_guard lock(timedTextMutex_);
        timedTextVisiblePixelCacheSequence_[slotIndex] = renderedSequence;
        timedTextVisiblePixelCacheCount_[slotIndex] = visible;
        timedTextVisiblePixelCacheValid_[slotIndex].store(true, std::memory_order_release);
    }
    return FFFResult::Success;
}

ID3D11Device* PlayerVideoRenderer::TimedTextDevice() const noexcept {
    return d3d12_ ? d3d12_->TextDevice() : device_;
}

ID3D11DeviceContext* PlayerVideoRenderer::TimedTextContext() const noexcept {
    return d3d12_ ? d3d12_->TextContext() : context_;
}

FFFResult PlayerVideoRenderer::EnsureD2DContext() noexcept {
    if (d3d12_) {
        const auto hr = d3d12_->EnsureTextDevice();
        if (FAILED(hr)) return HandleD3D12Error(hr, "D3D12 Direct2D interop device");
    }
    if (!TimedTextDevice()) return FFFResult::InvalidState;
    // The deferred cover backdrop worker and timed-text presenter share the
    // device context under deviceMutex_. Use a multithreaded factory so the
    // resource remains valid when ownership moves between those threads.
    if (d2dFactory_ == nullptr && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED,
        IID_PPV_ARGS(&d2dFactory_)))) {
        SetError("Could not create the Direct2D rendering factory.");
        return FFFResult::DeviceFailure;
    }
    if (d2dContext_ == nullptr) {
        ComPtr<IDXGIDevice> dxgiDevice;
        if (FAILED(TimedTextDevice()->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
            FAILED(d2dFactory_->CreateDevice(dxgiDevice.Get(), &d2dDevice_)) ||
            FAILED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
                &d2dContext_))) {
            SetError("Could not bind Direct2D to the playback text device.");
            return FFFResult::DeviceFailure;
        }
    }
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::EnsureTimedTextResources(const TimedTextLayerSlot slot) noexcept {
    const auto slotIndex = static_cast<std::size_t>(slot);
    if (slotIndex >= ARRAYSIZE(timedTextTextures_)) return FFFResult::InvalidArgument;
    if (swapWidth_ == 0 || swapHeight_ == 0) return FFFResult::Success;
    const bool hdrLinear = !sdrReadback_ && actualMode_ == FFF3FPColorMode::MapToHdr;
    if (timedTextTextures_[slotIndex] != nullptr &&
        timedTextWidths_[slotIndex] == swapWidth_ && timedTextHeights_[slotIndex] == swapHeight_ &&
        timedTextResourcesHdr_ == hdrLinear)
        return FFFResult::Success;
    ReleaseTimedTextSlotResources(slot);
    const auto d2dResult = EnsureD2DContext();
    if (d2dResult != FFFResult::Success) return d2dResult;
    if (timedTextStrokeStyle_ == nullptr) {
        const auto properties = fff::render::TimedTextStrokeStyleProperties();
        if (FAILED(d2dFactory_->CreateStrokeStyle(&properties, nullptr, 0,
            &timedTextStrokeStyle_))) {
            SetError("Could not create the timed-text outline stroke style.");
            return FFFResult::DeviceFailure;
        }
    }
    if (writeFactory_ == nullptr && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&writeFactory_)))) {
        SetError("Could not create the DirectWrite timed-text factory."); return FFFResult::DeviceFailure;
    }
    if (timedTextRenderingParams_ == nullptr) {
        ComPtr<IDWriteRenderingParams> defaults;
        if (FAILED(writeFactory_->CreateRenderingParams(&defaults)) ||
            FAILED(writeFactory_->CreateCustomRenderingParams(defaults->GetGamma(),
                defaults->GetEnhancedContrast(), 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, &timedTextRenderingParams_))) {
            SetError("Could not create high-quality timed-text rendering parameters.");
            return FFFResult::DeviceFailure;
        }
    }
    D3D11_TEXTURE2D_DESC texture{};
    texture.Width = swapWidth_; texture.Height = swapHeight_;
    texture.MipLevels = texture.ArraySize = 1;
    texture.Format = hdrLinear ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    texture.SampleDesc.Count = 1; texture.Usage = D3D11_USAGE_DEFAULT;
    texture.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    const auto textureResult = d3d12_ ? d3d12_->CreateOverlay(static_cast<UINT>(slotIndex),
        texture.Width, texture.Height, texture.Format, &timedTextTextures_[slotIndex]) :
        TimedTextDevice()->CreateTexture2D(&texture, nullptr, &timedTextTextures_[slotIndex]);
    if (FAILED(textureResult) && d3d12_) {
        HandleD3D12Error(textureResult, "D3D12 overlay allocation");
    }
    if (FAILED(textureResult) ||
        FAILED(TimedTextDevice()->CreateRenderTargetView(timedTextTextures_[slotIndex], nullptr,
            &timedTextTargets_[slotIndex])) ||
        (!d3d12_ && FAILED(TimedTextDevice()->CreateShaderResourceView(timedTextTextures_[slotIndex], nullptr,
            &timedTextViews_[slotIndex])))) {
        ReleaseTimedTextSlotResources(slot);
        SetError("Could not create the requested subtitle/danmaku surface.");
        return FFFResult::DeviceFailure;
    }
    ComPtr<IDXGISurface> surface;
    // The D3D12 wrapper is render-target-only to D2D. Sampling is done by
    // the native compositor after ReleaseWrappedResources transitions it.
    const auto bitmapOptions = d3d12_ ? D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW :
        D2D1_BITMAP_OPTIONS_TARGET;
    const auto properties = D2D1::BitmapProperties1(bitmapOptions,
        D2D1::PixelFormat(texture.Format, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    auto wrappedResult = timedTextTextures_[slotIndex]->QueryInterface(IID_PPV_ARGS(&surface));
    if (SUCCEEDED(wrappedResult)) wrappedResult = d2dContext_->CreateBitmapFromDxgiSurface(
        surface.Get(), &properties, &d2dTargets_[slotIndex]);
    if (FAILED(wrappedResult)) {
        ReleaseTimedTextSlotResources(slot);
        if (d3d12_) return HandleD3D12Error(wrappedResult, "D3D12 Direct2D overlay interop");
        SetError("Could not bind the requested subtitle/danmaku surface to Direct2D.");
        return FFFResult::DeviceFailure;
    }
    if (!d3d12_) {
        const auto blend = EnsureTimedTextBlend();
        if (blend != FFFResult::Success) {
            ReleaseTimedTextSlotResources(slot);
            return blend;
        }
    }
    timedTextResourcesHdr_ = hdrLinear;
    timedTextWidths_[slotIndex] = swapWidth_;
    timedTextHeights_[slotIndex] = swapHeight_;
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::EnsureTimedTextSpritePipeline() noexcept {
    if (timedTextSpriteVertexShader_ == nullptr || timedTextSpritePixelShader_ == nullptr) {
        if (FAILED(TimedTextDevice()->CreateVertexShader(FFFTimedTextSpriteVertexShaderBytecode,
                sizeof(FFFTimedTextSpriteVertexShaderBytecode), nullptr,
                &timedTextSpriteVertexShader_)) ||
            FAILED(TimedTextDevice()->CreatePixelShader(FFFTimedTextSpritePixelShaderBytecode,
                sizeof(FFFTimedTextSpritePixelShaderBytecode), nullptr,
                &timedTextSpritePixelShader_))) {
            SetError("Could not create the precompiled timed-text sprite shaders.");
            return FFFResult::DeviceFailure;
        }
    }
    if (d3d12_ && !timedTextAtlasSampler_) {
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        const auto hr = TimedTextDevice()->CreateSamplerState(&sampler, &timedTextAtlasSampler_);
        if (FAILED(hr)) return HandleD3D12Error(hr, "D3D12 text atlas sampler");
    }
    return EnsureTimedTextBlend();
}

FFFResult PlayerVideoRenderer::EnsureTimedTextBlend() noexcept {
    if (timedTextBlend_ == nullptr) {
        D3D11_BLEND_DESC blend{};
        blend.RenderTarget[0].BlendEnable = TRUE;
        blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(TimedTextDevice()->CreateBlendState(&blend, &timedTextBlend_))) {
            SetError("Could not create the GPU timed-text blend state."); return FFFResult::DeviceFailure;
        }
    }
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::EnsureTimedTextAtlas(const std::uint32_t requestedSize) noexcept {
    const auto size = std::clamp(requestedSize, InitialTimedTextAtlasSize,
        MaximumTimedTextAtlasSize);
    const bool hdrLinear = !sdrReadback_ && actualMode_ == FFF3FPColorMode::MapToHdr;
    if (timedTextAtlasTexture_ != nullptr && timedTextAtlasSize_ >= size &&
        timedTextAtlasHdr_ == hdrLinear)
        return FFFResult::Success;
    if (d3d12_ && !d3d12_->CanAllocateLocal(static_cast<std::uint64_t>(size) * size *
        (hdrLinear ? 16u : 8u))) return FFFResult::NotSupported;
    if (d2dContext_ == nullptr || !TimedTextDevice()) return FFFResult::InvalidState;
    if (d2dContext_ != nullptr) d2dContext_->SetTarget(nullptr);
    if (timedTextShadowBlurEffect_ != nullptr) {
        timedTextShadowBlurEffect_->SetInput(0, nullptr);
        timedTextShadowBlurEffect_->Release(); timedTextShadowBlurEffect_ = nullptr;
    }
    ReleaseCom(d2dTimedTextShadowTarget_);
    ReleaseCom(d2dAtlasTarget_);
    ReleaseCom(timedTextAtlasView_);
    ReleaseCom(timedTextAtlasTexture_);
    D3D11_TEXTURE2D_DESC texture{};
    texture.Width = texture.Height = size; texture.MipLevels = texture.ArraySize = 1;
    texture.Format = hdrLinear ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    texture.SampleDesc.Count = 1;
    texture.Usage = D3D11_USAGE_DEFAULT;
    texture.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(TimedTextDevice()->CreateTexture2D(&texture, nullptr, &timedTextAtlasTexture_)) ||
        FAILED(TimedTextDevice()->CreateShaderResourceView(timedTextAtlasTexture_, nullptr, &timedTextAtlasView_))) {
        SetError("Could not create the GPU timed-text sprite atlas.");
        return FFFResult::DeviceFailure;
    }
    ComPtr<IDXGISurface> surface;
    const auto properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(texture.Format, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    const auto shadowProperties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(texture.Format, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(timedTextAtlasTexture_->QueryInterface(IID_PPV_ARGS(&surface))) ||
        FAILED(d2dContext_->CreateBitmapFromDxgiSurface(surface.Get(), &properties, &d2dAtlasTarget_)) ||
        FAILED(d2dContext_->CreateBitmap(D2D1::SizeU(size, size), nullptr, 0,
            &shadowProperties, &d2dTimedTextShadowTarget_)) ||
        FAILED(d2dContext_->CreateEffect(CLSID_D2D1GaussianBlur,
            &timedTextShadowBlurEffect_))) {
        SetError("Could not expose the GPU timed-text atlas to Direct2D.");
        return FFFResult::DeviceFailure;
    }
    timedTextShadowBlurEffect_->SetInput(0, d2dTimedTextShadowTarget_);
    timedTextShadowBlurEffect_->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION,
        D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
    timedTextShadowBlurEffect_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE,
        D2D1_BORDER_MODE_SOFT);
    d2dContext_->SetTarget(d2dAtlasTarget_); d2dContext_->BeginDraw();
    d2dContext_->Clear(D2D1::ColorF(0, 0));
    const auto end = d2dContext_->EndDraw(); d2dContext_->SetTarget(nullptr);
    if (FAILED(end)) {
        if (end == D2DERR_RECREATE_TARGET)
            RequestDeviceRecovery(end, "Direct2D target recreation");
        return FFFResult::DeviceFailure;
    }
    timedTextAtlasSize_ = size;
    timedTextAtlasHdr_ = hdrLinear;
    timedTextAtlasX_ = timedTextAtlasY_ = timedTextAtlasRowHeight_ = 0;
    timedTextSprites_.clear();
    // A new texture invalidates every rect in the table and in the free list.
    timedTextAtlasFreeRects_.clear();
    danmakuSpriteCount_ = 0;
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::EnsureTimedTextInstanceCapacity(const std::size_t count) noexcept {
    if (count == 0 || count <= timedTextSpriteInstanceCapacity_) return FFFResult::Success;
    const auto requested = static_cast<std::uint32_t>(std::min<std::size_t>(count, 4096));
    auto capacity = std::max<std::uint32_t>(64, timedTextSpriteInstanceCapacity_);
    while (capacity < requested) capacity = std::min<std::uint32_t>(capacity * 2, 4096);
    ReleaseCom(timedTextSpriteInstanceView_);
    ReleaseCom(timedTextSpriteInstanceBuffer_);
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(TimedTextSpriteInstance) * capacity;
    buffer.Usage = D3D11_USAGE_DYNAMIC; buffer.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    buffer.StructureByteStride = sizeof(TimedTextSpriteInstance);
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_UNKNOWN; view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    view.Buffer.NumElements = capacity;
    if (FAILED(TimedTextDevice()->CreateBuffer(&buffer, nullptr, &timedTextSpriteInstanceBuffer_)) ||
        FAILED(TimedTextDevice()->CreateShaderResourceView(timedTextSpriteInstanceBuffer_, &view,
            &timedTextSpriteInstanceView_))) {
        SetError("Could not create the timed-text sprite instance buffer.");
        return FFFResult::DeviceFailure;
    }
    timedTextSpriteInstanceCapacity_ = capacity;
    timedTextSpriteInstances_.reserve(capacity);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::DrawTimedText(const TimedTextLayerSlot slot) noexcept {
    const auto slotIndex = static_cast<std::size_t>(slot);
    if (slotIndex >= ARRAYSIZE(timedTextLayers_)) return FFFResult::InvalidArgument;
    std::shared_ptr<const TimedTextRenderLayer> layer;
    {
        std::lock_guard lock(timedTextMutex_);
        if (!timedTextLayers_[slotIndex] ||
            timedTextLayers_[slotIndex]->sequence == timedTextRenderedSequences_[slotIndex])
            return FFFResult::Success;
        layer = timedTextLayers_[slotIndex];
    }
    if (layer->commands.empty()) {
        std::lock_guard lock(timedTextMutex_);
        timedTextRenderedSequences_[slotIndex] = layer->sequence;
        timedTextRenderedCommandCounts_[slotIndex] = 0;
        timedTextRenderedHdrHighlights_[slotIndex] = false;
        timedTextVisiblePixelCacheValid_[slotIndex].store(false, std::memory_order_release);
        timedTextWidths_[slotIndex] = swapWidth_; timedTextHeights_[slotIndex] = swapHeight_;
        ReleaseTimedTextSlotResources(slot);
        return FFFResult::Success;
    }
    const auto resourceResult = EnsureTimedTextResources(slot);
    if (resourceResult != FFFResult::Success) return resourceResult;
    d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
    d2dContext_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    d2dContext_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    d2dContext_->SetTextRenderingParams(timedTextRenderingParams_);
    const bool hdrLinear = !sdrReadback_ && actualMode_ == FFF3FPColorMode::MapToHdr;
    // One LRU stamp per layer draw. Every visible sprite refreshes its stamp
    // before any eviction decision for this frame can run, so on-screen text
    // is never the eviction candidate.
    const auto frameClock = ++timedTextSpriteClock_;
    const auto danmakuLayer = slot == TimedTextLayerSlot::Danmaku;
    const auto scaleX = layer->canvasWidth == 0 ? 1.0f : static_cast<float>(swapWidth_) / layer->canvasWidth;
    const auto scaleY = layer->canvasHeight == 0 ? 1.0f : static_cast<float>(swapHeight_) / layer->canvasHeight;
    if (timedTextBrushes_.size() >= MaximumTimedTextBrushes) {
        for (auto& [color, brush] : timedTextBrushes_)
            if (brush != nullptr) brush->Release();
        timedTextBrushes_.clear();
    }
    const auto getBrush = [this, hdrLinear](const std::uint32_t argb) noexcept -> ID2D1SolidColorBrush* {
        const auto existing = timedTextBrushes_.find(argb);
        if (existing != timedTextBrushes_.end()) return existing->second;
        ID2D1SolidColorBrush* brush = nullptr;
        if (FAILED(d2dContext_->CreateSolidColorBrush(ToD2dColor(argb, hdrLinear), &brush))) return nullptr;
        timedTextBrushes_.emplace(argb, brush);
        return brush;
    };
    const auto getLayout = [this, scaleX, scaleY](const TimedTextRenderCommand& command,
        const float fontSize) noexcept -> IDWriteTextLayout* {
        const auto width = std::max(command.width * scaleX, 1.0f);
        const auto height = std::max(command.height * scaleY, 1.0f);
        const auto layoutKey = TimedTextLayoutKey(command, width, height, fontSize);
        const auto existing = timedTextLayouts_.find(layoutKey);
        if (existing != timedTextLayouts_.end()) return existing->second;
        ComPtr<IDWriteTextLayout> layout;
        if (!command.content || FAILED(CreateTimedTextLayout(writeFactory_, command.content->text,
            command.content->fontFamily, fontSize, command.flags, command.horizontalAlignment,
            command.verticalAlignment,
            width, height, &layout))) return nullptr;
        constexpr std::size_t MaximumCachedLayouts = 512;
        while (timedTextLayoutOrder_.size() >= MaximumCachedLayouts) {
            const auto oldest = timedTextLayoutOrder_.front();
            timedTextLayoutOrder_.pop_front();
            const auto entry = timedTextLayouts_.find(oldest);
            if (entry != timedTextLayouts_.end()) {
                entry->second->Release();
                timedTextLayouts_.erase(entry);
            }
        }
        auto* retained = layout.Detach();
        timedTextLayouts_.emplace(layoutKey, retained);
        timedTextLayoutOrder_.push_back(layoutKey);
        return retained;
    };
    const auto usesSoftShadow = [](const TimedTextRenderCommand& command) noexcept {
        return (static_cast<std::uint32_t>(command.flags) &
            static_cast<std::uint32_t>(FFF3FPTimedTextFlags::SoftShadow)) != 0;
    };
    const auto usesSprite = [](const TimedTextRenderCommand& command) noexcept {
        return command.type == FFF3FPTimedTextCommandType::Text && command.contentId != 0 &&
            command.horizontalAlignment == FFF3FPTimedTextAlignment::Near &&
            command.verticalAlignment == FFF3FPTimedTextAlignment::Near;
    };
    bool sprites = std::ranges::any_of(layer->commands, usesSprite);
    if (sprites) {
        const auto atlas = EnsureTimedTextAtlas(InitialTimedTextAtlasSize);
        if (atlas == FFFResult::NotSupported) sprites = false;
        else if (atlas != FFFResult::Success) return atlas;
        if (sprites) {
            const auto pipeline = EnsureTimedTextSpritePipeline();
            if (pipeline != FFFResult::Success) return pipeline;
        }
    }
    const auto softShadowDepth = [](const float shadowX, const float shadowY) noexcept {
        return std::max(std::abs(shadowX), std::abs(shadowY));
    };
    const auto drawLayout = [&getBrush, this](const TimedTextRenderCommand& command,
        IDWriteTextLayout* layout, const D2D1_POINT_2F origin, const float outline,
        const float shadowX, const float shadowY, const bool maskAlreadyDrawn = false) noexcept {
        if (layout == nullptr) return;
        const auto softShadow = (static_cast<std::uint32_t>(command.flags) &
            static_cast<std::uint32_t>(FFF3FPTimedTextFlags::SoftShadow)) != 0;
        auto* outlineBrush = outline > 0.0f && (command.outlineArgb >> 24) != 0
            ? getBrush(command.outlineArgb) : nullptr;
        auto* shadowBrush = !(softShadow && maskAlreadyDrawn) && (command.shadowArgb >> 24) != 0
            ? getBrush(command.shadowArgb) : nullptr;
        if (outlineBrush != nullptr || shadowBrush != nullptr) {
            auto* effects = new (std::nothrow) TimedTextEffectRenderer(d2dFactory_, d2dContext_,
                timedTextStrokeStyle_, outlineBrush, shadowBrush, outline, shadowX, shadowY);
            if (effects != nullptr) {
                layout->Draw(nullptr, effects, origin.x, origin.y);
                effects->Release();
            }
        }
        if ((command.foregroundArgb >> 24) != 0) {
            if (auto* foreground = getBrush(command.foregroundArgb); foreground != nullptr)
                d2dContext_->DrawTextLayout(origin, layout, foreground,
                    D2D1_DRAW_TEXT_OPTIONS_NO_SNAP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    };
    const auto drawSoftShadowMask = [&getBrush, this](const TimedTextRenderCommand& command,
        IDWriteTextLayout* layout, const D2D1_POINT_2F origin, const float outline) noexcept {
        if (layout == nullptr || (command.shadowArgb >> 24) == 0) return;
        auto* shadowBrush = getBrush(command.shadowArgb);
        if (shadowBrush == nullptr) return;
        auto* effects = new (std::nothrow) TimedTextEffectRenderer(d2dFactory_, d2dContext_,
            timedTextStrokeStyle_, nullptr, shadowBrush, outline, 0.0f, 0.0f);
        if (effects != nullptr) {
            layout->Draw(nullptr, effects, origin.x, origin.y);
            effects->Release();
        }
    };

    auto& pendingSprites = timedTextPendingSprites_;
    pendingSprites.clear();
    if (sprites) pendingSprites.reserve(std::min<std::size_t>(layer->commands.size(), MaximumTimedTextSprites));
    const auto clearAtlas = [this]() noexcept -> bool {
        timedTextSprites_.clear();
        timedTextAtlasFreeRects_.clear();
        danmakuSpriteCount_ = 0;
        timedTextAtlasX_ = timedTextAtlasY_ = timedTextAtlasRowHeight_ = 0;
        d2dContext_->SetTarget(d2dAtlasTarget_);
        d2dContext_->BeginDraw();
        d2dContext_->Clear(D2D1::ColorF(0, 0));
        const auto result = d2dContext_->EndDraw();
        d2dContext_->SetTarget(nullptr);
        return SUCCEEDED(result);
    };
    // Atlas space recycling. Evicted sprites hand their rect back here; new
    // sprites take a fitting rect before the shelf cursor advances. Splits
    // keep the unused bottom and right strips reusable, so churning danmaku
    // settles into a steady-state recycle loop instead of marching the cursor
    // into a full clear every few frames.
    const auto pushFreeRect = [this](const TimedTextAtlasRect& rect) noexcept {
        if (rect.w == 0 || rect.h == 0) return;
        if (timedTextAtlasFreeRects_.size() < MaximumTimedTextAtlasFreeRects) {
            timedTextAtlasFreeRects_.push_back(rect);
            return;
        }
        auto smallest = timedTextAtlasFreeRects_.begin();
        for (auto it = timedTextAtlasFreeRects_.begin(); it != timedTextAtlasFreeRects_.end(); ++it) {
            if (static_cast<std::uint64_t>(it->w) * it->h <
                static_cast<std::uint64_t>(smallest->w) * smallest->h) smallest = it;
        }
        if (static_cast<std::uint64_t>(smallest->w) * smallest->h >=
            static_cast<std::uint64_t>(rect.w) * rect.h) return;
        *smallest = rect;
    };
    const auto releaseSpriteRect = [this, &pushFreeRect](const TimedTextSprite& sprite) noexcept {
        pushFreeRect(TimedTextAtlasRect{static_cast<std::uint32_t>(sprite.atlasX),
            static_cast<std::uint32_t>(sprite.atlasY),
            static_cast<std::uint32_t>(sprite.width),
            static_cast<std::uint32_t>(sprite.height)});
    };
    // 仅回收不在本帧使用的最旧弹幕精灵；本帧全部可见时交给图集容量策略处理。
    const auto evictLeastRecentlyUsedDanmaku =
        [this, &releaseSpriteRect](const std::uint64_t frameClock) noexcept -> bool {
        auto best = timedTextSprites_.end();
        for (auto it = timedTextSprites_.begin(); it != timedTextSprites_.end(); ++it) {
            if (!it->second.danmaku) continue;
            if (best == timedTextSprites_.end()) { best = it; continue; }
            const bool candidateCurrent = it->second.lastUsed >= frameClock;
            const bool bestCurrent = best->second.lastUsed >= frameClock;
            if (candidateCurrent != bestCurrent) {
                if (!candidateCurrent) best = it;
                continue;
            }
            if (it->second.lastUsed < best->second.lastUsed) best = it;
        }
        if (best == timedTextSprites_.end() || best->second.lastUsed >= frameClock) return false;
        releaseSpriteRect(best->second);
        timedTextSprites_.erase(best);
        --danmakuSpriteCount_;
        ++danmakuSpriteEvictions_;
        return true;
    };
    const auto allocateAtlasRect =
        [this, &pushFreeRect](const std::uint32_t width, const std::uint32_t height,
        std::uint32_t& outX, std::uint32_t& outY) noexcept -> bool {
        for (std::size_t index = 0; index < timedTextAtlasFreeRects_.size(); ++index) {
            const auto candidate = timedTextAtlasFreeRects_[index];
            if (candidate.w < width || candidate.h < height) continue;
            outX = candidate.x; outY = candidate.y;
            // Detach the consumed rect first, then hand the unused bottom
            // strip (full width) and right strip (placed height) back so both
            // stay reusable by later sprites.
            timedTextAtlasFreeRects_[index] = timedTextAtlasFreeRects_.back();
            timedTextAtlasFreeRects_.pop_back();
            if (candidate.h > height && candidate.w >= 8)
                pushFreeRect(TimedTextAtlasRect{candidate.x, candidate.y + height,
                    candidate.w, candidate.h - height});
            if (candidate.w > width && candidate.h >= 8)
                pushFreeRect(TimedTextAtlasRect{candidate.x + width, candidate.y,
                    candidate.w - width, height});
            return true;
        }
        if (timedTextAtlasX_ + width > timedTextAtlasSize_) {
            timedTextAtlasX_ = 0;
            timedTextAtlasY_ += timedTextAtlasRowHeight_;
            timedTextAtlasRowHeight_ = 0;
        }
        if (timedTextAtlasY_ + height > timedTextAtlasSize_) return false;
        outX = timedTextAtlasX_; outY = timedTextAtlasY_;
        timedTextAtlasX_ += width;
        timedTextAtlasRowHeight_ = std::max(timedTextAtlasRowHeight_, height);
        return true;
    };
    const auto buildPendingSprites = [&](const bool stopWhenFull) noexcept -> bool {
        pendingSprites.clear();
        // 先标记本帧全部可见精灵，再回收过期矩形，避免后面的命令引用已被覆盖的图集区域。
        for (const auto& command : layer->commands) {
            if (!usesSprite(command)) continue;
            const auto key = TimedTextSpriteKey(command, std::max(command.width * scaleX, 1.0f),
                std::max(command.height * scaleY, 1.0f), std::max(command.fontSize * scaleY, 1.0f),
                std::max(command.outlineWidth * (scaleX + scaleY) * 0.5f, 0.0f),
                command.shadowOffsetX * scaleX, command.shadowOffsetY * scaleY);
            if (const auto existing = timedTextSprites_.find(key); existing != timedTextSprites_.end())
                existing->second.lastUsed = frameClock;
        }
        std::unordered_set<std::uint64_t> pendingKeys;
        pendingKeys.reserve(std::min(layer->commands.size(),
            static_cast<std::size_t>(MaximumTimedTextSprites)));
        for (std::size_t commandIndex = 0; commandIndex < layer->commands.size(); ++commandIndex) {
            const auto& command = layer->commands[commandIndex];
            if (!usesSprite(command)) continue;
            const auto fontSize = std::max(command.fontSize * scaleY, 1.0f);
            const auto outline = std::max(command.outlineWidth * (scaleX + scaleY) * 0.5f, 0.0f);
            const auto shadowX = command.shadowOffsetX * scaleX;
            const auto shadowY = command.shadowOffsetY * scaleY;
            const auto key = TimedTextSpriteKey(command, std::max(command.width * scaleX, 1.0f),
                std::max(command.height * scaleY, 1.0f), fontSize, outline, shadowX, shadowY);
            if (const auto existing = timedTextSprites_.find(key); existing != timedTextSprites_.end()) {
                // Still wanted this frame: refresh the LRU stamp so eviction
                // never picks text that is currently on screen.
                existing->second.lastUsed = frameClock;
                continue;
            }
            if (!pendingKeys.insert(key).second) continue;
            if (danmakuLayer) {
                // Churning quota: dead strings recycle their rects instead of
                // pushing the atlas into a full clear. The loop is bounded by
                // the eviction return value; on accounting drift it stops.
                while (danmakuSpriteCount_ >= MaximumDanmakuSprites &&
                       evictLeastRecentlyUsedDanmaku(frameClock)) {}
            }
            if (timedTextSprites_.size() + pendingSprites.size() >= MaximumTimedTextSprites)
                return !stopWhenFull;
            auto* layout = getLayout(command, fontSize);
            if (layout == nullptr) continue;
            DWRITE_OVERHANG_METRICS overhang{};
            if (FAILED(layout->GetOverhangMetrics(&overhang))) continue;
            auto inkBounds = D2D1::RectF(-overhang.left, -overhang.top,
                layout->GetMaxWidth() + overhang.right, layout->GetMaxHeight() + overhang.bottom);
            if (outline > 0.0f && ((command.outlineArgb | command.shadowArgb) >> 24) != 0) {
                auto* boundsRenderer = new (std::nothrow) TimedTextEffectRenderer(
                    d2dFactory_, d2dContext_, timedTextStrokeStyle_, nullptr, nullptr,
                    outline, 0.0f, 0.0f, &inkBounds);
                if (boundsRenderer == nullptr) continue;
                const auto boundsResult = layout->Draw(nullptr, boundsRenderer, 0.0f, 0.0f);
                boundsRenderer->Release();
                if (FAILED(boundsResult)) continue;
            }
            const auto extents = DescribeTimedTextEffects(0.0f, shadowX, shadowY,
                (command.shadowArgb >> 24) != 0, usesSoftShadow(command));
            const auto left = std::floor(inkBounds.left - extents.left) - 2.0f;
            const auto top = std::floor(inkBounds.top - extents.top) - 2.0f;
            const auto right = std::ceil(inkBounds.right + extents.right) + 2.0f;
            const auto bottom = std::ceil(inkBounds.bottom + extents.bottom) + 2.0f;
            const auto measuredWidth = right - left;
            const auto measuredHeight = bottom - top;
            if (!std::isfinite(measuredWidth) || !std::isfinite(measuredHeight) ||
                measuredWidth <= 0.0f || measuredHeight <= 0.0f ||
                measuredWidth > MaximumTimedTextAtlasSize || measuredHeight > MaximumTimedTextAtlasSize) continue;
            if (measuredWidth > timedTextAtlasSize_ || measuredHeight > timedTextAtlasSize_)
                return !stopWhenFull;
            const auto width = static_cast<std::uint32_t>(measuredWidth);
            const auto height = static_cast<std::uint32_t>(measuredHeight);
            std::uint32_t atlasX = 0;
            std::uint32_t atlasY = 0;
            if (!allocateAtlasRect(width, height, atlasX, atlasY))
                return !stopWhenFull;
            TimedTextSprite sprite{static_cast<float>(atlasX),
                static_cast<float>(atlasY), left, top,
                static_cast<float>(width), static_cast<float>(height)};
            sprite.danmaku = danmakuLayer;
            sprite.lastUsed = frameClock;
            layout->AddRef();
            pendingSprites.push_back(PendingTimedTextSprite{commandIndex,
                std::shared_ptr<IDWriteTextLayout>(layout, [](IDWriteTextLayout* retained) {
                    retained->Release();
                }), key, sprite, outline, shadowX, shadowY, danmakuLayer});
        }
        return true;
    };

    // Rasterize new strings into one GPU atlas. If the bounded atlas fills, it
    // is rebuilt from the currently visible set; old off-screen content never
    // forces unbounded GPU memory growth.
    auto pendingFit = !sprites || buildPendingSprites(true);
    while (!pendingFit && timedTextAtlasSize_ < MaximumTimedTextAtlasSize) {
        const auto growResult = EnsureTimedTextAtlas(std::min(
            timedTextAtlasSize_ * 2, MaximumTimedTextAtlasSize));
        if (growResult == FFFResult::NotSupported) break;
        if (growResult != FFFResult::Success) return growResult;
        pendingFit = buildPendingSprites(true);
    }
    if (!pendingFit) {
        if (!clearAtlas()) {
            SetError("Direct2D could not reset the timed-text sprite atlas.");
            return FFFResult::DeviceFailure;
        }
        buildPendingSprites(false);
    }
    if (!pendingSprites.empty()) {
        d2dContext_->SetTarget(d2dAtlasTarget_);
        d2dContext_->BeginDraw();
        for (const auto& pending : pendingSprites) {
            const auto& sprite = pending.sprite;
            d2dContext_->PushAxisAlignedClip(D2D1::RectF(sprite.atlasX, sprite.atlasY,
                sprite.atlasX + sprite.width, sprite.atlasY + sprite.height),
                D2D1_ANTIALIAS_MODE_ALIASED);
            d2dContext_->Clear(D2D1::ColorF(0, 0));
            d2dContext_->PopAxisAlignedClip();
        }
        const auto clearEnd = d2dContext_->EndDraw();
        d2dContext_->SetTarget(nullptr);
        if (FAILED(clearEnd)) return FFFResult::DeviceFailure;
        std::vector<std::uint32_t> softShadowDepths;
        for (const auto& pending : pendingSprites) {
            const auto& command = layer->commands[pending.commandIndex];
            if (!usesSoftShadow(command) || (command.shadowArgb >> 24) == 0) continue;
            const auto depth = softShadowDepth(pending.shadowX, pending.shadowY);
            if (depth <= 0.0f) continue;
            const auto bits = std::bit_cast<std::uint32_t>(depth);
            if (std::find(softShadowDepths.begin(), softShadowDepths.end(), bits) ==
                softShadowDepths.end()) softShadowDepths.push_back(bits);
        }
        for (const auto depthBits : softShadowDepths) {
            const auto depth = std::bit_cast<float>(depthBits);
            d2dContext_->SetTarget(d2dTimedTextShadowTarget_);
            d2dContext_->BeginDraw();
            d2dContext_->Clear(D2D1::ColorF(0, 0));
            for (const auto& pending : pendingSprites) {
                const auto& command = layer->commands[pending.commandIndex];
                if (!usesSoftShadow(command) || (command.shadowArgb >> 24) == 0 ||
                    std::bit_cast<std::uint32_t>(softShadowDepth(
                        pending.shadowX, pending.shadowY)) != depthBits) continue;
                const auto& sprite = pending.sprite;
                const auto clip = D2D1::RectF(sprite.atlasX, sprite.atlasY,
                    sprite.atlasX + sprite.width, sprite.atlasY + sprite.height);
                d2dContext_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
                drawSoftShadowMask(command, pending.layout.get(),
                    D2D1::Point2F(sprite.atlasX - sprite.offsetX,
                        sprite.atlasY - sprite.offsetY), pending.outline);
                d2dContext_->PopAxisAlignedClip();
            }
            const auto maskEnd = d2dContext_->EndDraw();
            d2dContext_->SetTarget(nullptr);
            if (FAILED(maskEnd)) {
                SetError("Direct2D could not rasterize the timed-text soft-shadow mask.");
                return FFFResult::DeviceFailure;
            }
            timedTextShadowBlurEffect_->SetValue(
                D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, depth);
            d2dContext_->SetTarget(d2dAtlasTarget_);
            d2dContext_->BeginDraw();
            for (const auto& pending : pendingSprites) {
                const auto& command = layer->commands[pending.commandIndex];
                if (!usesSoftShadow(command) || (command.shadowArgb >> 24) == 0 ||
                    std::bit_cast<std::uint32_t>(softShadowDepth(
                        pending.shadowX, pending.shadowY)) != depthBits) continue;
                const auto& sprite = pending.sprite;
                const auto clip = D2D1::RectF(sprite.atlasX + 1.0f, sprite.atlasY + 1.0f,
                    sprite.atlasX + sprite.width - 1.0f, sprite.atlasY + sprite.height - 1.0f);
                d2dContext_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
                d2dContext_->DrawImage(timedTextShadowBlurEffect_,
                    D2D1::Point2F(clip.left, clip.top), clip);
                d2dContext_->PopAxisAlignedClip();
            }
            const auto blurEnd = d2dContext_->EndDraw();
            d2dContext_->SetTarget(nullptr);
            if (FAILED(blurEnd)) {
                SetError("Direct2D could not blur the timed-text soft shadow.");
                return FFFResult::DeviceFailure;
            }
        }
        d2dContext_->SetTarget(d2dAtlasTarget_);
        d2dContext_->BeginDraw();
        for (const auto& pending : pendingSprites) {
            const auto& command = layer->commands[pending.commandIndex];
            const auto& sprite = pending.sprite;
            const auto clip = D2D1::RectF(sprite.atlasX + 1.0f, sprite.atlasY + 1.0f,
                sprite.atlasX + sprite.width - 1.0f, sprite.atlasY + sprite.height - 1.0f);
            d2dContext_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
            drawLayout(command, pending.layout.get(),
                D2D1::Point2F(sprite.atlasX - sprite.offsetX,
                    sprite.atlasY - sprite.offsetY), pending.outline,
                pending.shadowX, pending.shadowY, true);
            d2dContext_->PopAxisAlignedClip();
        }
        const auto atlasEnd = d2dContext_->EndDraw();
        d2dContext_->SetTarget(nullptr);
        if (FAILED(atlasEnd)) {
            SetError("Direct2D could not rasterize the timed-text sprite atlas.");
            return FFFResult::DeviceFailure;
        }
        for (const auto& pending : pendingSprites) {
            timedTextSprites_[pending.key] = pending.sprite;
            if (pending.danmaku) ++danmakuSpriteCount_;
            ++timedTextSpriteCacheMisses_;
        }
        pendingSprites.clear();
    }

    timedTextSpriteInstances_.clear();
    if (d3d12_) {
        const auto hr = d3d12_->BeginOverlay(static_cast<UINT>(slotIndex), timedTextTextures_[slotIndex]);
        if (FAILED(hr)) return HandleD3D12Error(hr, "D3D12 text surface acquire");
    }
    const auto finishOverlay = [this, slotIndex](void*) noexcept {
        if (d3d12_) {
            const auto hr = d3d12_->EndOverlay(static_cast<UINT>(slotIndex), timedTextTextures_[slotIndex]);
            if (FAILED(hr)) HandleD3D12Error(hr, "D3D12 text surface release");
        }
    };
    std::unique_ptr<void, decltype(finishOverlay)> overlayScope(timedTextTextures_[slotIndex], finishOverlay);
    d2dContext_->SetTarget(d2dTargets_[slotIndex]);
    d2dContext_->BeginDraw();
    d2dContext_->Clear(D2D1::ColorF(0, 0));
    for (const auto& command : layer->commands) {
        const auto destination = D2D1::RectF(command.x * scaleX, command.y * scaleY,
            (command.x + command.width) * scaleX, (command.y + command.height) * scaleY);
        if (command.type == FFF3FPTimedTextCommandType::Bitmap) {
            D2D1_BITMAP_PROPERTIES properties{};
            // Bitmap subtitle frames are premultiplied sRGB.  HDR timed-text
            // targets are linear FP16, so let Direct2D perform the source
            // transfer conversion at this boundary instead of decoding the
            // same bytes again in the fullscreen shader.
            properties.pixelFormat = D2D1::PixelFormat(
                hdrLinear ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM,
                D2D1_ALPHA_MODE_PREMULTIPLIED);
            properties.dpiX = properties.dpiY = 96.0f;
            ComPtr<ID2D1Bitmap> bitmap;
            if (SUCCEEDED(d2dContext_->CreateBitmap(D2D1::SizeU(command.bitmapWidth, command.bitmapHeight),
                command.bitmap.data(), command.bitmapStride, &properties, &bitmap)))
                d2dContext_->DrawBitmap(bitmap.Get(), destination, 1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            continue;
        }
        const auto fontSize = std::max(command.fontSize * scaleY, 1.0f);
        const auto outline = std::max(command.outlineWidth * (scaleX + scaleY) * 0.5f, 0.0f);
        const auto shadowX = command.shadowOffsetX * scaleX;
        const auto shadowY = command.shadowOffsetY * scaleY;
        if (sprites && usesSprite(command)) {
            const auto spriteKey = TimedTextSpriteKey(command, std::max(command.width * scaleX, 1.0f),
                std::max(command.height * scaleY, 1.0f), fontSize, outline, shadowX, shadowY);
            const auto sprite = timedTextSprites_.find(spriteKey);
            if (sprite != timedTextSprites_.end()) {
                ++timedTextSpriteCacheHits_;
                // Visible again this frame: refresh the LRU stamp so the
                // danmaku quota cannot evict on-screen text.
                sprite->second.lastUsed = frameClock;
                const auto left = destination.left + sprite->second.offsetX;
                const auto top = destination.top + sprite->second.offsetY;
                const auto right = left + sprite->second.width;
                const auto bottom = top + sprite->second.height;
                TimedTextSpriteInstance instance{};
                instance.destination[0] = left * 2.0f / swapWidth_ - 1.0f;
                instance.destination[1] = 1.0f - top * 2.0f / swapHeight_;
                instance.destination[2] = right * 2.0f / swapWidth_ - 1.0f;
                instance.destination[3] = 1.0f - bottom * 2.0f / swapHeight_;
                // 保持一比一映射；着色器将线性采样限制在本精灵的纹素中心内。
                instance.uv[0] = sprite->second.atlasX / timedTextAtlasSize_;
                instance.uv[1] = sprite->second.atlasY / timedTextAtlasSize_;
                instance.uv[2] = (sprite->second.atlasX + sprite->second.width) / timedTextAtlasSize_;
                instance.uv[3] = (sprite->second.atlasY + sprite->second.height) / timedTextAtlasSize_;
                timedTextSpriteInstances_.push_back(instance);
                continue;
            }
        }
        auto* layout = getLayout(command, fontSize);
        drawLayout(command, layout, D2D1::Point2F(destination.left, destination.top),
            outline, shadowX, shadowY);
    }
    const auto end = d2dContext_->EndDraw();
    d2dContext_->SetTarget(nullptr);
    if (FAILED(end)) {
        if (end == D2DERR_RECREATE_TARGET)
            RequestDeviceRecovery(end, "Direct2D timed-text rendering");
        SetError("Direct2D could not render the timed-text layer.");
        return FFFResult::DeviceFailure;
    }
    if (!timedTextSpriteInstances_.empty()) {
        const auto capacityResult = EnsureTimedTextInstanceCapacity(
            timedTextSpriteInstances_.size());
        if (capacityResult != FFFResult::Success) return capacityResult;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(TimedTextContext()->Map(timedTextSpriteInstanceBuffer_, 0,
            D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            SetError("Could not update the timed-text sprite instances.");
            return FFFResult::DeviceFailure;
        }
        std::memcpy(mapped.pData, timedTextSpriteInstances_.data(),
            timedTextSpriteInstances_.size() * sizeof(TimedTextSpriteInstance));
        TimedTextContext()->Unmap(timedTextSpriteInstanceBuffer_, 0);
        constexpr float blendFactor[] = {0, 0, 0, 0};
        D3D11_VIEWPORT viewport{0, 0, static_cast<float>(swapWidth_),
            static_cast<float>(swapHeight_), 0, 1};
        TimedTextContext()->OMSetRenderTargets(1, &timedTextTargets_[slotIndex], nullptr);
        TimedTextContext()->OMSetBlendState(timedTextBlend_, blendFactor, UINT_MAX);
        TimedTextContext()->RSSetViewports(1, &viewport);
        TimedTextContext()->IASetInputLayout(nullptr);
        TimedTextContext()->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        TimedTextContext()->VSSetShader(timedTextSpriteVertexShader_, nullptr, 0);
        TimedTextContext()->VSSetShaderResources(1, 1, &timedTextSpriteInstanceView_);
        TimedTextContext()->PSSetShader(timedTextSpritePixelShader_, nullptr, 0);
        TimedTextContext()->PSSetShaderResources(0, 1, &timedTextAtlasView_);
        auto* sampler = d3d12_ ? timedTextAtlasSampler_ : sampler_;
        TimedTextContext()->PSSetSamplers(0, 1, &sampler);
        TimedTextContext()->DrawInstanced(6, static_cast<UINT>(timedTextSpriteInstances_.size()), 0, 0);
        ID3D11ShaderResourceView* nullView = nullptr;
        TimedTextContext()->VSSetShaderResources(1, 1, &nullView);
        TimedTextContext()->PSSetShaderResources(0, 1, &nullView);
        TimedTextContext()->OMSetRenderTargets(0, nullptr, nullptr);
        TimedTextContext()->OMSetBlendState(nullptr, blendFactor, UINT_MAX);
    }
    {
        std::lock_guard lock(timedTextMutex_);
        timedTextRenderedSequences_[slotIndex] = layer->sequence;
        timedTextRenderedCommandCounts_[slotIndex] = static_cast<std::uint32_t>(layer->commands.size());
        timedTextVisiblePixelCacheValid_[slotIndex].store(false, std::memory_order_release);
        timedTextRenderedHdrHighlights_[slotIndex] = std::all_of(layer->commands.begin(),
            layer->commands.end(), [](const TimedTextRenderCommand& command) noexcept {
                return command.type == FFF3FPTimedTextCommandType::Bitmap &&
                    (static_cast<std::uint32_t>(command.flags) &
                     static_cast<std::uint32_t>(FFF3FPTimedTextFlags::HdrHighlightBitmap)) != 0;
            });
    }
    return FFFResult::Success;
}

void PlayerVideoRenderer::CompositeTimedText(ID3D11RenderTargetView* target,
    const TimedTextLayerSlot slot) noexcept {
    const auto slotIndex = static_cast<std::size_t>(slot);
    if (slotIndex >= ARRAYSIZE(timedTextViews_) || timedTextViews_[slotIndex] == nullptr ||
        timedTextRenderedCommandCounts_[slotIndex] == 0) return;
    ID3D11ShaderResourceView* views[] = {timedTextViews_[slotIndex], nullptr, nullptr};
    constexpr float blendFactor[] = {0, 0, 0, 0};
    D3D11_VIEWPORT viewport{0, 0, static_cast<float>(swapWidth_),
        static_cast<float>(swapHeight_), 0, 1};
    if (slot == TimedTextLayerSlot::Disc) {
        const auto aspect = discAspect_.load();
        const auto rect = CalculateVideoDestination(aspect > 0 ? static_cast<unsigned>(aspect * 10000) : sourceWidth_,
            aspect > 0 ? 10000u : sourceHeight_, swapWidth_, swapHeight_);
        viewport.TopLeftX = static_cast<float>(rect.x); viewport.TopLeftY = static_cast<float>(rect.y);
        viewport.Width = static_cast<float>(rect.width); viewport.Height = static_cast<float>(rect.height);
    }
    // Restore the complete fullscreen pipeline after instanced danmaku drawing.
    context_->OMSetRenderTargets(1, &target, nullptr);
    context_->OMSetBlendState(timedTextBlend_, blendFactor, UINT_MAX);
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_, nullptr, 0);
    context_->PSSetShader(timedTextPixelShader_, nullptr, 0);
    auto overlaySettings = cachedVideoSettings_;
    overlaySettings.colorMode = ShaderColorMode();
    overlaySettings.reserved = (timedTextRenderedHdrHighlights_[slotIndex] ? 1u : 0u) |
        (!sdrReadback_ && actualMode_ == FFF3FPColorMode::MapToHdr ? 2u : 0u);
    context_->UpdateSubresource(constants_, 0, nullptr, &overlaySettings, 0, 0);
    context_->PSSetConstantBuffers(0, 1, &constants_);
    context_->PSSetShaderResources(0, ARRAYSIZE(views), views);
    context_->PSSetSamplers(0, 1, &sampler_);
    auto measurePipeline = false;
    if (timedTextPipelineQueries_[slotIndex] != nullptr) {
        if (!timedTextPipelineQueryInFlight_[slotIndex]) {
            measurePipeline = true;
        } else {
            D3D11_QUERY_DATA_PIPELINE_STATISTICS statistics{};
            if (context_->GetData(timedTextPipelineQueries_[slotIndex], &statistics,
                    sizeof(statistics), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
                timedTextCompositePixelInvocations_[slotIndex] += statistics.PSInvocations;
                timedTextPipelineQueryInFlight_[slotIndex] = false;
                measurePipeline = true;
            }
        }
        if (measurePipeline) context_->Begin(timedTextPipelineQueries_[slotIndex]);
    }
    context_->Draw(3, 0);
    if (measurePipeline) {
        context_->End(timedTextPipelineQueries_[slotIndex]);
        timedTextPipelineQueryInFlight_[slotIndex] = true;
    }
    ID3D11ShaderResourceView* nullViews[] = {nullptr, nullptr, nullptr};
    context_->PSSetShaderResources(0, ARRAYSIZE(nullViews), nullViews);
    context_->OMSetBlendState(nullptr, blendFactor, UINT_MAX);
}

void PlayerVideoRenderer::ReleaseTimedTextSlotResources(
    const TimedTextLayerSlot slot) noexcept {
    const auto index = static_cast<std::size_t>(slot);
    if (index >= ARRAYSIZE(timedTextTextures_)) return;
    if (d2dContext_ != nullptr) d2dContext_->SetTarget(nullptr);
    ReleaseCom(d2dTargets_[index]);
    if (d3d12_) d3d12_->ReleaseOverlay(static_cast<UINT>(index), timedTextTextures_[index]);
    ReleaseCom(timedTextPipelineQueries_[index]);
    ReleaseCom(timedTextViews_[index]);
    ReleaseCom(timedTextTargets_[index]);
    ReleaseCom(timedTextTextures_[index]);
    timedTextVisiblePixelCacheValid_[index].store(false, std::memory_order_release);
    timedTextWidths_[index] = timedTextHeights_[index] = 0;
    timedTextRenderedHdrHighlights_[index] = false;
    timedTextPipelineQueryInFlight_[index] = false;
}

void PlayerVideoRenderer::ReleaseTimedTextResources(const bool resetRenderedState) noexcept {
    if (d2dContext_ != nullptr) d2dContext_->SetTarget(nullptr);
    for (auto& [key, layout] : timedTextLayouts_) if (layout != nullptr) layout->Release();
    timedTextLayouts_.clear();
    timedTextLayoutOrder_.clear();
    timedTextPendingSprites_.clear();
    for (auto& [color, brush] : timedTextBrushes_) if (brush != nullptr) brush->Release();
    timedTextBrushes_.clear();
    timedTextSprites_.clear();
    timedTextAtlasFreeRects_.clear();
    danmakuSpriteCount_ = 0;
    danmakuSpriteEvictions_ = 0;
    timedTextSpriteInstances_.clear();
    timedTextAtlasX_ = timedTextAtlasY_ = timedTextAtlasRowHeight_ = 0;
    timedTextAtlasSize_ = 0;
    timedTextSpriteInstanceCapacity_ = 0;
    timedTextSpriteCacheHits_ = timedTextSpriteCacheMisses_ = 0;
    ReleaseCom(timedTextRenderingParams_);
    ReleaseCom(timedTextStrokeStyle_);
    if (timedTextShadowBlurEffect_ != nullptr) {
        timedTextShadowBlurEffect_->SetInput(0, nullptr);
        timedTextShadowBlurEffect_->Release(); timedTextShadowBlurEffect_ = nullptr;
    }
    ReleaseCom(d2dTimedTextShadowTarget_);
    ReleaseCom(d2dAtlasTarget_);
    for (std::size_t index = 0; index < ARRAYSIZE(timedTextTextures_); ++index)
        ReleaseTimedTextSlotResources(static_cast<TimedTextLayerSlot>(index));
    if (d2dCoverBackdropSource_ == nullptr && d2dCoverBackdropTarget_ == nullptr &&
        coverBackdropBlurEffect_ == nullptr) {
        ReleaseCom(d2dContext_);
        ReleaseCom(d2dDevice_);
    }
    ReleaseCom(timedTextSpriteInstanceView_);
    ReleaseCom(timedTextSpriteInstanceBuffer_);
    ReleaseCom(timedTextSpritePixelShader_);
    ReleaseCom(timedTextSpriteVertexShader_);
    ReleaseCom(timedTextAtlasSampler_);
    ReleaseCom(timedTextAtlasView_);
    ReleaseCom(timedTextAtlasTexture_);
    timedTextAtlasHdr_ = false;
    timedTextResourcesHdr_ = false;
    ReleaseCom(timedTextBlend_);
    {
        std::lock_guard lock(timedTextMutex_);
        for (std::size_t index = 0; index < ARRAYSIZE(timedTextLayers_); ++index) {
            timedTextWidths_[index] = timedTextHeights_[index] = 0;
            if (resetRenderedState) {
                timedTextRenderedSequences_[index] = 0;
                timedTextRenderedCommandCounts_[index] = 0;
                timedTextRenderedHdrHighlights_[index] = false;
            }
            timedTextPipelineQueryInFlight_[index] = false;
            timedTextCompositePixelInvocations_[index] = 0;
        }
    }
}

void PlayerVideoRenderer::InvalidateHdrMetadataCache() noexcept {
    lastHdrMetadata_ = {};
    hdrMetadataValid_ = false;
}

void PlayerVideoRenderer::SetHdrMetadata() noexcept {
    if (swapChain_ == nullptr || !swapHdr_) return;
    DXGI_HDR_METADATA_HDR10 metadata{};
    if (videoTrueHdrActive_.load(std::memory_order_acquire)) {
        // A TrueHDR frame carries PQ/BT.2020 samples by the extension's output
        // contract even though the stream classifier still sees the original
        // SDR picture. Signal the HDR10 block the pixels actually carry, so
        // DWM maps the extended highlights into the display's range instead of
        // treating them as an un-signalled SDR window's linear values.
        hdrProcessor_.BuildTrueHdrMetadata(metadata);
    } else {
        // An SDR source presented on the scRGB chain has no mastering display and no
        // content light level. The fallback HDR10 block would still declare Rec.2020
        // primaries and a 100-nit peak the source never claimed, which is exactly the
        // kind of hint that makes a display tone map the picture. Declare "none" and
        // let DWM apply its default mapping to the linear values we hand over.
        if (hdrProcessor_.State().format == FFF3FPHdrFormat::Sdr && !hdr10Output_) {
            swapChain_->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
            hdrMetaDataCalls_.fetch_add(1, std::memory_order_relaxed);
            signaledMaxMastering_.store(0, std::memory_order_relaxed);
            signaledMinMastering_.store(0, std::memory_order_relaxed);
            signaledMaxCll_.store(0, std::memory_order_relaxed);
            signaledMaxFall_.store(0, std::memory_order_relaxed);
            lastHdrMetadata_ = {};
            hdrMetadataValid_ = false;
            return;
        }
        hdrProcessor_.BuildDxgiHdr10Metadata(metadata);
    }
    // With ST 2094 metadata present these fields now change per scene, and DWM
    // does not take kindly to a new block on every frame: pushing one per frame
    // makes the display's tone mapping visibly hunt. Only submit when a field
    // moved by more than a perceptual threshold.
    if (hdrMetadataValid_ && !HdrMetadataChanged(lastHdrMetadata_, metadata)) {
        hdrMetaDataSuppressed_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    lastHdrMetadata_ = metadata;
    hdrMetadataValid_ = true;
    swapChain_->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(metadata), &metadata);
    hdrMetaDataCalls_.fetch_add(1, std::memory_order_relaxed);
    signaledMaxMastering_.store(metadata.MaxMasteringLuminance, std::memory_order_relaxed);
    signaledMinMastering_.store(metadata.MinMasteringLuminance, std::memory_order_relaxed);
    signaledMaxCll_.store(metadata.MaxContentLightLevel, std::memory_order_relaxed);
    signaledMaxFall_.store(metadata.MaxFrameAverageLightLevel, std::memory_order_relaxed);
}

// Build the b2 constant buffer and the curve LUT for this frame.
//
// Returns false whenever the dynamic path must not be taken, which includes:
// no metadata, a window with no usable curve, or missing GPU resources. Every
// one of those cases leaves the shader's DynamicEnabled at 0, i.e. the original
// mapping, so the failure mode is "as before" rather than "wrong picture".
bool PlayerVideoRenderer::BuildDynamicToneSettings(const HdrDynamicMetadata& metadata,
    DynamicShaderSettings& settings, std::array<float, kDynamicCurveLutWidth *
        kDynamicCurveLutRows>& curves, std::uint32_t pictureWidth,
    std::uint32_t pictureHeight, float displayPeakNits, bool hdrOutput,
    std::uint32_t* toneFeatureFlags) noexcept {
    settings = DynamicShaderSettings{};
    if (toneFeatureFlags != nullptr) *toneFeatureFlags = 0;
    if (!d3d12_ && (!dynamicCurveBuilt_ || dynamicConstants_ == nullptr || !dynamicCurveView_)) {
        return false;
    }

    // HDR Vivid (CUVA/T-UWA 005.1-2024) path: bake the display-adaptation
    // curve into row 0 and the saturation gain table into row 3.  The shader
    // mode selector is 2.0 in dynamicLocalInfo.w.
    if (metadata.kind == HdrMetadataKind::HdrVivid) {
        if (IsBlockingDegrade(metadata.degrade)) return false;
        HdrVividCurve vivid{};
        const float displayD = displayPeakNits > 0.0f
            ? std::clamp(displayPeakNits, 1.0f, 10000.0f) : 1000.0f;
        if (!HdrVivid::Build(metadata.vivid, metadata.masteringDisplayMaxNits,
                displayD, hdrOutput, vivid) || !vivid.present) {
            return false;
        }
        static_assert(kHdrVividCurveLutSize == kDynamicCurveLutWidth,
            "Vivid LUT width must match CurveLut width");
        curves.fill(0.0f);
        for (std::uint32_t sample = 0; sample < kDynamicCurveLutWidth; ++sample) {
            curves[sample] = vivid.curveLut[sample];
            curves[3u * kDynamicCurveLutWidth + sample] = vivid.saturationLut[sample];
        }
        settings.enabled = 1;
        settings.windowCount = 1;
        settings.flags = vivid.saturationEnabled ? 1u : 0u;
        settings.sourcePeak = std::clamp(
            metadata.windows[0].valid ? metadata.windows[0].signalPeakNits : displayD,
            1.0f, 10000.0f);
        settings.targetPeak = displayD;
        settings.windowTargetPeak[0] = displayD;
        settings.windowTargetPeak[1] = displayD;
        settings.windowTargetPeak[2] = displayD;
        settings.windowTargetPeak[3] = displayD;
        settings.windowInputScale[3] = displayD;
        settings.dynamicLocalInfo[0] = metadata.pictureWidth > 0
            ? static_cast<float>(metadata.pictureWidth) : static_cast<float>(pictureWidth);
        settings.dynamicLocalInfo[1] = metadata.pictureHeight > 0
            ? static_cast<float>(metadata.pictureHeight) : static_cast<float>(pictureHeight);
        settings.dynamicLocalInfo[2] = 0.0f;
        settings.dynamicLocalInfo[3] = 2.0f;  // HDR Vivid mode selector

        std::uint32_t featureFlags = FFF3FP_DYNAMIC_TONE_CURVE_APPLIED;
        if (vivid.saturationEnabled) featureFlags |= FFF3FP_DYNAMIC_TONE_SATURATION;
        if (hdrOutput) featureFlags |= FFF3FP_DYNAMIC_TONE_HDR_OUTPUT;
        if (toneFeatureFlags != nullptr) *toneFeatureFlags = featureFlags;
        return true;
    }

    // ST 2094-50 Application #5 path: bake alternate gain curves into LUT rows
    // 6..9 and parameters into row 10. ComputeHeadroomBlend precomputes the 6.2.5
    // headroom blend weights for this display peak so the shader only sums them.
    if (metadata.kind == HdrMetadataKind::Smpte2094App5) {
        static_assert(kApp5CurveLutSize == kDynamicCurveLutWidth,
            "App5 LUT width must match CurveLut width");
        const auto& app5 = metadata.app5;
        if (!app5.present) return false;
        const float displayD = displayPeakNits > 0.0f
            ? std::clamp(displayPeakNits, 1.0f, 10000.0f) : 1000.0f;
        float targetWhiteNits = kApp5DefaultReferenceWhiteNits;
        float targetPeakNits = displayD;
        float weights[kApp5MaxAlternates] = {};
        HdrApp5::ComputeHeadroomBlend(app5, displayD, targetWhiteNits, targetPeakNits, weights);

        curves.fill(0.0f);
        for (std::uint32_t a = 0; a < kApp5MaxAlternates; ++a) {
            for (std::uint32_t s = 0; s < kDynamicCurveLutWidth; ++s) {
                curves[(6u + a) * kDynamicCurveLutWidth + s] =
                    app5.alternates[a].gainCurve[s];
            }
        }
        float* p = &curves[10u * kDynamicCurveLutWidth];
        for (int i = 0; i < 9; ++i) {
            p[i] = app5.bt2020ToGain[i];
            p[9 + i] = app5.gainToBt2020[i];
        }
        p[18] = app5.referenceWhiteNits;
        p[19] = targetWhiteNits;
        p[20] = targetPeakNits;
        p[21] = static_cast<float>(app5.numAlternates);
        for (std::uint32_t a = 0; a < kApp5MaxAlternates; ++a) {
            p[22 + a] = weights[a];
            for (int j = 0; j < 6; ++j)
                p[26 + a * 6 + j] = app5.alternates[a].k[j];
        }
        p[50] = app5.hasAdaptiveToneMap ? 1.0f : 0.0f;

        settings.enabled = 1;
        settings.windowCount = 1;
        settings.flags = 0;
        settings.sourcePeak = std::clamp(app5.referenceWhiteNits *
            std::exp2(app5.baselineHeadroom), 1.0f, 10000.0f);
        settings.targetPeak = targetPeakNits;
        settings.windowTargetPeak[0] = targetPeakNits;
        settings.windowTargetPeak[1] = targetPeakNits;
        settings.windowTargetPeak[2] = targetPeakNits;
        settings.windowTargetPeak[3] = displayD;
        settings.windowInputScale[3] = targetPeakNits;
        settings.dynamicLocalInfo[0] = metadata.pictureWidth > 0
            ? static_cast<float>(metadata.pictureWidth) : static_cast<float>(pictureWidth);
        settings.dynamicLocalInfo[1] = metadata.pictureHeight > 0
            ? static_cast<float>(metadata.pictureHeight) : static_cast<float>(pictureHeight);
        settings.dynamicLocalInfo[2] = 0.0f;
        settings.dynamicLocalInfo[3] = 1.0f;  // App5 mode selector

        std::uint32_t featureFlags = FFF3FP_DYNAMIC_TONE_CURVE_APPLIED |
            FFF3FP_DYNAMIC_TONE_2094_50;
        if (hdrOutput) featureFlags |= FFF3FP_DYNAMIC_TONE_HDR_OUTPUT;
        if (toneFeatureFlags != nullptr) *toneFeatureFlags = featureFlags;
        return true;
    }

    if (metadata.windowCount == 0 ||
        metadata.kind != HdrMetadataKind::Hdr10Plus) {
        return false;
    }
    // A stream whose metadata was rejected carries no usable curve; stay on the
    // static path rather than applying a degenerate mapping.
    if (IsBlockingDegrade(metadata.degrade)) return false;

    // Nominal targeted display peak T (stage-2 source range). When the payload
    // names no targeted display, fall back to window 0's signal peak.
    const float nominalT = metadata.hasTargetedDisplay && metadata.targetedDisplayNits > 0.0f
        ? std::clamp(metadata.targetedDisplayNits, 1.0f, 10000.0f)
        : std::clamp(metadata.windows[0].signalPeakNits, 1.0f, 10000.0f);
    const float presentationD = displayPeakNits > 0.0f
        ? std::clamp(displayPeakNits, 1.0f, 10000.0f) : nominalT;

    std::uint32_t built = 0;
    std::uint32_t featureFlags = FFF3FP_DYNAMIC_TONE_CURVE_APPLIED;
    std::uint32_t shaderSatFlags = 0;
    for (std::uint32_t index = 0; index < metadata.windowCount &&
        index < kHdrMaxProcessingWindows; ++index) {
        const auto& window = metadata.windows[index];
        HdrToneCurve curve{};
        if (!HdrToneCurveBuild::BuildFromWindow(window, curve, &metadata, nominalT))
            break;
        for (std::uint32_t sample = 0; sample < kDynamicCurveLutWidth; ++sample) {
            curves[index * kDynamicCurveLutWidth + sample] = curve.lut[sample];
            curves[(index + kHdrMaxProcessingWindows) * kDynamicCurveLutWidth + sample] =
                curve.saturationGain[sample];
        }
        settings.windowInputScale[index] = 1.0f / curve.inputNormalization;
        settings.windowTargetPeak[index] = curve.targetCurvePeakNits;
        if (curve.saturationMapping) {
            shaderSatFlags |= (1u << index);
            featureFlags |= FFF3FP_DYNAMIC_TONE_SATURATION;
        }
        ++built;
    }
    // Require every declared window to have produced a curve: applying a curve
    // to only part of the frame would make the mapped region visibly different
    // from the rest, which is worse than the static mapping.
    if (built == 0 || built != metadata.windowCount) return false;

    settings.enabled = 1;
    settings.windowCount = built;
    settings.flags = shaderSatFlags;
    settings.sourcePeak = std::clamp(metadata.windows[0].signalPeakNits, 1.0f, 10000.0f);
    settings.targetPeak = nominalT;
    settings.windowInputScale[3] = nominalT;
    settings.windowTargetPeak[3] = presentationD;
    if (built > 1) featureFlags |= FFF3FP_DYNAMIC_TONE_LOCAL_WINDOWS;
    if (metadata.targetedActualPeak.present)
        featureFlags |= FFF3FP_DYNAMIC_TONE_TARGETED_ACTUAL_PEAK;
    if (metadata.masteringActualPeak.present)
        featureFlags |= FFF3FP_DYNAMIC_TONE_MASTERING_ACTUAL_PEAK;
    if (hdrOutput) featureFlags |= FFF3FP_DYNAMIC_TONE_HDR_OUTPUT;

    settings.windowBlend = built > 1 ? kDynamicWindowBlend : 0.0f;
    const auto write = [](float (&minimum)[2], float (&maximum)[2],
        const HdrProcessingWindow& window) noexcept {
        minimum[0] = window.upperLeftX; minimum[1] = window.upperLeftY;
        maximum[0] = window.lowerRightX; maximum[1] = window.lowerRightY;
    };
    write(settings.windowMin0, settings.windowMax0, metadata.windows[0]);
    settings.windowMin0[0] = settings.windowMin0[1] = 0.0f;
    settings.windowMax0[0] = settings.windowMax0[1] = 1.0f;
    if (built > 1) {
        write(settings.windowMin1, settings.windowMax1, metadata.windows[1]);
    } else {
        settings.windowMin1[0] = settings.windowMin1[1] = 2.0f;
        settings.windowMax1[0] = settings.windowMax1[1] = 3.0f;
    }
    if (built > 2) {
        write(settings.windowMin2, settings.windowMax2, metadata.windows[2]);
    } else {
        settings.windowMin2[0] = settings.windowMin2[1] = 2.0f;
        settings.windowMax2[0] = settings.windowMax2[1] = 3.0f;
    }

    // Picture geometry + elliptical pixel selectors for local windows 1 and 2.
    const std::uint32_t metaW = metadata.pictureWidth > 1 ? metadata.pictureWidth : pictureWidth;
    const std::uint32_t metaH = metadata.pictureHeight > 1 ? metadata.pictureHeight : pictureHeight;
    settings.dynamicLocalInfo[0] = metaW > 1 ? static_cast<float>(metaW) : 1920.0f;
    settings.dynamicLocalInfo[1] = metaH > 1 ? static_cast<float>(metaH) : 1080.0f;
    settings.dynamicLocalInfo[2] = built > 1 ? static_cast<float>(metadata.windows[1].overlapProcessOption) : 0.0f;
    settings.dynamicLocalInfo[3] = 0.0f;
    constexpr float kPi = 3.14159265358979323846f;
    auto writeEllipse = [&](float (&posRot)[4], float (&axes)[4],
        const std::uint32_t index) noexcept {
        if (index >= built) return;
        const auto& w = metadata.windows[index];
        if (!w.hasEllipseSelector || w.ellipseSemiMajorExternal <= 0.0f ||
            w.ellipseSemiMinorExternal <= 0.0f)
            return;  // enabledFlag stays 0 -> smooth rectangle weight
        const float rad = w.ellipseRotationDegrees * kPi / 180.0f;
        posRot[0] = w.ellipseCenterX; posRot[1] = w.ellipseCenterY;
        posRot[2] = std::cos(rad); posRot[3] = std::sin(rad);
        axes[0] = w.ellipseSemiMajorInternal;
        axes[1] = w.ellipseSemiMajorExternal;
        axes[2] = w.ellipseSemiMinorExternal;
        axes[3] = 1.0f;
        featureFlags |= FFF3FP_DYNAMIC_TONE_ELLIPSE;
    };
    writeEllipse(settings.ellipse1PosRot, settings.ellipse1Axes, 1);
    writeEllipse(settings.ellipse2PosRot, settings.ellipse2Axes, 2);
    if (toneFeatureFlags != nullptr) *toneFeatureFlags = featureFlags;
    return true;
}

// Kind-3 (caller-supplied colour transform) state for this frame. The payload is
// fetched from the HDR processor, which owns the table; the renderer only
// uploads it. Runs after BuildDynamicToneSettings so the ST 2094 rows of b2 are
// already settled and the transform rows are additive.
//
// The 3-D LUT is uploaded only when the installed table changed: 421 KB per
// frame is avoidable, and a static table -- the common case -- then costs one
// upload per install instead of one per frame.
bool PlayerVideoRenderer::BuildColorTransformSettings(const HdrFrameState& hdrState,
    DynamicShaderSettings& settings,
    std::shared_ptr<const FFF3FPColorTransformPayload>* nativeLut) noexcept {
    cachedTransformEnabled_ = false;
    if (!hdrState.dynamic.externalTransform) return false;
    std::shared_ptr<const FFF3FPColorTransformPayload> payload;
    if (!hdrProcessor_.ActiveColorTransform(payload) || payload == nullptr) return false;
    // The processor validated the shape when the table was installed; the extra
    // checks here are the ones the GPU path depends on.
    if ((!nativeLut && (!transformLutBuilt_ || !transformLutTexture_ || !transformLutView_)) ||
        payload->lutResolution != kColorTransformLutResolution ||
        (payload->version != 1u && payload->version != 2u) ||
        payload->lutDomain > (payload->version == 1u ? 1u : 2u))
        return false;
    if (uploadedTransform_ != payload) {
        // Build the RGBA32 expansion unconditionally: D3D12's refresh path and
        // draw path both upload transformLutRgba_, and R32G32B32_FLOAT is not
        // reliably sampleable as a 3-D SRV across hardware (the D3D11 fix
        // already switched to RGBA32; D3D12 was still emptying the buffer).
        constexpr std::uint32_t texels = kColorTransformLutResolution;
        transformLutRgba_.resize(static_cast<std::size_t>(texels) * texels * texels * 4u);
        for (std::size_t i = 0; i < static_cast<std::size_t>(texels) * texels * texels; ++i) {
            transformLutRgba_[i * 4 + 0] = payload->curveLut[i * 3 + 0];
            transformLutRgba_[i * 4 + 1] = payload->curveLut[i * 3 + 1];
            transformLutRgba_[i * 4 + 2] = payload->curveLut[i * 3 + 2];
            transformLutRgba_[i * 4 + 3] = 1.0f;
        }
        if (nativeLut) {
            *nativeLut = payload;
        } else {
            constexpr std::uint32_t rowPitch = texels * 4 * static_cast<std::uint32_t>(sizeof(float));
            constexpr std::uint32_t depthPitch = rowPitch * texels;
            context_->UpdateSubresource(transformLutTexture_, 0, nullptr, transformLutRgba_.data(),
                rowPitch, depthPitch);
            uploadedTransform_ = payload;
        }
    }
    settings.transformEnabled = 1;
    settings.transformDomain = payload->lutDomain;
    settings.transformLutBound = 1;
    // Domain-0 tables end in coded BT.709 relative to the classic 100-nit SDR
    // bake target (the producer's default; the P5 tail is an SDR conversion,
    // not a display-peak HDR render). The shader has to multiply the decoded
    // value by that same target; with the field left at zero every domain-0
    // pixel became 0 nits -- the P5 black screen.
    if (payload->lutDomain == 0u || payload->lutDomain == 2u)
        settings.targetPeak = 100.0f;
    // All-zero matrix means identity (header contract). Normalised here so the
    // shader can apply the matrix unconditionally.
    bool any = false;
    for (const float value : payload->outputMatrix) any = any || value != 0.0f;
    if (any) {
        for (std::uint32_t row = 0; row < 3; ++row)
            for (std::uint32_t col = 0; col < 3; ++col)
                settings.outputMatrixRows[row][col] =
                    payload->outputMatrix[row * 3 + col];
    } else {
        settings.outputMatrixRows[0][0] = 1.0f;
        settings.outputMatrixRows[1][1] = 1.0f;
        settings.outputMatrixRows[2][2] = 1.0f;
    }
    cachedTransformEnabled_ = true;
    return true;
}

// Optional auxiliary video layer. Two ways in, one composition:
//  - a software layer arrives as three CPU 4:2:0 10-bit planes, uploaded as raw code
//    values (R16_UINT) so the integer composition neither re-quantises nor normalises
//    twice (an R16_UNORM upload cannot carry every 10-bit code exactly through a
//    float32 round trip);
//  - a hardware layer is copied GPU-to-GPU into elSurface_ and sampled through two
//    plane views, which is what removes the readback + repack + upload round trip.
//    That path needs the packed shader variant, since P010 keeps U and V interleaved.
FFFResult PlayerVideoRenderer::PrepareElComposition(const AVFrame* frame,
    const FFF3FPAuxiliaryComposition& composition,
    ElCompositionSettings& settings) noexcept {
    settings = ElCompositionSettings{};
    cachedElPacked_ = false;
    if (frame == nullptr || context_ == nullptr || device_ == nullptr)
        return FFFResult::InvalidState;
    if (composition.enabled == 0) return FFFResult::InvalidArgument;
    for (int c = 0; c < 3; ++c) {
        if (composition.nlqValid[c] > 1 ||
            !std::isfinite(composition.nlqSlope[c]) ||
            !std::isfinite(composition.nlqThreshold[c]) ||
            !std::isfinite(composition.nlqInMax[c]) ||
            composition.nlqSlope[c] < 0.0f ||
            composition.nlqThreshold[c] < 0.0f ||
            composition.nlqInMax[c] < 0.0f)
            return FFFResult::InvalidArgument;
        settings.nlqValid[c] = composition.nlqValid[c];
        settings.nlqOffset[c] = composition.nlqOffset[c];
        settings.nlqSlope[c] = composition.nlqSlope[c];
        settings.nlqThreshold[c] = composition.nlqThreshold[c];
        settings.nlqInMax[c] = composition.nlqInMax[c];
    }
    for (float value : composition.yccToRgb) {
        if (!std::isfinite(value)) return FFFResult::InvalidArgument;
    }
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col)
            settings.yccToRgbRows[row][col] = composition.yccToRgb[row * 3 + col];
    settings.enabled = 1;
    if (frame->format == AV_PIX_FMT_D3D11) {
        if (!CanComposeAuxiliaryFromSurfaceLocked(frame)) return FFFResult::NotSupported;
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        const auto slice = static_cast<UINT>(reinterpret_cast<std::uintptr_t>(frame->data[1]));
        const auto width = static_cast<std::uint32_t>(frame->width);
        const auto height = static_cast<std::uint32_t>(frame->height);
        if (elSurface_.texture == nullptr || elSurface_.width != width ||
            elSurface_.height != height) {
            ReleaseCom(elSurface_.views[0]);
            ReleaseCom(elSurface_.views[1]);
            ReleaseCom(elSurface_.texture);
            D3D11_TEXTURE2D_DESC description{};
            description.Width = width;
            description.Height = height;
            description.MipLevels = description.ArraySize = 1;
            description.Format = DXGI_FORMAT_P010;
            description.SampleDesc.Count = 1;
            description.Usage = D3D11_USAGE_DEFAULT;
            description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device_->CreateTexture2D(&description, nullptr, &elSurface_.texture)))
                return FFFResult::DeviceFailure;
            if (!CreateYuvPlaneViews(elSurface_.texture, DXGI_FORMAT_P010, elSurface_.views)) {
                ReleaseCom(elSurface_.texture);
                return FFFResult::DeviceFailure;
            }
            elSurface_.width = width;
            elSurface_.height = height;
        }
        // The decoder's array slices are transient: copy the selected one rather than
        // sampling it, exactly as the base layer does. GPU-to-GPU, no PCIe traffic.
        //
        // The source box is explicit on purpose. A null box means "the whole
        // subresource", and a decoder surface is usually allocated on a macroblock
        // grid -- 1080 lines live in a 1088-line texture -- while this destination
        // is exactly the picture. Asking for the whole surface would then describe a
        // copy that does not fit its destination and leave the runtime to clamp it.
        const D3D11_BOX region{0, 0, 0, static_cast<UINT>(width), static_cast<UINT>(height), 1};
        context_->CopySubresourceRegion(elSurface_.texture, 0, 0, 0, 0, texture, slice, &region);
        cachedElPacked_ = true;
        return FFFResult::Success;
    }
    if (frame->format != AV_PIX_FMT_YUV420P10LE || frame->width <= 0 || frame->height <= 0)
        return FFFResult::NotSupported;
    const auto planeWidth = [frame](const int plane) noexcept {
        return plane == 0 ? frame->width : (frame->width + 1) / 2;
    };
    const auto planeHeight = [frame](const int plane) noexcept {
        return plane == 0 ? frame->height : (frame->height + 1) / 2;
    };
    for (int plane = 0; plane < 3; ++plane) {
        const auto width = static_cast<std::uint32_t>(planeWidth(plane));
        const auto height = static_cast<std::uint32_t>(planeHeight(plane));
        if (frame->data[plane] == nullptr || frame->linesize[plane] < 0 ||
            static_cast<std::uint32_t>(frame->linesize[plane]) < width * 2u)
            return FFFResult::NotSupported;
        auto& target = elPlanes_[plane];
        if (target.texture == nullptr || target.width != width || target.height != height) {
            ReleaseCom(target.view);
            ReleaseCom(target.texture);
            D3D11_TEXTURE2D_DESC description{};
            description.Width = width;
            description.Height = height;
            description.MipLevels = description.ArraySize = 1;
            description.Format = DXGI_FORMAT_R16_UINT;
            description.SampleDesc.Count = 1;
            description.Usage = D3D11_USAGE_DYNAMIC;
            description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            description.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateTexture2D(&description, nullptr, &target.texture)) ||
                FAILED(device_->CreateShaderResourceView(target.texture, nullptr, &target.view))) {
                ReleaseCom(target.view);
                ReleaseCom(target.texture);
                return FFFResult::DeviceFailure;
            }
            target.width = width;
            target.height = height;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(target.texture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            SetError("Could not map the auxiliary-layer plane.");
            return FFFResult::DeviceFailure;
        }
        const auto rowBytes = static_cast<std::size_t>(width) * 2u;
        for (std::uint32_t row = 0; row < height; ++row)
            std::memcpy(static_cast<std::uint8_t*>(mapped.pData) +
                    static_cast<std::size_t>(row) * mapped.RowPitch,
                frame->data[plane] + static_cast<std::ptrdiff_t>(row) * frame->linesize[plane],
                rowBytes);
        context_->Unmap(target.texture, 0);
    }
    return FFFResult::Success;
}

void PlayerVideoRenderer::ReleaseElCompositionResources() noexcept {
    for (auto& plane : elPlanes_) {
        ReleaseCom(plane.view);
        ReleaseCom(plane.texture);
        plane.width = plane.height = 0;
    }
    for (auto*& view : elSurface_.views) ReleaseCom(view);
    ReleaseCom(elSurface_.texture);
    elSurface_.width = elSurface_.height = 0;
    cachedElPacked_ = false;
    ReleaseCom(elCompositionBuffer_);
    cachedElComposeEnabled_ = false;
    cachedElTransformBlocked_ = false;
}

FFFResult PlayerVideoRenderer::SetInjectedHdrMetadata(
    const FFF3FPHdrDynamicMetadataEntry* entries, const std::uint32_t count) noexcept {
    const auto result = hdrProcessor_.SetInjectedMetadata(entries, count);
    // Flag before redrawing: the pump's next draw refreshes the shader inputs on its own
    // call stack, so a table installed while paused or at end-of-stream reaches the
    // picture, not only the diagnostics.
    if (result == FFFResult::Success) {
        hdrInputsDirty_.store(true);
        (void)Redraw();
    }
    return result;
}

void PlayerVideoRenderer::ClearInjectedHdrMetadata() noexcept {
    hdrProcessor_.ClearInjectedMetadata();
    hdrInputsDirty_.store(true);
    (void)Redraw();
}

// Generic dynamic-metadata carrier (FFF3FP_SetDynamicMetadata): the same table,
// the same matching rule and the same flag-then-redraw contract as the ST 2094-40
// entry point, so a table installed while paused reaches the picture and not
// only the diagnostics.
FFFResult PlayerVideoRenderer::SetDynamicMetadata(
    const FFF3FPDynamicMetadataPacket* packets, const std::uint32_t count) noexcept {
    const auto result = hdrProcessor_.SetInjectedMetadataPackets(packets, count);
    if (result == FFFResult::Success) {
        hdrInputsDirty_.store(true);
        (void)Redraw();
    }
    return result;
}

void PlayerVideoRenderer::ClearDynamicMetadata(const std::uint32_t kind) noexcept {
    hdrProcessor_.ClearInjectedMetadata(kind);
    hdrInputsDirty_.store(true);
    (void)Redraw();
}

std::uint32_t PlayerVideoRenderer::HdrMetadataSource() const noexcept {
    return hdrProcessor_.InjectedMetadataActive()
        ? static_cast<std::uint32_t>(FFF3FPHdrMetadataSource::Injected)
        : static_cast<std::uint32_t>(FFF3FPHdrMetadataSource::Bitstream);
}

FFF3FPHdrSignalDiagnostics PlayerVideoRenderer::HdrSignalDiagnostics() const noexcept {
    FFF3FPHdrSignalDiagnostics out{};
    out.size = sizeof(out);
    out.version = 20;
    out.dynamicCurveFramesApplied = dynamicCurveFramesApplied_.load(std::memory_order_relaxed);
    out.dynamicCurveFramesRefused = dynamicCurveFramesRefused_.load(std::memory_order_relaxed);
    out.setHdrMetaDataCalls = hdrMetaDataCalls_.load(std::memory_order_relaxed);
    out.setHdrMetaDataSuppressed = hdrMetaDataSuppressed_.load(std::memory_order_relaxed);
    out.lastSignaledMaxMasteringLuminance = signaledMaxMastering_.load(std::memory_order_relaxed);
    out.lastSignaledMinMasteringLuminance = signaledMinMastering_.load(std::memory_order_relaxed);
    out.lastSignaledMaxContentLightLevel = signaledMaxCll_.load(std::memory_order_relaxed);
    out.lastSignaledMaxFrameAverageLightLevel = signaledMaxFall_.load(std::memory_order_relaxed);
    out.swapChainHdrEnabled =
        (swapChainValid_.load(std::memory_order_acquire) &&
            publishedSwapHdr_.load(std::memory_order_acquire)) ? 1u : 0u;
    out.reserved = 0;
    return out;
}

std::uint32_t PlayerVideoRenderer::ResolveDecodeTransfer(
    const HdrFrameState& hdrState) const noexcept {
    //   1) Otherwise follow the frame's own color_trc when it declares one.
    //   2) Fall back to the format-based inference for frames that declare
    //      nothing (previous behaviour).
    //
    // The frame tag wins because it is the only place a cICP chunk (PNG/AVIF) or a
    // per-picture VUI can state its own encoding -- that is the whole point of the
    // explicit-tag fix. It must not win when it *contradicts* a stream already known
    // to be HDR: a PQ/HLG stream cannot also be BT.709- or sRGB-encoded, and a remux
    // that overwrote the VUI with a display-referred SDR transfer would then push PQ
    // code values through the 709 curve -- the entire picture goes dark with lifted
    // blacks, which is far worse than the colour error the tag was meant to prevent.
    // Only the display-referred transfers are treated as contradictions; linear and
    // 240M are left to the tag because they are plausible HDR encodings.
    const bool displayReferredSdrTag = lastTransferFromFrame_ == 0u ||
        lastTransferFromFrame_ == 4u || lastTransferFromFrame_ == 5u ||
        lastTransferFromFrame_ == 6u || lastTransferFromFrame_ == 8u;
    if (lastFrameDeclaresTrc_ &&
        !(hdrState.format != FFF3FPHdrFormat::Sdr && displayReferredSdrTag))
        return lastTransferFromFrame_;
    // Vivid has no transfer function of its own; once promoted to HdrVivid,
    // recover the baseline transfer from the retained compatibility bit instead
    // of falling through to the PQ default (an HLG-baseline Vivid frame that
    // omits color_trc must stay HLG).
    if (hdrState.format == FFF3FPHdrFormat::HdrVivid) {
        return (hdrState.compatibility &
            static_cast<std::uint32_t>(FFF3FPHdrCompatibility::Hlg)) != 0 ? 2u : 1u;
    }
    return hdrState.format == FFF3FPHdrFormat::Hlg ? 2u :
        (hdrState.format != FFF3FPHdrFormat::Sdr ? 1u : 0u);
}

void PlayerVideoRenderer::RefreshHdrShaderInputs() noexcept {
    // Present-path only (called from DrawWithShader under the device/present locks):
    // cachedVideoSettings_ and the constant buffers belong to that lock, not to the
    // thread that received FFF3FP_SetHdrDynamicMetadata.
    if (!hasCachedVideo_ || (!d3d12_ && !context_)) return;
    const auto hdrState = hdrProcessor_.State();
    cachedVideoSettings_.transfer = decodedTransfer_.load(std::memory_order_acquire) == 3u ?
        3u : ResolveDecodeTransfer(hdrState);
    cachedVideoSettings_.hdrPeak = cachedVideoSettings_.transfer == 1 || cachedVideoSettings_.transfer == 2 ?
        hdrState.sourcePeakNits : 100.0f;
    sourcePeakNits_ = cachedVideoSettings_.hdrPeak;
    cachedVideoSettings_.paperWhite = EffectivePaperWhiteNits();
    cachedVideoSettings_.targetPeak = hdrState.targetPeakNits;
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
    FFF_ZCWhitePoint(sdrWhiteLevelNits_, paperWhiteNits_, EffectivePaperWhiteNits(),
        cachedVideoSettings_.targetPeak);
#endif
    // Same gate as the per-frame path. The scoped SDR screenshot is the one
    // exception: it intentionally runs the SDR tone-map arm on a live HDR chain.
    DynamicShaderSettings dynamicSettings{};
    std::array<float, kDynamicCurveLutWidth * kDynamicCurveLutRows> dynamicCurves{};
    const std::uint32_t shaderMode = ShaderColorMode();
    const bool hdrToneOut = shaderMode >= 2u;
    const float displayPeakD = hdrToneOut
        ? (hdrState.targetPeakNits > 0.0f ? hdrState.targetPeakNits : 1000.0f)
        : cachedVideoSettings_.sdrPeak;
    std::uint32_t dynamicToneFlags = 0;
    const bool transferDynamicEligible = cachedVideoSettings_.transfer == 1 ||
        (cachedVideoSettings_.transfer == 2 &&
         hdrState.dynamic.kind == HdrMetadataKind::HdrVivid);
    const bool useDynamicCurve = transferDynamicEligible &&
        shaderMode != 1u &&
        BuildDynamicToneSettings(hdrState.dynamic, dynamicSettings, dynamicCurves,
            0, 0, displayPeakD, hdrToneOut, &dynamicToneFlags);
    if (!useDynamicCurve) {
        // Guarded rather than left to short-circuit order: whatever the gate decides,
        // the buffer that reaches the shader has to agree with it.
        dynamicSettings = DynamicShaderSettings{};
        dynamicCurves = {};
        dynamicToneFlags = 0;
    }
    // Kind-3 rows are additive to whatever the ST 2094 gate decided: a transform
    // can drive the picture with or without a curve in force.
    std::shared_ptr<const FFF3FPColorTransformPayload> nativeLut;
    (void)BuildColorTransformSettings(hdrState, dynamicSettings, d3d12_ ? &nativeLut : nullptr);
    // A frame whose auxiliary layer could not be paired withheld the table, and a
    // refresh of that same cached frame must not put it back: the pixels on the
    // surface are the uncomposed base layer.
    if (cachedElTransformBlocked_) {
        dynamicSettings.transformEnabled = 0;
        dynamicSettings.transformDomain = 0;
        cachedTransformEnabled_ = false;
    }
    if (d3d12_) {
        d3d12_->InvalidateBackdrop();
        std::array<D3D12VideoRenderer::UploadPlane, D3D12VideoRenderer::ResourceCount> planes{};
        if (dynamicSettings.enabled) planes[3] = {dynamicCurves.data(), kDynamicCurveLutWidth * sizeof(float),
            kDynamicCurveLutWidth, kDynamicCurveLutRows, 1, DXGI_FORMAT_R32_FLOAT};
        if (dynamicSettings.transformEnabled && nativeLut) {
            constexpr auto n = kColorTransformLutResolution;
            planes[4] = {transformLutRgba_.data(), n * 4 * sizeof(float), n, n, n,
                DXGI_FORMAT_R32G32B32A32_FLOAT};
        }
        if (planes[3].data || planes[4].data) {
            const auto hr = d3d12_->UpdateColorResources(planes);
            if (FAILED(hr)) {
                HandleD3D12Error(hr, "D3D12 HDR metadata upload");
                return;
            }
            if (planes[4].data) uploadedTransform_ = std::move(nativeLut);
        }
        decodedTransfer_.store(cachedVideoSettings_.transfer, std::memory_order_relaxed);
        cachedD3D12Dynamic_ = dynamicSettings;
    }
    // Uploaded unconditionally, exactly like the per-frame path: a stale table with
    // enabled == 0 must never survive into the next draw.
    if (dynamicConstants_ != nullptr) {
        context_->UpdateSubresource(dynamicConstants_, 0, nullptr, &dynamicSettings, 0, 0);
        if (dynamicCurveTexture_ != nullptr) {
            context_->UpdateSubresource(dynamicCurveTexture_, 0, nullptr,
                dynamicCurves.data(), kDynamicCurveLutWidth * sizeof(float), 0);
        }
    }
    // Counted from the buffer the shader actually receives, not from the predicate:
    // the cached-draw path has to move the same counters as the per-frame path.
    if (hdrState.dynamicMetadata) {
        const bool applied = dynamicSettings.enabled != 0 ||
            dynamicSettings.transformEnabled != 0;
        (applied ? dynamicCurveFramesApplied_
            : dynamicCurveFramesRefused_).fetch_add(1, std::memory_order_relaxed);
    }
    lastDynamicToneFlags_.store(dynamicSettings.enabled != 0 ? dynamicToneFlags : 0u,
        std::memory_order_relaxed);
    lastDynamicWindowTargetPeakNits_.store(dynamicSettings.enabled != 0
        ? static_cast<std::uint32_t>(std::lround(std::clamp(
            dynamicSettings.windowTargetPeak[0], 0.0f, 10000.0f))) : 0u,
        std::memory_order_relaxed);
}

// The planar upload of Render's directYuv arm, extracted verbatim so the CUDA
// fallback (and any future caller that has just rebuilt the textures CPU-writable)
// runs exactly the code the ordinary directYuv frame has always run.
// Call invariants, all guaranteed at the call sites:
//  1. Shape: EnsurePipeline has just succeeded for (uploadWidth, uploadHeight,
//     input.layout, input.bitDepth, the chroma shifts, externalSource=false,
//     cudaInteropSource=false), and cudaInterop_.Bound() is false -- the
//     doubleRing std::swap of sourceTextures_/uploadTextures_ below would
//     otherwise swap away a registered texture.
//  2. Lock domain: deviceMutex_ is held; only the DrawCachedVideo call chain
//     can reach this.
//  3. Pointers: uploadPlanes/uploadLines point at decoded CPU planes whose
//     per-plane row width is >= the destination texture row bytes.
//  4. Consumption: Map/UpdateSubresource copy synchronously, so the planes may
//     be released or reused once this returns.
//  5. Accounting: the function records uploadCount_ (+1 exactly once),
//     upload100ns_ once and uploadPath_ per arm (1/2/3/6); the caller must not
//     account again.
FFFResult PlayerVideoRenderer::UploadPlanarFrames(const std::uint8_t* const* uploadPlanes,
    const int* uploadLines, std::uint32_t uploadWidth, std::uint32_t uploadHeight,
    const InputDescription& input) noexcept {
    const auto uploadStart = std::chrono::steady_clock::now();
    // uploadPlanes/uploadLines already point at the resampled copy when the
    // adaptive policy engaged, and uploadWidth/uploadHeight match the textures
    // EnsurePipeline just created for that size.
    const auto largeFrame = WantsStagingUpload(uploadWidth, uploadHeight);
    if (input.layout == 1 || input.layout == 2) {
        const auto planeCount = input.layout == 1 ? 3u : 2u;
        if (largeFrame && ResolveUploadCopyModeCached() == UploadCopyMode::UpdateSubresource) {
            // 实验臂：回到 #25 之前的做法，让驱动自己搬，CPU 不直接碰 staging。
            // 字节量在这里仍然是可精确算出的——交给驱动的就是那 box 的整帧数据，
            // 所以照常记账，否则这一臂会显示"搬了 0 字节"而和 STAGING 臂不可比。
            const auto copyStart = std::chrono::steady_clock::now();
            std::size_t moved = 0;
            for (unsigned plane = 0; plane < planeCount; ++plane) {
                const auto xs = plane == 0 ? 0u : input.chromaWidthShift;
                const auto ys = plane == 0 ? 0u : input.chromaHeightShift;
                const auto rows = (uploadHeight + (1u << ys) - 1) >> ys;
                const auto rowBytes = ((uploadWidth + (1u << xs) - 1) >> xs) *
                    (input.layout == 2 && plane != 0 ? 2u : 1u) * (input.bitDepth > 8 ? 2u : 1u);
                context_->UpdateSubresource(sourceTextures_[plane], 0, nullptr,
                    uploadPlanes[plane], uploadLines[plane], 0);
                moved += rows * rowBytes;
            }
            uploadCopy100ns_.fetch_add(To100ns(
                std::chrono::steady_clock::now() - copyStart), std::memory_order_relaxed);
            uploadCopyBytes_.fetch_add(moved, std::memory_order_relaxed);
            // uploadCount_ is NOT touched here: the tail of the directYuv block
            // already counts one per picture. Counting it twice made bytes_per_upload
            // read half of the truth and per-upload times read double.
            uploadPath_.store(6, std::memory_order_relaxed);
        } else if (largeFrame) {
            const bool doubleRing = UploadRingDepthCached() >= 2u;
            // Alternate sampled textures and CPU-write staging resources so
            // uploading the next picture can overlap sampling the last one.
            for (unsigned plane = 0; plane < planeCount; ++plane) {
                if (doubleRing) {
                    std::swap(sourceTextures_[plane], uploadTextures_[plane]);
                    std::swap(sourceViews_[plane], uploadViews_[plane]);
                }
                auto* staging = uploadStaging_[doubleRing ? uploadSlot_ : 0u][plane];
                D3D11_MAPPED_SUBRESOURCE mapped{};
                const auto mapStart = std::chrono::steady_clock::now();
                if (FAILED(context_->Map(staging, 0, D3D11_MAP_WRITE, 0, &mapped))) {
                    SetError("Could not map the upload staging texture.");
                    return FFFResult::DeviceFailure;
                }
                uploadMapWait100ns_.fetch_add(To100ns(
                    std::chrono::steady_clock::now() - mapStart), std::memory_order_relaxed);
                const auto xs = plane == 0 ? 0u : input.chromaWidthShift;
                const auto ys = plane == 0 ? 0u : input.chromaHeightShift;
                const auto rows = (uploadHeight + (1u << ys) - 1) >> ys;
                const auto rowBytes = ((uploadWidth + (1u << xs) - 1) >> xs) *
                    (input.layout == 2 && plane != 0 ? 2u : 1u) * (input.bitDepth > 8 ? 2u : 1u);
                const auto copyStart = std::chrono::steady_clock::now();
                const std::size_t moved = CopyUploadPlane(
                    static_cast<std::uint8_t*>(mapped.pData),
                    static_cast<std::size_t>(mapped.RowPitch),
                    uploadPlanes[plane], static_cast<std::size_t>(uploadLines[plane]),
                    rowBytes, rows, ResolveUploadCopyModeCached());
                uploadCopy100ns_.fetch_add(To100ns(
                    std::chrono::steady_clock::now() - copyStart), std::memory_order_relaxed);
                uploadCopyBytes_.fetch_add(moved, std::memory_order_relaxed);
                context_->Unmap(staging, 0);
                context_->CopyResource(sourceTextures_[plane], staging);
            }
            if (doubleRing) uploadSlot_ = (uploadSlot_ + 1) % 2;
            uploadPath_.store(1, std::memory_order_relaxed);
        } else {
            for (unsigned plane = 0; plane < planeCount; ++plane) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                const auto mapStart = std::chrono::steady_clock::now();
                if (FAILED(context_->Map(sourceTextures_[plane], 0,
                    D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                    SetError("Could not map the decoded frame plane.");
                    return FFFResult::DeviceFailure;
                }
                uploadMapWait100ns_.fetch_add(To100ns(
                    std::chrono::steady_clock::now() - mapStart), std::memory_order_relaxed);
                const auto xShift = plane == 0 ? 0u : input.chromaWidthShift;
                const auto yShift = plane == 0 ? 0u : input.chromaHeightShift;
                const auto rows = (uploadHeight + (1u << yShift) - 1) >> yShift;
                // A row of the destination texture is (texels x samples-per-texel x
                // bytes-per-sample). Semi-planar chroma packs U and V into one R8G8 /
                // R16G16 texel, so it carries two samples per texel -- skipping that
                // factor copies half of every chroma row and leaves the rest at the
                // zeroed pages a freshly created texture starts with, which samples
                // as (U=0, V=0) and reads as a strong green cast. Planar formats
                // (and the luma plane) are one sample per texel, so they are
                // unaffected. The >= 4K staging arm multiplies the same factor, so
                // it never had this either -- it is not a route that bypasses the
                // arithmetic, contrary to what this note used to claim.
                const auto samplesPerTexel = (input.layout == 2 && plane != 0) ? 2u : 1u;
                const auto rowBytes = ((uploadWidth + (1u << xShift) - 1) >> xShift) *
                    samplesPerTexel * (input.bitDepth > 8 ? 2u : 1u);
                const auto copyStart = std::chrono::steady_clock::now();
                const std::size_t moved = CopyUploadPlane(
                    static_cast<std::uint8_t*>(mapped.pData),
                    static_cast<std::size_t>(mapped.RowPitch),
                    uploadPlanes[plane], static_cast<std::size_t>(uploadLines[plane]),
                    rowBytes, rows, ResolveUploadCopyModeCached());
                uploadCopy100ns_.fetch_add(To100ns(
                    std::chrono::steady_clock::now() - copyStart), std::memory_order_relaxed);
                uploadCopyBytes_.fetch_add(moved, std::memory_order_relaxed);
                context_->Unmap(sourceTextures_[plane], 0);
            }
            uploadPath_.store(2, std::memory_order_relaxed);
        }
    } else {
        const auto copyStart = std::chrono::steady_clock::now();
        context_->UpdateSubresource(sourceTextures_[0], 0, nullptr, uploadPlanes[0],
            uploadLines[0], 0);
        uploadCopy100ns_.fetch_add(To100ns(
            std::chrono::steady_clock::now() - copyStart), std::memory_order_relaxed);
        // The driver owns the byte count here, so this arm records no bytes and
        // stays identifiable by path 3 rather than diluting bytes-per-upload.
        uploadPath_.store(3, std::memory_order_relaxed);
    }
    uploadCount_.fetch_add(1, std::memory_order_relaxed);
    upload100ns_.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now() - uploadStart).count() / 100));
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::UploadD3D11Frame(const AVFrame*& frame,
    std::uint8_t* const* uploadPlanes, const int* uploadLines,
    const std::uint32_t uploadWidth, const std::uint32_t uploadHeight,
    const InputDescription& input) noexcept {
    const bool d3d11Frame = frame->format == AV_PIX_FMT_D3D11;
    const bool cudaFrame = frame->format == AV_PIX_FMT_CUDA;
    const bool floatRgb = input.layout == 3;
    const bool directYuv = input.layout != 0 && !floatRgb;
    const bool cudaInteropSource = cudaFrame && CanImportCudaFrame(frame) &&
        cudaInterop_.Probe(frame, device_) == CudaD3D11Interop::Status::Success;
    const auto pipelineResult = EnsurePipeline(uploadWidth, uploadHeight, input.layout, input.bitDepth,
        input.chromaWidthShift, input.chromaHeightShift, d3d11Frame, cudaInteropSource);
    if (pipelineResult != FFFResult::Success) return pipelineResult;
    if (cudaFrame) {
        // Telemetry (uploadPath 8): a GPU-to-GPU paste with no PCIe traffic in either
        // direction. uploadCopy100ns is the whole copy -- cuMemcpy2D is synchronous, so
        // there is no separate map-wait interval to record.
        const auto importStart = std::chrono::steady_clock::now();
        auto imported = CudaD3D11Interop::Status::Refused;
        if (cudaInteropSource && sourceCudaInterop_)
            imported = cudaInterop_.Import(frame);
        if (imported == CudaD3D11Interop::Status::Success) {
            const auto importNs = std::chrono::steady_clock::now() - importStart;
            upload100ns_.fetch_add(To100ns(importNs), std::memory_order_relaxed);
            uploadCopy100ns_.fetch_add(To100ns(importNs), std::memory_order_relaxed);
            // Exactly what moved: three planes, the chroma ones at the input's own
            // subsampling, one byte per sample at 8 bit and two above it.
            const auto lumaSamples = static_cast<std::uint64_t>(uploadWidth) * uploadHeight;
            const auto chromaSamples =
                static_cast<std::uint64_t>((uploadWidth + (1u << input.chromaWidthShift) - 1) >>
                    input.chromaWidthShift) *
                ((uploadHeight + (1u << input.chromaHeightShift) - 1) >>
                    input.chromaHeightShift);
            uploadCopyBytes_.fetch_add(static_cast<std::size_t>(
                (lumaSamples + 2u * chromaSamples) * (input.bitDepth <= 8 ? 1u : 2u)),
                std::memory_order_relaxed);
            uploadCount_.fetch_add(1, std::memory_order_relaxed);
            uploadPath_.store(8, std::memory_order_relaxed);
        } else {
            // The driver would not take it after all. Download this frame and rebuild
            // the textures CPU-writable, so the picture is carried by the ordinary
            // planar upload (`UploadPlanarFrames`) rather than dropped; the refusal
            // is latched for the stream.
            cudaInteropRefused_.store(true, std::memory_order_relaxed);
            if (cudaTransferFrame_ == nullptr) cudaTransferFrame_ = av_frame_alloc();
            if (cudaTransferFrame_ == nullptr) {
                SetError("Could not allocate the hardware frame transfer target.");
                return FFFResult::NativeFailure;
            }
            av_frame_unref(cudaTransferFrame_);
            if (av_hwframe_transfer_data(cudaTransferFrame_, frame, 0) < 0) {
                SetError("Could not transfer the hardware-decoded frame for presentation.");
                return FFFResult::FfmpegFailure;
            }
            av_frame_copy_props(cudaTransferFrame_, frame);
            frame = cudaTransferFrame_;
            uploadPlanes = frame->data;
            uploadLines = frame->linesize;
            const auto rebuild = EnsurePipeline(uploadWidth, uploadHeight, input.layout,
                input.bitDepth, input.chromaWidthShift, input.chromaHeightShift, false, false);
            if (rebuild != FFFResult::Success) return rebuild;
            const auto uploaded = UploadPlanarFrames(uploadPlanes, uploadLines,
                uploadWidth, uploadHeight, input);
            if (uploaded != FFFResult::Success) return uploaded;
        }
    } else if (d3d11Frame) {
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        const auto slice = static_cast<UINT>(reinterpret_cast<std::uintptr_t>(frame->data[1]));
        if (texture == nullptr || input.layout != 2) {
            SetError("The shared D3D11 decoder produced an unsupported surface.");
            return FFFResult::NotSupported;
        }
        // Decoder array slices are transient and are reused as soon as the AVFrame
        // is released. Retain only one shader-readable GPU surface and copy the
        // selected slice; this remains GPU-to-GPU and removes the full CPU transfer.
        //
        // Telemetry (uploadPath 7): this arm used to record nothing at all, so a
        // hardware-decode run showed uploads=0 / upload_ms=0 / upath=0 and the whole
        // upload family of CSV columns read as "no work happened" -- which made the
        // "unmetered 97%" of hardware arms impossible to attribute. The counters
        // below are the same ones the CPU arms use; CopySubresourceRegion IS the
        // copy, so upload100ns and uploadCopy100ns are the same interval here and
        // uploadMapWait100ns stays 0 by construction (no Map on this path).
        const auto hwCopyStart = std::chrono::steady_clock::now();
        context_->CopySubresourceRegion(sourceTextures_[0], 0, 0, 0, 0, texture, slice, nullptr);
        const auto hwCopyNs = std::chrono::steady_clock::now() - hwCopyStart;
        upload100ns_.fetch_add(To100ns(hwCopyNs), std::memory_order_relaxed);
        uploadCopy100ns_.fetch_add(To100ns(hwCopyNs), std::memory_order_relaxed);
        // Byte count mirrors how buildSourceTextures sizes this texture
        // (NV12 / P010 / P016 by bit depth, :3762-3765): 1.5 bytes per pixel at
        // 8 bit, 3 at 10/12 bit. Recording it keeps bytes_per_upload (and the
        // bandwidth column) comparable across paths instead of silently zero.
        const std::uint64_t hwCopyBytes = static_cast<std::uint64_t>(uploadWidth) * uploadHeight *
            (input.bitDepth <= 8 ? 3u : 6u) / 2u;
        uploadCopyBytes_.fetch_add(static_cast<std::size_t>(hwCopyBytes), std::memory_order_relaxed);
        uploadCount_.fetch_add(1, std::memory_order_relaxed);
        uploadPath_.store(7, std::memory_order_relaxed);
    } else if (directYuv) {
        // Planar (1) and semi-planar (2) frames arrive as CPU planes and must be
        // copied into shader-visible textures. Two upload strategies: the policy
        // block above picks one (Map by default since 2026-10-20), and
        // WantsStagingUpload can still turn the ring off when this adapter cannot
        // carry it (see the constants above):
        //
        //  - Default: Map(WRITE_DISCARD) into a DYNAMIC texture. The driver can
        //    rename storage rather than waiting for the previous frame to stop
        //    sampling the same DEFAULT texture, which is why this path exists --
        //    and since 2026-10-20 it is also the measured winner at every size.
        //  - Opt-in (FFF3FP_UPLOAD_FORCE_STAGING=1, >= 4K): CPU-write STAGING ->
        //    alternating DEFAULT textures, keeping upload and sampling on separate
        //    resources. EnsurePipeline creates the matching resource ring.
        const auto uploaded = UploadPlanarFrames(uploadPlanes, uploadLines,
            uploadWidth, uploadHeight, input);
        if (uploaded != FFFResult::Success) return uploaded;
    } else if (floatRgb) {
        // Verbatim (no quantisation) so negatives and super-whites survive; taken from uploadPlanes/
        // uploadLines, like directYuv above, so an engaged downscale cannot leave a top-left crop.
        const auto floatUploadStart = std::chrono::steady_clock::now();
        context_->UpdateSubresource(sourceTextures_[0], 0, nullptr, uploadPlanes[0], uploadLines[0], 0);
        const auto floatUploadNs = std::chrono::steady_clock::now() - floatUploadStart;
        upload100ns_.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<
            std::chrono::nanoseconds>(floatUploadNs).count() / 100));
        uploadCopy100ns_.fetch_add(To100ns(floatUploadNs), std::memory_order_relaxed);
        uploadCount_.fetch_add(1, std::memory_order_relaxed);
        uploadCopyBytes_.fetch_add(static_cast<std::uint64_t>(uploadWidth) * uploadHeight * (input.bitDepth == 32 ? 16u : 8u), std::memory_order_relaxed);
        uploadPath_.store(4, std::memory_order_relaxed);
    } else {
        // Layout 0: convertedRgb_ already holds the frame at uploadWidth x uploadHeight,
        // so the row pitch has to be the uploaded width. A decoded-width pitch inside a
        // destination-sized texture makes UpdateSubresource read only the top-left corner
        // of the conversion and drop the rest of the frame.
        const auto bytesPerPixel = input.bitDepth <= 8 ? 4u : 8u;
        const auto rgbUploadStart = std::chrono::steady_clock::now();
        context_->UpdateSubresource(sourceTextures_[0], 0, nullptr, uploadPlanes[0], uploadLines[0], 0);
        const auto rgbUploadNs = std::chrono::steady_clock::now() - rgbUploadStart;
        upload100ns_.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<
            std::chrono::nanoseconds>(rgbUploadNs).count() / 100));
        // This arm's upload IS its copy. Without this the layout-0 route reports
        // uploadCopy100ns == 0 while upload100ns is non-zero, which reads as "moved no
        // bytes" instead of "bytes moved that nobody instrumented".
        uploadCopy100ns_.fetch_add(To100ns(rgbUploadNs), std::memory_order_relaxed);
        // Exact here: the whole box moves and both dimensions and the pitch are known.
        uploadCopyBytes_.fetch_add(static_cast<std::size_t>(uploadWidth) * uploadHeight *
            bytesPerPixel, std::memory_order_relaxed);
        uploadCount_.fetch_add(1, std::memory_order_relaxed);
        uploadPath_.store(5, std::memory_order_relaxed);
    }
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::Render(const AVFrame* frame, const std::int64_t frameIndex,
    const bool limitToNativeSize,
    const bool coverArt, const bool prepareOnly, const bool imageMode,
    const AVFrame* auxiliaryFrame,
    const FFF3FPAuxiliaryComposition* auxiliaryComposition,
    const std::uint32_t displayWidth, const std::uint32_t displayHeight) noexcept {
    if (frame == nullptr || frame->width <= 0 || frame->height <= 0) return FFFResult::InvalidArgument;
    displayWidth_ = displayWidth;
    displayHeight_ = displayHeight;
    // A decoder on another adapter hands us a D3D11 texture this device cannot
    // sample. CopySubresourceRegion is only legal between resources of the same
    // device, so bring such a frame back to CPU planes before any pipeline, HDR or
    // input-layout decision is made. The session normally does this already; this
    // keeps cover-art, retained-still and device-recovery callers correct too.
    if ((frame->format == AV_PIX_FMT_D3D11 && frame->data[0] &&
            !OwnsD3D11Texture(reinterpret_cast<ID3D11Texture2D*>(frame->data[0]))) ||
        (frame->format == AV_PIX_FMT_D3D12 && !CanImportD3D12Frame(frame)) ||
        (frame->format == AV_PIX_FMT_CUDA && WantsD3D12() && !d3d12Rejected_)) {
        std::lock_guard transferLock(deviceMutex_);
        if (d3d11TransferFrame_ == nullptr) d3d11TransferFrame_ = av_frame_alloc();
        if (d3d11TransferFrame_ == nullptr) {
            SetError("Could not allocate the cross-adapter frame transfer target.");
            return FFFResult::NativeFailure;
        }
        av_frame_unref(d3d11TransferFrame_);
        if (av_hwframe_transfer_data(d3d11TransferFrame_, frame, 0) < 0) {
            SetError("Could not transfer a hardware frame decoded on another adapter.");
            return FFFResult::FfmpegFailure;
        }
        av_frame_copy_props(d3d11TransferFrame_, frame);
        frame = d3d11TransferFrame_;
    }
    const auto originalFormat = static_cast<AVPixelFormat>(frame->format);
    // FFmpeg's EXR and PFM decoders hand out planar float, with or without an alpha
    // plane. Both shapes carry linear light and values outside [0,1]; the alpha variant
    // used to fall through to sws, which clamps those values into 16-bit integers.
    const bool planarFloat = originalFormat == AV_PIX_FMT_GBRPF16LE ||
        originalFormat == AV_PIX_FMT_GBRPF32LE ||
        originalFormat == AV_PIX_FMT_GBRAPF16LE ||
        originalFormat == AV_PIX_FMT_GBRAPF32LE;
    const bool grayFloat = originalFormat == AV_PIX_FMT_GRAYF16LE || originalFormat == AV_PIX_FMT_GRAYF32LE;
    AVFrame packedFrame{};
    if (planarFloat || grayFloat) {
        const bool half = originalFormat == AV_PIX_FMT_GBRPF16LE ||
            originalFormat == AV_PIX_FMT_GRAYF16LE ||
            originalFormat == AV_PIX_FMT_GBRAPF16LE;
        const auto width = static_cast<std::size_t>(frame->width);
        const auto height = static_cast<std::size_t>(frame->height);
        if (width > SIZE_MAX / height / 4 || width > static_cast<std::size_t>(INT_MAX) / 16) {
            SetError("The floating frame dimensions exceed the upload buffer limits.");
            return FFFResult::InvalidArgument;
        }
        // Member buffer, reused across frames: at 8K this is 530 MB, and the previous
        // per-frame allocation both paid that cost every frame and, on failure, threw
        // out of a noexcept function.
        if (!ResizeStagingBuffer(packedFloat_, width * height * 4)) {
            SetError("Could not allocate the packed floating-point upload buffer.");
            return FFFResult::NotSupported;
        }
        const auto component = [frame, half](const int plane, const std::size_t x, const std::size_t y) {
            const auto* row = frame->data[plane] + static_cast<std::ptrdiff_t>(y) * frame->linesize[plane];
            if (half) {
                std::uint16_t value;
                std::memcpy(&value, row + x * 2, 2);
                return DirectX::PackedVector::XMConvertHalfToFloat(value);
            }
            float value;
            std::memcpy(&value, row + x * 4, 4);
            return value;
        };
        const bool alphaPlane = planarFloat &&
            (originalFormat == AV_PIX_FMT_GBRAPF16LE || originalFormat == AV_PIX_FMT_GBRAPF32LE) &&
            frame->data[3] != nullptr;
        for (std::size_t y = 0; y < height; ++y)
            for (std::size_t x = 0; x < width; ++x) {
                auto* rgba = packedFloat_.data() + (y * width + x) * 4;
                rgba[0] = component(planarFloat ? 2 : 0, x, y);
                rgba[1] = component(0, x, y);
                rgba[2] = component(planarFloat ? 1 : 0, x, y);
                rgba[3] = alphaPlane ? component(3, x, y) : 1.0f;
            }
        // Shallow metadata view: no AVFrame ownership is transferred or released here.
        packedFrame = *frame;
        packedFrame.format = AV_PIX_FMT_RGBAF32LE;
        packedFrame.data[0] = reinterpret_cast<std::uint8_t*>(packedFloat_.data());
        packedFrame.linesize[0] = static_cast<int>(width * 16);
        // The shallow copy left extended_data pointing at this frame's original planes.
        // Nothing in the present path reads it today, but a frame view whose data[0]
        // and extended_data[0] disagree is a booby trap for the next caller.
        packedFrame.extended_data = packedFrame.data;
        frame = &packedFrame;
    }
    const auto hdrState = hdrProcessor_.ProcessFrame(
        frame, hdrPeakNits_, paperWhiteNits_, frameIndex);
    struct PlaybackWorkGuard final {
        std::atomic<std::uint32_t>& pending;
        explicit PlaybackWorkGuard(std::atomic<std::uint32_t>& value) noexcept : pending(value) {
            pending.fetch_add(1, std::memory_order_acq_rel);
        }
        ~PlaybackWorkGuard() { pending.fetch_sub(1, std::memory_order_acq_rel); }
    } playbackWorkGuard(playbackWorkPending_);
    const auto width = static_cast<std::uint32_t>(frame->width);
    const auto height = static_cast<std::uint32_t>(frame->height);
    // Captured here, before any early return: the refresh path re-resolves the
    // transfer from these, and pairing this frame's format with the previous
    // frame's trc is exactly what the frame's own declaration is there to prevent.
    // An unrecognised primaries or transfer code is not a reason to refuse the picture.
    // Refusing one costs the whole file: PlayerSession retries the frame through the
    // software decoder and then fails the session, so a single unfamiliar tag turns
    // "colours slightly off" into "will not open". Degrade to the defaults that were in
    // force before the tags were read (709 for SDR, 2020 for HDR) and say so once.
    // Hard failure stays reserved for the YUV matrix below: an unknown component
    // transform has no approximated inverse, so there is nothing honest to fall back to.
    bool supportedPrimaries = fff::render::CicpPrimariesSupported(frame->color_primaries);
    bool supportedTransfer = fff::render::CicpTransferSupported(frame->color_trc);
    const bool frameDeclaresTrc = supportedTransfer &&
        frame->color_trc != AVCOL_TRC_UNSPECIFIED && frame->color_trc != AVCOL_TRC_RESERVED0;
    auto transferFromFrame = 0u;
    if (frameDeclaresTrc) {
        switch (frame->color_trc) {
        case AVCOL_TRC_SMPTE2084: transferFromFrame = 1u; break;
        case AVCOL_TRC_ARIB_STD_B67: transferFromFrame = 2u; break;
        case AVCOL_TRC_IEC61966_2_1: transferFromFrame = 4u; break;
        case AVCOL_TRC_GAMMA22: transferFromFrame = 5u; break;
        case AVCOL_TRC_GAMMA28: transferFromFrame = 6u; break;
        case AVCOL_TRC_LINEAR: transferFromFrame = 7u; break;
        case AVCOL_TRC_SMPTE240M: transferFromFrame = 8u; break;
        default: break;
        }
    }
    lastFrameDeclaresTrc_ = frameDeclaresTrc;
    lastTransferFromFrame_ = transferFromFrame;
    // YUV matrix selection stays a property of the transfer/colorspace pair;
    // the shader's gamut switch is driven by the primaries instead.
    const bool hdrSource = hdrState.format != FFF3FPHdrFormat::Sdr;
    const auto source2020 = hdrSource || IsRec2020(frame);
    // An ignored (unsupported) primaries code must not silently pin an HDR stream to the
    // Rec.709 gamut, which is what ResolveSourceGamut's "any specified primaries -> 0"
    // rule would otherwise do.
    const auto gamut = !supportedPrimaries && hdrSource ? 1u : ResolveSourceGamut(frame, hdrSource);
    auto input = DescribeInput(static_cast<AVPixelFormat>(frame->format));
    const auto d3d11Frame = frame->format == AV_PIX_FMT_D3D11;
    const auto cudaFrame = frame->format == AV_PIX_FMT_CUDA;
    const auto d3d12Frame = frame->format == AV_PIX_FMT_D3D12;
    static std::atomic<bool> loggedDecodedFrameFormat{false};
    if (!loggedDecodedFrameFormat.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
            "[d3d12] decoded frame format=%d (d3d12=%d) hw_frames=%p width=%d height=%d\n",
            static_cast<int>(frame->format), d3d12Frame ? 1 : 0,
            static_cast<void*>(frame->hw_frames_ctx),
            frame->width, frame->height);
    }
    if ((d3d11Frame || d3d12Frame) && frame->hw_frames_ctx != nullptr) {
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
        input = DescribeInput(frames->sw_format);
    }
    // A CUDA surface describes its layout the same way: AV_PIX_FMT_CUDA says "on the
    // GPU", the frames context says which planes those are.
    if (cudaFrame && frame->hw_frames_ctx != nullptr) {
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
        input = DescribeInput(frames->sw_format);
    }
    // Layout 3 is interleaved half-float RGBA (JPEG XR's rgbaf16le): like layout 0 it
    // is sampled directly as RGB, so it must NOT take the planar/semi-planar upload
    // path. Unlike layout 0 it needs no CPU conversion at all -- the decoded buffer is
    // already half-float, which is bit-compatible with DXGI_FORMAT_R16G16B16A16_FLOAT,
    // so sws_scale would only re-quantise it into an integer range that cannot hold the
    // negatives and super-whites float RGB legitimately carries (see docs/65, docs/70).
    const auto floatRgb = input.layout == 3;
    const auto directYuv = input.layout != 0 && !floatRgb;
    const auto* sourceDescriptor = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
    const bool packedYuv = !directYuv && !floatRgb && sourceDescriptor != nullptr &&
        (sourceDescriptor->flags & AV_PIX_FMT_FLAG_RGB) == 0;
    if (packedYuv && (frame->colorspace == AVCOL_SPC_BT2020_CL || frame->colorspace == AVCOL_SPC_YCGCO)) {
        SetError("The packed source requires a planar CL or YCgCo component transform.");
        return FFFResult::NotSupported;
    }

    const bool sourceYuv = directYuv || (packedYuv && sourceDescriptor->nb_components >= 3);
    // Unknown component transforms (ICTCP, IPT_C2, YCGCO_RE/RO, SMPTE2085,
    // CHROMA_DERIVED_*) must not make a playable file fail. sws already has a
    // documented fallback in ToSwsColorSpace: Rec.709 for HD/UHD, Rec.601 for
    // SD. Keep the result honest by leaving the media-info Space field marked
    // ignored (CicpMatrixSupported is still false); this path only guarantees
    // playback, not an exact ICTCP->RGB conversion.
    (void)sourceYuv;

    // The size that gets uploaded has to be settled before the CPU conversion below,
    // because the layout-0 arm folds an engaged downscale into that conversion (see the
    // fold inside it). The planar arms and float RGB keep deciding at the pipeline, where
    // the resample has always happened, so their timing is unchanged.
    auto uploadWidth = width;
    auto uploadHeight = height;
    auto uploadPlanes = frame->data;
    auto uploadLines = frame->linesize;
    // A session with no window has nowhere to put the picture: the conversion below
    // would be computed and then thrown away by the null-window return further down.
    // This is not a rare path -- the first present of every startup runs before the
    // window exists -- so the wasted work was measured as ~4.5 ms per open of pure
    // sws traffic (softwareConvert100ns). Return before it instead.
    if (window_ == nullptr) {
        ++presentedVideoFrames_;
        return FFFResult::Success;
    }
    std::uint8_t* outputData[4]{};
    int outputLines[4]{};
    if (!directYuv && !floatRgb) {
        const auto* yuvDescriptor = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(frame->format));
        if (yuvDescriptor != nullptr && yuvDescriptor->nb_components > 0)
            input.bitDepth = std::max(8, yuvDescriptor->comp[0].depth);
        const auto conversionStart = std::chrono::steady_clock::now();
        // CPU pixel conversion does not touch D3D state. Keeping it outside the
        // immediate-context critical section lets the 60 Hz overlay presenter
        // continue moving cached text while a 4K software frame is converted.
        const auto convertedFormat = input.bitDepth <= 8 ? AV_PIX_FMT_BGRA : AV_PIX_FMT_RGBA64LE;
        const auto bytesPerPixel = input.bitDepth <= 8 ? 4u : 8u;
        // Same size in and out unless the adaptive policy folded a downscale into this
        // pass (uploadWidth/uploadHeight above), so this is normally a pure format
        // conversion (rgb24 -> BGRA) and sws already takes its unscaled path. Measured on
        // a 4K rgb24 frame: 4.73 ms with BILINEAR against 4.76 ms with POINT, i.e.
        // identical -- the cost is memory bandwidth (~58 MB moved at ~12 GB/s), not
        // filtering. The flags are therefore not worth changing; a real win would need the
        // conversion itself to move to the GPU (see docs/45 section 6).
        // The fold: when the policy is engaged this pass resamples to the destination size
        // instead of the frame size, so the buffer, the texture EnsurePipeline creates and
        // the row pitch of the upload all describe the same picture. Converting at full
        // frame size and pouring that into the smaller texture is what used to leave a
        // magnified top-left corner of the frame on screen.
        const auto fittedWidth = lastDestWidth_.load(std::memory_order_relaxed);
        const auto fittedHeight = lastDestHeight_.load(std::memory_order_relaxed);
        // Deliberately the same guards PrepareAdaptiveDownscale applies, minus its
        // resample: that one produces planes in the *decoded* format (rgb24 and friends),
        // which this arm cannot upload into a BGRA / RGBA64LE texture. Keep the two in
        // step if those guards ever change.
        if (adaptiveDownscaleEnabled_.load(std::memory_order_acquire) &&
            adaptiveDownscaleActive_.load(std::memory_order_acquire) &&
            fittedWidth != 0 && fittedHeight != 0 &&
            (width > fittedWidth || height > fittedHeight)) {
            uploadWidth = fittedWidth;
            uploadHeight = fittedHeight;
        }
        scaler_ = sws_getCachedContext(scaler_, frame->width, frame->height,
            static_cast<AVPixelFormat>(frame->format), static_cast<int>(uploadWidth),
            static_cast<int>(uploadHeight), convertedFormat,
            SWS_BILINEAR | SWS_ACCURATE_RND, nullptr, nullptr, nullptr);
        if (scaler_ == nullptr) { SetError("FFmpeg could not create the video conversion context."); return FFFResult::FfmpegFailure; }
        const auto* sourceCoefficients = sws_getCoefficients(ToSwsColorSpace(frame, source2020));
        const auto* destinationCoefficients = sws_getCoefficients(SWS_CS_ITU709);
        if (sourceCoefficients == nullptr || destinationCoefficients == nullptr ||
            sws_setColorspaceDetails(scaler_, sourceCoefficients, IsFullRange(frame) ? 1 : 0,
                destinationCoefficients, 1, 0, 1 << 16, 1 << 16) < 0) {
            SetError("FFmpeg could not configure the frame color matrix and range.");
            return FFFResult::FfmpegFailure;
        }
        if (!ResizeVideoConversionBuffer(convertedRgb_,
            static_cast<std::size_t>(uploadWidth) * uploadHeight * bytesPerPixel)) {
            SetError("Could not allocate the video conversion buffer.");
            return FFFResult::NotSupported;
        }
        outputData[0] = convertedRgb_.data();
        outputLines[0] = static_cast<int>(uploadWidth * bytesPerPixel);
        if (sws_scale(scaler_, frame->data, frame->linesize, 0, frame->height, outputData, outputLines) <= 0) {
            SetError("FFmpeg could not convert the decoded video frame."); return FFFResult::FfmpegFailure;
        }
        uploadPlanes = outputData;
        uploadLines = outputLines;
        softwareConvert100ns_.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<
            std::chrono::nanoseconds>(std::chrono::steady_clock::now() - conversionStart).count() / 100));
    }
    const auto deviceWaitStart = std::chrono::steady_clock::now();
    std::unique_lock deviceLock(deviceMutex_);
    deviceLockWait100ns_.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now() - deviceWaitStart).count() / 100));
    // Keep the logical render counter useful for headless/clip-mode sessions;
    // swapChainPresents remains the separate counter for real DXGI presents.
    // (The null-window case already returned above, before paying for the conversion.)
    // Ordinary SDR uploads do not access the back buffer. Avoid waiting for a
    // blocking Present when the chain's size/precision/color contract is stable.
    // All resize, HDR and output reconfiguration still take both locks.
    RECT client{};
    const bool stableSdrChain = swapChain_ != nullptr && !swapHdr_ &&
        requestedMode_ == FFF3FPColorMode::MapToSdr &&
        actualMode_ == FFF3FPColorMode::MapToSdr &&
        PreferredOutputBitDepth(input.bitDepth, false) == swapOutputBits_ &&
        GetClientRect(window_, &client) && client.right > 0 && client.bottom > 0 &&
        static_cast<std::uint32_t>(client.right) == swapWidth_ &&
        static_cast<std::uint32_t>(client.bottom) == swapHeight_;
    if (!stableSdrChain) {
        std::unique_lock presentLock(presentMutex_);
        const auto chainResult = EnsureSwapChain(frame->width, frame->height, input.bitDepth);
        if (chainResult != FFFResult::Success) return chainResult;
        if (swapHdr_) SetHdrMetadata();
    }
    // Adaptive downscale must be decided BEFORE the pipeline is created: the source
    // textures are sized here, and uploading a resampled frame into full-size textures
    // would save nothing while also mismatching the source stride. When the policy is
    // engaged the frame is resampled to the display size and the pipeline is built for
    // that smaller size instead. Layout 0 settled its share above, inside the colour
    // conversion, so the planes resampled here only ever feed the planar arms and float.
    const auto destWidth = lastDestWidth_.load(std::memory_order_relaxed);
    const auto destHeight = lastDestHeight_.load(std::memory_order_relaxed);
    if ((directYuv || floatRgb) &&
        PrepareAdaptiveDownscale(frame, width, height, destWidth, destHeight)) {
        uploadWidth = adaptiveSourceWidth_;
        uploadHeight = adaptiveSourceHeight_;
        uploadPlanes = AdaptivePlanes();
        uploadLines = AdaptiveLines();
    }
    if (!d3d12_) {
        const auto uploaded = UploadD3D11Frame(frame, uploadPlanes, uploadLines, uploadWidth, uploadHeight, input);
        if (uploaded != FFFResult::Success) return uploaded;
    } else {
        sourceWidth_ = uploadWidth;
        sourceHeight_ = uploadHeight;
        sourceCodedWidth_ = static_cast<std::uint32_t>(frame->width);
        sourceInputLayout_ = input.layout;
        sourceBitDepth_ = input.bitDepth;
        sourceChromaWidthShift_ = input.chromaWidthShift;
        sourceChromaHeightShift_ = input.chromaHeightShift;
        sourceExternal_ = d3d12Frame;
        sourceCudaInterop_ = false;
    }
    PublishSourceGeometry();
    VideoShaderSettings settings{};
    settings.colorMode = ShaderColorMode();
    settings.reserved = 0;
    // The decode transfer function must follow the *pixels*, not the metadata
    // classification. ST 2094 dynamic metadata (HDR10+, HDR Vivid) is defined
    // for streams that keep their own encoding: metadata arriving later must
    // not change how the samples are decoded. A "HLG signal + HDR Vivid
    // metadata" stream decoded as PQ over-brightens its highlights by an order
    // of magnitude, and would flip transfer mid-playback.
    // The decision itself lives in ResolveDecodeTransfer, shared with the
    // injection refresh path.
    settings.transfer = ResolveDecodeTransfer(hdrState);
    settings.gamut = gamut;
    // Preserve the known native JPEG XR convention only for an untagged packed
    // half-float source. Planar float and explicitly tagged RGB follow CICP.
    if (floatRgb && originalFormat == AV_PIX_FMT_RGBAF16LE &&
        !frameDeclaresTrc && (frame->color_primaries == AVCOL_PRI_UNSPECIFIED ||
            frame->color_primaries == AVCOL_PRI_RESERVED0)) {
        settings.transfer = 3u; // absolute scRGB units: 1.0 = 80 nits
        settings.gamut = 0u;
    }
    // Planar float RGB has no CICP of its own and only a few decoders deliver it:
    // FFmpeg's EXR and PFM paths hand out gbrpf32le/gbrapf32le, and both are linear
    // light by definition. With nothing declared, "unspecified transfer" previously
    // fell through as BT.709-coded, so linear samples were read through a ~2.2 curve:
    // 18% grey came out at 46/255 instead of 118/255 (washed out), and on an HDR
    // output the same frame was multiplied by the paper white and went dark.
    // An explicit tag always wins; this only fills the silence, and only for the
    // planar shapes nothing else produces. In this tree FFmpeg's EXR decoder already
    // reports linear itself (ffprobe: color_transfer=linear), so EXR does not take
    // this branch; it is a backstop for PFM-shaped input and for decoder builds that
    // do not propagate the tag, not the reason EXR looks right today.
    if (floatRgb && planarFloat && !frameDeclaresTrc &&
        (frame->color_primaries == AVCOL_PRI_UNSPECIFIED ||
            frame->color_primaries == AVCOL_PRI_RESERVED0)) {
        settings.transfer = 7u; // linear light: relative units, 1.0 = display white
        settings.gamut = 0u;
    }
    // Stash the frame's decode transfer for the TrueHDR gate and the draw
    // baseline. The memcpy below lands this value in cachedVideoSettings_, but
    // DrawWithShader's TrueHDR re-tag later overwrites THAT field with 1 (PQ)
    // whenever the frame came out of the TrueHDR pass, and a repeated draw of
    // the same frame never re-runs this prepare to restore it. See
    // decodedTransfer_ in the header.
    decodedTransfer_.store(settings.transfer, std::memory_order_relaxed);
    settings.sdrPeak = sdrPeakNits_;
    settings.hdrPeak = settings.transfer == 1 || settings.transfer == 2 ? hdrProcessor_.State().sourcePeakNits : 100.0f;
    sourcePeakNits_ = settings.hdrPeak;
    // ST 2094-40 Annex B dynamic mapping applies to SDR, MapToHdr scRGB and
    // HDR10 PQ outputs for PQ input: Windows SetHDRMetaData only carries static
    // HDR10 blocks, so applying the dynamic curve inside the player is what
    // makes HDR10+ take effect on both SDR and HDR displays.
    DynamicShaderSettings dynamicSettings{};
    std::array<float, kDynamicCurveLutWidth * kDynamicCurveLutRows> dynamicCurves{};
    const bool hdrToneOut = ShaderColorMode() >= 2u;
    const float displayPeakD = hdrToneOut
        ? (hdrState.targetPeakNits > 0.0f ? hdrState.targetPeakNits : 1000.0f)
        : settings.sdrPeak;
    std::uint32_t dynamicToneFlags = 0;
    const bool transferDynamicEligible = settings.transfer == 1 ||
        (settings.transfer == 2 &&
         hdrState.dynamic.kind == HdrMetadataKind::HdrVivid);
    const bool useDynamicCurve = !prepareOnly && transferDynamicEligible &&
        ShaderColorMode() != 1u &&
        BuildDynamicToneSettings(hdrState.dynamic, dynamicSettings, dynamicCurves,
            uploadWidth, uploadHeight, displayPeakD, hdrToneOut, &dynamicToneFlags);
    // The gate result is applied to the buffer that is actually uploaded, the same way
    // RefreshHdrShaderInputs does it, instead of being computed and dropped: a variable
    // that decides nothing reads like a gate that is not enforced (and is what the
    // compiler was reporting as C4189).
    if (!useDynamicCurve) {
        dynamicSettings = DynamicShaderSettings{};
        dynamicCurves = {};
        dynamicToneFlags = 0;
    }
    // Upload unconditionally so the GPU state never keeps a previous frame's
    // curve when this frame has none: the buffer and texture are bound on every
    // draw, and a stale table with enabled==0 would still be sampled if the
    // shader were ever changed to ignore the gate.
    std::shared_ptr<const FFF3FPColorTransformPayload> nativeLut;
    if (!prepareOnly)
        (void)BuildColorTransformSettings(hdrState, dynamicSettings, d3d12_ ? &nativeLut : nullptr);
    // Optional auxiliary layer. A request without a paired frame must NOT leave the
    // kind-3 table running: the caller baked that table against composed samples,
    // and sampling it on the bare base layer would map the wrong signal onto every
    // pixel. Withholding the table for that one frame degrades to the plain base
    // picture, which is the only honest option -- and it is what the caller's own
    // "pre-applied" claim would otherwise make invisible.
    const bool elRequested = auxiliaryComposition != nullptr && auxiliaryComposition->enabled != 0;
    ElCompositionSettings elSettings{};
    cachedElComposeEnabled_ = false;
    if (!d3d12_ && elRequested && auxiliaryFrame != nullptr && directYuv && !floatRgb &&
        PrepareElComposition(auxiliaryFrame, *auxiliaryComposition, elSettings) ==
            FFFResult::Success)
        cachedElComposeEnabled_ = true;
    std::array<D3D12VideoRenderer::UploadPlane, D3D12VideoRenderer::ResourceCount> nativePlanes{};
    // The layer can also arrive as a decoder surface. Importing it keeps the samples
    // on the GPU: one copy into a texture the backend owns, sampled as two plane
    // views. Nothing is read back, repacked or re-uploaded, which is where the whole
    // cost of a hardware layer used to sit.
    const AVFrame* auxiliarySurface = nullptr;
    const auto fillElSettings = [](const FFF3FPAuxiliaryComposition& composition,
        ElCompositionSettings& settings) noexcept {
        settings = ElCompositionSettings{};
        if (composition.enabled == 0) return false;
        for (int c = 0; c < 3; ++c) {
            if (composition.nlqValid[c] > 1 ||
                !std::isfinite(composition.nlqSlope[c]) ||
                !std::isfinite(composition.nlqThreshold[c]) ||
                !std::isfinite(composition.nlqInMax[c]) ||
                composition.nlqSlope[c] < 0.0f ||
                composition.nlqThreshold[c] < 0.0f ||
                composition.nlqInMax[c] < 0.0f)
                return false;
            settings.nlqValid[c] = composition.nlqValid[c];
            settings.nlqOffset[c] = composition.nlqOffset[c];
            settings.nlqSlope[c] = composition.nlqSlope[c];
            settings.nlqThreshold[c] = composition.nlqThreshold[c];
            settings.nlqInMax[c] = composition.nlqInMax[c];
        }
        for (float value : composition.yccToRgb)
            if (!std::isfinite(value)) return false;
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                settings.yccToRgbRows[row][col] = composition.yccToRgb[row * 3 + col];
        settings.enabled = 1;
        return true;
    };
    const bool elComposable =
        d3d12_ && elRequested && auxiliaryFrame != nullptr && directYuv &&
        fillElSettings(*auxiliaryComposition, elSettings);
    if (elComposable && d3d12_ && d3d12_->CanImportAuxiliary(auxiliaryFrame)) {
        cachedElComposeEnabled_ = true;
        auxiliarySurface = auxiliaryFrame;
    } else if (elComposable &&
        auxiliaryFrame->format == AV_PIX_FMT_YUV420P10LE && auxiliaryFrame->width > 0 && auxiliaryFrame->height > 0) {
        cachedElComposeEnabled_ = true;
        for (UINT i = 0; i < 3; ++i) {
            const auto aw = static_cast<UINT>(i == 0 ? auxiliaryFrame->width : (auxiliaryFrame->width + 1LL) / 2);
            const auto ah = static_cast<UINT>(i == 0 ? auxiliaryFrame->height : (auxiliaryFrame->height + 1LL) / 2);
            if (!auxiliaryFrame->data[i] || auxiliaryFrame->linesize[i] < static_cast<int>(aw * 2u)) {
                cachedElComposeEnabled_ = false;
                break;
            }
            nativePlanes[i + 5] = {auxiliaryFrame->data[i], auxiliaryFrame->linesize[i], aw, ah, 1, DXGI_FORMAT_R16_UINT};
        }
    }
    if (!cachedElComposeEnabled_)
        for (UINT i = 5; i < nativePlanes.size(); ++i) nativePlanes[i] = {};
    if (!cachedElComposeEnabled_) elSettings = ElCompositionSettings{};
    cachedElTransformBlocked_ = elRequested && !cachedElComposeEnabled_;
    if (cachedElTransformBlocked_) {
        dynamicSettings.transformEnabled = 0;
        dynamicSettings.transformDomain = 0;
        cachedTransformEnabled_ = false;
    }
    if (d3d12_) {
        if (!d3d12Frame) {
            const auto planeCount = input.layout == 1 ? 3u : input.layout == 2 ? 2u : 1u;
            for (UINT i = 0; i < planeCount; ++i) {
                const auto w = i == 0 ? uploadWidth :
                    (uploadWidth + (1u << input.chromaWidthShift) - 1) >> input.chromaWidthShift;
                const auto h = i == 0 ? uploadHeight :
                    (uploadHeight + (1u << input.chromaHeightShift) - 1) >> input.chromaHeightShift;
                const auto format = input.layout == 3 ?
                    (input.bitDepth == 32 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT) :
                    input.layout == 0 ? (input.bitDepth <= 8 ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R16G16B16A16_UNORM) :
                    (input.layout == 2 && i == 1 ?
                        (input.bitDepth <= 8 ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R16G16_UNORM) :
                        (input.bitDepth <= 8 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM));
                if (!uploadPlanes[i]) return FFFResult::InvalidArgument;
                nativePlanes[i] = {uploadPlanes[i], uploadLines[i], w, h, 1, format};
            }
        }
        if (dynamicSettings.enabled) nativePlanes[3] = {dynamicCurves.data(), kDynamicCurveLutWidth * sizeof(float),
            kDynamicCurveLutWidth, kDynamicCurveLutRows, 1, DXGI_FORMAT_R32_FLOAT};
        if (dynamicSettings.transformEnabled && nativeLut) {
            constexpr auto n = kColorTransformLutResolution;
            nativePlanes[4] = {transformLutRgba_.data(), n * 4 * sizeof(float), n, n, n,
                DXGI_FORMAT_R32G32B32A32_FLOAT};
        }
        const auto start = std::chrono::steady_clock::now();
        UINT64 bytes = 0;
        // D3D12 的 RTX 超分 / TrueHDR 桥接同样接受 CPU 上传的 4:2:0 NV12/P010
        // （软解或 D3D11VA 回读帧），与 D3D11 的视频处理器输入契约对齐。
        DXGI_FORMAT cpuBridgeFormat = DXGI_FORMAT_UNKNOWN;
        if (!d3d12Frame && input.layout == 2 &&
            input.chromaWidthShift == 1 && input.chromaHeightShift == 1 &&
            !sourceInterlaced_ && frame != nullptr) {
            if (frame->format == AV_PIX_FMT_NV12 && input.bitDepth <= 8)
                cpuBridgeFormat = DXGI_FORMAT_NV12;
            else if (frame->format == AV_PIX_FMT_P010LE && input.bitDepth <= 10)
                cpuBridgeFormat = DXGI_FORMAT_P010;
        }
        const auto hr = d3d12_->UploadPicture(nativePlanes, d3d12Frame ? frame : nullptr, bytes,
            auxiliarySurface, d3d12Frame, cpuBridgeFormat);
        if (FAILED(hr)) return HandleD3D12Error(hr, "D3D12 video upload/import");
        publishedD3D12DirectTelemetry_.store(d3d12_->DirectTelemetry(), std::memory_order_relaxed);
        const auto elapsed = To100ns(std::chrono::steady_clock::now() - start);
        upload100ns_.fetch_add(elapsed, std::memory_order_relaxed);
        uploadCopy100ns_.fetch_add(elapsed, std::memory_order_relaxed);
        uploadCopyBytes_.fetch_add(bytes, std::memory_order_relaxed);
        uploadCount_.fetch_add(1, std::memory_order_relaxed);
        uploadPath_.store(d3d12Frame ? 10u : 9u, std::memory_order_relaxed);
        if (nativePlanes[4].data) uploadedTransform_ = std::move(nativeLut);
    }
    cachedD3D12Auxiliary_ = elSettings;
    cachedD3D12Dynamic_ = dynamicSettings;
    if (elCompositionBuffer_ != nullptr)
        context_->UpdateSubresource(elCompositionBuffer_, 0, nullptr, &elSettings, 0, 0);
    if (dynamicConstants_ != nullptr) {
        context_->UpdateSubresource(dynamicConstants_, 0, nullptr, &dynamicSettings, 0, 0);
        if (dynamicCurveTexture_ != nullptr) {
            context_->UpdateSubresource(dynamicCurveTexture_, 0, nullptr,
                dynamicCurves.data(), kDynamicCurveLutWidth * sizeof(float), 0);
        }
    }
    // Counted from the buffer the shader actually receives, not from the predicate: the
    // gate and the hardware must not be able to disagree about what was reported. A
    // kind-3 frame counts as applied when its table reached the shader: it has no
    // curve, so enabled alone would misreport every transform frame as refused.
    if (hdrState.dynamicMetadata) {
        const bool applied = dynamicSettings.enabled != 0 ||
            dynamicSettings.transformEnabled != 0;
        (applied ? dynamicCurveFramesApplied_
            : dynamicCurveFramesRefused_).fetch_add(1, std::memory_order_relaxed);
    }
    if (!prepareOnly) {
        lastDynamicToneFlags_.store(dynamicSettings.enabled != 0 ? dynamicToneFlags : 0u,
            std::memory_order_relaxed);
        lastDynamicWindowTargetPeakNits_.store(dynamicSettings.enabled != 0
            ? static_cast<std::uint32_t>(std::lround(std::clamp(
                dynamicSettings.windowTargetPeak[0], 0.0f, 10000.0f))) : 0u,
            std::memory_order_relaxed);
    }
    settings.paperWhite = EffectivePaperWhiteNits();
    settings.targetPeak = hdrState.targetPeakNits;
    // Report the size actually uploaded: when adaptive downscale engaged this is the
    // resampled size, and the shader scales from that. Using the original frame size
    // here would make the shader sample a texture it believes is larger than it is.
    settings.sourceWidth = static_cast<float>(uploadWidth);
    settings.sourceHeight = static_cast<float>(uploadHeight);
    settings.outputWidth = static_cast<float>(swapWidth_); settings.outputHeight = static_cast<float>(swapHeight_);
    settings.inputLayout = input.layout;
    settings.sampleScale = input.sampleScale;
    cachedOriginalInputLayout_ = input.layout;
    cachedOriginalSampleScale_ = input.sampleScale;
    const auto maximum = floatRgb ? 1.0f : static_cast<float>((1u << input.bitDepth) - 1u);
    const auto shift = !floatRgb && input.bitDepth > 8 ? input.bitDepth - 8 : 0;
    if (directYuv && !IsFullRange(frame)) {
        settings.yOffset = static_cast<float>(16u << shift) / maximum;
        settings.yScale = maximum / static_cast<float>(219u << shift);
        settings.cOffset = static_cast<float>(128u << shift) / maximum;
        settings.cScale = maximum / static_cast<float>(224u << shift);
    } else {
        settings.yOffset = 0.0f; settings.yScale = 1.0f;
        settings.cOffset = floatRgb ? 0.0f : FullRangeChromaOffset(input.bitDepth);
        settings.cScale = 1.0f;
    }
    YuvCoefficients(frame, source2020, settings.kr, settings.kb);
    // DXGI exposes NV12/P010 processor color spaces with left chroma siting, and that is
    // the phase every decoder/hardware surface without bitstream siting metadata is
    // assumed to follow -- software planes included, so VP and shader A/B paths sample
    // the same phase.
    const auto chromaLocation = frame->chroma_location != AVCHROMA_LOC_UNSPECIFIED
        ? frame->chroma_location
        : IsJpegFullRangeFormat(static_cast<AVPixelFormat>(frame->format)) ? AVCHROMA_LOC_CENTER
        : (input.chromaWidthShift || input.chromaHeightShift) ? AVCHROMA_LOC_LEFT : AVCHROMA_LOC_UNSPECIFIED;
    ResolveChromaOffset(frame, input, chromaLocation,
        settings.chromaOffsetX, settings.chromaOffsetY);
    // A still image that is being enlarged (its fitted destination is larger than the
    // source) switches SampleVideo to pixel-block sampling so the picture keeps its
    // own pixel grid. Shrinking one still needs the smoothing kernel, so the flag is
    // only set when the destination actually exceeds the source.
    settings.imageModeX = 0.0f;
    sourceColorSpace_ = frame->colorspace;
    sourceChromaLocation_ = chromaLocation;
    sourceFullRange_ = IsFullRange(frame);
    sourceInterlaced_ = (frame->flags & AV_FRAME_FLAG_INTERLACED) != 0;
    cachedVideoSettings_ = settings;
    sourceLimitedToNativeSize_ = limitToNativeSize;
    sourceCoverArt_ = coverArt;
    sourceImageMode_ = imageMode;
    PublishSourceGeometry();
    if (prepareOnly) return FFFResult::Success;
    hasCachedVideo_ = true;
    videoGeneration_.fetch_add(1);
    // docs/111 D-01: stamp the epoch at the moment the texture actually receives this
    // frame's pixels. A seek that lands afterwards bumps the epoch and invalidates
    // exactly this content -- the case the old build kept presenting.
    cachedFrameEpoch_.store(presentationEpoch_.load(std::memory_order_acquire),
        std::memory_order_release);
    cachedFramePts_.store(frame->pts, std::memory_order_relaxed);
    if (coverArt && !d3d12_) RequestCoverBackdropRender();
    {
        std::lock_guard lock(timedTextMutex_);
        if (!timedTextThread_.joinable()) {
            timedTextThreadStop_ = false;
            timedTextThreadRunning_ = true;
            timedTextThread_ = std::thread(&PlayerVideoRenderer::TimedTextThread, this);
        } else {
            timedTextThreadRunning_ = true;
        }
        ++presentationGeneration_;
    }
    deviceLock.unlock();
    timedTextCondition_.notify_one();
    return FFFResult::Success;
}

bool PlayerVideoRenderer::InteractiveViewActive() const noexcept {
    // A still-image gesture (wheel zoom / drag pan / double-click fit) issues a
    // Redraw() per timer sample. Holding a short low-latency window around the
    // last request lets the presenter skip its cadence hold and submit the flip
    // without waiting for a vblank, so each intermediate state reaches the swap
    // chain inside the same 8 ms tick. It expires 250 ms after the last request,
    // with no host-side engage/release to leak into video pacing.
    // Only a chain created with ALLOW_TEARING can honour an off-vblank flip.
    // On a fixed-refresh desktop the flag is absent and Present(0,0) is still
    // composited by DWM on a vblank: an ungated window bought no latency win and
    // instead filled the frame-latency queue (measured 23/46/66 ms spikes, vs
    // the stable 13.9-17.1 ms baseline). Gate the whole path on the capability
    // so such hosts keep the vblank-clamped cadence exactly as before.
    if (!swapAllowTearing_) return false;
    // Same benign cross-thread read as the other source flags in DrawCachedVideo:
    // sourceImageMode_ only changes when a new medium is opened, and a stale
    // answer here costs at most one off-vblank flip. It also keeps a lingering
    // gesture window from following a still image into the next video.
    if (!sourceImageMode_) return false;
    const auto last = lastInteractiveRedrawQpc_.load(std::memory_order_acquire);
    if (last <= 0) return false;
    const auto elapsed = QpcNowValue() - last;
    return elapsed >= 0 && elapsed < QpcTicks() / 4;
}

FFFResult PlayerVideoRenderer::Redraw() noexcept {
    if (sourceImageMode_)
        lastInteractiveRedrawQpc_.store(QpcNowValue(), std::memory_order_release);
    {
        std::lock_guard deviceLock(deviceMutex_);
        if (!hasCachedVideo_ || window_ == nullptr) return FFFResult::Success;
        // The presenter owns presentMutex_ across the flip. Blocking the UI
        // thread here for a whole vblank is what made wheel/timer samples drop.
        // PresentTimedText re-checks (and creates) the chain itself, so a failed
        // try_lock is safe: the generation bump below is the wake-up that keeps
        // the newest view state from being lost.
        std::unique_lock presentLock(presentMutex_, std::try_to_lock);
        if (presentLock.owns_lock()) {
            const auto chainResult = EnsureSwapChain(sourceWidth_, sourceHeight_, sourceBitDepth_);
            if (chainResult != FFFResult::Success) return chainResult;
        }
    }
    {
        std::lock_guard lock(timedTextMutex_);
        if (!timedTextThread_.joinable()) {
            timedTextThreadStop_ = false; timedTextThreadRunning_ = true;
            timedTextThread_ = std::thread(&PlayerVideoRenderer::TimedTextThread, this);
        }
        ++presentationGeneration_;
    }
    timedTextCondition_.notify_one();
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::PresentAfterBind() noexcept {
    // Same lock order as the presenter thread: deviceMutex_ then presentMutex_,
    // with deviceMutex_ released across the actual Present so an upload from the
    // playback worker is never stalled behind it.
    std::unique_lock deviceLock(deviceMutex_);
    if (window_ == nullptr) return FFFResult::Success;
    std::unique_lock presentLock(presentMutex_);
    const auto chainResult = EnsureSwapChain(hasCachedVideo_ ? sourceWidth_ : 1,
        hasCachedVideo_ ? sourceHeight_ : 1, hasCachedVideo_ ? sourceBitDepth_ : 8);
    if (chainResult != FFFResult::Success || swapChain_ == nullptr) return chainResult;
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> backBufferTarget;
    if (d3d12_) {
        const auto submitted = SubmitD3D12Frame();
        if (submitted != FFFResult::Success) return submitted;
    } else {
        const auto targetResult = AcquireBackBufferTarget(
            backBuffer.GetAddressOf(), backBufferTarget.GetAddressOf());
        if (targetResult != FFFResult::Success) return targetResult;
        if (hasCachedVideo_) {
            // Present path: this blit feeds a bind-time repaint flip. It runs off the
            // presenter thread (the worker/bind thread), which the contract guard degrades
            // with a trace rather than rejects -- this one-shot repaint is the known exception.
            const auto drawResult = DrawCachedVideo(backBufferTarget.Get(), /*forPresent=*/true);
            if (drawResult != FFFResult::Success) return drawResult;
        } else {
            // No frame was ever rendered into this window (headless open dropped
            // them all). One black frame is strictly better than a window with no
            // swap chain at all: it proves the chain works, gives the text layers a
            // real canvas to size themselves against, and is superseded by the next
            // decoded frame.
            constexpr float black[] = {0, 0, 0, 1};
            context_->ClearRenderTargetView(backBufferTarget.Get(), black);
        }
        context_->OMSetRenderTargets(0, nullptr, nullptr);
    }
    ComPtr<IDXGISwapChain4> retainedChain = swapChain_;
    const auto generation = videoGeneration_.load();
    deviceLock.unlock();
    const auto result = PresentCurrentFrame(retainedChain.Get(), generation);
    retainedChain.Reset();
    backBufferTarget.Reset();
    backBuffer.Reset();
    return result;
}

void PlayerVideoRenderer::ReleaseCoverBackdropResources() noexcept {
    if (d2dContext_ != nullptr) d2dContext_->SetTarget(nullptr);
    if (coverBackdropBlurEffect_ != nullptr) {
        coverBackdropBlurEffect_->SetInput(0, nullptr);
        coverBackdropBlurEffect_->Release(); coverBackdropBlurEffect_ = nullptr;
    }
    ReleaseCom(d2dCoverBackdropTarget_);
    ReleaseCom(d2dCoverBackdropSource_);
    ReleaseCom(coverBackdropSourceTarget_);
    ReleaseCom(coverBackdropSourceTexture_);
    ReleaseCom(coverBackdropView_);
    ReleaseCom(coverBackdropTexture_);
    coverBackdropWidth_ = coverBackdropHeight_ = 0;
    coverBackdropVideoGeneration_ = 0;
    coverBackdropAppliedBlurSettingsGeneration_ = 0;
}

FFFResult PlayerVideoRenderer::EnsureCoverBackdropResources() noexcept {
    if (device_ == nullptr || sourceWidth_ == 0 || sourceHeight_ == 0)
        return FFFResult::InvalidState;
    const auto blurSettingsGeneration =
        coverBackdropBlurSettingsGeneration_.load(std::memory_order_acquire);
    const auto downsampleFactor = std::max(1u,
        coverBackdropDownsampleFactor_.load(std::memory_order_acquire));
    const auto cacheSize = CalculateCoverBackdropCacheSize(
        sourceWidth_, sourceHeight_, downsampleFactor);
    const auto width = cacheSize.width;
    const auto height = cacheSize.height;
    if (width == 0 || height == 0) return FFFResult::InvalidState;
    // Keep source-relative cache sizing and FP16 values above 1.0 for HDR blur.
    const auto format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (coverBackdropTexture_ != nullptr && width == coverBackdropWidth_ &&
        height == coverBackdropHeight_ &&
        blurSettingsGeneration == coverBackdropAppliedBlurSettingsGeneration_)
        return FFFResult::Success;

    ReleaseCoverBackdropResources();
    D3D11_TEXTURE2D_DESC description{};
    description.Width = width; description.Height = height;
    description.MipLevels = description.ArraySize = 1;
    description.Format = format; description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&description, nullptr,
            &coverBackdropSourceTexture_)) ||
        FAILED(device_->CreateRenderTargetView(coverBackdropSourceTexture_, nullptr,
            &coverBackdropSourceTarget_)) ||
        FAILED(device_->CreateTexture2D(&description, nullptr, &coverBackdropTexture_)) ||
        FAILED(device_->CreateShaderResourceView(coverBackdropTexture_, nullptr,
            &coverBackdropView_))) {
        ReleaseCoverBackdropResources();
        SetError("Could not create the blurred cover backdrop resources.");
        return FFFResult::DeviceFailure;
    }
    const auto d2dResult = EnsureD2DContext();
    if (d2dResult != FFFResult::Success) {
        ReleaseCoverBackdropResources();
        return d2dResult;
    }
    const auto properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(format, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    ComPtr<IDXGISurface> sourceSurface;
    ComPtr<IDXGISurface> targetSurface;
    if (FAILED(coverBackdropSourceTexture_->QueryInterface(IID_PPV_ARGS(&sourceSurface))) ||
        FAILED(coverBackdropTexture_->QueryInterface(IID_PPV_ARGS(&targetSurface))) ||
        FAILED(d2dContext_->CreateBitmapFromDxgiSurface(sourceSurface.Get(), &properties,
            &d2dCoverBackdropSource_)) ||
        FAILED(d2dContext_->CreateBitmapFromDxgiSurface(targetSurface.Get(), &properties,
            &d2dCoverBackdropTarget_)) ||
        FAILED(d2dContext_->CreateEffect(CLSID_D2D1GaussianBlur,
            &coverBackdropBlurEffect_))) {
        ReleaseCoverBackdropResources();
        SetError("Could not create the LakeUI Gaussian cover backdrop resources.");
        return FFFResult::DeviceFailure;
    }
    coverBackdropBlurEffect_->SetInput(0, d2dCoverBackdropSource_);
    // LakeUI converts repeated box-blur radius to a single Gaussian sigma.
    const auto configuredRadius = std::bit_cast<float>(
        coverBackdropBlurRadiusBits_.load(std::memory_order_acquire));
    const auto configuredPasses =
        coverBackdropBlurPasses_.load(std::memory_order_acquire);
    const auto cacheScale = std::max(
        static_cast<float>(sourceWidth_) / static_cast<float>(width),
        static_cast<float>(sourceHeight_) / static_cast<float>(height));
    const auto radius = configuredRadius / std::max(cacheScale, 1.0f);
    const auto sigma = std::sqrt(static_cast<float>(std::max(1u, configuredPasses))) *
        radius / std::sqrt(3.0f);
    coverBackdropBlurEffect_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION,
        std::max(0.1f, sigma));
    coverBackdropBlurEffect_->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION,
        D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
    coverBackdropBlurEffect_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE,
        D2D1_BORDER_MODE_HARD);
    coverBackdropWidth_ = width; coverBackdropHeight_ = height;
    coverBackdropAppliedBlurSettingsGeneration_ = blurSettingsGeneration;
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::RenderCoverBackdropCache() noexcept {
    if (!sourceCoverArt_ || !hasCachedVideo_) return FFFResult::Success;
    const auto resourceResult = EnsureCoverBackdropResources();
    if (resourceResult != FFFResult::Success) return resourceResult;
    const auto videoGeneration = videoGeneration_.load(std::memory_order_acquire);
    if (coverBackdropVideoGeneration_ == videoGeneration) return FFFResult::Success;
    const auto sourceResult = DrawWithShader(coverBackdropSourceTarget_, 0.0f, 0.0f,
        static_cast<float>(coverBackdropWidth_), static_cast<float>(coverBackdropHeight_),
        CoverBackdropEffect);
    if (sourceResult != FFFResult::Success) return sourceResult;

    d2dContext_->SetTarget(d2dCoverBackdropTarget_);
    d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
    d2dContext_->BeginDraw();
    d2dContext_->Clear(D2D1::ColorF(0, 0));
    if (coverBackdropBlurPasses_.load(std::memory_order_acquire) > 0)
        d2dContext_->DrawImage(coverBackdropBlurEffect_);
    else
        d2dContext_->DrawImage(d2dCoverBackdropSource_);
    const auto blurResult = d2dContext_->EndDraw();
    d2dContext_->SetTarget(nullptr);
    if (FAILED(blurResult)) {
        SetError("LakeUI Gaussian cover backdrop rendering failed.");
        return FFFResult::DeviceFailure;
    }
    coverBackdropVideoGeneration_ = videoGeneration;
    return FFFResult::Success;
}

PlayerVideoRenderer::CoverBackdropRenderResult
PlayerVideoRenderer::TryRenderCoverBackdropCache() noexcept {
    if (playbackWorkPending_.load(std::memory_order_acquire) != 0)
        return CoverBackdropRenderResult::Deferred;
    std::unique_lock deviceLock(deviceMutex_, std::try_to_lock);
    if (!deviceLock.owns_lock()) return CoverBackdropRenderResult::Deferred;
    if (playbackWorkPending_.load(std::memory_order_acquire) != 0)
        return CoverBackdropRenderResult::Deferred;
    const auto wasReady = coverBackdropTexture_ != nullptr &&
        coverBackdropVideoGeneration_ == videoGeneration_.load(std::memory_order_acquire) &&
        coverBackdropAppliedBlurSettingsGeneration_ ==
            coverBackdropBlurSettingsGeneration_.load(std::memory_order_acquire);
    const auto result = RenderCoverBackdropCache();
    if (result != FFFResult::Success) return CoverBackdropRenderResult::Failed;
    const auto ready = sourceCoverArt_ && coverBackdropTexture_ != nullptr &&
        coverBackdropVideoGeneration_ == videoGeneration_.load(std::memory_order_acquire);
    deviceLock.unlock();
    if (ready && !wasReady) {
        {
            std::lock_guard lock(timedTextMutex_);
            ++presentationGeneration_;
        }
        timedTextCondition_.notify_one();
    }
    return CoverBackdropRenderResult::Complete;
}

void PlayerVideoRenderer::RequestCoverBackdropRender(const bool force) noexcept {
    if (activeBackend_.load(std::memory_order_acquire) == 1) return;
    try {
        {
            std::lock_guard lock(coverBackdropThreadMutex_);
            if (coverBackdropThreadStop_) return;
            if (coverBackdropRequestPending_ && !force) return;
            coverBackdropRequestPending_ = true;
            ++coverBackdropRequestGeneration_;
            if (!coverBackdropThread_.joinable()) {
                coverBackdropThreadStop_ = false;
                coverBackdropThread_ = std::thread(
                    &PlayerVideoRenderer::CoverBackdropThread, this);
            }
        }
        coverBackdropCondition_.notify_one();
    } catch (...) {
        std::lock_guard lock(coverBackdropThreadMutex_);
        coverBackdropRequestPending_ = false;
        SetError("Could not start the deferred cover backdrop renderer.");
    }
}

void PlayerVideoRenderer::CoverBackdropThread() noexcept {
    FFFThreadNaming::SetCurrentThreadName("FFF.Player.CoverBackdrop");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::uint64_t observedRequest = 0;
    for (;;) {
        std::uint64_t request = 0;
        {
            std::unique_lock lock(coverBackdropThreadMutex_);
            coverBackdropCondition_.wait(lock, [this, &observedRequest] {
                return coverBackdropThreadStop_ ||
                    coverBackdropRequestGeneration_ != observedRequest;
            });
            if (coverBackdropThreadStop_) return;
            request = coverBackdropRequestGeneration_;
            const auto changed = coverBackdropCondition_.wait_for(lock,
                std::chrono::milliseconds(120), [this, request] {
                    return coverBackdropThreadStop_ ||
                        coverBackdropRequestGeneration_ != request;
                });
            if (coverBackdropThreadStop_) return;
            if (changed) continue;
        }
        for (;;) {
            const auto result = TryRenderCoverBackdropCache();
            if (result != CoverBackdropRenderResult::Deferred) {
                {
                    std::lock_guard lock(coverBackdropThreadMutex_);
                    observedRequest = request;
                    if (coverBackdropRequestGeneration_ == request)
                        coverBackdropRequestPending_ = false;
                }
                if (result == CoverBackdropRenderResult::Failed)
                    RequestRecoveryIfDeviceLost();
                break;
            }
            std::unique_lock lock(coverBackdropThreadMutex_);
            const auto changed = coverBackdropCondition_.wait_for(lock,
                std::chrono::milliseconds(16), [this, request] {
                    return coverBackdropThreadStop_ ||
                        coverBackdropRequestGeneration_ != request;
                });
            if (coverBackdropThreadStop_) return;
            if (changed) break;
        }
    }
}

void PlayerVideoRenderer::StopCoverBackdropThread() noexcept {
    {
        std::lock_guard lock(coverBackdropThreadMutex_);
        coverBackdropThreadStop_ = true;
    }
    coverBackdropCondition_.notify_all();
    if (coverBackdropThread_.joinable()) coverBackdropThread_.join();
    std::lock_guard lock(coverBackdropThreadMutex_);
    coverBackdropThreadStop_ = false;
    coverBackdropRequestPending_ = false;
}

FFFResult PlayerVideoRenderer::DrawCoverBackdrop(ID3D11RenderTargetView* target) noexcept {
    if (target == nullptr || context_ == nullptr) return FFFResult::InvalidArgument;
    // Keep the last completed cache visible while a newer frame or blur
    // configuration is being rendered in the deferred worker. The video
    // frame must never flash to a plain black backdrop just because the newer
    // cache has not finished yet.
    if (coverBackdropTexture_ == nullptr || coverBackdropView_ == nullptr ||
        coverBackdropWidth_ == 0 || coverBackdropHeight_ == 0) {
        RequestCoverBackdropRender();
        return FFFResult::Success;
    }

    constexpr float blendFactor[] = {0, 0, 0, 0};
    context_->OMSetRenderTargets(1, &target, nullptr);
    context_->OMSetBlendState(nullptr, blendFactor, UINT_MAX);
    const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(swapWidth_),
        static_cast<float>(swapHeight_), 0.0f, 1.0f};
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_, nullptr, 0);
    context_->PSSetShader(coverBackdropPixelShader_, nullptr, 0);
    const auto sourceWidth = cachedVideoSettings_.sourceWidth;
    const auto sourceHeight = cachedVideoSettings_.sourceHeight;
    const auto outputWidth = cachedVideoSettings_.outputWidth;
    const auto outputHeight = cachedVideoSettings_.outputHeight;
    cachedVideoSettings_.sourceWidth = static_cast<float>(coverBackdropWidth_);
    cachedVideoSettings_.sourceHeight = static_cast<float>(coverBackdropHeight_);
    cachedVideoSettings_.outputWidth = static_cast<float>(swapWidth_);
    cachedVideoSettings_.outputHeight = static_cast<float>(swapHeight_);
    cachedVideoSettings_.colorMode = ShaderColorMode();
    cachedVideoSettings_.reserved =
        coverBackdropTintArgb_.load(std::memory_order_acquire);
    context_->UpdateSubresource(constants_, 0, nullptr, &cachedVideoSettings_, 0, 0);
    context_->PSSetConstantBuffers(0, 1, &constants_);
    context_->PSSetSamplers(0, 1, &sampler_);
    ID3D11ShaderResourceView* views[] = {coverBackdropView_, nullptr, nullptr};
    context_->PSSetShaderResources(0, ARRAYSIZE(views), views);
    context_->Draw(3, 0);
    ID3D11ShaderResourceView* nullViews[] = {nullptr, nullptr, nullptr};
    context_->PSSetShaderResources(0, ARRAYSIZE(nullViews), nullViews);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    cachedVideoSettings_.sourceWidth = sourceWidth;
    cachedVideoSettings_.sourceHeight = sourceHeight;
    cachedVideoSettings_.outputWidth = outputWidth;
    cachedVideoSettings_.outputHeight = outputHeight;
    return FFFResult::Success;
}

// ---- Presentation-policy toggle (exported as FFF3FP_SetPresentConfig) ----
FFFResult PlayerVideoRenderer::SetPresentConfig(const bool enableTearing) noexcept {
    // Preference only: the chain already carries DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING
    // when the adapter supports it, so no chain recreation is needed, and the request
    // outlives the next creation because it is stored apart from that capability.
    // Takes effect on the next Present.
    tearingRequested_.store(enableTearing, std::memory_order_release);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::SetVrrEnabled(const bool enable) noexcept {
    // Capability gate: probe NVAPI + OS for the window's monitor first. The gate rejects
    // ONLY an explicit possible=0 (panel reports it is not VRR-capable). A missing/unknown
    // capability stays fail-open so a user who just enabled G-SYNC is not locked out by a
    // stale enabled bit; the classification in QueryPresentPacing keeps the evidence visible.
    ProbeVrrCapabilityLocked();
    if (vrrCapabilityKnown_.load(std::memory_order_acquire) &&
        !vrrPossible_.load(std::memory_order_acquire)) {
        // Fixed-refresh panel: keep the Present(1,0) path, do not tear.
        OutputDebugStringA("3FP: VRR rejected: panel reports possible=0.\n");
        if (enable)
            NoteRendererDiagnostic(RendererNoticeVrrRejected,
                "VRR 未启用：显示器报告不支持可变刷新率");
        vrrRequested_.store(false, std::memory_order_release);
        return FFFResult::Success;
    }
    vrrRequested_.store(enable, std::memory_order_release);
    return FFFResult::Success;
}

void PlayerVideoRenderer::ProbeVrrCapabilityLocked() noexcept {
    VrrCapabilitySnapshot snap = ProbeVrrCapability(window_);
    if (ResolveVrrForceActive()) {
        snap.known = true; snap.possible = true; snap.requested = true;
        snap.enabled = true; snap.inVrrMode = true;
        snap.osVrrKnown = true; snap.osVrrOn = true;
    }
    vrrCapabilityKnown_.store(snap.known, std::memory_order_release);
    vrrPossible_.store(snap.possible, std::memory_order_release);
    vrrRequestedDriver_.store(snap.requested, std::memory_order_release);
    vrrEnabledDriver_.store(snap.enabled, std::memory_order_release);
    vrrInVrrMode_.store(snap.inVrrMode, std::memory_order_release);
    osVrrKnown_.store(snap.osVrrKnown, std::memory_order_release);
    osVrrOn_.store(snap.osVrrOn, std::memory_order_release);
}

std::uint32_t PlayerVideoRenderer::ClassifyVrrState() const noexcept {
    // Order matters: unknown first, then explicit unsupported, then OS gate, then driver gate.
    if (!vrrCapabilityKnown_.load(std::memory_order_acquire)) return FFF3FP_VRR_STATE_UNKNOWN;
    if (!vrrPossible_.load(std::memory_order_acquire)) return FFF3FP_VRR_STATE_UNSUPPORTED;
    if (osVrrKnown_.load(std::memory_order_acquire) && !osVrrOn_.load(std::memory_order_acquire))
        return FFF3FP_VRR_STATE_OS_OFF;
    if (!vrrRequestedDriver_.load(std::memory_order_acquire) ||
        !vrrEnabledDriver_.load(std::memory_order_acquire))
        return FFF3FP_VRR_STATE_DRIVER_OFF;
    if (vrrEnabledDriver_.load(std::memory_order_acquire) &&
        vrrInVrrMode_.load(std::memory_order_acquire))
        return FFF3FP_VRR_STATE_ACTIVE;
    return FFF3FP_VRR_STATE_DRIVER_OFF;
}

std::uint32_t PlayerVideoRenderer::VrrState() const noexcept {
    return ClassifyVrrState();
}

void PlayerVideoRenderer::UpdateVrrWatchdog(const std::int64_t syncRefreshCount,
    const std::int64_t presentCount) noexcept {
    // One-way downgrade: if already tripped, never re-upgrade from the count stream.
    if (!vrrWatchdogEnabled_.load(std::memory_order_acquire)) return;
    if (vrrWatchdogDowngraded_.load(std::memory_order_acquire)) return;
    // Only the Active state has an off-vblank path to protect; OsOff/DriverOff/Unknown are
    // already on Present(1,0), so the watchdog has nothing to downgrade there.
    if (ClassifyVrrState() != FFF3FP_VRR_STATE_ACTIVE) {
        watchdogLastSync_ = syncRefreshCount;
        watchdogLastPresent_ = presentCount;
        return;
    }
    if (watchdogLastSync_ < 0) {
        watchdogLastSync_ = syncRefreshCount;
        watchdogLastPresent_ = presentCount;
        return;
    }
    const std::int64_t dSync = syncRefreshCount - watchdogLastSync_;
    const std::int64_t dPresent = presentCount - watchdogLastPresent_;
    watchdogLastSync_ = syncRefreshCount;
    watchdogLastPresent_ = presentCount;
    // Count-ratio health gate. On this driver junk streams report dSync ~65.6M while dPresent
    // is ~4600; that falls far outside the [0, 4x] window and must be skipped, never allowed
    // to trip the downgrade. An unhealthy sample resets the streak and keeps both last counts.
    if (dPresent <= 0 || dSync < 0 || dSync > 4 * dPresent) {
        watchdogStreak_ = 0;
        return;
    }
    // Main verdict: refresh runs >1.5x ahead of the presents (not following). Second verdict:
    // refresh stalled (dSync == 0). Both require a healthy sample; 60 consecutive bad
    // windows downgrade one-way to Present(1,0). This is best-effort, not an authoritative
    // VRR verdict.
    const bool stalled = dSync <= 0;
    const bool ahead = 2 * dSync > 3 * dPresent;
    if (stalled || ahead) {
        if (++watchdogStreak_ >= 60) {
            vrrWatchdogDowngraded_.store(true, std::memory_order_release);
            OutputDebugStringA("3FP: VRR watchdog downgraded to Present(1,0): refresh not following over 60 presents.\n");
            NoteRendererDiagnostic(RendererNoticeVrrDowngraded,
                "VRR 已降级：刷新率连续未跟随呈现，恢复固定刷新率呈现");
        }
    } else {
        watchdogStreak_ = 0;
    }
}

// ---- Presentation pacing ceiling (exported as FFF3FP_GetPresentPacingStatus) ----
//
// This layer produces one number and nothing else:
//     bound = min(declared panel refresh rate, per-media frame-rate ceiling),
//             raised back up to a visible layer's requested rate (still ≤ panel)
// and apart from that layer-request raise it only ever holds the presenter back. Both
// ceiling halves are needed:
//   * content < panel (60 fps on 144 Hz) -- the panel would accept 144 flips, and flipping
//     more often than the source changes picture only re-scan-outs the same frame, so the
//     content rate is the useful limit;
//   * content > panel (240 fps on 144 Hz) -- the panel cannot show more than its own rate,
//     so the panel is the limit and the surplus is dropped upstream by the session's
//     existing lateness rule.
// Expressed as a period this is simply "the longer of the two periods", which is the interval
// the presenter schedules its next flip over. Choosing *which* refresh a flip lands on was a
// second system on top of that (a calibrated grid, a Bresenham carry, a lead and a wait); it
// is gone -- see the header note on FrameRateBoundHz for the two measurements that killed it,
// and what is left of its readings below.
double PlayerVideoRenderer::DisplayCadenceHz() const noexcept {
    // presentationFrameRate_ is atomic; reading it without timedTextMutex_ is safe.
    // A one-frame-stale rate only shifts the classification threshold, not the
    // presentation.
    //
    // The calibrated value (measuredRefreshHz_) is deliberately NOT used here any more, even
    // though it is still measured. Two reasons, both from this machine:
    //   * it is self-referential once variable refresh is on -- the panel paces itself to the
    //     flips we submit, so the "panel rate" it reports *is* the content rate, and
    //     min(panel, content) would then be min(content, content): the ceiling would follow
    //     whatever it is supposed to be limiting.
    //   * the session reads this number to split two discard buckets (PlayerSession's
    //     display-rate vs pipeline-lateness test), and the adaptive-downscale policy is fed
    //     only the pipeline bucket. A content-shaped panel rate would misfile panel-limited
    //     discards as a decode bottleneck and start resampling picture size to fix something
    //     the panel owns.
    // EnumDisplaySettings' declared value cannot go self-referential, and PublishPacingStatus
    // re-reads it when the panel's mode changes mid-session, which is what made it usable as
    // the only panel half.
    return static_cast<double>(presentationFrameRate_.load(std::memory_order_acquire));
}

double PlayerVideoRenderer::FrameRateBoundHz() const noexcept {
    const auto panelHz = DisplayCadenceHz();
    const auto ceilingHz = mediaCeilingHz_.load(std::memory_order_acquire);
    const auto paceHz = paceFloorHz_.load(std::memory_order_acquire);
    // The per-media ceiling, not the per-frame period: contentPeriod100ns_ is now read only by
    // the hold-band scoring and the discard bucketing. Feeding a variable-frame-rate source's
    // frame-by-frame period into the ceiling made the ceiling itself stutter frame to frame.
    auto bound = ceilingHz <= 0.0 ? panelHz : std::min(panelHz, ceilingHz);
    // The media ceiling bounds how often the *picture* changes; a visible animated
    // layer (danmaku) still owes flips at its own requested rate even when the source
    // is slower. Raise the bound back up to that request, capped by the declared panel
    // rate only (panelHz is never raised by a layer target) -- the ceiling must not
    // swallow a floor the host asked for, and the floor must not exceed what the panel
    // can scan out. Video frames do not wait on this number (they bypass it while
    // !paceEngaged), so the extra flips are overlay-only re-compositions of the
    // already-presented picture.
    if (const auto layerTargetHz = timedTextLayerTargetHz_.load(std::memory_order_acquire);
        layerTargetHz > 0.0f)
        bound = std::max(bound, std::min(panelHz, static_cast<double>(layerTargetHz)));
    // 拖动时减少重复合成的开销，视频仍按自己的时间戳提交，不丢弃待显示的电影帧。
    if (interactiveMove_.load(std::memory_order_acquire)) bound = std::min(bound, 60.0);
    // The adaptive pace floor caps the bound from below: the session sets it when the
    // pipeline falls behind the media clock, and holding every flip one floor-period
    // out is what presents every picture at a slower cadence (which a variable-refresh
    // panel follows as a lower refresh rate) instead of discarding late pictures.
    if (paceHz > 0.0 && (bound <= 0.0 || paceHz < bound)) bound = paceHz;
    // TODO(LFC): Low-frame-rate compensation is deliberately NOT implemented here. Revisit
    // only after enabled=1 and 24/25/30 fps measurements show no 2x/3x driver repeat and no
    // panel floor lock. If the driver already LFCs, the application must NOT repeat frames
    // on top of it (double repetition); the floor clamp / repeat-present path lives behind
    // that mutual-exclusion check.
    return bound;
}

void PlayerVideoRenderer::SetContentFramePeriod100ns(const std::int64_t period100ns) noexcept {
    contentPeriod100ns_.store(period100ns > 0 ? period100ns : 0, std::memory_order_release);
}

void PlayerVideoRenderer::SetMediaFrameRateCeilingHz(const double ceilingHz) noexcept {
    mediaCeilingHz_.store(ceilingHz > 0.0 ? ceilingHz : 0.0, std::memory_order_release);
}

void PlayerVideoRenderer::SetPresentPaceFloorHz(const double paceHz) noexcept {
    paceFloorHz_.store(paceHz > 0.0 ? paceHz : 0.0, std::memory_order_release);
}

// 只上抬、永不回落的那个方向。必需，不是保险：`r_frame_rate` 在 MPEG-TS 上会**偏低**
// （解容器没有索引，按流头采样），本机实测 `12b_vfr_20then40.ts` 的 r=20/1、
// av_guess=20/1，而后半段真是 40fps（无窗口电池读到 [2.60s@20.0Hz][1.88s@40.0Hz]）。
// 危害的边界由消融划清（docs/03 §A12）：不上抬时**报出去的上限是假的**，而视频翻帧并不会
// 被它掐住（有 new picture 时 presenter 不等排程，实测后半段仍 40.1Hz、丢弃 0）；这条真正
// 保护的读数与"没有新画面时那条覆盖层排程"。所以钳视频不是它的职责——那样只能靠丢真帧兑现。
void PlayerVideoRenderer::RaiseMediaFrameRateCeilingHz(const double ceilingHz) noexcept {
    if (ceilingHz <= 0.0) return;
    auto current = mediaCeilingHz_.load(std::memory_order_acquire);
    while (ceilingHz > current &&
        !mediaCeilingHz_.compare_exchange_weak(current, ceilingHz,
            std::memory_order_release, std::memory_order_acquire)) {
    }
}

double PlayerVideoRenderer::MediaFrameRateCeilingHz() const noexcept {
    return mediaCeilingHz_.load(std::memory_order_acquire);
}

PlayerVideoRenderer::PresentPacingStatus PlayerVideoRenderer::QueryPresentPacing() const noexcept {
    PresentPacingStatus status;
    status.declaredRefreshHz = static_cast<float>(declaredRefreshHz_.load(std::memory_order_acquire));
    status.measuredRefreshHz = static_cast<float>(measuredRefreshHz_.load(std::memory_order_acquire));
    // Derived here rather than stored, so the reading can never disagree with the rule:
    // a cached bound would be one more thing that can go stale between a media change and
    // the next flip.
    status.frameRateBoundHz = static_cast<float>(FrameRateBoundHz());
    status.gridLocked = gridLocked_.load(std::memory_order_acquire);
    status.pacingBypass = pacingBypass_.load(std::memory_order_acquire);
    status.lastSlotError100ns = lastSlotError100ns_.load(std::memory_order_acquire);
    status.holdSampled = holdSampled_.load(std::memory_order_acquire);
    status.holdWithinRounding = holdWithinRounding_.load(std::memory_order_acquire);
    status.holdWorstDeviationRefreshes = holdWorstDeviation_.load(std::memory_order_acquire);
    status.neverCompositedPresents = neverCompositedPresents_.load(std::memory_order_acquire);
    status.vrrState = ClassifyVrrState();
    return status;
}

void PlayerVideoRenderer::PublishPacingStatus() noexcept {
    // Presenter thread, called by TimedTextThread after releasing timedTextMutex_. The
    // declared rate is an atomic, so the display query below must not make status/layer
    // APIs wait on that lock. The atomics still describe the presenter cadence.
    const auto frequency = QpcTicks();
    const auto nowQpc = QpcNowValue();
    // 声明刷新率要能自己变新鲜。输出窗口是宿主的 HWND，内核没有它的 wndproc，也不去
    // subclass 或注册什么，所以用"漂移当触发器 + 翻帧当节拍"：用户在 Windows 设置里把面板
    // 从 144 调到 60 时，窗口和交换链都没动，而重取声明值原本只发生在四个站点
    // (SetWindow / 换窗 / EnsureSwapChain / 图层变更)，播放中的会话就会带着一个过期的
    // 面板率一路跑到停——上限的那一半因此是错的。标定值与声明值差过 5% 即视为声明值可能
    // 已经过期，一秒最多重取一次（这条只是限流，用的就是循环已有的时间点，不新加定时器）。
    // 标定值为 0 时不重取：它表示序列尚未标定或刚被 DXGI 判为 disjoint，不是"声明值可能变了"；
    // 播放中每秒 EnumDisplaySettingsExW 反而会让帧统计一直重启，把 measured 永久钉在 0。
    // 换显示器仍由上面的 MonitorFromWindow 分支立即处理。
    // window_ 在这里不加锁读，与 :4485 那条已有的写路径同一口径；指针短暂过期最多是拿
    // 邻近显示器重取一次，而 DetectDisplayRefreshRate 自己对 null 返回 60。
    // 同一 HWND 被拖到另一块显示器时 MonitorFromWindow 会换值；这里先把声明刷新率
    // 刷新到新输出，EnsureSwapChain 每次链决策会直接重查并重建链，不需要 subclass。
    if (nowQpc - pacingPollQpc_ >= frequency) {
        pacingPollQpc_ = nowQpc;
        // Periodic VRR capability reprobe (~2 s): a user who enables G-SYNC / the OS VRR
        // toggle after playback starts, or a display-mode/monitor change, reclassifies the
        // state. OFF -> Active then re-engages Present(0,ALLOW_TEARING) on the next frame;
        // the watchdog downgrade stays one-way and is not undone here.
        if (nowQpc - vrrProbeQpc_ >= 2 * frequency) {
            const std::uint32_t stateBefore = ClassifyVrrState();
            ProbeVrrCapabilityLocked();
            vrrProbeQpc_ = nowQpc;
            const std::uint32_t stateAfter = ClassifyVrrState();
            if (stateBefore != stateAfter && stateAfter == FFF3FP_VRR_STATE_ACTIVE) {
                OutputDebugStringA("3FP: VRR reclassified to Active; off-vblank path re-engaged.\n");
            }
        }
        if (window_ != nullptr && IsWindow(window_)) {
            const auto monitorNow = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
            if (monitorNow != nullptr &&
                monitorNow != outputMonitor_.load(std::memory_order_acquire)) {
                // No wndproc subclass: keep the declared rate fresh until the
                // next EnsureSwapChain observes the move and rebuilds the chain.
                // The rate is atomic now; this query is outside timedTextMutex_.
                presentationFrameRate_.store(
                    DetectDisplayRefreshRate(window_), std::memory_order_release);
            }
        }
        const auto declared =
            static_cast<double>(presentationFrameRate_.load(std::memory_order_acquire));
        const auto measured = measuredRefreshHz_.load(std::memory_order_acquire);
        // Under an explicit VRR policy the measured cadence is the content rate,
        // not the panel's declared maximum; using that drift to re-read the mode
        // can overwrite 144 with the current 60 Hz presentation. The host's
        // declared rate is the correct bound in that mode.
        if (!VrrActive() && measured > 0.0 && declared > 0.0 &&
            std::fabs(measured - declared) / declared > 0.05) {
            const auto fresh = static_cast<double>(DetectDisplayRefreshRate(window_));
            if (fresh > 0.0 && fresh !=
                static_cast<double>(presentationFrameRate_.load(std::memory_order_acquire))) {
                presentationFrameRate_.store(static_cast<float>(fresh),
                    std::memory_order_release);
                // 上限的倒数就是排程周期，所以下一次 nextPresentation 自然按新值排；不必
                // 再把自己叫醒一次，那只会多一次空转。
            }
        }
    }
    declaredRefreshHz_.store(
        static_cast<double>(presentationFrameRate_.load(std::memory_order_acquire)),
        std::memory_order_release);

    // Whether the ceiling is actually in force (gridLocked's present meaning), and if not,
    // which way it stood down -- so "not in charge" stays diagnosable instead of a silent
    // fall-back to free-running.
    if (VrrActive()) {
        // Explicit VRR policy: the display follows the flip cadence, so this layer
        // has no fixed grid to clamp against. This is a steady-state policy, not a
        // reaction to a late pipeline.
        gridLocked_.store(0, std::memory_order_release);
        pacingBypass_.store(1, std::memory_order_release);
        return;
    }
    if (tearingRequested_.load(std::memory_order_acquire) &&
        paceFloorHz_.load(std::memory_order_acquire) > 0.0) {
        // Tearing-on-pace-floor variant: the host requested tearing and the pacer
        // is holding a floor, so this layer stands down and lets the flip go out
        // off-vblank. With the floor off the request stays a preference only --
        // healthy playback is vblank-clamped, the ceiling is in force, and this
        // bypass does not apply (see PresentCurrentFrame).
        gridLocked_.store(0, std::memory_order_release);
        pacingBypass_.store(1, std::memory_order_release);
        return;
    }
    if (interactiveMove_.load(std::memory_order_acquire)) {
        // 系统移动循环期间不等待垂直同步，仍保留每一张尚未提交的视频帧。
        gridLocked_.store(0, std::memory_order_release);
        pacingBypass_.store(3, std::memory_order_release);
        return;
    }
    if (window_ == nullptr ||
        presentationFrameRate_.load(std::memory_order_acquire) <= 0.0f) {
        // 上限不可用：没有输出窗口（无头/剪辑播放），或者声明刷新率取不到。这时排程只能
        // 走 FrameRateBoundHz 那条 fallback，等于面板那一半也没有。
        gridLocked_.store(0, std::memory_order_release);
        pacingBypass_.store(2, std::memory_order_release);
        return;
    }
    gridLocked_.store(1, std::memory_order_release);
    pacingBypass_.store(0, std::memory_order_release);
}

void PlayerVideoRenderer::UpdatePresentGrid(const std::int64_t syncRefresh,
    const std::int64_t syncQpc, const std::int64_t landedRefresh,
    const std::int64_t presentCount, const std::uint64_t generation,
    const bool sequenceDisjoint) noexcept {
    const auto frequency = QpcTicks();
    const bool resetRequested = gridResetRequested_.exchange(false, std::memory_order_acq_rel);
    if (resetRequested || sequenceDisjoint || syncRefresh <= 0 || syncQpc <= 0) {
        // The first sample, every mode change and every chain reconfiguration restart the
        // sequence. Drop the calibration instead of trusting a delta taken across the break --
        // DXGI reports DXGI_ERROR_FRAME_STATISTICS_DISJOINT precisely because the counts no
        // longer form one series, and a period recovered from a straddling delta is not a
        // refresh interval at all. The presenter thread consumes the chain-creation request
        // here because this is the only reader of that state.
        lastSyncRefresh_ = 0;
        lastSyncQpc_ = 0;
        gridPeriodQpc_ = 0.0;
        lastLandedRefresh_ = 0;
        pendingHoldRatio_ = 0.0;
        intervalFlips_ = 0;
        intervalAdvances_ = 0;
        intervalNeverComposited_ = 0;
        intervalUnscoreable_ = false;
        lastPresentCount_ = 0;
        lastFlipGeneration_ = 0;
        previousSubmitQpc_ = 0;
        lastSlotError100ns_.store(0, std::memory_order_release);
        measuredRefreshHz_.store(0.0, std::memory_order_release);
        return;
    }
    if (lastSyncRefresh_ != 0 && syncRefresh > lastSyncRefresh_) {
        const auto period = static_cast<double>(syncQpc - lastSyncQpc_) /
            static_cast<double>(syncRefresh - lastSyncRefresh_);
        // Plausibility band 10-1000 Hz. Outside it the sample is not a refresh interval, and
        // adopting it would corrupt the readout rather than merely miss it by a little.
        if (period > frequency / 1000.0 && period < frequency / 10.0) {
            gridPeriodQpc_ = period;
            // Readout only now. The ceiling's panel half is the declared value: with variable
            // refresh on, this number tracks the cadence of the flips we submit, so letting it
            // define the ceiling would make min(panel, content) measure itself (see
            // DisplayCadenceHz). It still proves whether the panel is compositing at all,
            // which is what PublishPacingStatus's drift trigger and the hold band's
            // refresh-unit conversion read.
            measuredRefreshHz_.store(static_cast<double>(frequency) / period,
                std::memory_order_release);
        }
    }
    lastSyncRefresh_ = syncRefresh;
    lastSyncQpc_ = syncQpc;
    // 上限合规误差。成员名与导出字段名里的 slot 是旧名字，留着是为了 ABI 和宿主已经在读它，
    // 语义已经从"对某个槽位的偏差"换成这句话：这次提交 −（上次提交 + 上限周期）。
    // 这是这一层唯一还归它管的事——翻帧的**间隔**有没有守住上限，而不是它落在哪一格。
    // 仍按 100 ns 带符号存，读的一方按惯例除以面板周期换算成"几个刷新周期"（探针和下面的
    // HOLD 行都是这么打的）。固定刷新下 Present(1,0) 把每次提交钉在一个 vblank 上，上限周期
    // 不是面板周期的整数倍时这里就会留下 ±半个刷新周期量级的固定偏移，那是钳位本身，不是失准。
    // 两条刻意不用的东西：
    //   * PresentRefreshCount -- 它只在图像真上屏的那些 vblank 前进，60 fps on 144 Hz 下每次
    //     翻帧约进 2.4 格，拿去和提交间隔比会量出一个屏幕上根本不存在的"差好几个周期"。
    //   * SyncQPCTime -- 那是调度器的采样时刻，会把队列深度报成误差。
    // 不在岗时清零，而不是留着上一次在岗时的准头：一条恒 0 会让"误差落在一格内 ≥95%"那句判据
    // 空转成假绿，而残留的旧读数更能替一次根本没钳位的翻帧说谎。
    if (gridLocked_.load(std::memory_order_acquire) != 0 && previousSubmitQpc_ != 0 &&
        lastSubmitQpc_ > previousSubmitQpc_) {
        const auto capHz = FrameRateBoundHz();
        if (capHz > 0.0) {
            const double capPeriodQpc = static_cast<double>(frequency) / capHz;
            const double errorQpc =
                static_cast<double>(lastSubmitQpc_ - previousSubmitQpc_) - capPeriodQpc;
            lastSlotError100ns_.store(static_cast<std::int64_t>(
                errorQpc * 10'000'000.0 / frequency), std::memory_order_release);
        }
    } else {
        lastSlotError100ns_.store(0, std::memory_order_release);
    }
    previousSubmitQpc_ = lastSubmitQpc_;
    // The other half of the job: how long the panel actually held the previous flip.
    // Presented only when the sequence is continuous (landedRefresh advancing by a plausible
    // amount); a chain reconfiguration restarts these counts, and a delta across that break is
    // not a hold.
    // 归属要在这里算清，否则这条判据量的不是节律：
    // ① held = 这次落地刷新 − 上次落地刷新，那是**上一帧**（以及停在等待采样里的那几帧）的
    //    停留，所以预期值不能取"这一次翻帧的 ratio"。累计口径已经把这件事办了：每一次翻帧都
    //    把自己该占的格数加进 pendingHoldRatio_，结算时用的是整段的和，不再有"新档的 {2,3}
    //    去判旧档 6 格"那种错位。
    // ② 更要紧的是：PresentRefreshCount 只在图像真上屏那一场 vblank 前进。被后来者取代、
    //    从未合成的那些翻帧不推进它，于是两三帧会被并成一次"跨 5~7 格"的停留——按单帧
    //    ratio 判就是带外 hitch，按**累计**判才是它本来的样子。实测就是这么定位的：
    //    60fps 臂提交误差最差 2.2 个刷新周期，停留偏差却 10~11 格，差五倍，"翻晚了"
    //    解释不了，只能是中间有翻帧没上屏。
    // 每次进入这里＝一次翻帧：先把它该占的刷新数累加，等某次翻帧真的上屏才结算一个样本。
    // 判带的预期值就是"内容周期 ÷ 声明面板周期"这一行推导，没有别的来源。分母刻意不用标定的
    // 面板周期：VRR 一开，标定值就等于内容周期，ratio 会永远算成 1，判带因此退化成"每帧只能
    // 停一格"这句假话。声明值取不到时 ratio 为 0，落到下面的 1 格兜底。
    // 读声明值走 declaredRefreshHz_ 这个原子：它由同一条线程在每次翻帧前刚镜像过；
    // presentationFrameRate_ 本身也是原子，这里不再需要 timedTextMutex_。
    const auto holdContent100ns = contentPeriod100ns_.load(std::memory_order_acquire);
    const auto declaredHz = declaredRefreshHz_.load(std::memory_order_acquire);
    const double holdContentRatio = declaredHz > 0.0 && holdContent100ns > 0
        ? static_cast<double>(holdContent100ns) / 10'000'000.0 * declaredHz
        : 0.0;
    // 没有内容周期就是"这一帧我该占几格没有依据"：会话还没给出逐帧时长（首几帧、
    // 或纯覆盖层翻帧的那几趟）。拿 1 格兜底去判这段停留，会把一次本来没有预期的重翻记成
    // 偏差——实测三趟 60fps 臂各只有 1 个这样的样本（形状固定：flips=2 adv=1 nc=0 err=0.00
    // held=1），而它正是整轮里唯一的带外样本。所以这段区间标成不可判，跳过结算：判带只对
    // "会话真的给出过预期"的区间成立，这与上面丢弃重启两侧差分是同一条理由。
    // 1 格兜底同时让撕裂/旁路那条路也能出样本，别把它一起删了。
    if (holdContent100ns <= 0) intervalUnscoreable_ = true;
    pendingHoldRatio_ += std::max(1.0, holdContentRatio);
    ++intervalFlips_;
    const auto advance = (generation != 0 && lastFlipGeneration_ != 0 &&
        generation > lastFlipGeneration_) ? generation - lastFlipGeneration_ : 0;
    intervalAdvances_ += static_cast<std::uint32_t>(advance > 16 ? 16 : advance);
    if (generation != 0) lastFlipGeneration_ = generation;
    const auto presentDelta = lastPresentCount_ == 0 ? std::int64_t{ 0 } :
        presentCount - lastPresentCount_;
    lastPresentCount_ = presentCount;
    const bool composited = landedRefresh > 0 && lastLandedRefresh_ > 0 &&
        landedRefresh > lastLandedRefresh_;
    if (!composited && landedRefresh > 0 && lastLandedRefresh_ > 0) {
        neverCompositedPresents_.fetch_add(1, std::memory_order_relaxed);
        ++intervalNeverComposited_;
    }
    if (composited) {
        const auto held = landedRefresh - lastLandedRefresh_;
        if (held <= 16 && pendingHoldRatio_ >= 1.0 && !intervalUnscoreable_) {
            // Accept either rounding of the fractional refresh count the content period asks
            // for: 60 fps on 144 Hz is legitimately held 2 or 3 refreshes, and a steady
            // alternation between those two is what an even cadence looks like. A hold of 1,
            // or of 4 and up, is what a viewer calls a hitch, and that is the quantity this
            // counter is actually able to prove.
            const auto low = static_cast<std::int64_t>(std::floor(pendingHoldRatio_));
            const auto high = static_cast<std::int64_t>(std::ceil(pendingHoldRatio_));
            const bool within = (held == low || held == high);
            ++holdSampled_;
            if (within) ++holdWithinRounding_;
            const auto deviation = static_cast<std::uint64_t>(within ? 0 :
                (held > high ? held - high : (held < low ? low - held : high - held)));
            if (deviation > holdWorstDeviation_.load(std::memory_order_relaxed))
                holdWorstDeviation_.store(deviation, std::memory_order_release);
            // ratio = 这一段的预期停留（内容周期 ÷ 声明面板周期，逐次累加前的那一条）；
            // err = 上限合规误差换算成"几个刷新周期"，分母优先用标定面板周期，没标定时
            // 退回声明周期——两个都是面板周期，只是一个是量的、一个是系统声明的。
        }
        pendingHoldRatio_ = 0.0;
        intervalFlips_ = 0;
        intervalAdvances_ = 0;
        intervalNeverComposited_ = 0;
        intervalUnscoreable_ = false;
    }
    if (landedRefresh > 0) lastLandedRefresh_ = landedRefresh;
}

FFFResult PlayerVideoRenderer::GetRenderTargetInfo(RenderTargetInfo& info) noexcept {
    info = {};
    // "Not ready" instead of an all-zero Success: callers map pixel-probe
    // coordinates through these numbers, so a zeroed struct must remain
    // diagnosable as a failure rather than a real 0x0 target.
    if (!swapChainValid_.load(std::memory_order_acquire))
        return FFFResult::InvalidState;
    // The published geometry is a release/acquire snapshot. Do not take
    // deviceMutex_: a 4K render holds it for milliseconds, and this API is
    // polled by the UI while the video is playing.
    const auto hdr = publishedSwapHdr_.load(std::memory_order_acquire) != 0;
    const auto swapExtent = publishedSwapExtent_.load(std::memory_order_acquire);
    const auto swapWidth = static_cast<std::uint32_t>(swapExtent >> 32);
    const auto swapHeight = static_cast<std::uint32_t>(swapExtent);
    if (swapWidth == 0 || swapHeight == 0)
        return FFFResult::InvalidState;
    info.swapWidth = swapWidth;
    info.swapHeight = swapHeight;
    info.outputBitDepth = swapOutputBits_.load(std::memory_order_relaxed);
    info.hdr = hdr;
    if (window_ != nullptr && IsWindow(window_)) {
        RECT client{};
        if (GetClientRect(window_, &client)) {
            info.clientWidth = static_cast<std::uint32_t>(client.right - client.left);
            info.clientHeight = static_cast<std::uint32_t>(client.bottom - client.top);
        }
    }
    info.destX = lastDestX_.load(std::memory_order_relaxed);
    info.destY = lastDestY_.load(std::memory_order_relaxed);
    info.destWidth = lastDestWidth_.load(std::memory_order_relaxed);
    info.destHeight = lastDestHeight_.load(std::memory_order_relaxed);
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::Set360View(const bool enabled, const float yaw,
    const float pitch, const float fovY) noexcept {
    if (!std::isfinite(yaw) || !std::isfinite(pitch) ||
        !std::isfinite(fovY) || fovY <= 0.0f)
        return FFFResult::InvalidArgument;
    view360YawBits_.store(std::bit_cast<float>(std::remainder(yaw, 360.0f)),
        std::memory_order_relaxed);
    view360PitchBits_.store(std::bit_cast<float>(std::clamp(pitch, -89.0f, 89.0f)),
        std::memory_order_relaxed);
    view360FovYBits_.store(std::bit_cast<float>(std::clamp(fovY, 30.0f, 90.0f)),
        std::memory_order_relaxed);
    // Publish the enable flag last so an acquire load observes this complete
    // yaw/pitch/FOV tuple rather than a partially updated camera state.
    projection360Enabled_.store(enabled ? 1u : 0u, std::memory_order_release);
    // View updates wake the presenter directly and coalesce to the latest camera tuple.
    if (!view360RedrawPending_.exchange(true, std::memory_order_acq_rel)) {
        {
            std::lock_guard lock(timedTextMutex_);
            ++presentationGeneration_;
        }
        timedTextCondition_.notify_one();
    }
    return FFFResult::Success;
}

PlayerVideoRenderer::PictureLayout PlayerVideoRenderer::LayoutPicture(const std::uint32_t outputWidth,
    const std::uint32_t outputHeight) const noexcept {
    const auto projection360 = projection360Enabled_.load(std::memory_order_acquire) != 0;
    VideoDestination destination{};
    // The destination rect is integral because diagnostics/hit testing read it
    // back as integers. Keep the sub-pixel remainder of the zoom transform and
    // add it back at the shader call: lround()/truncation used to swallow every
    // move below half a pixel, which read as the picture "climbing a grid".
    float subPixelX = 0.0f, subPixelY = 0.0f;
    float subPixelW = 0.0f, subPixelH = 0.0f;
    if (lyricsLayoutEnabled_.load(std::memory_order_acquire) && sourceLimitedToNativeSize_) {
        destination = CalculateLyricsCoverDestination(sourceWidth_, sourceHeight_,
            outputWidth, outputHeight,
            std::bit_cast<float>(coverRegionWidthPercentageBits_.load(
                std::memory_order_acquire)),
            std::bit_cast<float>(lyricsRegionWidthPercentageBits_.load(
                std::memory_order_acquire)),
            std::bit_cast<float>(coverLeftPaddingPercentageBits_.load(
                std::memory_order_acquire)),
            std::bit_cast<float>(coverRightPaddingPercentageBits_.load(
                std::memory_order_acquire)),
            std::bit_cast<float>(coverVerticalPaddingPercentageBits_.load(
                std::memory_order_acquire)));
    } else if (projection360) {
        destination = {0, 0, outputWidth, outputHeight};
    } else {
        const auto aspect = discAspect_.load();
        // A rotated view presents the picture with its axes swapped, so the fit
        // box must be computed from the swapped dimensions; otherwise a portrait
        // photo keeps a landscape box and is letterboxed into a sliver.
        const auto rotation = viewRotation_.load(std::memory_order_acquire);
        const auto swapAxes = (rotation & 1u) != 0;
        const auto boxWidth = displayWidth_ > 0 ? displayWidth_ : sourceWidth_;
        const auto boxHeight = displayHeight_ > 0 ? displayHeight_ : sourceHeight_;
        const auto layoutWidth = swapAxes ? boxHeight : boxWidth;
        const auto layoutHeight = swapAxes ? boxWidth : boxHeight;
        destination = CalculateVideoDestination(
            aspect > 0 ? static_cast<unsigned>(layoutHeight * aspect + 0.5f) : layoutWidth,
            layoutHeight, outputWidth, outputHeight,
            sourceLimitedToNativeSize_ || fitLimitToNative_.load(std::memory_order_acquire));
    }
    // Apply the view transform (zoom + pan) around the destination center.
    // Zoom scales the fitted video box; pan offsets are normalized to the
    // unzoomed box and clamped to the interval the transformed box can actually
    // occupy: z > 1 slides a magnified box that still covers the fitted box,
    // z < 1 slides a shrunken box inside it (letterbox around the picture).
    const auto zoom = std::bit_cast<float>(viewZoomBits_.load(std::memory_order_acquire));
    const auto panX = std::bit_cast<float>(viewPanXBits_.load(std::memory_order_acquire));
    const auto panY = std::bit_cast<float>(viewPanYBits_.load(std::memory_order_acquire));
    if (!projection360 && std::abs(zoom - 1.0f) > 1e-4f) {
        const float fittedWidth = static_cast<float>(destination.width);
        const float fittedHeight = static_cast<float>(destination.height);
        const float zoomedWidth = std::max(1.0f, fittedWidth * zoom);
        const float zoomedHeight = std::max(1.0f, fittedHeight * zoom);
        // min/max keeps clamp bounds ordered for both zoom-in and zoom-out.
        const float edgeX0 = static_cast<float>(destination.x);
        const float edgeX1 = static_cast<float>(destination.x) + fittedWidth - zoomedWidth;
        const float minX = std::min(edgeX0, edgeX1), maxX = std::max(edgeX0, edgeX1);
        const float edgeY0 = static_cast<float>(destination.y);
        const float edgeY1 = static_cast<float>(destination.y) + fittedHeight - zoomedHeight;
        const float minY = std::min(edgeY0, edgeY1), maxY = std::max(edgeY0, edgeY1);
        // Travel range = half the interval, and it must be an **absolute** value: the
        // old max(maxPan, 0) form swallowed it to zero for z < 1, which killed panning
        // entirely in the downscaled state. The mapping stays continuous through z = 1.
        //
        // pan is positive = the picture moves right/down, i.e. it follows the pointer.
        // The sign here was the opposite, which made a drag push the image away from the
        // cursor -- measured with pan_direction_probe: panX = +0.5 moved the content 316
        // px left, and the usual convention (lakeUI's PixelPictureBox, and scroll views
        // generally) is that dragging right reveals what is to the left, so the image
        // travels with the pointer. Adding the offset instead of subtracting matches that.
        const float offsetX = panX * std::abs(zoomedWidth - fittedWidth) / 2.0f;
        const float offsetY = panY * std::abs(zoomedHeight - fittedHeight) / 2.0f;
        const float originX = std::clamp((minX + maxX) * 0.5f + offsetX, minX, maxX);
        const float originY = std::clamp((minY + maxY) * 0.5f + offsetY, minY, maxY);
        destination.x = static_cast<std::int32_t>(std::lround(originX));
        destination.y = static_cast<std::int32_t>(std::lround(originY));
        destination.width = static_cast<std::uint32_t>(zoomedWidth);
        destination.height = static_cast<std::uint32_t>(zoomedHeight);
        subPixelX = originX - static_cast<float>(destination.x);
        subPixelY = originY - static_cast<float>(destination.y);
        subPixelW = zoomedWidth - static_cast<float>(destination.width);
        subPixelH = zoomedHeight - static_cast<float>(destination.height);
    }
    return {destination.x, destination.y, destination.width, destination.height,
        static_cast<float>(destination.x) + subPixelX,
        static_cast<float>(destination.y) + subPixelY,
        static_cast<float>(destination.width) + subPixelW,
        static_cast<float>(destination.height) + subPixelH};
}

void PlayerVideoRenderer::PublishPictureLayout(const PictureLayout& destination) noexcept {
    lastDestX_.store(destination.x, std::memory_order_relaxed);
    lastDestY_.store(destination.y, std::memory_order_relaxed);
    lastDestWidth_.store(destination.width, std::memory_order_relaxed);
    lastDestHeight_.store(destination.height, std::memory_order_relaxed);
}

FFFResult PlayerVideoRenderer::DrawCachedVideo(ID3D11RenderTargetView* target,
    const std::uint32_t outputWidth, const std::uint32_t outputHeight,
    const bool forPresent) noexcept {
    // Explicit-contract guard (docs/111 D-01): forPresent declares which timeline this
    // blit serves. The presenter thread is the one that runs PresentTimedText; a readback
    // arriving ON that thread would block the flip cadence on a staging Map, so reject
    // it. A present blit arriving OFF the presenter thread is the documented
    // PresentAfterBind bind-time repaint (a one-shot best-effort on the worker thread) --
    // degrade: draw as today, but trace it once. We trace rather than silently tolerate
    // because a future refactor could otherwise route a readback through the present path
    // (or vice versa) with no signal; we do NOT hard-assert in release because the one
    // legitimate off-thread present exists and must not crash a paused session.
    {
        const auto callerTid = static_cast<std::uint64_t>(::GetCurrentThreadId());
        const auto presenterTid =
            static_cast<std::uint64_t>(timedTextThreadId_.load(std::memory_order_relaxed));
        const bool onPresenter = presenterTid != 0 && callerTid == presenterTid;
        if (forPresent != onPresenter) {
            // Readback on the presenter thread is the dangerous direction (stalls flips on
            // a staging Map): refuse. Off-thread present degrades to the historical draw.
            if (!forPresent && onPresenter) return FFFResult::InvalidState;
        }
    }
    if (!hasCachedVideo_ || target == nullptr) return FFFResult::InvalidState;
    if (outputWidth == 0 || outputHeight == 0) return FFFResult::InvalidArgument;
    const auto destination = LayoutPicture(outputWidth, outputHeight);
    const auto projection360 = projection360Enabled_.load(std::memory_order_acquire) != 0;
    ID3D11ShaderResourceView* presentationViews[3]{};
    if (projection360) {
        // The panorama projection is view-dependent. Scaling the equirectangular
        // image to the window first throws away source detail (and can distort
        // its 2:1 aspect ratio), especially in small windows. Sample the native
        // source planes directly in the projection shader instead.
        {
            std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
            videoSuperResolutionReason_.store(FFF3FPVideoSuperResolutionReason::UnsupportedSourceFormat,
                std::memory_order_release);
            videoSuperResolutionActive_.store(false, std::memory_order_release);
            videoTrueHdrReason_.store(FFF3FPVideoAutoHdrReason::UnsupportedSourceFormat,
                std::memory_order_release);
            videoTrueHdrActive_.store(false, std::memory_order_release);
        }
        std::copy(std::begin(sourceViews_), std::end(sourceViews_), presentationViews);
    } else {
        // Rebuild the per-frame source views from the pipeline's decoded planes,
        // then optionally redirect them at the RTX VSR upscale result. The
        // pipeline-owned sourceViews_ array is never mutated, so switching VSR
        // on or off mid-stream cannot corrupt the next frame.
        for (std::size_t plane = 0; plane < ARRAYSIZE(effectiveSourceViews_); ++plane)
            effectiveSourceViews_[plane] = sourceViews_[plane];
        // TrueHDR runs first: its pass produces the frame's final pixel format
        // (PQ/BT.2020 in a single R10G10B10A2 plane), so when it engages there
        // is no NV12/P010 intermediate for VSR to feed and the planar shader
        // arm must not run. When it does not engage, VSR owns the pass exactly
        // as before -- including the retry after a latched TrueHDR rejection.
        const auto trueHdrBlitStart = std::chrono::steady_clock::now();
        const auto trueHdrResult = ApplyTrueHdr(destination.width, destination.height);
        trueHdrBlit100ns_.fetch_add(To100ns(std::chrono::steady_clock::now() - trueHdrBlitStart),
            std::memory_order_relaxed);
        const auto trueHdrEngaged =
            trueHdrResult == FFFResult::Success &&
            videoTrueHdrActive_.load(std::memory_order_acquire) &&
            trueHdrView_ != nullptr;
        if (trueHdrEngaged) {
            const bool trueHdrVsrHeightInRange = sourceHeight_ >= 360 && sourceHeight_ <= 1440;
            const bool trueHdrVsrUpscale =
                destination.width > sourceWidth_ || destination.height > sourceHeight_;
            effectiveSourceViews_[0] = trueHdrView_;
            effectiveSourceViews_[1] = nullptr;
            effectiveSourceViews_[2] = nullptr;
            // VSR did not produce this frame's pixels even when its PPE
            // extension rode inside the same blit; report the state honestly
            // instead of leaving a stale "VSR active" behind. Gate on the
            // *request*, not on a previous reason being None: gating it on
            // None meant a cold start -- TrueHDR engaging on the first drawn
            // frame -- left the reason at its NotRequested default, and the
            // host then told the user the feature was off while it was asked
            // for. But only overwrite the *empty* reasons: a specific one the
            // last VSR attempt wrote (driver rejected, not upscaling, out of
            // range, unsupported format) is the reading the user can act on,
            // and "yields to automatic HDR" would hide it.
            {
                std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
                videoSuperResolutionSourceWidth_ = sourceWidth_;
                videoSuperResolutionSourceHeight_ = sourceHeight_;
                videoSuperResolutionTargetWidth_ = destination.width;
                videoSuperResolutionTargetHeight_ = destination.height;
                if (requestedVideoSuperResolution_.load(std::memory_order_acquire) ==
                        FFF3FPVideoSuperResolution::Off) {
                    videoSuperResolutionReason_.store(
                        FFF3FPVideoSuperResolutionReason::NotRequested,
                        std::memory_order_release);
                } else if (videoSuperResolutionRejected_.load(std::memory_order_acquire)) {
                    videoSuperResolutionReason_.store(
                        FFF3FPVideoSuperResolutionReason::DriverRejected,
                        std::memory_order_release);
                } else if (!trueHdrVsrHeightInRange) {
                    videoSuperResolutionReason_.store(
                        FFF3FPVideoSuperResolutionReason::SourceResolutionOutOfRange,
                        std::memory_order_release);
                } else if (!trueHdrVsrUpscale) {
                    videoSuperResolutionReason_.store(
                        FFF3FPVideoSuperResolutionReason::NotUpscaling,
                        std::memory_order_release);
                } else {
                    videoSuperResolutionReason_.store(
                        FFF3FPVideoSuperResolutionReason::YieldedToAutoHdr,
                        std::memory_order_release);
                }
                videoSuperResolutionActive_.store(false, std::memory_order_release);
            }
        } else if ([&] {
                const auto vsrBlitStart = std::chrono::steady_clock::now();
                const auto blitResult = ApplySuperResolution(destination.width, destination.height);
                vsrBlit100ns_.fetch_add(To100ns(std::chrono::steady_clock::now() - vsrBlitStart),
                    std::memory_order_relaxed);
                return blitResult;
            }() == FFFResult::Success &&
            videoSuperResolutionActive_.load(std::memory_order_acquire)) {
            for (std::size_t plane = 0; plane < ARRAYSIZE(effectiveSourceViews_); ++plane)
                effectiveSourceViews_[plane] = superResolutionViews_[plane];
        }
        const auto scaleResult = PrepareScaledVideo(destination.width, destination.height,
            presentationViews, trueHdrEngaged);
        if (scaleResult != FFFResult::Success) return scaleResult;
    }
    constexpr float black[] = {0, 0, 0, 1};
    context_->ClearRenderTargetView(target, black);
    if (sourceCoverArt_) {
        const auto backdropResult = DrawCoverBackdrop(target);
        if (backdropResult != FFFResult::Success) return backdropResult;
    }
    // Rendering all inputs through the same shader removes the CPU/GPU
    // scaler discrepancy.  SDR still writes ordinary Rec.709 code values to
    // the implicit SDR swap-chain contract, so DWM remains the sole owner of
    // the Windows HDR SDR-white adjustment.
    // mainDraw 口径 = 整个 DrawWithShader 调用（含内部状态设置与最终 Draw）。
    const auto mainDrawStart = std::chrono::steady_clock::now();
    const auto result = DrawWithShader(target, destination.left, destination.top,
        destination.drawWidth, destination.drawHeight, 0, presentationViews);
    mainDraw100ns_.fetch_add(To100ns(std::chrono::steady_clock::now() - mainDrawStart),
        std::memory_order_relaxed);
    if (result == FFFResult::Success) {
        // Report the path that actually produced the frame. A VP-upscaled frame
        // leaves PrepareScaledVideo with zero passes (source already equals the
        // target), so this is the only place that knows VSR ran; the TrueHDR
        // pass is the same story with its own surface.
        actualVideoScalingMode_.store(
            videoSuperResolutionActive_.load(std::memory_order_acquire) ||
            videoTrueHdrActive_.load(std::memory_order_acquire)
                ? FFF3FPVideoScalingMode::D3D11VideoProcessor
                : FFF3FPVideoScalingMode::Shader);
        // Record the drawn rect for GetRenderTargetInfo.
        lastDestX_.store(destination.x, std::memory_order_relaxed);
        lastDestY_.store(destination.y, std::memory_order_relaxed);
        lastDestWidth_.store(destination.width, std::memory_order_relaxed);
        lastDestHeight_.store(destination.height, std::memory_order_relaxed);
    }
    return result;
}

namespace {
void DecodeReadbackPixel(const DXGI_FORMAT format, const void* bytes, float* rgba) noexcept {
    if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        DirectX::PackedVector::HALF components[4];
        std::memcpy(components, bytes, sizeof(components));
        for (UINT i = 0; i < 4; ++i) rgba[i] = DirectX::PackedVector::XMConvertHalfToFloat(components[i]);
    } else if (format == DXGI_FORMAT_R10G10B10A2_UNORM) {
        std::uint32_t pixel;
        std::memcpy(&pixel, bytes, sizeof(pixel));
        for (UINT i = 0; i < 3; ++i) rgba[i] = static_cast<float>((pixel >> (i * 10)) & 1023) / 1023.0f;
        rgba[3] = static_cast<float>(pixel >> 30) / 3.0f;
    } else {
        const auto* bgra = static_cast<const std::uint8_t*>(bytes);
        rgba[0] = bgra[2] / 255.0f;
        rgba[1] = bgra[1] / 255.0f;
        rgba[2] = bgra[0] / 255.0f;
        rgba[3] = bgra[3] / 255.0f;
    }
}
}

FFFResult PlayerVideoRenderer::ReadPixel(FFF3FPVideoPixelProbe& probe) noexcept {
    if (probe.version != 20 || probe.size < sizeof(FFF3FPVideoPixelProbe))
        return FFFResult::InvalidArgument;
    std::lock_guard deviceLock(deviceMutex_);
    if (!hasCachedVideo_ || !swapChain_ || (!d3d12_ && (!device_ || !context_)) ||
        probe.x >= swapWidth_ || probe.y >= swapHeight_)
        return FFFResult::InvalidState;
    std::lock_guard presentLock(presentMutex_);
    if (d3d12_) {
        std::uint8_t bytes[8]{};
        const auto format = SwapChainFormatForOutputBits(swapOutputBits_);
        const auto result = ReadD3D12Picture(swapWidth_, swapHeight_, format, probe.x, probe.y, 1, 1,
            bytes, sizeof(bytes), false);
        if (result != FFFResult::Success) return result;
        float rgba[4];
        DecodeReadbackPixel(format, bytes, rgba);
        probe.red = rgba[0]; probe.green = rgba[1]; probe.blue = rgba[2]; probe.alpha = rgba[3];
        probe.scalingMode = actualVideoScalingMode_.load(std::memory_order_acquire);
        probe.outputBitDepth = swapOutputBits_;
        probe.colorMode = static_cast<FFF3FPColorMode>(ShaderColorMode());
        probe.reserved = 0;
        return FFFResult::Success;
    }
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> target;
    const auto targetResult = AcquireBackBufferTarget(
        backBuffer.GetAddressOf(), target.GetAddressOf());
    if (targetResult != FFFResult::Success) return targetResult;
    // Readback path: the pixel probe samples the current resident texture, independent
    // of the presentation epoch -- no stale-epoch gating.
    const auto drawResult = DrawCachedVideo(target.Get(), /*forPresent=*/false);
    if (drawResult != FFFResult::Success) return drawResult;

    D3D11_TEXTURE2D_DESC description{};
    backBuffer->GetDesc(&description);
    if (description.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
        description.Format != DXGI_FORMAT_R10G10B10A2_UNORM &&
        description.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
        return FFFResult::NotSupported;
    description.Width = description.Height = 1;
    description.MipLevels = description.ArraySize = 1;
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    description.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device_->CreateTexture2D(&description, nullptr, &staging)))
        return FFFResult::DeviceFailure;
    const D3D11_BOX source{probe.x, probe.y, 0, probe.x + 1, probe.y + 1, 1};
    context_->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, backBuffer.Get(), 0, &source);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        return FFFResult::DeviceFailure;
    if (description.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        const auto* bgra = static_cast<const std::uint8_t*>(mapped.pData);
        constexpr float scale = 1.0f / 255.0f;
        probe.red = bgra[2] * scale;
        probe.green = bgra[1] * scale;
        probe.blue = bgra[0] * scale;
        probe.alpha = bgra[3] * scale;
    } else if (description.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
        std::uint32_t packed = 0;
        std::memcpy(&packed, mapped.pData, sizeof(packed));
        constexpr float rgbScale = 1.0f / 1023.0f;
        probe.red = static_cast<float>(packed & 0x3ffu) * rgbScale;
        probe.green = static_cast<float>((packed >> 10) & 0x3ffu) * rgbScale;
        probe.blue = static_cast<float>((packed >> 20) & 0x3ffu) * rgbScale;
        probe.alpha = static_cast<float>((packed >> 30) & 0x3u) / 3.0f;
    } else if (description.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        // scRGB linear output (1.0 = 80 nits); report raw linear values.
        const auto* rgba = static_cast<const DirectX::PackedVector::HALF*>(mapped.pData);
        probe.red = DirectX::PackedVector::XMConvertHalfToFloat(rgba[0]);
        probe.green = DirectX::PackedVector::XMConvertHalfToFloat(rgba[1]);
        probe.blue = DirectX::PackedVector::XMConvertHalfToFloat(rgba[2]);
        probe.alpha = DirectX::PackedVector::XMConvertHalfToFloat(rgba[3]);
    }
    context_->Unmap(staging.Get(), 0);
    probe.scalingMode = actualVideoScalingMode_.load();
    probe.outputBitDepth = swapOutputBits_;
    probe.colorMode = static_cast<FFF3FPColorMode>(ShaderColorMode());
    probe.reserved = 0;
    return FFFResult::Success;
}

// Batch pixel readback. One staging copy + one Map
// replaces the per-pixel GPU round trip used by CapturePixelSampled (~14,400
// serialized flushes for a 320px thumbnail). Returns normalized RGBA floats
// (range [0,1], scRGB linear for 16-bit output) in row-major order.
FFFResult PlayerVideoRenderer::ReadPixelRegion(const std::uint32_t x, const std::uint32_t y,
    const std::uint32_t width, const std::uint32_t height, float* dst,
    const std::uint32_t dstFloatCount, std::uint32_t* outputBitDepth) noexcept {
    // Compare in 64-bit: width * height * 4 wraps around for large requests,
    // which would otherwise let an undersized dst buffer pass this check.
    if (dst == nullptr || width == 0 || height == 0 ||
        dstFloatCount < static_cast<std::uint64_t>(width) * height * 4u)
        return FFFResult::InvalidArgument;
    std::lock_guard deviceLock(deviceMutex_);
    if (!hasCachedVideo_ || !swapChain_ || (!d3d12_ && (!device_ || !context_)) ||
        x >= swapWidth_ || y >= swapHeight_)
        return FFFResult::InvalidState;
    // The header documents dst as a width x height row-major block. Truncating
    // to the swapchain here used to return Success with a compact row pitch and
    // untouched tail samples, which the caller cannot detect. Reject instead.
    // Safe from underflow: x < swapWidth_ and y < swapHeight_ just above.
    if (width > swapWidth_ - x || height > swapHeight_ - y)
        return FFFResult::InvalidArgument;
    std::lock_guard presentLock(presentMutex_);
    if (d3d12_) {
        const auto format = SwapChainFormatForOutputBits(swapOutputBits_);
        const auto result = ReadD3D12Picture(swapWidth_, swapHeight_, format, x, y, width, height,
            dst, static_cast<std::uint64_t>(dstFloatCount) * sizeof(float), false);
        if (result != FFFResult::Success) return result;
        // Expand the packed readback in place backwards; no second CPU frame buffer.
        const auto bytes = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
        const auto* packed = reinterpret_cast<const std::uint8_t*>(dst);
        for (auto count = static_cast<std::size_t>(width) * height; count > 0; --count) {
            float rgba[4];
            DecodeReadbackPixel(format, packed + (count - 1) * bytes, rgba);
            std::memcpy(dst + (count - 1) * 4, rgba, sizeof(rgba));
        }
        if (outputBitDepth) *outputBitDepth = swapOutputBits_;
        return FFFResult::Success;
    }
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> target;
    const auto targetResult = AcquireBackBufferTarget(
        backBuffer.GetAddressOf(), target.GetAddressOf());
    if (targetResult != FFFResult::Success) return targetResult;
    // Readback path: batch pixel readback samples the current resident texture, epoch
    // be damned -- the algorithm wants what is on the GPU right now, not a gated frame.
    const auto drawResult = DrawCachedVideo(target.Get(), /*forPresent=*/false);
    if (drawResult != FFFResult::Success) return drawResult;

    D3D11_TEXTURE2D_DESC description{};
    backBuffer->GetDesc(&description);
    const auto sourceFormat = description.Format;
    if (sourceFormat != DXGI_FORMAT_B8G8R8A8_UNORM &&
        sourceFormat != DXGI_FORMAT_R10G10B10A2_UNORM &&
        sourceFormat != DXGI_FORMAT_R16G16B16A16_FLOAT)
        return FFFResult::NotSupported;
    // Occasional readback uses a per-call staging texture, sized to the checked region.
    const auto copyWidth = width;
    const auto copyHeight = height;
    D3D11_TEXTURE2D_DESC stagingDesc{};
    stagingDesc.Width = copyWidth;
    stagingDesc.Height = copyHeight;
    stagingDesc.MipLevels = stagingDesc.ArraySize = 1;
    stagingDesc.Format = sourceFormat;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device_->CreateTexture2D(&stagingDesc, nullptr, &staging)))
        return FFFResult::DeviceFailure;
    const D3D11_BOX source{x, y, 0, x + copyWidth, y + copyHeight, 1};
    context_->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, backBuffer.Get(), 0, &source);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        return FFFResult::DeviceFailure;
    const auto* srcBytes = static_cast<const std::uint8_t*>(mapped.pData);
    auto* out = dst;
    for (std::uint32_t row = 0; row < copyHeight; ++row) {
        const auto* rowPtr = srcBytes + static_cast<std::size_t>(row) * mapped.RowPitch;
        if (sourceFormat == DXGI_FORMAT_B8G8R8A8_UNORM) {
            const auto* bgra = rowPtr;
            for (std::uint32_t col = 0; col < copyWidth; ++col) {
                constexpr float scale = 1.0f / 255.0f;
                out[0] = bgra[2] * scale;
                out[1] = bgra[1] * scale;
                out[2] = bgra[0] * scale;
                out[3] = bgra[3] * scale;
                bgra += 4; out += 4;
            }
        } else if (sourceFormat == DXGI_FORMAT_R10G10B10A2_UNORM) {
            const auto* packed = reinterpret_cast<const std::uint32_t*>(rowPtr);
            constexpr float rgbScale = 1.0f / 1023.0f;
            for (std::uint32_t col = 0; col < copyWidth; ++col) {
                const auto p = packed[col];
                out[0] = static_cast<float>(p & 0x3ffu) * rgbScale;
                out[1] = static_cast<float>((p >> 10) & 0x3ffu) * rgbScale;
                out[2] = static_cast<float>((p >> 20) & 0x3ffu) * rgbScale;
                out[3] = static_cast<float>((p >> 30) & 0x3u) / 3.0f;
                out += 4;
            }
        } else { // R16G16B16A16_FLOAT: each channel is HALF (2 bytes), NOT float.
            // Must convert like the single-pixel ReadPixel does. The previous code
            // reinterpret_cast to float* and memcpy'd copyWidth*4*sizeof(float) bytes,
            // which is 2x the real row size => wrong values AND out-of-bounds read.
            const auto* rgba = reinterpret_cast<const DirectX::PackedVector::HALF*>(rowPtr);
            for (std::uint32_t col = 0; col < copyWidth; ++col) {
                out[0] = DirectX::PackedVector::XMConvertHalfToFloat(rgba[col * 4u + 0]);
                out[1] = DirectX::PackedVector::XMConvertHalfToFloat(rgba[col * 4u + 1]);
                out[2] = DirectX::PackedVector::XMConvertHalfToFloat(rgba[col * 4u + 2]);
                out[3] = DirectX::PackedVector::XMConvertHalfToFloat(rgba[col * 4u + 3]);
                out += 4;
            }
        }
    }
    context_->Unmap(staging.Get(), 0);
    if (outputBitDepth != nullptr) *outputBitDepth = swapOutputBits_;
    return FFFResult::Success;
}

FFFResult PlayerVideoRenderer::PresentCurrentFrame(IDXGISwapChain4* chain,
    const std::uint64_t renderedVideoGeneration, const bool compositesTimedText) noexcept {
    if (chain == nullptr) return FFFResult::InvalidState;
    const auto start = std::chrono::steady_clock::now();
    // 普通播放与垂直同步对齐；系统移动期间使用零同步间隔。
    // 不再把交换链忙视为已成功呈现，视频代次的背压与音频预缓冲共同保护播放连续性。
    const auto interactiveMove = interactiveMove_.load(std::memory_order_acquire);
    // Window-move flips are the one tearing path that needs neither the host's
    // request nor a pace floor: the move loop repaints faster than the cadence can
    // serve, so the flip goes out with SyncInterval 0 for the duration of the drag.
    // On a fixed-refresh panel that simply tears for a few frames -- deliberate
    // drag-latency relief, DXGI-legal because the chain carries the flag, and there
    // is deliberately no switch for it: steady-state playback (everything outside
    // the move loop) remains gated by the tearing request below.
    // Still-image gestures take the same off-vblank path as a window move. The
    // 15 ms that zoom_cost_probe measured per wheel step was Present(1,0)
    // waiting for a vblank; the interactive window above keeps that path off
    // steady playback and expires 250 ms after the last Redraw().
    const auto interactiveView = InteractiveViewActive();
    const auto vrr = VrrActive();
    // A VRR display follows the flip cadence, so its steady-state contract is
    // SyncInterval 0 for every frame. That is deliberately separate from the
    // pace-floor tearing path: VRR must not be inferred from "the pipeline is
    // late", and a fixed-refresh panel must not tear just because a host set a
    // tearing preference.
    const auto tearingOnPaceFloor = swapAllowTearing_ &&
        tearingRequested_.load(std::memory_order_acquire) &&
        paceFloorHz_.load(std::memory_order_acquire) > 0.0;
    const auto tearing = vrr || tearingOnPaceFloor;
    // Off-vblank without ALLOW_TEARING is not a latency win: DWM still composites
    // on a vblank and the extra queued frames can make the open slower. Only take
    // this path when the chain can actually tear; otherwise the still keeps the
    // normal vblank-clamped Present(1,0).
    const auto progressiveStill = progressiveStillPresentation_.load(std::memory_order_acquire)
        && swapAllowTearing_;
    // An off-vblank Present is only legal/useful when the chain really carries the
    // tearing capability. The old ternary chose the flag but still issued
    // Present(0,0) on a non-tearing chain, leaving the path with neither a latency
    // win nor a vblank clamp (DWM still composites on a vblank). Keep every
    // interactive case on Present(1,0) when tearing is unavailable.
    const auto offVblank = swapAllowTearing_ &&
        (vrr || interactiveMove || interactiveView || progressiveStill || tearingOnPaceFloor);
    // VRR wants exactly one frame in flight. Apply the policy lazily on the
    // presenter thread so a host can switch FFF3FP_SetVrrConfig at runtime
    // without recreating the chain; restore the buffer-safe value when off.
    const auto desiredLatency = vrr ? 1u : baseMaxFrameLatency_;
    if (desiredLatency != appliedFrameLatency_ &&
        SUCCEEDED(chain->SetMaximumFrameLatency(desiredLatency)))
        appliedFrameLatency_ = desiredLatency;
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
    if (!SkipPresentRequested()) FFF_LedgerPresentStamp();
#endif
    const auto present = SkipPresentRequested() ? S_OK
        : (offVblank
        ? chain->Present(0, DXGI_PRESENT_ALLOW_TEARING)
        : chain->Present(1, 0));
    presentWait100ns_.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count() / 100));
    if (present == DXGI_ERROR_WAS_STILL_DRAWING)
        return FFFResult::Success;
    if (present == DXGI_ERROR_DEVICE_REMOVED || present == DXGI_ERROR_DEVICE_RESET ||
        present == DXGI_ERROR_DEVICE_HUNG || present == DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
        RequestDeviceRecovery(present, "DXGI presentation");
        return FFFResult::DeviceFailure;
    }
    if (FAILED(present)) {
        std::ostringstream message;
        message << "Could not present the playback swap chain (HRESULT 0x" << std::hex
                << static_cast<std::uint32_t>(present) << ").";
        SetError(message.str());
        return FFFResult::DeviceFailure;
    }
    ++swapChainPresents_;
    // Feed the pacing readouts. PresentRefreshCount says on which vblank this image actually
    // reached the monitor, and the (SyncRefreshCount, SyncQPCTime) pair is the panel period
    // itself; together they are the only reading that distinguishes "held 2 refreshes" from
    // "held 3", which is the outcome the ceiling is supposed to make predictable.
    DXGI_FRAME_STATISTICS frameStatistics{};
    const auto statisticsResult = chain->GetFrameStatistics(&frameStatistics);
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
    if (!SkipPresentRequested())
        FFF_LedgerPresentComplete(
            static_cast<std::uint64_t>(frameStatistics.PresentCount),
            static_cast<std::uint64_t>(frameStatistics.SyncRefreshCount),
            frameStatistics.SyncQPCTime.QuadPart);
#endif
    if (!SkipPresentRequested())
        UpdatePresentGrid(static_cast<std::int64_t>(frameStatistics.SyncRefreshCount),
            frameStatistics.SyncQPCTime.QuadPart,
            static_cast<std::int64_t>(frameStatistics.PresentRefreshCount),
            static_cast<std::int64_t>(frameStatistics.PresentCount), renderedVideoGeneration,
            statisticsResult == DXGI_ERROR_FRAME_STATISTICS_DISJOINT || FAILED(statisticsResult));
    UpdateVrrWatchdog(static_cast<std::int64_t>(frameStatistics.SyncRefreshCount),
        static_cast<std::int64_t>(frameStatistics.PresentCount));
    presentedVideoGeneration_.store(renderedVideoGeneration);
    const auto previous = countedVideoGeneration_.exchange(renderedVideoGeneration);
    if (renderedVideoGeneration != 0 && renderedVideoGeneration != previous)
        ++presentedVideoFrames_;
    if (renderedVideoGeneration > previous + 1)
        coalescedVideoFrames_.fetch_add(renderedVideoGeneration - previous - 1);
    if (compositesTimedText) {
        std::lock_guard lock(timedTextMutex_);
        for (std::size_t index = 0; index < ARRAYSIZE(timedTextPresentCounts_); ++index)
            if (timedTextRenderedCommandCounts_[index] != 0) ++timedTextPresentCounts_[index];
        constexpr auto subtitle = static_cast<std::size_t>(TimedTextLayerSlot::Subtitle);
        const auto sequence = timedTextRenderedSequences_[subtitle];
        if (timedTextRenderedCommandCounts_[subtitle] != 0 && sequence != presentedSubtitleSequence_) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            presentedSubtitleSequence_ = sequence;
            presentedSubtitleQpc_ = now.QuadPart;
        }
    }
    return FFFResult::Success;
}

void PlayerVideoRenderer::AdvancePresentationEpoch() noexcept {
    // Writer side is the session worker (DoSeek / track switch / format reopen);
    // the presenter reads with acquire, so this release publishes the bump before
    // any content uploaded afterwards can be stamped with it.
    const auto next = presentationEpoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    epochAdvances_.store(next, std::memory_order_relaxed);
}

std::uint64_t PlayerVideoRenderer::PresentationEpoch() const noexcept {
    return presentationEpoch_.load(std::memory_order_acquire);
}

std::uint64_t PlayerVideoRenderer::StaleEpochSkipCount() const noexcept {
    return staleEpochSkips_.load(std::memory_order_relaxed);
}

std::uint64_t PlayerVideoRenderer::FlipsAfterBumpCount() const noexcept {
    return flipsAfterBump_.load(std::memory_order_relaxed);
}

FFFResult PlayerVideoRenderer::PresentTimedText() noexcept {
    std::unique_lock deviceLock(deviceMutex_);
    const auto lyricsLayout = lyricsLayoutEnabled_.load(std::memory_order_acquire);
    const auto subtitleOverlay = subtitleOverlayEnabled_.load(std::memory_order_acquire);
    if (window_ == nullptr ||
        (!hasCachedVideo_ && swapChain_ == nullptr && !lyricsLayout && !subtitleOverlay) ||
        // A cached frame with no chain means the presenter won the race against
        // the first post-seek frame. Creating the chain here runs the HDR probe
        // (CreateDXGIFactory1) on the timed-text thread, which can block in
        // win32u and freeze the session. Let the video render path build it.
        (hasCachedVideo_ && swapChain_ == nullptr && !lyricsLayout &&
            !sourceImageMode_ && !subtitleOverlay))
        return FFFResult::Success;
    // A video source whose first frame has not arrived yet must not fall through
    // to the overlay-only chain: after a resume seek the subtitle presenter can
    // run before the decoder publishes that frame, and presenting a 1x1 (or
    // subtitle-canvas) chain blocks DWM/NVIDIA while the seek is still in flight,
    // freezing playback at the resume position. Wait for the real video frame.
    if (!hasCachedVideo_ && !lyricsLayout && !sourceImageMode_ && !subtitleOverlay)
        return FFFResult::Success;
    // docs/111 D-01: a texture uploaded before the current epoch belongs to a
    // timeline the session has already left. Hold the last flipped image instead of
    // re-presenting it: skipping the flip is what stops "seeked" from looking like
    // "still playing the old position", and no flip is spent on stale content.
    if (hasCachedVideo_ &&
        cachedFrameEpoch_.load(std::memory_order_acquire) !=
            presentationEpoch_.load(std::memory_order_acquire)) {
        const auto skips = staleEpochSkips_.fetch_add(1, std::memory_order_relaxed) + 1;
        const auto epoch = presentationEpoch_.load(std::memory_order_relaxed);
        return FFFResult::Success;
    }
    // Hold both locks across EnsureSwapChain: it may resize or recreate the
    // swap chain, and Present must never overlap that rewrite (the same
    // invariant the main render path enforces).
    std::unique_lock presentLock(presentMutex_);
    // No video: the chain is sized to the pending overlay canvas when one is
    // published (canvas-to-swap scale 1:1, stretched to the window by DXGI --
    // the same geometry a video session gets from canvas == source size). The
    // old 1x1 request made every canvas-scaled layer a single pixel wide.
    const auto overlayChainWidth = subtitleOverlay
        ? std::max(subtitleOverlayCanvasWidth_.load(std::memory_order_acquire), 1u) : 1u;
    const auto overlayChainHeight = subtitleOverlay
        ? std::max(subtitleOverlayCanvasHeight_.load(std::memory_order_acquire), 1u) : 1u;
    const auto chainResult = EnsureSwapChain(hasCachedVideo_ ? sourceWidth_ : overlayChainWidth,
        hasCachedVideo_ ? sourceHeight_ : overlayChainHeight,
        hasCachedVideo_ ? sourceBitDepth_ : 8);
    if (chainResult != FFFResult::Success || swapChain_ == nullptr) return chainResult;
    // Clear before drawing so an input arriving during this frame can publish a
    // fresh generation instead of being hidden by the current presentation.
    view360RedrawPending_.store(false, std::memory_order_release);
    if (!hasCachedVideo_) {
        if (!d3d12_) {
            const auto pipelineResult = EnsurePipeline(1, 1, 0, 8, 0, 0, false);
            if (pipelineResult != FFFResult::Success) return pipelineResult;
        }
        cachedVideoSettings_ = {};
        cachedVideoSettings_.colorMode = ShaderColorMode();
        cachedVideoSettings_.sdrPeak = sdrPeakNits_;
        cachedVideoSettings_.hdrPeak = sdrPeakNits_;
        cachedVideoSettings_.paperWhite = EffectivePaperWhiteNits();
        cachedVideoSettings_.targetPeak = hdrProcessor_.State().targetPeakNits;
    }
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> backBufferTarget;
    if (!d3d12_) {
        const auto targetResult = AcquireBackBufferTarget(
            backBuffer.GetAddressOf(), backBufferTarget.GetAddressOf());
        if (targetResult != FFFResult::Success) return targetResult;
        if (hasCachedVideo_) {
            // Present path: the eye-side flip. The stale-epoch gate above (before presentMutex_)
            // already ran on this presenter thread and decided this frame is current; this blit
            // is on the gated timeline, so forPresent=true.
            const auto drawResult = DrawCachedVideo(backBufferTarget.Get(), /*forPresent=*/true);
            if (drawResult != FFFResult::Success) return drawResult;
        } else {
            constexpr float black[] = {0, 0, 0, 1};
            context_->ClearRenderTargetView(backBufferTarget.Get(), black);
        }
    }
    const auto danmakuResult = DrawTimedText(TimedTextLayerSlot::Danmaku);
    if (danmakuResult != FFFResult::Success) return danmakuResult;
    const auto subtitleResult = DrawTimedText(TimedTextLayerSlot::Subtitle);
    if (subtitleResult != FFFResult::Success) return subtitleResult;
    const auto lyricsResult = DrawTimedText(TimedTextLayerSlot::Lyrics);
    if (lyricsResult != FFFResult::Success) return lyricsResult;
    const auto informationResult = DrawTimedText(TimedTextLayerSlot::PlayerInformation);
    if (informationResult != FFFResult::Success) return informationResult;
    const auto discResult = DrawTimedText(TimedTextLayerSlot::Disc);
    if (discResult != FFFResult::Success) return discResult;
    if (!d3d12_) {
        CompositeTimedText(backBufferTarget.Get(), TimedTextLayerSlot::Danmaku);
        CompositeTimedText(backBufferTarget.Get(), TimedTextLayerSlot::Subtitle);
        CompositeTimedText(backBufferTarget.Get(), TimedTextLayerSlot::Lyrics);
        CompositeTimedText(backBufferTarget.Get(), TimedTextLayerSlot::Disc);
        CompositeTimedText(backBufferTarget.Get(), TimedTextLayerSlot::PlayerInformation);
        context_->OMSetRenderTargets(0, nullptr, nullptr);
    }
    const auto generation = videoGeneration_.load();
    // presentMutex_ protects the chain/back buffer from reconfiguration, and it is
    // still held across Present. deviceMutex_ guards the immediate context, and is
    // released for the duration so the playback worker can upload the next frame
    // instead of stalling behind a synchronised Present.
    //
    // This is safe but not free, and the cost is worth naming: the D3D11 immediate
    // context accepts commands from any thread, so an upload landing inside this
    // window is legal, but its commands interleave with the composite that is
    // already waiting on the GPU. That makes submission order across the two threads
    // non-deterministic and is the most likely source of the present-wait jitter we
    // measured (2.1-5.9 ms spread run to run, wider than the effect of any scheduling
    // change we tested). Reconfiguration cannot slip in here -- it needs presentMutex_,
    // which is still held -- so this does not risk tearing down the live chain.
    //
    // If the jitter ever becomes a problem, the clean fix is a deferred context for
    // uploads rather than re-taking this lock, which would reintroduce the stall.
    if (d3d12_) {
        const auto submitted = SubmitD3D12Frame(true);
        if (submitted != FFFResult::Success) return submitted;
    }
    ComPtr<IDXGISwapChain4> retainedChain = swapChain_;
    deviceLock.unlock();
    const auto result = PresentCurrentFrame(retainedChain.Get(), generation, true);
    if (result != FFFResult::Success) return result;
    // docs/111 D-04: the stale gate above ran before this flip, but AdvancePresentationEpoch
    // (seek / track switch) can fire on the worker thread in between. Re-reading both epochs
    // now tells us whether this flip published content the session already moved past. Under
    // the "hold the last image" semantics that has no visible effect, but the count lets the
    // 4th-round probe prove it never double-flips. No lock -- this is a diagnostic observation,
    // not a synchronization point.
    if (hasCachedVideo_ &&
        cachedFrameEpoch_.load(std::memory_order_acquire) !=
            presentationEpoch_.load(std::memory_order_acquire))
        flipsAfterBump_.fetch_add(1, std::memory_order_relaxed);
    // A format/color-space switch destroys and recreates the flip-model chain.
    // Drop every reference to the old chain and its back buffer before handing
    // presentMutex_ to the reconfiguration path. Otherwise CreateSwapChainForHwnd
    // can wait for these references while this thread waits for deviceMutex_.
    backBufferTarget.Reset();
    backBuffer.Reset();
    retainedChain.Reset();
    // Empty layers no longer need full-size GPU surfaces. Release them after the
    // clearing composite reached the display, preserving the submitted sequence.
    presentLock.unlock();
    deviceLock.lock();
    auto allEmpty = true;
    for (std::size_t index = 0; index < ARRAYSIZE(timedTextLayers_); ++index) {
        bool empty = false;
        {
            std::lock_guard lock(timedTextMutex_);
            empty = timedTextLayers_[index] == nullptr || timedTextLayers_[index]->commands.empty();
        }
        if (empty) ReleaseTimedTextSlotResources(static_cast<TimedTextLayerSlot>(index));
        else allEmpty = false;
    }
    if (allEmpty && timedTextAtlasTexture_ != nullptr) ReleaseTimedTextResources(false);
    return FFFResult::Success;
}

void PlayerVideoRenderer::ClearSurface() noexcept {
    // Precondition: the caller holds deviceMutex_. Presenting here only needs
    // presentMutex_; swapChain_ was already validated under deviceMutex_.
    if (d3d12_ && swapChain_) {
        std::lock_guard presentLock(presentMutex_);
        if (SubmitD3D12Frame(false, false) == FFFResult::Success) swapChain_->Present(0, 0);
    } else if (context_ != nullptr && device_ != nullptr && swapChain_ != nullptr) {
        ComPtr<ID3D11Texture2D> backBuffer;
        ComPtr<ID3D11RenderTargetView> backBufferTarget;
        if (AcquireBackBufferTarget(backBuffer.GetAddressOf(),
                backBufferTarget.GetAddressOf()) == FFFResult::Success) {
            constexpr float black[] = {0, 0, 0, 1};
            context_->OMSetRenderTargets(1, backBufferTarget.GetAddressOf(), nullptr);
            context_->ClearRenderTargetView(backBufferTarget.Get(), black);
            context_->OMSetRenderTargets(0, nullptr, nullptr);
            context_->Flush();
            std::lock_guard presentLock(presentMutex_);
            swapChain_->Present(0, 0);
        }
    }
    if (window_ != nullptr && IsWindow(window_))
        InvalidateRect(window_, nullptr, TRUE);
}

bool PlayerVideoRenderer::DeviceRecoveryRequested() const noexcept {
    return deviceRecoveryRequested_.load(std::memory_order_acquire);
}

void PlayerVideoRenderer::RequestDeviceRecovery(const long result,
    const char* operation) noexcept {
    try {
        std::ostringstream message;
        message << (operation == nullptr ? "The playback graphics device failed" : operation)
                << " requested graphics resource reconstruction (HRESULT 0x" << std::hex
                << static_cast<std::uint32_t>(result) << ").";
        SetError(message.str());
        if (!deviceRecoveryRequested_.exchange(true, std::memory_order_acq_rel) && recoveryCallback_)
            recoveryCallback_();
    } catch (...) {
        deviceRecoveryRequested_.store(true, std::memory_order_release);
        try { if (recoveryCallback_) recoveryCallback_(); } catch (...) {}
    }
}

bool PlayerVideoRenderer::RequestRecoveryIfDeviceLost() noexcept {
    std::lock_guard deviceLock(deviceMutex_);
    return RequestRecoveryIfDeviceLostLocked();
}

bool PlayerVideoRenderer::RequestRecoveryIfDeviceLostLocked() noexcept {
    if (deviceRecoveryRequested_.load(std::memory_order_acquire)) return true;
    if (device_) {
        const auto reason = device_->GetDeviceRemovedReason();
        if (FAILED(reason)) {
            RequestDeviceRecovery(reason, "D3D11 device removal");
            return true;
        }
    }
    if (d3d12_) {
        const auto dx12Reason = d3d12_->DeviceStatus();
        if (FAILED(dx12Reason)) {
            HandleD3D12Error(dx12Reason, "D3D12 device removal");
            return true;
        }
    }
    return false;
}

void PlayerVideoRenderer::ReleaseDeviceObjects(const bool releaseDevice) noexcept {
    ReleaseVideoProcessor();
    ReleaseVideoProcessorInputSurface();
    ReleaseSuperResolutionResources();
    ReleaseTrueHdrResources();
    ReleaseOffscreenTarget();
    ReleaseCoverBackdropResources();
    ReleaseTimedTextResources();
    ReleaseScaleResources();
    if (swapChain_ != nullptr) {
        std::lock_guard presentLock(presentMutex_);
        ReleaseSwapChain();
    }
    d3d12_.reset();
    PublishVideoRenderDiagnostics(true);
    cachedD3D12Dynamic_ = {};
    cachedD3D12Auxiliary_ = {};
    // Unregister before the textures go away: the CUDA driver holds a reference to
    // every registered plane and would be left with dangling handles.
    cudaInterop_.Reset();
    if (cudaTransferFrame_ != nullptr) av_frame_free(&cudaTransferFrame_);
    if (d3d11TransferFrame_ != nullptr) av_frame_free(&d3d11TransferFrame_);
    for (std::size_t plane = 0; plane < ARRAYSIZE(sourceTextures_); ++plane) {
        ReleaseCom(sourceViews_[plane]);
        ReleaseCom(sourceTextures_[plane]);
        ReleaseCom(uploadViews_[plane]);
        ReleaseCom(uploadTextures_[plane]);
        for (auto& slot : uploadStaging_) ReleaseCom(slot[plane]);
    }
    ReleaseCom(constants_);
    ReleaseCom(scaleConstants_);
    ReleaseCom(pointSampler_);
    ReleaseCom(panoramaSampler_);
    ReleaseCom(sampler_);
    ReleaseCom(pixelShader_);
    ReleaseCom(elPackedPixelShader_);
    for (auto*& shader : sdrPixelShaders_) ReleaseCom(shader);
    ReleaseCom(dynamicCurveView_);
    ReleaseCom(dynamicCurveTexture_);
    ReleaseCom(dynamicConstants_);
    dynamicCurveBuilt_ = false;
    ReleaseCom(transformLutView_);
    ReleaseCom(transformLutTexture_);
    transformLutBuilt_ = false;
    ReleaseElCompositionResources();
    // The resident-table pointer must not survive the texture: a recreated device
    // gets a fresh texture, and a matching pointer would skip the upload.
    uploadedTransform_ = nullptr;
    cachedTransformEnabled_ = false;
    ReleaseCom(scalePixelShader_);
    ReleaseCom(coverBackdropPixelShader_);
    ReleaseCom(timedTextPixelShader_);
    ReleaseCom(vertexShader_);
    // D3D11 defers destruction. Flush after dropping the swap chain, views and
    // textures so their releases are submitted before the device goes away.
    if (context_ != nullptr &&
        (device_ == nullptr || SUCCEEDED(device_->GetDeviceRemovedReason()))) {
        context_->ClearState();
        context_->Flush();
        ComPtr<IDXGIDevice3> dxgiDevice;
        if (device_ != nullptr && SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&dxgiDevice))))
            dxgiDevice->Trim();
    }
    // Keep one idle device for the next PlayerSession only after the owning
    // PlayerSession has also released the decoder and all hardware frames.
    // ReleaseDeviceObjects may run while those still reference the device, so
    // the pool hand-off is explicit (ReturnIdleDevice) instead of automatic.
    swapWidth_ = swapHeight_ = sourceWidth_ = sourceHeight_ = 0;
    displayWidth_ = displayHeight_ = 0;
    swapHdr_ = false;
    swapOutputBits_ = 8;
    swapChainValid_.store(false, std::memory_order_release);
    PublishSwapGeometry();
    sourceInputLayout_ = UINT32_MAX;
    sourceBitDepth_ = 0;
    sourceChromaWidthShift_ = sourceChromaHeightShift_ = 0;
    sourceExternal_ = false;
    sourceLimitedToNativeSize_ = false;
    sourceCoverArt_ = false;
    sourceImageMode_ = false;
    PublishSourceGeometry();
    hasCachedVideo_ = false;
    subtitleOverlayEnabled_.store(false, std::memory_order_release);
    subtitleOverlayCanvasWidth_.store(0, std::memory_order_release);
    subtitleOverlayCanvasHeight_.store(0, std::memory_order_release);
    hdrMonitor_ = nullptr;
    hdrSupportValid_ = false;
    hdrSupportCheckedAt_ = std::chrono::steady_clock::time_point::min();
    hdrSwapChainRejected_ = false;
    if (!releaseDevice) return;
    ReleaseCom(context_);
    ReleaseCom(device_);
    ReleaseCom(renderAdapter_);
}

FFFResult PlayerVideoRenderer::RecreateDeviceResources() noexcept {
    StopCoverBackdropThread();
    StopTimedTextThread();
    std::lock_guard deviceLock(deviceMutex_);
    ReleaseDeviceObjects();
    const auto result = EnsureDevice();
    if (result == FFFResult::Success)
        deviceRecoveryRequested_.store(false, std::memory_order_release);
    return result;
}

void PlayerVideoRenderer::ClearDeviceRecoveryRequest() noexcept {
    deviceRecoveryRequested_.store(false, std::memory_order_release);
}

void PlayerVideoRenderer::NoteRendererDiagnostic(const std::uint32_t bit, const char* const message) noexcept {
    if (message == nullptr || *message == '\0') return;
    const auto flag = 1u << bit;
    if ((noticedRendererBits_.fetch_or(flag, std::memory_order_relaxed) & flag) != 0) return;
    AppendDiagnosticNotice(message);
}

void PlayerVideoRenderer::AppendDiagnosticNotice(const char* const message) noexcept {
    if (message == nullptr || *message == '\0') return;
    try {
        constexpr std::size_t MaxDiagnosticNotices = 32;
        std::lock_guard lock(diagnosticMutex_);
        for (const auto& existing : diagnosticNotices_)
            if (existing == message) return;
        if (diagnosticNotices_.size() >= MaxDiagnosticNotices) return;
        diagnosticNotices_.emplace_back(message);
    } catch (...) {
    }
}

std::string PlayerVideoRenderer::DiagnosticNotices() const {
    try {
        std::lock_guard lock(diagnosticMutex_);
        std::string joined;
        for (const auto& line : diagnosticNotices_) {
            if (!joined.empty()) joined.push_back('\n');
            joined += line;
        }
        return joined;
    } catch (...) {
        return {};
    }
}

void PlayerVideoRenderer::ClearDiagnosticNotices() noexcept {
    try {
        std::lock_guard lock(diagnosticMutex_);
        diagnosticNotices_.clear();
    } catch (...) {
    }
    noticedRendererBits_.store(0, std::memory_order_relaxed);
    std::lock_guard deviceLock(deviceMutex_);
    if (d3d12_) d3d12_->ResetDiagnosticNotices();
}

void PlayerVideoRenderer::ResetMedia() noexcept {
    StopCoverBackdropThread();
    StopTimedTextThread();
    std::lock_guard deviceLock(deviceMutex_);
    ClearSurface();
    ReleaseTimedTextResources();
    if (d3d12_) {
        const auto hr = d3d12_->ResetVideo();
        if (FAILED(hr)) HandleD3D12Error(hr, "D3D12 media teardown");
    }
    uploadedTransform_.reset();
    cachedD3D12Dynamic_ = {};
    cachedD3D12Auxiliary_ = {};
    if (scaler_ != nullptr) { sws_freeContext(scaler_); scaler_ = nullptr; }
    if (adaptiveScaler_ != nullptr) { sws_freeContext(adaptiveScaler_); adaptiveScaler_ = nullptr; }
    ReleaseVideoProcessor();
    ReleaseVideoProcessorInputSurface();
    ReleaseSuperResolutionResources();
    ReleaseTrueHdrResources();
    ReleaseOffscreenTarget();
    ReleaseCoverBackdropResources();
    ReleaseScaleResources();
    // Media boundary: drop the CUDA binding before the planes it refers to, and forget
    // a refusal -- the next stream may be opened on another adapter entirely.
    cudaInterop_.Reset();
    cudaInteropRefused_.store(false, std::memory_order_relaxed);
    if (cudaTransferFrame_ != nullptr) av_frame_free(&cudaTransferFrame_);
    if (d3d11TransferFrame_ != nullptr) av_frame_free(&d3d11TransferFrame_);
    for (std::size_t plane = 0; plane < ARRAYSIZE(sourceTextures_); ++plane) {
        ReleaseCom(sourceViews_[plane]);
        ReleaseCom(sourceTextures_[plane]);
        ReleaseCom(uploadViews_[plane]);
        ReleaseCom(uploadTextures_[plane]);
        for (auto& slot : uploadStaging_) ReleaseCom(slot[plane]);
    }
    sourceWidth_ = sourceHeight_ = 0;
    displayWidth_ = displayHeight_ = 0;
    sourceInputLayout_ = UINT32_MAX;
    sourceBitDepth_ = 0;
    sourceChromaWidthShift_ = sourceChromaHeightShift_ = 0;
    sourceColorSpace_ = AVCOL_SPC_UNSPECIFIED;
    sourceChromaLocation_ = AVCHROMA_LOC_UNSPECIFIED;
    sourceFullRange_ = sourceInterlaced_ = false;
    sourcePeakNits_ = 100.0f;
    hdrProcessor_.Reset();
    // A previous 8K/RGBA64 source can leave hundreds of MiB in this staging
    // vector. Media replacement is already a pipeline boundary, so release it.
    std::vector<std::uint8_t>().swap(convertedRgb_);
    std::vector<float>().swap(packedFloat_);
    std::vector<std::uint8_t>().swap(adaptiveBuffer_);
    std::fill(std::begin(adaptivePlanes_), std::end(adaptivePlanes_), nullptr);
    hasCachedVideo_ = false; sourceExternal_ = false; sourceCudaInterop_ = false;
    sourceLimitedToNativeSize_ = false;
    sourceCoverArt_ = false;
    sourceImageMode_ = false;
    PublishSourceGeometry();
    viewZoomBits_.store(1.0f, std::memory_order_relaxed);
    viewPanXBits_.store(0.0f, std::memory_order_relaxed);
    viewPanYBits_.store(0.0f, std::memory_order_relaxed);
    projection360Enabled_.store(0, std::memory_order_release);
    view360YawBits_.store(std::bit_cast<float>(0.0f), std::memory_order_relaxed);
    view360PitchBits_.store(std::bit_cast<float>(0.0f), std::memory_order_relaxed);
    view360FovYBits_.store(std::bit_cast<float>(90.0f), std::memory_order_relaxed);
    lyricsLayoutEnabled_.store(false, std::memory_order_release);
    subtitleOverlayEnabled_.store(false, std::memory_order_release);
    subtitleOverlayCanvasWidth_.store(0, std::memory_order_release);
    subtitleOverlayCanvasHeight_.store(0, std::memory_order_release);
    // Same reason as the constructor: nothing on this path has drawn yet, so
    // resetting to D3D11VideoProcessor would advertise a scaling mechanism that
    // cannot have run.
    actualVideoScalingMode_.store(FFF3FPVideoScalingMode::Shader);
    videoGeneration_.store(0); presentedVideoGeneration_.store(0);
    countedVideoGeneration_.store(0);
    presentedVideoFrames_.store(0); coalescedVideoFrames_.store(0);
    swapChainPresents_.store(0); presentWait100ns_.store(0);
    deviceLockWait100ns_.store(0); softwareConvert100ns_.store(0); upload100ns_.store(0);
    uploadMapWait100ns_.store(0); uploadCopy100ns_.store(0);
    downscaleResample100ns_.store(0); scalePassCount_.store(0);
    uploadCount_.store(0); uploadCopyBytes_.store(0); uploadPath_.store(0);
    trueHdrBlit100ns_.store(0); vsrBlit100ns_.store(0);
    mainDraw100ns_.store(0); scalePass100ns_.store(0);
    {
        std::lock_guard lock(timedTextMutex_);
        ++presentationGeneration_;
        for (std::size_t index = 0; index < ARRAYSIZE(timedTextLayers_); ++index) {
            timedTextLayers_[index].reset();
            timedTextRenderedSequences_[index] = 0;
            timedTextRenderedCommandCounts_[index] = 0;
            timedTextRenderedHdrHighlights_[index] = false;
            timedTextPresentCounts_[index] = 0;
        }
        timedTextLayerTargetHz_.store(0.0f, std::memory_order_release);
    }
    timedTextCondition_.notify_one();
}

void PlayerVideoRenderer::TrimCachesForPause() noexcept {
    std::lock_guard deviceLock(deviceMutex_);
    if (d3d12_) {
        d3d12_->TrimCachesForPause();
        return;
    }
    // D3D11: keep sourceTextures_ (the paused picture may be re-presented) but
    // return the scale/SR/TrueHDR intermediates, the offscreen readback target
    // and the upload staging ring. All are rebuilt lazily on resume.
    ReleaseScaleResources();
    ReleaseSuperResolutionResources();
    ReleaseTrueHdrResources();
    ReleaseOffscreenTarget();
    for (auto& slot : uploadStaging_)
        for (auto& texture : slot) ReleaseCom(texture);
}

void PlayerVideoRenderer::ReturnIdleDevice() noexcept {
    std::lock_guard deviceLock(deviceMutex_);
    if (device_ != nullptr && context_ != nullptr) ReturnD3D11DeviceToPool(device_, context_);
    ReleaseCom(context_);
    ReleaseCom(device_);
    ReleaseCom(renderAdapter_);
}

void PlayerVideoRenderer::Close(const bool deferDeviceRelease) noexcept {
    // Join before taking deviceMutex_: the presenter may already be waiting in
    // PresentTimedText and must be allowed to leave that critical section.
    StopCoverBackdropThread();
    StopTimedTextThread();
    std::lock_guard deviceLock(deviceMutex_);
    ClearSurface();
    if (scaler_ != nullptr) { sws_freeContext(scaler_); scaler_ = nullptr; }
    if (adaptiveScaler_ != nullptr) { sws_freeContext(adaptiveScaler_); adaptiveScaler_ = nullptr; }
    ReleaseDeviceObjects(!deferDeviceRelease);
    ReleaseCom(writeFactory_);
    ReleaseCom(d2dFactory_);
    {
        std::lock_guard lock(timedTextMutex_);
        for (std::size_t index = 0; index < ARRAYSIZE(timedTextLayers_); ++index) {
            timedTextLayers_[index].reset();
            timedTextPresentCounts_[index] = 0;
        }
        timedTextLayerTargetHz_.store(0.0f, std::memory_order_release);
    }
    std::vector<std::uint8_t>().swap(convertedRgb_);
    std::vector<float>().swap(packedFloat_);
    std::vector<std::uint8_t>().swap(adaptiveBuffer_);
    std::fill(std::begin(adaptivePlanes_), std::end(adaptivePlanes_), nullptr);
    deviceRecoveryRequested_.store(false, std::memory_order_release);
}

FFF3FPColorMode PlayerVideoRenderer::ActualColorMode() const noexcept { return actualMode_; }
bool PlayerVideoRenderer::IsWideGamutSource() const noexcept {
    return sourceWideGamut_.load(std::memory_order_acquire);
}
float PlayerVideoRenderer::EffectivePaperWhiteNits() const noexcept {
    // SDR on scRGB anchors white at Windows SDR content brightness (1.0 = 80 nits).
    // HDR keeps the configured paper white.
    if (actualMode_ == FFF3FPColorMode::MapToHdr && !hdrProcessor_.IsHdrSourceStream()) {
        // Reported whenever Windows HDR is active. If the platform does not
        // report it, fall back to scRGB 1.0 (80 nits) rather than the 200-nit
        // graphics white: 80 is the contract reference and sits much closer to
        // what an ordinary SDR window looks like.
        return sdrWhiteLevelNits_ > 0.0f ? sdrWhiteLevelNits_ : 80.0f;
    }
    return paperWhiteNits_;
}

bool PlayerVideoRenderer::WantsScRgbPresentationPath(const std::uint32_t bitDepth) const noexcept {
    // HDR and wide gamut always need scRGB; Auto SDR also admits >8-bit sources.
    // Use the supplied depth because sourceBitDepth_ is unset before the first frame.
    if (hdrProcessor_.IsHdrSourceStream() || IsWideGamutSource()) return true;
    // RTX Video HDR turns an 8-bit SDR source into HDR output. MapToHdr
    // implies Auto unless the host explicitly opted out, so an HDR output
    // switch also brings the scRGB chain up for SDR content.
    if (requestedMode_ == FFF3FPColorMode::MapToHdr &&
        EffectiveVideoAutoHdrRequest() == FFF3FPVideoAutoHdr::Auto)
        return true;
    return sdrScRgbMode_ != 0 && bitDepth > 8;
}
float PlayerVideoRenderer::SourcePeakNits() const noexcept { return sourcePeakNits_; }
HdrFrameState PlayerVideoRenderer::HdrState() const noexcept { return hdrProcessor_.State(); }
std::uint32_t PlayerVideoRenderer::DynamicToneMappingFlags() const noexcept {
    return lastDynamicToneFlags_.load(std::memory_order_relaxed);
}
std::uint32_t PlayerVideoRenderer::DynamicWindowTargetPeakNits() const noexcept {
    return lastDynamicWindowTargetPeakNits_.load(std::memory_order_relaxed);
}
HdrFrameState PlayerVideoRenderer::StreamHdrState() const noexcept { return hdrProcessor_.StreamState(); }
HdrSourceColor PlayerVideoRenderer::FrameSourceColor() const noexcept { return hdrProcessor_.SourceColor(); }
bool PlayerVideoRenderer::IsHdrSourceStream() const noexcept { return hdrProcessor_.IsHdrSourceStream(); }
std::uint64_t PlayerVideoRenderer::PresentedVideoFrames() const noexcept { return presentedVideoFrames_.load(); }
void PlayerVideoRenderer::SetProgressiveStillPresentation(const bool enabled) noexcept {
    progressiveStillPresentation_.store(enabled, std::memory_order_release);
}
std::uint64_t PlayerVideoRenderer::CoalescedVideoFrames() const noexcept { return coalescedVideoFrames_.load(); }
std::uint64_t PlayerVideoRenderer::SwapChainPresents() const noexcept { return swapChainPresents_.load(); }
std::uint64_t PlayerVideoRenderer::SubmittedVideoGeneration() const noexcept { return videoGeneration_.load(); }
std::uint64_t PlayerVideoRenderer::PresentedVideoGeneration() const noexcept { return presentedVideoGeneration_.load(); }
bool PlayerVideoRenderer::HasPendingVideoPresentation() const noexcept {
    return videoGeneration_.load() > presentedVideoGeneration_.load() && HasOutputWindow();
}

FFFResult PlayerVideoRenderer::CopySdrFrame(void* pixels, std::uint32_t capacity,
    std::uint32_t& width, std::uint32_t& height, bool discOnly) noexcept {
    std::lock_guard deviceLock(deviceMutex_);
    if (!hasCachedVideo_ || !swapChain_ || (!d3d12_ && (!device_ || !context_))) return FFFResult::InvalidState;
    std::lock_guard presentLock(presentMutex_);
    width = swapWidth_; height = swapHeight_;
    const auto bytes = static_cast<std::uint64_t>(width) * height * 4;
    if (!pixels || bytes > capacity) return FFFResult::BufferTooSmall;
    if (d3d12_) {
        if (swapOutputBits_ != 8) return FFFResult::NotSupported;
        return ReadD3D12Picture(width, height, DXGI_FORMAT_B8G8R8A8_UNORM,
            0, 0, width, height, pixels, capacity, true, discOnly);
    }
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> target;
    auto result = AcquireBackBufferTarget(backBuffer.GetAddressOf(), target.GetAddressOf());
    if (result != FFFResult::Success) return result;
    D3D11_TEXTURE2D_DESC description{}; backBuffer->GetDesc(&description);
    if (description.Format != DXGI_FORMAT_B8G8R8A8_UNORM) return FFFResult::NotSupported;
    if (discOnly) { constexpr float clear[4]{}; context_->ClearRenderTargetView(target.Get(), clear); }
    // Readback path: SDR frame copy-out feeds the host's screenshot buffer, so it paints
    // the current texture without any stale-epoch gate.
    else { result = DrawCachedVideo(target.Get(), /*forPresent=*/false); if (result != FFFResult::Success) return result; }
    const TimedTextLayerSlot slots[] = {TimedTextLayerSlot::Danmaku, TimedTextLayerSlot::Subtitle,
        TimedTextLayerSlot::Lyrics, TimedTextLayerSlot::Disc, TimedTextLayerSlot::PlayerInformation};
    for (auto slot : slots) {
        if (discOnly && slot != TimedTextLayerSlot::Disc) continue;
        result = DrawTimedText(slot); if (result != FFFResult::Success) return result;
        CompositeTimedText(target.Get(), slot);
    }
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    description.Usage = D3D11_USAGE_STAGING; description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ; description.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device_->CreateTexture2D(&description, nullptr, &staging))) return FFFResult::DeviceFailure;
    context_->CopyResource(staging.Get(), backBuffer.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return FFFResult::DeviceFailure;
    for (unsigned y = 0; y < height; ++y)
        std::memcpy(static_cast<uint8_t*>(pixels) + static_cast<size_t>(y) * width * 4,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, width * 4);
    context_->Unmap(staging.Get(), 0);
    return FFFResult::Success;
}
bool PlayerVideoRenderer::HasOutputWindow() const noexcept {
    std::lock_guard lock(deviceMutex_);
    return window_ != nullptr && IsWindow(window_);
}
std::uint64_t PlayerVideoRenderer::PresentWait100ns() const noexcept { return presentWait100ns_.load(); }
std::uint64_t PlayerVideoRenderer::DeviceLockWait100ns() const noexcept { return deviceLockWait100ns_.load(); }
std::uint64_t PlayerVideoRenderer::SoftwareConvert100ns() const noexcept { return softwareConvert100ns_.load(); }
std::uint64_t PlayerVideoRenderer::Upload100ns() const noexcept { return upload100ns_.load(); }
std::uint64_t PlayerVideoRenderer::UploadMapWait100ns() const noexcept { return uploadMapWait100ns_.load(); }
std::uint64_t PlayerVideoRenderer::UploadCopy100ns() const noexcept { return uploadCopy100ns_.load(); }
std::uint64_t PlayerVideoRenderer::DownscaleResample100ns() const noexcept {
    return downscaleResample100ns_.load();
}
std::uint64_t PlayerVideoRenderer::ScalePassCount() const noexcept { return scalePassCount_.load(); }
std::uint64_t PlayerVideoRenderer::UploadCount() const noexcept { return uploadCount_.load(); }
std::uint64_t PlayerVideoRenderer::UploadCopyBytes() const noexcept { return uploadCopyBytes_.load(); }
std::uint32_t PlayerVideoRenderer::UploadPath() const noexcept { return uploadPath_.load(); }
std::uint64_t PlayerVideoRenderer::TrueHdrBlit100ns() const noexcept { return trueHdrBlit100ns_.load(); }
std::uint64_t PlayerVideoRenderer::VsrBlit100ns() const noexcept { return vsrBlit100ns_.load(); }
std::uint64_t PlayerVideoRenderer::MainDraw100ns() const noexcept { return mainDraw100ns_.load(); }
std::uint64_t PlayerVideoRenderer::ScalePass100ns() const noexcept { return scalePass100ns_.load(); }
std::uint32_t PlayerVideoRenderer::OutputBitDepth() const noexcept {
    return swapOutputBits_.load(std::memory_order_acquire);
}
FFF3FPVideoScalingMode PlayerVideoRenderer::ActualVideoScalingMode() const noexcept {
    return actualVideoScalingMode_.load();
}

FFFResult PlayerVideoRenderer::SetVideoSuperResolution(
    const FFF3FPVideoSuperResolution mode) noexcept {
    if (mode != FFF3FPVideoSuperResolution::Off &&
        mode != FFF3FPVideoSuperResolution::Auto)
        return FFFResult::InvalidArgument;
    // A fresh Auto request clears a previous driver rejection: the user may have
    // just turned the feature on in the NVIDIA control panel, and re-probing
    // costs one extension call per frame at worst until the next blit settles
    // it. This is the counterpart of the latch in ApplySuperResolution, so a
    // "latched off" state lasts until the next Auto request, not forever.
    const auto clearRejection = mode == FFF3FPVideoSuperResolution::Auto &&
        videoSuperResolutionRejected_.load(std::memory_order_acquire);
    // Drop the cached pass on every request. The extension is processor state
    // and a live pass never re-runs the negotiation, so without this a "fresh
    // Auto re-probes" promise is dead code while the cache is warm, and Off
    // keeps the whole upscaled surface plus its reference on the decoded
    // texture alive. Requests are user-paced, so the rebuild cost is noise.
    {
        std::lock_guard deviceLock(deviceMutex_);
        std::lock_guard statusLock(videoFeatureStatusMutex_);
        // Commit-time check: a concurrent SetComparisonMode(true) may have crossed
        // the session-level check after that check and before this lock. Re-check
        // under the device lock so Auto can never be committed into comparison mode.
        if (mode == FFF3FPVideoSuperResolution::Auto &&
            comparisonModeActive_.load(std::memory_order_acquire))
            return FFFResult::InvalidState;
        requestedVideoSuperResolution_.store(mode, std::memory_order_release);
        // A fresh request re-arms the cadence warning. The warning never turns
        // VSR off; it only tells the host to prompt on the original control.
        videoSuperResolutionCadenceWarning_.store(false, std::memory_order_release);
        vsrWindowStartMs_.store(0, std::memory_order_release);
        vsrWindowFrames_.store(0, std::memory_order_release);
        if (clearRejection)
            videoSuperResolutionRejected_.store(false, std::memory_order_release);
        if (mode == FFF3FPVideoSuperResolution::Off) {
            videoSuperResolutionReason_.store(FFF3FPVideoSuperResolutionReason::NotRequested,
                std::memory_order_release);
            videoSuperResolutionActive_.store(false, std::memory_order_release);
        }
        if (d3d12_) d3d12_->ResetNvidiaFailures();
        ReleaseSuperResolutionResources();
    }
    return FFFResult::Success;
}

FFF3FPVideoSuperResolution PlayerVideoRenderer::RequestedVideoSuperResolution() const noexcept {
    return requestedVideoSuperResolution_.load(std::memory_order_acquire);
}

bool PlayerVideoRenderer::VideoSuperResolutionActive() const noexcept {
    return videoSuperResolutionActive_.load(std::memory_order_acquire);
}

void PlayerVideoRenderer::FillVideoSuperResolutionStatus(
    FFF3FPVideoSuperResolutionStatus& status) const noexcept {
    std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
    status.requested = requestedVideoSuperResolution_.load(std::memory_order_acquire);
    status.nvidiaAdapter = nvidiaAdapter_.load(std::memory_order_acquire) ? 1u : 0u;
    status.active = videoSuperResolutionActive_.load(std::memory_order_acquire) ? 1u : 0u;
    status.driverRejected = videoSuperResolutionRejected_.load(std::memory_order_acquire) ? 1u : 0u;
    status.reason = status.active
        ? FFF3FPVideoSuperResolutionReason::None
        : videoSuperResolutionReason_.load(std::memory_order_acquire);
    status.sourceWidth = videoSuperResolutionSourceWidth_.load(std::memory_order_acquire);
    status.sourceHeight = videoSuperResolutionSourceHeight_.load(std::memory_order_acquire);
    status.targetWidth = videoSuperResolutionTargetWidth_.load(std::memory_order_acquire);
    status.targetHeight = videoSuperResolutionTargetHeight_.load(std::memory_order_acquire);
}

FFFResult PlayerVideoRenderer::SetVideoAutoHdr(
    const FFF3FPVideoAutoHdr mode) noexcept {
    if (mode != FFF3FPVideoAutoHdr::Off &&
        mode != FFF3FPVideoAutoHdr::Auto)
        return FFFResult::InvalidArgument;
    // A fresh Auto request clears the latches AND re-arms the driver probe:
    // a driver update (or an NVIDIA panel switch) can make TrueHDR appear
    // without the adapter changing. Same discipline as VSR.
    // Same reason as the VSR setter: the capability probe and the extension are
    // both processor state, and a warm pass would skip the probe entirely, so
    // the re-arm above would never reach the driver. Dropping the pass also
    // frees the 10-bit surface when the user turns the feature off.
    {
        std::lock_guard deviceLock(deviceMutex_);
        std::lock_guard statusLock(videoFeatureStatusMutex_);
        // Same commit-time gate as SetVideoSuperResolution: comparison mode must
        // not be re-entered by a racing Auto request.
        if (mode == FFF3FPVideoAutoHdr::Auto &&
            comparisonModeActive_.load(std::memory_order_acquire))
            return FFFResult::InvalidState;
        if (mode == FFF3FPVideoAutoHdr::Auto) {
            videoAutoHdrExplicitOff_.store(false, std::memory_order_release);
            videoTrueHdrRejected_.store(false, std::memory_order_release);
            videoTrueHdrProbed_.store(false, std::memory_order_release);
        } else {
            // Off is a real opt-out only while the HDR output mode is active. An
            // Off sent by a host before it selects MapToHdr is just its default,
            // and must not veto the automatic promotion described above.
            videoAutoHdrExplicitOff_.store(requestedMode_ == FFF3FPColorMode::MapToHdr,
                std::memory_order_release);
        }
        requestedVideoAutoHdr_.store(mode, std::memory_order_release);
        // A fresh request (Auto or Off) clears the stale cadence warning. The
        // warning never disables AutoHDR by itself.
        videoAutoHdrCadenceWarning_.store(false, std::memory_order_release);
        autoHdrWindowStartMs_.store(0, std::memory_order_release);
        autoHdrWindowFrames_.store(0, std::memory_order_release);
        if (mode == FFF3FPVideoAutoHdr::Off) {
            videoTrueHdrReason_.store(FFF3FPVideoAutoHdrReason::NotRequested,
                std::memory_order_release);
            videoTrueHdrActive_.store(false, std::memory_order_release);
        }
        if (d3d12_) d3d12_->ResetNvidiaFailures();
        ReleaseTrueHdrResources();
    }
    return FFFResult::Success;
}

FFF3FPVideoAutoHdr PlayerVideoRenderer::EffectiveVideoAutoHdrRequest() const noexcept {
    if (comparisonModeActive_.load(std::memory_order_acquire))
        return FFF3FPVideoAutoHdr::Off;
    if (requestedVideoAutoHdr_.load(std::memory_order_acquire) == FFF3FPVideoAutoHdr::Auto)
        return FFF3FPVideoAutoHdr::Auto;
    if (videoAutoHdrExplicitOff_.load(std::memory_order_acquire))
        return FFF3FPVideoAutoHdr::Off;
    // MapToHdr is the HDR output switch; without an explicit Off, it also
    // requests TrueHDR for the SDR sources that feature exists to convert.
    return requestedMode_ == FFF3FPColorMode::MapToHdr
        ? FFF3FPVideoAutoHdr::Auto
        : FFF3FPVideoAutoHdr::Off;
}

FFF3FPVideoAutoHdr PlayerVideoRenderer::RequestedVideoAutoHdr() const noexcept {
    return EffectiveVideoAutoHdrRequest();
}

void PlayerVideoRenderer::SetComparisonModeActive(const bool active) noexcept {
    comparisonModeActive_.store(active, std::memory_order_release);
}

bool PlayerVideoRenderer::VideoAutoHdrActive() const noexcept {
    return videoTrueHdrActive_.load(std::memory_order_acquire);
}

void PlayerVideoRenderer::FillVideoAutoHdrStatus(
    FFF3FPVideoAutoHdrStatus& status) const noexcept {
    std::lock_guard<std::recursive_mutex> statusLock(videoFeatureStatusMutex_);
    status.requested = EffectiveVideoAutoHdrRequest();
    status.nvidiaAdapter = nvidiaAdapter_.load(std::memory_order_acquire) ? 1u : 0u;
    status.active = videoTrueHdrActive_.load(std::memory_order_acquire) ? 1u : 0u;
    status.driverRejected = videoTrueHdrRejected_.load(std::memory_order_acquire) ? 1u : 0u;
    status.reason = status.active
        ? FFF3FPVideoAutoHdrReason::None
        : videoTrueHdrReason_.load(std::memory_order_acquire);
    status.sourceWidth = videoTrueHdrSourceWidth_.load(std::memory_order_acquire);
    status.sourceHeight = videoTrueHdrSourceHeight_.load(std::memory_order_acquire);
    status.outputWidth = videoTrueHdrOutputWidth_.load(std::memory_order_acquire);
    status.outputHeight = videoTrueHdrOutputHeight_.load(std::memory_order_acquire);
}

std::string PlayerVideoRenderer::FallbackReason() const {
    try { std::lock_guard fallbackLock(fallbackMutex_); return fallbackReason_; }
    catch (...) { return {}; }
}
std::string PlayerVideoRenderer::LastError() const { std::lock_guard lock(errorMutex_); return lastError_; }
void PlayerVideoRenderer::SetError(std::string message) noexcept {
    try { std::lock_guard lock(errorMutex_); lastError_ = std::move(message); } catch (...) {}
}
