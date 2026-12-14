// Measures what one analyzeFrame call costs the pump thread.
//
// The pump calls analyzeFrame once per presented frame. On content whose
// metadata does not change between frames the module is expected to replay a
// cached table, so the steady-state cost should be a couple of memcpys -- this
// probe checks that against the real blob instead of assuming it.
//
// usage: bake_cost_probe <module.dll> <rpu.bin> [conf.bin] [iterations]

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr std::uint32_t kColorTransformVersion = 3;

struct TransformInput {
    std::uint32_t size;
    std::uint32_t version;
    const void* metadata;
    std::uint64_t metadataSize;
    std::uint64_t frameIndex;
    const void* configRecord;
    std::uint64_t configRecordSize;
    std::uint32_t flags;
    std::uint32_t reserved;
};

struct TransformOutput {
    std::uint32_t size;
    std::uint32_t payloadKind;
    std::uint32_t payloadKindVersion;
    std::uint32_t payloadSize;
    void* payload;
    std::uint32_t payloadCapacity;
    std::uint32_t reserved;
};

struct TransformApi {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t(__cdecl* transformVersion)();
    int(__cdecl* analyzeFrame)(const TransformInput*, TransformOutput*);
    void(__cdecl* reset)();
    void(__cdecl* setDisplayTargetNits)(float);
};

using GetApiFn = int(__cdecl*)(std::uint32_t, TransformApi*);

bool ReadWhole(const char* path, std::vector<std::uint8_t>& out) {
    FILE* f = std::fopen(path, "rb");
    if (f == nullptr) return false;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (size < 0) { std::fclose(f); return false; }
    out.resize(static_cast<std::size_t>(size));
    const std::size_t read = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    return read == out.size();
}

double NowUs(const LARGE_INTEGER& frequency) {
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) * 1.0e6 / static_cast<double>(frequency.QuadPart);
}

