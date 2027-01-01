#include "pch.h"
#include "3FP/Spatial/SofaRenderer.h"
#include "3FP/Audio/MonitorFir.h"

#include <cmath>
#include <filesystem>
#include <iterator>
#include <mysofa.h>

namespace FFFPlayer::Spatial {
namespace {
constexpr SpeakerId kOrder[] = {
    SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter, SpeakerId::LowFrequency,
    SpeakerId::BackLeft, SpeakerId::BackRight, SpeakerId::SideLeft, SpeakerId::SideRight,
    SpeakerId::TopFrontLeft, SpeakerId::TopFrontRight, SpeakerId::TopBackLeft, SpeakerId::TopBackRight
};
static_assert(std::size(kOrder) == 12);
constexpr std::uint32_t kMaxResponseFrames = 4096;
constexpr float kMatrixGain = 0.5f / 3.4641016151377544f; // 0.5 / sqrt(12)

void Require(bool condition, const char* why) {
    if (!condition) throw std::runtime_error(why);
}

// Keep a read-only handle across validation and publication so the model cannot
// be replaced between the worker's validation pass and the graph it publishes.
struct Asset {
    HANDLE handle;
    explicit Asset(const wchar_t* name) : handle(CreateFileW(name, GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    ~Asset() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
} // namespace

struct SofaRenderer::State {
    MonitorFir convolver;
    std::uint32_t rate = 0;
    std::atomic<bool> failed{false};

    void Build(const char* data, long dataSize, std::uint32_t hz) {
        rate = hz;
        int filterLength = 0;
        int sofaError = MYSOFA_OK;
        std::unique_ptr<MYSOFA_EASY, decltype(&mysofa_close)> easy(
            mysofa_open_data(data, dataSize, static_cast<float>(hz), &filterLength, &sofaError), mysofa_close);
        Require(easy && sofaError == MYSOFA_OK, "Cannot parse or resample SOFA asset");
        Require(filterLength > 0 && filterLength <= static_cast<int>(kMaxResponseFrames),
            "SOFA impulse response exceeds 4096-frame limit");

        std::vector<std::vector<std::vector<float>>> matrix(
            2, std::vector<std::vector<float>>(std::size(kOrder)));
        std::vector<float> left(static_cast<std::size_t>(filterLength));
        std::vector<float> right(static_cast<std::size_t>(filterLength));
        const auto makeDelayedResponse = [this, filterLength](const float* source, float delaySeconds) {
            Require(std::isfinite(delaySeconds) && delaySeconds >= 0.0f,
                "SOFA contains an invalid receiver delay");
            const double delay = static_cast<double>(delaySeconds) * rate;
            Require(std::isfinite(delay) && delay <= kMaxResponseFrames - filterLength,
                "SOFA response plus receiver delay exceeds 4096 frames");
            const auto whole = static_cast<std::size_t>(std::floor(delay));
            const double fraction = delay - whole;
            const auto length = static_cast<std::size_t>(filterLength) + whole +
                (fraction > 1e-7 ? 1u : 0u);
            std::vector<float> response(length, 0.0f);
            for (int i = 0; i < filterLength; ++i) {
                Require(std::isfinite(source[i]) && std::abs(source[i]) <= 8.0f,
                    "SOFA contains an invalid impulse response");
                const float value = source[i] * kMatrixGain;
                response[whole + static_cast<std::size_t>(i)] +=
                    static_cast<float>(value * (1.0 - fraction));
                if (fraction > 1e-7) {
                    response[whole + static_cast<std::size_t>(i) + 1] +=
                        static_cast<float>(value * fraction);
                }
            }
            return response;
        };

        for (std::size_t channel = 0; channel < std::size(kOrder); ++channel) {
            const auto direction = SpeakerPosition(kOrder[channel], LayoutId::Layout7_1_4);
            const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y +
                direction.z * direction.z);
            Require(std::isfinite(length) && length > 0.0f, "Invalid 7.1.4 speaker position");
            // Engine space is right/up/front; SOFA listener space is front/left/up.
            const float x = direction.z / length;
            const float y = -direction.x / length;
            const float z = direction.y / length;
            float delayLeft = 0.0f, delayRight = 0.0f;
            mysofa_getfilter_float(easy.get(), x, y, z, left.data(), right.data(), &delayLeft, &delayRight);
            matrix[0][channel] = makeDelayedResponse(left.data(), delayLeft);
            matrix[1][channel] = makeDelayedResponse(right.data(), delayRight);
        }
        std::string error;
        Require(convolver.LoadImpulseResponseMatrix(matrix, hz, error), error.c_str());
    }

    const char* Render(const SpatialRenderBuffer& bus, SpatialRenderBuffer& stereo) noexcept {
        std::array<const float*, std::size(kOrder)> inputs{};
        std::array<float*, 2> outputs{stereo.Plane(0), stereo.Plane(1)};
        for (std::size_t channel = 0; channel < inputs.size(); ++channel) {
            inputs[channel] = bus.Plane(static_cast<std::uint32_t>(channel));
            if (!inputs[channel]) return "Missing SOFA input channel";
            for (std::uint32_t frame = 0; frame < bus.Frames(); ++frame) {
                if (!std::isfinite(inputs[channel][frame])) return "Non-finite SOFA input";
            }
        }
        if (!outputs[0] || !outputs[1]) return "Missing SOFA output channel";
        return convolver.ProcessMatrix(inputs.data(), inputs.size(), outputs.data(), outputs.size(), bus.Frames())
            ? nullptr : "SOFA FIR matrix rejected block";
    }

    // Offline checks reject silent/aliased channel directions and ensure each
    // response fits the supported window; they do not claim perceptual accuracy.
    void Validate() {
        constexpr std::uint32_t window = kMaxResponseFrames;
        std::array<std::vector<float>, std::size(kOrder)> inputData;
        std::array<std::vector<float>, 2> outputData;
        std::array<const float*, std::size(kOrder)> inputs{};
        std::array<float*, 2> outputs{};
        for (std::size_t i = 0; i < inputData.size(); ++i) {
            inputData[i].resize(window);
            inputs[i] = inputData[i].data();
        }
        for (std::size_t i = 0; i < outputData.size(); ++i) {
            outputData[i].resize(window);
            outputs[i] = outputData[i].data();
        }
        std::vector<std::vector<float>> responses;
        for (std::size_t channel = 0; channel < inputData.size(); ++channel) {
            for (auto& input : inputData) std::fill(input.begin(), input.end(), 0.0f);
            for (auto& output : outputData) std::fill(output.begin(), output.end(), 0.0f);
            inputData[channel][0] = 0.5f;
            convolver.Reset();
            Require(convolver.ProcessMatrix(inputs.data(), inputs.size(), outputs.data(), outputs.size(), window),
                "Cannot validate SOFA response matrix");
            std::vector<float> response;
            for (std::size_t ear = 0; ear < outputData.size(); ++ear) {
                const auto* samples = outputData[ear].data();
                if (std::none_of(samples, samples + window,
                    [](float value) { return std::abs(value) >= 1e-6f; })) {
                    throw std::runtime_error(std::string("Silent SOFA response: ") + SpeakerName(kOrder[channel]));
                }
                if (!std::all_of(samples, samples + window,
                    [](float value) { return std::isfinite(value); })) {
                    throw std::runtime_error("Non-finite SOFA impulse response");
                }
                response.insert(response.end(), samples, samples + window);
            }
            for (const auto& prior : responses) {
                if (std::equal(prior.begin(), prior.end(), response.begin(),
                    [](float a, float b) { return std::abs(a - b) < 1e-7f; })) {
                    throw std::runtime_error(std::string("Duplicate SOFA response: ") + SpeakerName(kOrder[channel]));
                }
            }
            responses.push_back(std::move(response));
        }
        convolver.Reset();
    }
};

SofaRenderer::~SofaRenderer() {
    Disable();
    CollectRetired();
}

bool SofaRenderer::Prepare(const std::wstring& absoluteFile, std::uint32_t sampleRate, std::string& error) {
    error.clear();
    CollectRetired();
    try {
        Require(sampleRate == 44100 || sampleRate == 48000 || sampleRate == 96000,
            "SOFA supports 44100, 48000 or 96000 Hz only");
        const auto& layout = GetLayout(LayoutId::Layout7_1_4);
        Require(layout.channels == std::size(kOrder) &&
            std::equal(std::begin(kOrder), std::end(kOrder), layout.speakers.begin()),
            "Unsupported 7.1.4 channel order");
        const std::filesystem::path path(absoluteFile);
        Require(absoluteFile.find(L'\0') == std::wstring::npos && path.is_absolute() &&
            path.root_name().native().size() == 2 && _wcsicmp(path.extension().c_str(), L".sofa") == 0,
            "Expected an absolute local drive path to a .sofa file");
        Asset asset(absoluteFile.c_str());
        LARGE_INTEGER length{};
        Require(asset.handle != INVALID_HANDLE_VALUE && GetFileType(asset.handle) == FILE_TYPE_DISK &&
            GetFileSizeEx(asset.handle, &length) && length.QuadPart > 0 && length.QuadPart <= 128ll * 1024 * 1024,
            "SOFA asset missing, inaccessible, empty or larger than 128 MiB");
        std::vector<char> data(static_cast<std::size_t>(length.QuadPart));
        DWORD bytesRead = 0;
        Require(ReadFile(asset.handle, data.data(), static_cast<DWORD>(data.size()), &bytesRead, nullptr) &&
            bytesRead == data.size(), "Cannot read complete SOFA asset");
        {
            State probe;
            probe.Build(data.data(), static_cast<long>(data.size()), sampleRate);
            probe.Validate();
        }
        auto next = std::make_unique<State>();
        next->Build(data.data(), static_cast<long>(data.size()), sampleRate);
        Publish(next.release());
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

void SofaRenderer::Publish(State* next) noexcept {
    publicationEpoch_.fetch_add(1); // enter odd publication epoch
    // Ready is an identity-only readiness query: compare this pointer, never
    // dereference it. Announce next before it can be acquired by Process, so a
    // render failure cannot be overwritten by a late readiness publication.
    ready_.store(next);
    // Single-reader hazard pointer. Seq-cst order ensures the reader either
    // protects old before our scan, or observes the replacement on recheck.
    auto* old = current_.exchange(next);
    const auto* active = inUse_.load();
    if (retired_ != active) {
        delete retired_;
        retired_ = nullptr;
    }
    if (old && old == active) retired_ = old;
    else delete old;
    publicationEpoch_.fetch_add(1); // publish stable even epoch
}

void SofaRenderer::CollectRetired() noexcept {
    if (retired_ && retired_ != inUse_.load()) {
        delete retired_;
        retired_ = nullptr;
    }
}

void SofaRenderer::Disable() noexcept { Publish(nullptr); }

bool SofaRenderer::Ready() const noexcept {
    return ready_.load() != nullptr;
}

bool SofaRenderer::Process(const SpatialRenderBuffer& bus, LayoutId layout, std::uint32_t sampleRate,
    SpatialRenderBuffer& stereo) noexcept {
    const auto epochBefore = publicationEpoch_.load();
    auto* state = current_.load();
    inUse_.store(state);
    const char* reason = nullptr;
    if (!state) reason = "SOFA not configured";
    // Do not touch state until the hazard pointer and identity have both been
    // rechecked. The epoch also prevents allocator-reuse ABA if Publish
    // reclaimed the first pointer before inUse_ was visible.
    const auto currentAfter = current_.load();
    const auto epochAfter = publicationEpoch_.load();
    const bool protectedState = state && !(epochBefore & 1u) &&
        epochBefore == epochAfter && state == currentAfter;
    if (state && !protectedState) reason = "SOFA graph changed during block acquisition";
    else if (protectedState && state->failed.load()) reason = "SOFA graph invalid; reprepare required";
    else if (protectedState) {
        if (layout != LayoutId::Layout7_1_4 || bus.Channels() != 12 || stereo.Channels() != 2)
            reason = "SOFA requires 7.1.4 input and stereo destination";
        else if (sampleRate != state->rate) reason = "SOFA sample rate changed";
        else if (!bus.Frames() || bus.Frames() > MaxFrames || bus.Frames() != stereo.Frames())
            reason = "Unsupported SOFA frame count";
        else reason = state->Render(bus, stereo);
        if (reason && protectedState) {
            state->failed.store(true);
            auto* expected = state;
            ready_.compare_exchange_strong(expected, nullptr);
        }
    }
    inUse_.store(nullptr);
    lastError_.store(reason ? reason : "");
    return reason == nullptr;
}

} // namespace FFFPlayer::Spatial
