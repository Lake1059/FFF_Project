#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {
using SetRuntimeDirectoryFn = std::int32_t(__cdecl*)(const char*);
using ProbeRuntimeCapabilitiesFn = std::int32_t(__cdecl*)(const char*, char*, std::uint32_t,
    std::uint32_t*);

constexpr std::int32_t ResultSuccess = 0;
constexpr std::int32_t ResultBufferTooSmall = -3;

std::wstring ModuleDirectory() {
    std::vector<wchar_t> buffer(MAX_PATH);
    for (;;) {
        const auto length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) return {};
        if (length < buffer.size() - 1) {
            std::wstring path(buffer.data(), length);
            const auto separator = path.find_last_of(L"\\/");
            return separator == std::wstring::npos ? std::wstring{} : path.substr(0, separator);
        }
        buffer.resize(buffer.size() * 2);
    }
}

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    const auto required = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.c_str(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0) return {};
    std::string result(static_cast<std::size_t>(required), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.c_str(),
        static_cast<int>(value.size()), result.data(), required, nullptr, nullptr);
    return result;
}

std::string ReadStdin() {
    const auto input = GetStdHandle(STD_INPUT_HANDLE);
    std::string content;
    if (input == nullptr || input == INVALID_HANDLE_VALUE) return content;
    char buffer[4096];
    for (;;) {
        DWORD readNow = 0;
        const auto ok = ReadFile(input, buffer, sizeof(buffer), &readNow, nullptr);
        if (!ok || readNow == 0) break;
        content.append(buffer, readNow);
    }
    return content;
}

void WriteStdout(const std::string& content) {
    const auto output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (output == nullptr || output == INVALID_HANDLE_VALUE) return;
    std::size_t offset = 0;
    while (offset < content.size()) {
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(65536, content.size() - offset));
        DWORD written = 0;
        if (!WriteFile(output, content.data() + offset, chunk, &written, nullptr) || written == 0) break;
        offset += written;
    }
}

int WriteFailure(const char* code) {
    WriteStdout(std::string("{\"probeVersion\":1,\"error\":\"") + code +
        "\",\"ffmpegMajorsMatch\":false,\"items\":[]}");
    return 2;
}
} // namespace

int wmain(int argc, wchar_t* argv[]) {
    if (argc < 2) {
        return WriteFailure("usage_missing_runtime_directory");
    }
    const std::wstring runtimeDirectory = argv[1];
    const std::wstring nativePath = argc >= 3 && argv[2][0] != L'\0'
        ? std::wstring(argv[2])
        : ModuleDirectory() + L"\\FFF.Native.dll";

    const auto native = LoadLibraryExW(nativePath.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (native == nullptr) return WriteFailure("native_load_failed");

    const auto setRuntimeDirectory = reinterpret_cast<SetRuntimeDirectoryFn>(
        GetProcAddress(native, "FFF_SetRuntimeDirectory"));
    const auto probe = reinterpret_cast<ProbeRuntimeCapabilitiesFn>(
        GetProcAddress(native, "FFF_ProbeRuntimeCapabilities"));
    if (setRuntimeDirectory == nullptr || probe == nullptr) {
        return WriteFailure("missing_export");
    }

    const auto directoryUtf8 = WideToUtf8(runtimeDirectory);
    if (directoryUtf8.empty()) return WriteFailure("invalid_runtime_directory");
    if (setRuntimeDirectory(directoryUtf8.c_str()) != ResultSuccess) {
        return WriteFailure("set_runtime_directory_failed");
    }

    const std::string request = ReadStdin();
    std::uint32_t requiredSize = 0;
    auto result = probe(request.c_str(), nullptr, 0, &requiredSize);
    if (result != ResultSuccess && result != ResultBufferTooSmall) {
        return WriteFailure("probe_failed");
    }
    std::vector<char> output(requiredSize > 0 ? requiredSize : 1, '\0');
    result = probe(request.c_str(), output.data(), static_cast<std::uint32_t>(output.size()), &requiredSize);
    if (result != ResultSuccess) return WriteFailure("probe_failed");

    WriteStdout(std::string(output.data(), strnlen(output.data(), output.size())));
    return 0;
}
