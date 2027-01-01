#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "3FP/Api/FFF.Player.SpatialInput.h"
#include "3FP/Spatial/SpatialTypes.h"

namespace FFFPlayer::Spatial {

// Loads a spatial input module and owns exactly one open stream. The module only
// decodes an authorized bitstream into elements; all rendering stays in
// SpatialEngine. `ReadFrame` returns borrowed planar pointers that remain valid
// until the next push/read/seek/flush/close call, matching the ABI contract.
class SpatialInputHost {
public:
    SpatialInputHost() = default;
    ~SpatialInputHost();
    SpatialInputHost(const SpatialInputHost&) = delete;
    SpatialInputHost& operator=(const SpatialInputHost&) = delete;

    bool Open(const std::string& modulePathUtf8, std::string& error) noexcept;
    void Close() noexcept;

    bool Loaded() const noexcept { return api_ != nullptr; }
    bool HasStream() const noexcept { return stream_ != nullptr; }
    const char* Name() const noexcept { return api_ != nullptr && api_->name != nullptr ? api_->name : ""; }
    bool IsAuthorized(std::int32_t codecId) const noexcept;

    bool OpenStream(const FFF3FP_SIOpenDesc& desc, std::string& error) noexcept;
    void CloseStream() noexcept;

    bool PushPacket(const std::uint8_t* data, std::uint32_t size,
        std::int64_t position100ns, std::uint32_t flags, std::string& error) noexcept;

    // Returns true when `out` contains a frame. `needMore` is true when the
    // module has buffered the packet and has no frame yet. `endOfStream` is true
    // when the module reports EOS.
    bool ReadFrame(SpatialFrame& out, bool& needMore, bool& endOfStream,
        std::string& error) noexcept;

    bool Seek(std::int64_t position100ns, std::string& error) noexcept;
    bool Flush(std::string& error) noexcept;
    bool GetCapabilities(std::uint32_t& flags) const noexcept;
    bool GetLatency(std::uint32_t& frames) const noexcept;
    bool GetScene(FFF3FP_SIScene& scene) const noexcept;

private:
    void* module_ = nullptr;
    const FFF3FP_SpatialInputApi* api_ = nullptr;
    void* stream_ = nullptr;
    std::vector<std::vector<const float*>> planePointers_;
    std::uint32_t streamSampleRate_ = 0;
};

} // namespace FFFPlayer::Spatial
