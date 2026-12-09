#include "3FP/Api/FFF.Player.Api.h"

#include <chrono>
#include <cstdio>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

namespace {

std::string ExeDirectoryUtf8() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return ".";
    std::wstring wide(exePath, length);
    const auto slash = wide.find_last_of(L"\\/");
    const std::wstring dir = slash == std::wstring::npos ? L"." : wide.substr(0, slash);
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return ".";
    std::string result(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, result.data(), bytes, nullptr, nullptr);
    if (!result.empty() && result.back() == '\0') result.pop_back();
    return result;
}

std::string LocalFixturePath() {
    return ExeDirectoryUtf8() + "\\..\\assets\\test.mp4";
}

FFF3FPHandle CreatePlayer() {
    FFF3FPConfiguration config{};
    config.size = sizeof(config);
    config.version = 20;
    config.decodeMode = FFF3FPDecodeMode::Cpu;
    config.colorMode = FFF3FPColorMode::MapToSdr;
    config.sdrPeakNits = 100.0f;
    config.hdrPeakNits = 1000.0f;
    config.sdrPaperWhiteNits = 100.0f;
    config.preferredAdapterIndex = -1;
    FFF3FPHandle player = nullptr;
    return FFF3FP_Create(&config, &player) == FFFResult::Success ? player : nullptr;
}

FFFResult OpenLocal(FFF3FPHandle player) {
    FFF3FPIoOptions options{};
    options.size = sizeof(options);
    options.version = 1;
    options.flags = FFF3FPIoCorrectnessFirst;
    options.openDeadlineMs = 15000;
    return FFF3FP_OpenEx(player, LocalFixturePath().c_str(), &options);
}
} // namespace

int main() {
    std::vector<FFF3FPHandle> players;
    for (int i = 0; i < 9; ++i) {
        auto* player = CreatePlayer();
        if (player == nullptr || OpenLocal(player) != FFFResult::Success) {
            std::fprintf(stderr, "route %d open failed\n", i);
            return 1;
        }
        players.push_back(player);
    }
    auto* tenth = CreatePlayer();
    const auto rejected = OpenLocal(tenth);
    std::printf("tenth=%d\n", static_cast<int>(rejected));
    if (rejected != FFFResult::ResourceExhausted) return 1;
    FFF3FP_Destroy(tenth);
    for (auto* player : players) FFF3FP_Close(player);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    for (auto* player : players) FFF3FP_Destroy(player);
    auto* afterRelease = CreatePlayer();
    const auto reopened = OpenLocal(afterRelease);
    std::printf("after-release=%d\n", static_cast<int>(reopened));
    if (reopened != FFFResult::Success) return 1;
    FFF3FP_Close(afterRelease);
    FFF3FP_Destroy(afterRelease);
    std::printf("PASS nine-route admission and release\n");
    return 0;
}
