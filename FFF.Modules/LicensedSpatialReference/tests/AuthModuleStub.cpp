// Test-only stand-in for the V2 entitlement module.
//
// LicensedSpatialModule resolves FFF3FP_LS_AUTH_MODULE and calls this one bare
// query. The tests flip FFF3FP_LS_AUTH_STUB_STATUS between "1" (refused) and
// "2" (authorized) so both branches stay deterministic without embedding the
// vendor's ticket or second segment. This DLL is never installed or shipped.

#include <windows.h>

#include <cstdint>
#include <iterator>

extern "C" __declspec(dllexport) std::uint32_t __cdecl
FFF_ColorTransformAuthorizationStatus() noexcept {
    wchar_t value[8]{};
    const auto length = GetEnvironmentVariableW(L"FFF3FP_LS_AUTH_STUB_STATUS",
        value, static_cast<DWORD>(std::size(value)));
    if (length == 1 && value[0] == L'2') return 2u;
    return 1u;
}
