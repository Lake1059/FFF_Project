#include "pch.h"
#include "Shared/Ffmpeg/FfmpegRuntimeConfig.h"

#include <delayimp.h>

extern HMODULE g_fffNativeModule;

namespace {

struct DelayLoadedModule {
    const char* importName;
    const wchar_t* filePrefix;
    bool configurable;
};

constexpr DelayLoadedModule Modules[] = {
    { "bluray-3.dll", L"bluray", false },
    { "ass-9.dll", L"ass", false },
    { "avcodec-63.dll", L"avcodec", true },
    { "avformat-63.dll", L"avformat", true },
    { "avutil-61.dll", L"avutil", true },
    { "swresample-7.dll", L"swresample", true },
    { "swscale-10.dll", L"swscale", true },
    { "avfilter-12.dll", L"avfilter", true },
};

std::mutex RuntimeConfigMutex;
std::wstring ConfiguredRuntimeDirectory;
std::wstring EffectiveRuntimeDirectory;
bool FfmpegRuntimeTouched = false;

bool EqualsIgnoreCase(const wchar_t* left, const wchar_t* right) {
    return CompareStringOrdinal(left, -1, right, -1, TRUE) == CSTR_EQUAL;
}

bool IsSupportedModuleName(const wchar_t* fileName, const wchar_t* prefix) {
    const auto prefixLength = wcslen(prefix);
    const auto fileNameLength = wcslen(fileName);
    if (fileNameLength < prefixLength + 4 ||
        CompareStringOrdinal(fileName, static_cast<int>(prefixLength), prefix,
            static_cast<int>(prefixLength), TRUE) != CSTR_EQUAL ||
        CompareStringOrdinal(fileName + fileNameLength - 4, 4, L".dll", 4, TRUE) != CSTR_EQUAL) {
        return false;
    }

    auto suffix = fileName + prefixLength;
    if (*suffix == L'\0') return false;
    if (EqualsIgnoreCase(suffix, L".dll")) return true;
    if (*suffix++ != L'-') return false;
    if (*suffix == L'\0') return false;
    while (*suffix != L'\0' && *suffix != L'.') {
        if (*suffix < L'0' || *suffix > L'9') return false;
        ++suffix;
    }
    return EqualsIgnoreCase(suffix, L".dll");
}

std::wstring GetDirectory(HMODULE module) {
    std::vector<wchar_t> path(MAX_PATH);
    for (;;) {
        const auto length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) return {};
        if (length < path.size() - 1) {
            std::wstring result(path.data(), length);
            const auto separator = result.find_last_of(L"\\/");
            return separator == std::wstring::npos ? std::wstring{} : result.substr(0, separator);
        }
        path.resize(path.size() * 2);
    }
}

HMODULE LoadMatchingModule(const wchar_t* directory, const wchar_t* prefix, std::wstring* loadedPath = nullptr) {
    if (directory == nullptr || *directory == L'\0') return nullptr;

    const std::wstring searchPath = std::wstring(directory) + L"\\" + prefix + L"*.dll";
    WIN32_FIND_DATAW findData{};
    const auto search = FindFirstFileW(searchPath.c_str(), &findData);
    if (search == INVALID_HANDLE_VALUE) return nullptr;

    std::wstring selected;
    do {
        if ((findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
            IsSupportedModuleName(findData.cFileName, prefix)) {
            const std::wstring candidate = std::wstring(directory) + L"\\" + findData.cFileName;
            if (EqualsIgnoreCase(findData.cFileName, (std::wstring(prefix) + L".dll").c_str())) {
                selected = candidate;
                break;
            }
            if (selected.empty() || CompareStringOrdinal(candidate.c_str(), -1, selected.c_str(), -1, TRUE) == CSTR_GREATER_THAN) {
                selected = candidate;
            }
        }
    } while (FindNextFileW(search, &findData));
    FindClose(search);

    if (selected.empty()) return nullptr;
    const auto loaded = LoadLibraryExW(selected.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (loaded != nullptr && loadedPath != nullptr) *loadedPath = selected;
    return loaded;
}

FARPROC WINAPI DelayLoadHook(const unsigned notification, PDelayLoadInfo delayLoadInfo) {
    if (notification != dliNotePreLoadLibrary || delayLoadInfo == nullptr || delayLoadInfo->szDll == nullptr) {
        return nullptr;
    }

    for (const auto& module : Modules) {
        if (_stricmp(delayLoadInfo->szDll, module.importName) != 0) continue;

        std::wstring configuredDirectory;
        if (module.configurable) {
            std::lock_guard lock(RuntimeConfigMutex);
            FfmpegRuntimeTouched = true;
            configuredDirectory = ConfiguredRuntimeDirectory;
        }
        if (module.configurable && !configuredDirectory.empty()) {
            // 手动/自动解析出的核心目录是唯一来源：找不到直接失败，不跨目录混拼。
            std::wstring selectedPath;
            if (const auto loaded = LoadMatchingModule(configuredDirectory.c_str(), module.filePrefix, &selectedPath)) {
                std::lock_guard lock(RuntimeConfigMutex);
                if (EffectiveRuntimeDirectory.empty()) EffectiveRuntimeDirectory = configuredDirectory;
                return reinterpret_cast<FARPROC>(loaded);
            }
            return nullptr;
        }

        const auto nativeDirectory = GetDirectory(g_fffNativeModule);
        std::wstring selectedPath;
        if (const auto loaded = LoadMatchingModule(nativeDirectory.c_str(), module.filePrefix, &selectedPath)) {
            if (module.configurable) {
                std::lock_guard lock(RuntimeConfigMutex);
                if (EffectiveRuntimeDirectory.empty()) EffectiveRuntimeDirectory = nativeDirectory;
            }
            return reinterpret_cast<FARPROC>(loaded);
        }
        const auto applicationDirectory = GetDirectory(nullptr);
        if (const auto loaded = LoadMatchingModule(applicationDirectory.c_str(), module.filePrefix, &selectedPath)) {
            if (module.configurable) {
                std::lock_guard lock(RuntimeConfigMutex);
                if (EffectiveRuntimeDirectory.empty()) EffectiveRuntimeDirectory = applicationDirectory;
            }
            return reinterpret_cast<FARPROC>(loaded);
        }
        return nullptr;
    }
    return nullptr;
}

} // namespace

bool SetConfiguredFfmpegRuntimeDirectory(const std::wstring& directory) {
    std::lock_guard lock(RuntimeConfigMutex);
    if (FfmpegRuntimeTouched) return false;
    ConfiguredRuntimeDirectory = directory;
    EffectiveRuntimeDirectory.clear();
    return true;
}

std::wstring GetConfiguredFfmpegRuntimeDirectory() {
    std::lock_guard lock(RuntimeConfigMutex);
    return ConfiguredRuntimeDirectory;
}

std::wstring GetEffectiveFfmpegRuntimeDirectory() {
    std::lock_guard lock(RuntimeConfigMutex);
    return EffectiveRuntimeDirectory.empty() ? ConfiguredRuntimeDirectory : EffectiveRuntimeDirectory;
}

extern "C" const PfnDliHook __pfnDliNotifyHook2 = DelayLoadHook;
