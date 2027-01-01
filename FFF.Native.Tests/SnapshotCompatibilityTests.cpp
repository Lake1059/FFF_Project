#include "3FP/Api/FFF.Player.Api.h"

#include <windows.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
int failures = 0;
int checks = 0;
void Check(bool condition, const char* label) {
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL %s\n", label); }
}

struct Layout { std::uint32_t version; std::uint32_t size; };
constexpr Layout layouts[] = {{21, 512}, {23, 608}, {24, 616}, {25, 624}};
constexpr unsigned char sentinel = 0xCD;

bool Sentinel(const unsigned char* bytes, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) if (bytes[i] != sentinel) return false;
    return true;
}

void Header(void* buffer, std::uint32_t capacity, std::uint32_t version) {
    const std::uint32_t header[] = {capacity, version};
    std::memcpy(buffer, header, sizeof(header));
}

void CheckLayout(FFF3FPHandle player, Layout layout) {
    // Place the exact historical buffer against a no-access page. A full-size
    // store into a legacy buffer must fail this test, not merely alter a canary.
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    auto* allocation = static_cast<unsigned char*>(VirtualAlloc(nullptr,
        system.dwPageSize * 2ull, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    Check(allocation != nullptr, "allocate guarded snapshot buffer");
    if (!allocation) return;
    DWORD oldProtect = 0;
    const bool guarded = VirtualProtect(allocation + system.dwPageSize,
        system.dwPageSize, PAGE_NOACCESS, &oldProtect) != FALSE;
    Check(guarded, "protect snapshot buffer boundary");
    if (!guarded) { VirtualFree(allocation, 0, MEM_RELEASE); return; }
    auto* bytes = allocation + system.dwPageSize - layout.size;
    std::memset(allocation, sentinel, system.dwPageSize);
    Header(bytes, layout.size, layout.version);
    const auto result = FFF3FP_GetSnapshot(player, reinterpret_cast<FFF3FPSnapshot*>(bytes));
    std::printf("snapshot version=%u capacity=%u result=%d\n", layout.version,
        layout.size, static_cast<int>(result));
    Check(result == FFFResult::Success, "historical snapshot accepted at exact capacity");
    std::uint32_t header[2]{};
    std::memcpy(header, bytes, sizeof(header));
    Check(header[0] == layout.size && header[1] == layout.version,
        "snapshot returns requested layout header");
    Check(Sentinel(allocation, system.dwPageSize - layout.size),
        "snapshot does not write before destination");
    if (result == FFFResult::Success) {
        FFF3FPSnapshot copy{};
        std::memcpy(&copy, bytes, layout.size);
        Check(copy.state == FFF3FPState::Idle, "snapshot reports idle session state");
        if (layout.version == 23) Check(copy.decodeSkipRung == 0, "v23 tail padding stays zero");
        if (layout.version == 24) Check(copy.audioNeedsModule == 0, "v24 tail padding stays zero");
    }
    VirtualFree(allocation, 0, MEM_RELEASE);

    // Larger callers still receive only their requested frozen prefix.
    alignas(FFF3FPSnapshot) std::array<unsigned char, sizeof(FFF3FPSnapshot) + 32> oversized;
    oversized.fill(sentinel);
    Header(oversized.data(), static_cast<std::uint32_t>(oversized.size()), layout.version);
    Check(FFF3FP_GetSnapshot(player, reinterpret_cast<FFF3FPSnapshot*>(oversized.data())) ==
        FFFResult::Success, "larger buffer accepted for supported layout");
    Check(Sentinel(oversized.data() + layout.size, oversized.size() - layout.size),
        "snapshot leaves bytes beyond requested layout unchanged");

    // Rejected requests must be non-mutating, including their original header.
    oversized.fill(sentinel);
    Header(oversized.data(), layout.size - 1, layout.version);
    const auto before = oversized;
    Check(FFF3FP_GetSnapshot(player, reinterpret_cast<FFF3FPSnapshot*>(oversized.data())) ==
        FFFResult::InvalidArgument, "undersized snapshot buffer rejected");
    Check(oversized == before, "rejected undersized request leaves buffer unchanged");
}
} // namespace

int main() {
    FFF3FPConfiguration configuration{};
    configuration.size = sizeof(configuration);
    configuration.version = 20;
    configuration.decodeMode = FFF3FPDecodeMode::Cpu;
    configuration.colorMode = FFF3FPColorMode::MapToSdr;
    configuration.sdrPeakNits = 100.0f;
    configuration.hdrPeakNits = 1000.0f;
    configuration.sdrPaperWhiteNits = 100.0f;
    configuration.preferredAdapterIndex = -1;
    FFF3FPHandle player = nullptr;
    Check(FFF3FP_Create(&configuration, &player) == FFFResult::Success && player,
        "create media-independent snapshot session");
    if (!player) return 1;
    for (const auto layout : layouts) CheckLayout(player, layout);
    for (const std::uint32_t version : {0u, 20u, 22u, 26u, 0xFFFFFFFFu}) {
        FFF3FPSnapshot snapshot{};
        snapshot.size = sizeof(snapshot);
        snapshot.version = version;
        const auto before = snapshot;
        Check(FFF3FP_GetSnapshot(player, &snapshot) == FFFResult::InvalidArgument,
            "unknown snapshot version rejected");
        Check(std::memcmp(&snapshot, &before, sizeof(snapshot)) == 0,
            "unknown version rejection leaves buffer unchanged");
    }
    Check(FFF3FP_GetSnapshot(player, nullptr) == FFFResult::InvalidArgument, "null snapshot rejected");
    FFF3FP_Destroy(player);
    std::printf("Snapshot compatibility: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
