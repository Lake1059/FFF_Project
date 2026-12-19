#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "3FP/Api/FFF.Player.LicensedSpatial.h"

namespace FFFPlayer::Spatial {

// One copied PCM block from a licensed module. Planar float32 is flattened to
// interleaved here so the kernel can wrap it in an AVFrame without depending on
// a module-owned buffer outliving the call.
struct LicensedPcm {
    std::uint32_t channels = 0;
    std::uint32_t frames = 0;
    std::uint32_t sampleRate = 0;
    std::uint32_t route = FFF3FP_LS_ROUTE_PCM_BED;
    std::uint32_t spatialProcessed = 0;
    std::uint32_t loudnessApplied = 0;
    std::uint32_t limiterApplied = 0;
    std::int64_t position100ns = 0;
    std::vector<float> interleaved;
};

// Loads a licensed spatial module and owns exactly one open stream. The host
// never interprets the bitstream: it asks the module for authorization, opens a
// stream, feeds access units, and receives finished PCM or a passthrough verdict.
class LicensedSpatialHost {
public:
    LicensedSpatialHost() = default;
    ~LicensedSpatialHost();
    LicensedSpatialHost(const LicensedSpatialHost&) = delete;
    LicensedSpatialHost& operator=(const LicensedSpatialHost&) = delete;

    // Loads the module PE and resolves its entry table. `modulePathUtf8` is a
    // filesystem path; the caller decides where the module lives.
    bool Open(const std::string& modulePathUtf8, std::string& error) noexcept;
    void Close() noexcept;

    bool Loaded() const noexcept { return api_ != nullptr; }
    bool HasStream() const noexcept { return stream_ != nullptr; }
    const char* Name() const noexcept { return api_ != nullptr && api_->name != nullptr ? api_->name : ""; }
    bool IsAuthorized(std::int32_t codecId) const noexcept;

    bool OpenStream(const FFF3FP_LSStreamDesc& desc, std::string& error) noexcept;
    void CloseStream() noexcept;

    // Returns true when the module produced a PCM block. `out.frames == 0` with a
    // true return means the module buffered the unit; the caller simply feeds
    // the next one.
    bool Decode(const std::uint8_t* data, std::uint32_t size, std::int64_t position100ns,
        LicensedPcm& out, std::string& error) noexcept;
    bool Flush(std::string& error) noexcept;
    bool SetParam(const void* command) noexcept;
    // Diagnostics for the host's scene view. The module remains the renderer;
    // this is a read-only copy of what it reports, never a kernel placement.
    bool GetSceneInfo(FFF3FP_LSSceneInfo& info) noexcept;

private:
    void* module_ = nullptr;
    const FFF3FP_LicensedSpatialApi* api_ = nullptr;
    void* stream_ = nullptr;
};

} // namespace FFFPlayer::Spatial