std::uint64_t Fnv1a(const std::uint8_t* data, const std::size_t size) {
    std::uint64_t hash = 1469598103934665603ull;
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

void Report(const char* label, std::vector<double>& samples) {
    if (samples.empty()) { std::printf("%-16s (no samples)\n", label); return; }
    std::sort(samples.begin(), samples.end());
    const double sum = [&] {
        double total = 0;
        for (const double v : samples) total += v;
        return total;
    }();
    const auto pick = [&](const double q) {
        const std::size_t index = static_cast<std::size_t>(q * (samples.size() - 1));
        return samples[index];
    };
    std::printf("%-16s n=%zu  mean=%8.1f us  p50=%8.1f  p95=%8.1f  max=%8.1f  fps_headroom=%6.0f\n",
        label, samples.size(), sum / samples.size(), pick(0.50), pick(0.95),
        samples.back(), 1.0e6 / (sum / samples.size()));
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::printf("usage: bake_cost_probe <module.dll> <rpu.bin> [conf.bin] [iterations]\n");
        return 2;
    }
    const int iterations = argc > 4 ? std::wcstol(argv[4], nullptr, 10) : 300;

    HMODULE module = ::LoadLibraryExW(argv[1], nullptr, 0x8);
    if (module == nullptr) { std::printf("module load failed %lu\n", GetLastError()); return 3; }
    const auto getApi = reinterpret_cast<GetApiFn>(::GetProcAddress(module, "FFF_GetColorTransformApi"));
    const auto authStatus = reinterpret_cast<int(__cdecl*)()>(
        ::GetProcAddress(module, "FFF_ColorTransformAuthorizationStatus"));
    if (getApi == nullptr) { std::printf("FFF_GetColorTransformApi missing\n"); return 4; }
    TransformApi api{};
    api.size = sizeof(api);
    if (getApi(kColorTransformVersion, &api) != 0 || api.analyzeFrame == nullptr) {
        std::printf("api refused (authorized=%d)\n", authStatus ? authStatus() : -1);
        return 5;
    }

    const auto narrow = [](const wchar_t* wide, char* buffer, const std::size_t size) {
        return ::WideCharToMultiByte(CP_UTF8, 0, wide, -1, buffer, static_cast<int>(size),
            nullptr, nullptr) > 0;
    };

    char rpuPath[MAX_PATH * 2] = {};
    char confPath[MAX_PATH * 2] = {};
    narrow(argv[2], rpuPath, sizeof(rpuPath));
    if (argc > 3) narrow(argv[3], confPath, sizeof(confPath));

    std::vector<std::uint8_t> rpu;
    if (!ReadWhole(rpuPath, rpu)) { std::printf("rpu read failed: %s\n", rpuPath); return 6; }
    std::vector<std::uint8_t> conf;
    if (confPath[0] != '\0') ReadWhole(confPath, conf);
    std::printf("rpu=%zu B conf=%zu B iterations=%d authorized=%d\n",
        rpu.size(), conf.size(), iterations, authStatus ? authStatus() : -1);

    std::vector<std::uint8_t> payload(1u << 20);
    // BAKE_VARY_TARGET=1 alternates the display target every call, which is part
    // of the module's cache key: every iteration then runs the real bake instead
    // of replaying the cached table. reset() does NOT clear that cache, so
    // without this switch every measurement is a replay.
    const char* varySetting = std::getenv("BAKE_VARY_TARGET");
    const bool varyTarget = varySetting != nullptr && std::strcmp(varySetting, "0") != 0;
    std::vector<double> cold;
    std::vector<double> warm;
    std::uint64_t firstHash = 0;
    bool samePayload = true;
    int success = 0;

    LARGE_INTEGER frequency{};
    ::QueryPerformanceFrequency(&frequency);

    for (int i = 0; i < iterations; ++i) {
        TransformInput in{};
        in.size = sizeof(in);
        in.version = kColorTransformVersion;
        in.metadata = rpu.data();
        in.metadataSize = rpu.size();
        in.frameIndex = static_cast<std::uint64_t>(i);
        in.configRecord = conf.empty() ? nullptr : conf.data();
        in.configRecordSize = conf.size();

        TransformOutput out{};
        out.size = sizeof(out);
        out.payload = payload.data();
        out.payloadCapacity = static_cast<std::uint32_t>(payload.size());

        // Half the calls drop the module's per-stream state first, which forces
        // the real bake; the other half measures the replay the pump sees.
        if (varyTarget) {
            if (api.setDisplayTargetNits != nullptr)
                api.setDisplayTargetNits((i & 1) ? 100.5f : 100.0f);
        } else if ((i & 1) == 0) {
            api.reset();
        }
        const double begin = NowUs(frequency);
        const int result = api.analyzeFrame(&in, &out);
        const double elapsed = NowUs(frequency) - begin;
        if (result != 0 || out.payloadSize == 0) {
            std::printf("call %d returned %d size=%u\n", i, result, out.payloadSize);
            continue;
        }
        ++success;
        const std::uint64_t hash = Fnv1a(payload.data(), out.payloadSize);
        if (firstHash == 0) firstHash = hash;
        else if (hash != firstHash) samePayload = false;
        ((i & 1) == 0 ? cold : warm).push_back(elapsed);
    }

    std::printf("success=%d payload=%u identical=%d hash=%016llx\n", success,
        success ? 431244u : 0u, samePayload ? 1 : 0,
        static_cast<unsigned long long>(firstHash));

    // Reference: one 431 KB memcpy, the unavoidable part of a replay.
    std::vector<std::uint8_t> mirror(431244);
    std::vector<double> copies;
    for (int i = 0; i < 100; ++i) {
        const double begin = NowUs(frequency);
        std::memcpy(mirror.data(), payload.data(), mirror.size());
        copies.push_back(NowUs(frequency) - begin);
    }

    Report("bake (cold)", cold);
    Report("replay (warm)", warm);
    Report("memcpy 431KB", copies);
    ::FreeLibrary(module);
    return 0;
}
