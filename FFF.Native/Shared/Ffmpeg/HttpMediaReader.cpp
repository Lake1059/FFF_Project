#include "pch.h"
#include "Shared/Windows/Utf8.h"
#include "Shared/Ffmpeg/HttpMediaReader.h"
#include "3FP/IO/ReadLedger.h"

extern "C" {
#include <libavutil/error.h>
}

#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace {
using FFFPlayer::Io::LedgerVerdict;
using FFFPlayer::Io::ReadLedger;
using FFFPlayer::Io::ReadObservation;

constexpr DWORD DefaultConnectTimeoutMs = 15000;
constexpr DWORD DefaultReceiveTimeoutMs = 30000;
constexpr std::uint64_t HttpSourceEpoch = 1;

std::string WinHttpErrorText(DWORD error);

// P0 HLS/DASH connection reuse: WinHTTP sessions own the connection pool. One
// session per origin, shared by every manifest and segment reader, lets FFmpeg's
// virtual demuxers reuse the TCP/TLS connection instead of paying a new handshake
// (and, on a long-RTT link, a new 30 s receive timeout) for each 2 s segment.
// The handles are process-lifetime; requests remain per-reader and abortable.
struct SharedHttpConnection final {
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    // WinHTTP timeouts and the request handle are session-scoped. Readers that
    // share an origin must not run one reader's short receive slice while
    // another is waiting for headers, nor close a handle another reader is
    // using. This recursive mutex serializes setup and reads per origin; it is
    // intentionally not held by Abort(), which only needs the request mutex.
    std::recursive_mutex ioMutex;
    // Guarded by SharedHttpMutex. A connection is evicted only when users==0,
    // so an idle-origin cap can trim handles without invalidating an active
    // reader.
    std::wstring key;
    std::size_t users = 0;
    std::uint64_t lastUseTick = 0;
};
constexpr std::size_t MaxSharedHttpConnections = 32;
std::mutex SharedHttpMutex;
std::map<std::wstring, SharedHttpConnection> SharedHttpConnections;

void CloseSharedHttpConnection(SharedHttpConnection& connection) noexcept {
    if (connection.connect != nullptr) {
        WinHttpCloseHandle(connection.connect);
        connection.connect = nullptr;
    }
    if (connection.session != nullptr) {
        WinHttpCloseHandle(connection.session);
        connection.session = nullptr;
    }
}

void ReleaseSharedConnection(SharedHttpConnection* connection) noexcept {
    if (connection == nullptr) return;
    std::lock_guard lock(SharedHttpMutex);
    if (connection->users > 0) --connection->users;
    if (connection->users != 0 || SharedHttpConnections.size() <= MaxSharedHttpConnections)
        return;
    // Evict the oldest idle origin. Never evict the connection that is still
    // being released: the caller may read its fields while unwinding.
    auto victim = SharedHttpConnections.end();
    for (auto it = SharedHttpConnections.begin(); it != SharedHttpConnections.end(); ++it) {
        if (it->second.users != 0 || &it->second == connection) continue;
        if (victim == SharedHttpConnections.end() ||
            it->second.lastUseTick < victim->second.lastUseTick)
            victim = it;
    }
    if (victim != SharedHttpConnections.end()) {
        CloseSharedHttpConnection(victim->second);
        SharedHttpConnections.erase(victim);
    }
}

bool AcquireSharedConnection(const std::wstring& host, const int port, const bool https,
    SharedHttpConnection*& connection, std::string& error) noexcept {
    const auto key = std::wstring(https ? L"https://" : L"http://") + host +
        L":" + std::to_wstring(port);
    std::lock_guard lock(SharedHttpMutex);
    const auto it = SharedHttpConnections.find(key);
    if (it != SharedHttpConnections.end()) {
        connection = &it->second;
        ++connection->users;
        connection->lastUseTick = GetTickCount64();
        return true;
    }
    auto open = [] {
        auto handle = WinHttpOpen(L"3FP/1.0 (I/O 2.0)",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS, 0);
        if (handle == nullptr) {
            handle = WinHttpOpen(L"3FP/1.0 (I/O 2.0)",
                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                WINHTTP_NO_PROXY_BYPASS, 0);
        }
        return handle;
    };
    auto newSession = open();
    if (newSession == nullptr) {
        error = "Could not initialize WinHTTP: " + WinHttpErrorText(GetLastError());
        return false;
    }
    auto newConnect = WinHttpConnect(newSession, host.c_str(),
        static_cast<INTERNET_PORT>(port), 0);
    if (newConnect == nullptr) {
        error = "Could not connect to the HTTP host: " + WinHttpErrorText(GetLastError());
        WinHttpCloseHandle(newSession);
        return false;
    }
    auto [entry, created] = SharedHttpConnections.try_emplace(key);
    if (!created) {
        WinHttpCloseHandle(newConnect);
        WinHttpCloseHandle(newSession);
        connection = &entry->second;
        ++connection->users;
        connection->lastUseTick = GetTickCount64();
        return true;
    }
    entry->second.session = newSession;
    entry->second.connect = newConnect;
    entry->second.key = key;
    entry->second.users = 1;
    entry->second.lastUseTick = GetTickCount64();
    connection = &entry->second;
    return true;
}


std::string WinHttpErrorText(const DWORD error) {
    char* message = nullptr;
    const auto length = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<char*>(&message), 0, nullptr);
    std::string result = "WinHTTP error " + std::to_string(error);
    if (length > 0 && message != nullptr) {
        result.assign(message, message + length);
        while (!result.empty() && (result.back() == '\r' || result.back() == '\n' ||
            result.back() == ' ')) result.pop_back();
    }
    if (message != nullptr) LocalFree(message);
    return result;
}

bool IsHttpUrlText(const std::wstring& url, bool& https) noexcept {
    const auto starts = [&url](const wchar_t* prefix) {
        const auto length = std::wcslen(prefix);
        if (url.size() < length) return false;
        for (std::size_t i = 0; i < length; ++i) {
            if (towlower(url[i]) != towlower(prefix[i])) return false;
        }
        return true;
    };
    if (starts(L"https://")) { https = true; return true; }
    if (starts(L"http://")) { https = false; return true; }
    return false;
}
std::wstring TrimUrl(const std::wstring& value) noexcept {
    const auto first = value.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return {};
    const auto last = value.find_last_not_of(L" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::wstring UrlPathOnly(const std::wstring& path) noexcept {
    auto end = path.find(L'?');
    if (end == std::wstring::npos) end = path.find(L'#');
    if (end == std::wstring::npos) return path;
    return path.substr(0, end);
}

bool StartsWithHttpScheme(const std::wstring& value) noexcept {
    const auto matches = [&value](const wchar_t* prefix) {
        const auto length = std::wcslen(prefix);
        if (value.size() < length) return false;
        for (std::size_t i = 0; i < length; ++i) {
            if (towlower(value[i]) != towlower(prefix[i])) return false;
        }
        return true;
    };
    return matches(L"http://") || matches(L"https://");
}

// RFC 3986 section 5.2.4. The HTTP stack hands us a Location header that may be
// absolute, scheme-relative ("//cdn/..."), an absolute path, or a relative
// reference containing "." / "..". The old code accepted only "/...", which
// rejected valid CDN redirects.
std::wstring NormalizeUrlPath(const std::wstring& path) noexcept {
    std::vector<std::wstring> segments;
    std::size_t cursor = 0;
    while (cursor <= path.size()) {
        const auto slash = path.find(L'/', cursor);
        const auto end = slash == std::wstring::npos ? path.size() : slash;
        const auto segment = path.substr(cursor, end - cursor);
        if (segment == L"..") {
            if (!segments.empty()) segments.pop_back();
        } else if (!segment.empty() && segment != L".") {
            segments.push_back(segment);
        }
        if (slash == std::wstring::npos) break;
        cursor = slash + 1;
    }
    std::wstring normalized = L"/";
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i != 0) normalized += L'/';
        normalized += segments[i];
    }
    if (!path.empty() && path.back() == L'/' && normalized.back() != L'/')
        normalized += L'/';
    return normalized;
}

std::wstring ResolveRedirectUrl(const std::wstring& location,
    const std::wstring& basePath, const std::wstring& host, const int port,
    const bool https) noexcept {
    if (StartsWithHttpScheme(location)) return location;
    const std::wstring origin = (https ? L"https://" : L"http://") + host +
        L":" + std::to_wstring(port);
    if (location.rfind(L"//", 0) == 0) return origin.substr(0, origin.find(L':')) + L":" + location;
    const std::wstring base = UrlPathOnly(basePath);
    std::wstring target;
    if (!location.empty() && location.front() == L'?') {
        target = base + location;
    } else if (!location.empty() && location.front() == L'#') {
        target = base;
    } else if (!location.empty() && location.front() == L'/') {
        target = location;
    } else {
        const auto slash = base.rfind(L'/');
        target = (slash == std::wstring::npos ? L"/" : base.substr(0, slash + 1)) + location;
    }
    const auto query = target.find(L'?');
    const auto path = query == std::wstring::npos ? target : target.substr(0, query);
    const auto suffix = query == std::wstring::npos ? std::wstring{} : target.substr(query);
    return origin + NormalizeUrlPath(path) + suffix;
}

std::wstring PercentDecode(const std::wstring& value) noexcept {
    std::wstring out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == L'%' && i + 2 < value.size()) {
            const auto hex = [](wchar_t c) -> int {
                if (c >= L'0' && c <= L'9') return c - L'0';
                if (c >= L'a' && c <= L'f') return c - L'a' + 10;
                if (c >= L'A' && c <= L'F') return c - L'A' + 10;
                return -1;
            };
            const int hi = hex(value[i + 1]);
            const int lo = hex(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<wchar_t>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(value[i]);
    }
    return out;
}

bool ParseLittleEndianNumber(const std::wstring& text, const std::size_t offset,
    std::int64_t& value, std::size_t& consumed) noexcept {
    std::wstring digits;
    consumed = offset;
    if (offset >= text.size()) return false;
    while (consumed < text.size() && iswdigit(text[consumed])) {
        digits.push_back(text[consumed]);
        ++consumed;
    }
    if (digits.empty()) return false;
    wchar_t* end = nullptr;
    const auto parsed = _wcstoi64(digits.c_str(), &end, 10);
    if (end == digits.c_str() || *end != L'\0' || parsed < 0) return false;
    value = parsed;
    return true;
}

bool ParseContentRange(const std::wstring& text, std::int64_t& start,
    std::int64_t& end, std::int64_t& total, bool& totalKnown) noexcept {
    const auto unit = text.find(L"bytes");
    if (unit == std::wstring::npos) return false;
    std::size_t cursor = unit + 5;
    while (cursor < text.size() && text[cursor] == L' ') ++cursor;
    std::size_t next = 0;
    if (!ParseLittleEndianNumber(text, cursor, start, next)) return false;
    cursor = next;
    if (cursor >= text.size() || text[cursor] != L'-') return false;
    ++cursor;
    if (!ParseLittleEndianNumber(text, cursor, end, next)) return false;
    cursor = next;
    if (end < start) return false;
    if (cursor >= text.size() || text[cursor] != L'/') return false;
    ++cursor;
    if (cursor < text.size() && text[cursor] == L'*') {
        totalKnown = false;
        total = -1;
        return true;
    }
    if (!ParseLittleEndianNumber(text, cursor, total, next)) return false;
    cursor = next;
    if (total < 0 || end >= total) return false;
    totalKnown = true;
    return true;
}

std::wstring QueryHeader(HINTERNET request, const DWORD query,
    const wchar_t* name) noexcept {
    DWORD bytes = 0;
    if (WinHttpQueryHeaders(request, query, name, WINHTTP_NO_OUTPUT_BUFFER,
        &bytes, WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes == 0) return {};
    std::vector<wchar_t> buffer(bytes / sizeof(wchar_t) + 2);
    if (!WinHttpQueryHeaders(request, query, name, buffer.data(), &bytes,
        WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    auto count = bytes / sizeof(wchar_t);
    if (count > 0 && buffer[count - 1] == L'\0') --count;
    return std::wstring(buffer.data(), count);
}

DWORD QueryStatus(HINTERNET request) noexcept {
    DWORD status = 0;
    DWORD bytes = sizeof(status);
    if (!WinHttpQueryHeaders(request,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &bytes, WINHTTP_NO_HEADER_INDEX)) {
        return 0;
    }
    return status;
}

struct ParsedHttpUrl final {
    std::wstring host;
    std::wstring path;
    std::wstring user;
    std::wstring password;
    int port = 80;
    bool https = false;
};

// Transport-level interruption: the connection/socket dropped mid-exchange.
// These are retryable by issuing a fresh Range request from the unchanged
// logical cursor. Deterministic failures (403/404, malformed Content-Range,
// ETag/size mismatch) never land here; EnsureRequest reports them directly.
bool IsInterruptiveTransportError(const DWORD error) noexcept {
    switch (error) {
    case ERROR_WINHTTP_TIMEOUT:
    case ERROR_WINHTTP_CANNOT_CONNECT:
    case ERROR_WINHTTP_CONNECTION_ERROR:
    case ERROR_WINHTTP_RESEND_REQUEST:
    case ERROR_WINHTTP_INTERNAL_ERROR:
        return true;
    default:
        return false;
    }
}

bool ParseHttpUrl(const std::wstring& urlText, ParsedHttpUrl& out,
    std::string& error) noexcept {
    const std::wstring url = TrimUrl(urlText);
    bool https = false;
    if (!IsHttpUrlText(url, https)) {
        error = "The URL is not an HTTP or HTTPS URL.";
        return false;
    }
    const std::wstring withoutScheme = url.substr(https ? 8 : 7);
    const auto slash = withoutScheme.find(L'/');
    const std::wstring authority = slash == std::wstring::npos
        ? withoutScheme : withoutScheme.substr(0, slash);
    if (authority.empty()) {
        error = "The HTTP URL has no host.";
        return false;
    }
    out.path = slash == std::wstring::npos ? L"/" : withoutScheme.substr(slash);
    const auto fragment = out.path.find(L'#');
    if (fragment != std::wstring::npos) out.path.resize(fragment);

    out.host = authority;
    out.user.clear();
    out.password.clear();
    const auto at = out.host.find(L'@');
    if (at != std::wstring::npos) {
        const std::wstring userInfo = out.host.substr(0, at);
        out.host = out.host.substr(at + 1);
        const auto colon = userInfo.find(L':');
        out.user = PercentDecode(userInfo.substr(0, colon));
        if (colon != std::wstring::npos) {
            out.password = PercentDecode(userInfo.substr(colon + 1));
        }
    }
    out.port = https ? 443 : 80;
    if (!out.host.empty() && out.host.front() == L'[') {
        const auto close = out.host.find(L']');
        if (close == std::wstring::npos) {
            error = "The HTTP URL has a malformed IPv6 host.";
            return false;
        }
        if (close + 1 < out.host.size() && out.host[close + 1] == L':') {
            out.port = _wtoi(out.host.c_str() + close + 2);
            out.host.resize(close + 1);
        }
    } else {
        const auto colon = out.host.rfind(L':');
        if (colon != std::wstring::npos) {
            out.port = _wtoi(out.host.c_str() + colon + 1);
            out.host.resize(colon);
        }
    }
    if (out.host.empty() || out.port <= 0 || out.port > 65535) {
        error = "The HTTP URL has an invalid host or port.";
        return false;
    }
    out.https = https;
    return true;
}
} // namespace

struct HttpMediaReader::Impl final {
    SharedHttpConnection* connection = nullptr;
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;
    mutable std::mutex requestMutex;
    std::atomic<bool> aborted{false};
    std::wstring path;
    std::wstring host;
    int port = 80;
    std::wstring user;
    std::wstring password;
    bool https = false;
    bool sizeKnown = false;
    bool eof = false;
    std::int64_t size = -1;
    std::int64_t position = 0;
    std::int64_t rangeStart = 0;
    std::uint64_t rangeBytes = 0;
    bool rangeResponse = false;
    DWORD lastError = 0;
    DWORD httpStatus = 0;
    bool retryableFailure = false;
    // OpenEx's FFF3FPIoAllowReconnect flag. When false, transient 429/5xx and
    // disconnected responses are surfaced after one attempt instead of being
    // retried behind the caller's back.
    bool allowReconnect = true;
    DWORD retryAfterMs = 0;
    std::uint32_t redirects = 0;
    static constexpr std::uint32_t kMaxRedirects = 3;
    std::uint64_t etagHash = 0;
    std::uint32_t rttMs = 0;
    std::uint64_t goodputBps = 0;
    std::uint64_t requestStartedTick = 0;
    std::uint64_t requestBytes = 0;
    ReadLedger ledger;

    ~Impl() {
        HINTERNET h = nullptr;
        {
            std::lock_guard lock(requestMutex);
            h = request;
            request = nullptr;
        }
        if (h != nullptr) WinHttpCloseHandle(h);
        // Return this reader's reference. Closing an idle origin is the
        // manager's decision; session/connect must not be closed while another
        // reader still owns them.
        ReleaseSharedConnection(connection);
        connection = nullptr;
        session = nullptr;
        connect = nullptr;
    }

    void CloseRequestLocked() noexcept {
        if (request != nullptr) {
            WinHttpCloseHandle(request);
            request = nullptr;
        }
    }

    void CloseRequest() noexcept {
        std::lock_guard lock(requestMutex);
        CloseRequestLocked();
    }

    bool RequestOpen() const noexcept {
        std::lock_guard lock(requestMutex);
        return request != nullptr;
    }

    bool AuthenticateWithChallenge(std::string& error) noexcept {
        if (user.empty()) return false;
        DWORD supported = 0;
        DWORD first = 0;
        if (!WinHttpQueryAuthSchemes(request, &supported, &first, nullptr)) {
            lastError = GetLastError();
            error = "HTTP auth challenge could not be queried: " + WinHttpErrorText(lastError);
            return false;
        }
        DWORD scheme = 0;
        if ((supported & WINHTTP_AUTH_SCHEME_DIGEST) != 0) scheme = WINHTTP_AUTH_SCHEME_DIGEST;
        else if ((supported & WINHTTP_AUTH_SCHEME_NEGOTIATE) != 0) scheme = WINHTTP_AUTH_SCHEME_NEGOTIATE;
        else if ((supported & WINHTTP_AUTH_SCHEME_BASIC) != 0) scheme = WINHTTP_AUTH_SCHEME_BASIC;
        if (scheme == 0) {
            error = "HTTP server offered no supported authentication scheme.";
            return false;
        }
        if (!WinHttpSetCredentials(request, WINHTTP_AUTH_TARGET_SERVER, scheme,
            user.c_str(), password.c_str(), nullptr)) {
            lastError = GetLastError();
            error = "HTTP credentials were rejected: " + WinHttpErrorText(lastError);
            return false;
        }
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
            lastError = GetLastError();
            error = "HTTP authenticated request failed: " + WinHttpErrorText(lastError);
            return false;
        }
        if (!WinHttpReceiveResponse(request, nullptr)) {
            lastError = GetLastError();
            error = "HTTP authenticated response failed: " + WinHttpErrorText(lastError);
            return false;
        }
        return true;
    }

    bool EnsureRequest(const std::int64_t offset, const DWORD timeoutMs,
        std::string& error, const std::int64_t endOffset = -1) noexcept {
        // Setup and reads share WinHTTP's session-wide timeouts. Hold the
        // per-origin lock for the whole exchange so another reader cannot
        // observe this request's shortened receive window or close its handle.
        std::unique_lock<std::recursive_mutex> ioLock;
        if (connection != nullptr)
            ioLock = std::unique_lock<std::recursive_mutex>(connection->ioMutex);
        std::unique_lock requestLock(requestMutex);
        if (aborted.load(std::memory_order_acquire)) {
            error = "HTTP request was cancelled.";
            return false;
        }
        CloseRequestLocked();
        requestStartedTick = GetTickCount64();
        requestBytes = 0;
        httpStatus = 0;
        retryableFailure = false;
        retryAfterMs = 0;
        request = WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
            https ? WINHTTP_FLAG_SECURE : 0);
        if (request == nullptr) {
            lastError = GetLastError();
            error = "Could not create the HTTP request: " + WinHttpErrorText(lastError);
            return false;
        }
        const DWORD receive = timeoutMs == 0 ? DefaultReceiveTimeoutMs : timeoutMs;
        // A 15 s connect cap made a 20 s-RTT origin unopenable even when the
        // caller supplied a 60 s open deadline. The caller's budget is the
        // authority here; the same value also bounds connect and send.
        const DWORD connectTimeout = receive == 0 ? DefaultConnectTimeoutMs : receive;
        WinHttpSetTimeouts(session, static_cast<int>(connectTimeout),
            static_cast<int>(connectTimeout), static_cast<int>(receive),
            static_cast<int>(receive));
        if (!user.empty()) {
            WinHttpSetCredentials(request, WINHTTP_AUTH_TARGET_SERVER,
                WINHTTP_AUTH_SCHEME_BASIC, user.c_str(), password.c_str(), nullptr);
        }
        std::wstring range = L"Range: bytes=" + std::to_wstring(offset);
        if (endOffset >= offset) range += L"-" + std::to_wstring(endOffset);
        else range += L"-";
        range += L"\r\n";
        WinHttpAddRequestHeaders(request, range.c_str(), static_cast<DWORD>(-1L),
            WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        WinHttpAddRequestHeaders(request, L"Accept-Encoding: identity\r\n",
            static_cast<DWORD>(-1L), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        wchar_t bearer[512]{};
        if (GetEnvironmentVariableW(L"FFF_HTTP_BEARER", bearer,
            static_cast<DWORD>(std::size(bearer))) > 0) {
            const std::wstring auth = L"Authorization: Bearer " +
                std::wstring(bearer) + L"\r\n";
            WinHttpAddRequestHeaders(request, auth.c_str(), static_cast<DWORD>(-1L),
                WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
            lastError = GetLastError();
            error = "HTTP request failed: " + WinHttpErrorText(lastError);
            CloseRequestLocked();
            return false;
        }
        if (aborted.load(std::memory_order_acquire)) {
            error = "HTTP request was cancelled.";
            CloseRequestLocked();
            return false;
        }
        if (!WinHttpReceiveResponse(request, nullptr)) {
            lastError = GetLastError();
            error = "HTTP response failed: " + WinHttpErrorText(lastError);
            CloseRequestLocked();
            return false;
        }
        if (aborted.load(std::memory_order_acquire)) {
            error = "HTTP request was cancelled.";
            CloseRequestLocked();
            return false;
        }
        const auto headerLatency = GetTickCount64() - requestStartedTick;
        const auto sample = static_cast<std::uint32_t>(std::min<std::uint64_t>(headerLatency, 30000));
        rttMs = rttMs == 0 ? std::max<std::uint32_t>(sample, 1)
                           : (rttMs * 3 + std::max<std::uint32_t>(sample, 1)) / 4;
        DWORD status = QueryStatus(request);
        if (status == 401 && !user.empty()) {
            // WebDAV commonly answers Basic/Digest 401 even when the first
            // request already carried Basic credentials. Query the advertised
            // scheme, not a guessed one, and retry once on the same request.
            std::string authError;
            if (AuthenticateWithChallenge(authError))
                status = QueryStatus(request);
        }
        if (status == 401 || status == 403) {
            error = "HTTP authentication is required.";
            CloseRequestLocked();
            return false;
        }
        if (status == 404 || status == 410) {
            error = status == 404 ? "HTTP resource was not found."
                                  : "HTTP resource is gone.";
            CloseRequestLocked();
            return false;
        }
        if (status >= 300 && status < 400) {
            // Follow redirects with a finite hop budget. A downgrade from HTTPS
            // to HTTP is rejected outright; mixed-origin redirects are allowed
            // only when the new scheme stays secure.
            if (redirects >= kMaxRedirects) {
                error = "Too many HTTP redirects.";
                CloseRequestLocked();
                return false;
            }
            const std::wstring location = TrimUrl(
                QueryHeader(request, WINHTTP_QUERY_CUSTOM, L"Location"));
            if (location.empty()) {
                error = "HTTP redirect has no Location header.";
                CloseRequestLocked();
                return false;
            }
            ParsedHttpUrl next{};
            const bool relative = !StartsWithHttpScheme(location);
            const bool networkPath = location.rfind(L"//", 0) == 0;
            const std::wstring nextUrl = ResolveRedirectUrl(
                location, path, host, port, https);
            std::string parseError;
            if (!ParseHttpUrl(nextUrl, next, parseError)) {
                error = parseError;
                CloseRequestLocked();
                return false;
            }
            if (https && !next.https) {
                error = "HTTP redirect downgrades HTTPS to HTTP.";
                CloseRequestLocked();
                return false;
            }
            const bool sameOrigin = next.https == https && next.port == port &&
                _wcsicmp(next.host.c_str(), host.c_str()) == 0;
            if (relative && !networkPath && sameOrigin) {
                // RFC 3986 path/query/fragment references inherit the current
                // authority and credentials. A network-path reference
                // ("//other/...") names its own authority even when it happens
                // to match the current one, so credentials must not ride along.
                next.user = user;
                next.password = password;
            }
            SharedHttpConnection* nextConnection = nullptr;
            if (!AcquireSharedConnection(next.host, next.port, next.https,
                    nextConnection, error)) {
                CloseRequestLocked();
                return false;
            }
            ++redirects;
            https = next.https;
            host = std::move(next.host);
            port = next.port;
            path = std::move(next.path);
            user = std::move(next.user);
            password = std::move(next.password);
            auto* previousConnection = connection;
            connection = nextConnection;
            if (previousConnection != nullptr) {
                // If the redirect stayed on the same origin, Acquire took a
                // second reference; release exactly one. Otherwise release the
                // old origin's reference and keep the newly acquired one.
                ReleaseSharedConnection(previousConnection);
            }
            session = connection->session;
            connect = connection->connect;
            CloseRequestLocked();
            return EnsureRequest(offset, timeoutMs, error, endOffset);
        }
        httpStatus = status;
        if (status == 429 || status >= 500) {
            // 429/5xx are origin-side transient conditions. Keep the status so
            // the AVIO layer can return EAGAIN and let the pump back off instead
            // of turning the response into EOF or a permanent read failure.
            retryableFailure = true;
            const std::wstring retryAfter = QueryHeader(request,
                WINHTTP_QUERY_CUSTOM, L"Retry-After");
            if (!retryAfter.empty()) {
                wchar_t* end = nullptr;
                const auto seconds = wcstoul(retryAfter.c_str(), &end, 10);
                if (end != retryAfter.c_str() && *end == L'\0')
                    retryAfterMs = static_cast<DWORD>(
                        std::min<std::uint64_t>(seconds, 60) * 1000);
            }
            error = "HTTP resource is temporarily unavailable (status " +
                std::to_string(status) + ").";
            // The error body must not be read as media: the next Read() would
            // otherwise skip setup (same offset, handle still open) and consume
            // the 429 page as if it were video data.
            CloseRequestLocked();
            return false;
        }
        if (status != 200 && status != 206) {
            error = "HTTP server returned unsupported status " + std::to_string(status) + ".";
            CloseRequestLocked();
            return false;
        }
        rangeResponse = status == 206;
        rangeStart = offset;
        rangeBytes = 0;
        if (rangeResponse) {
            const std::wstring contentRange = QueryHeader(request,
                WINHTTP_QUERY_CONTENT_RANGE, nullptr);
            if (GetEnvironmentVariableW(L"FFF_HTTP_TRACE", nullptr, 0))
                std::fwprintf(stderr, L"[http] status=206 range=[%ls] len=%zu\n",
                    contentRange.c_str(), contentRange.size());
            std::int64_t responseStart = 0;
            std::int64_t responseEnd = -1;
            std::int64_t total = -1;
            bool totalKnown = false;
            if (!ParseContentRange(contentRange, responseStart, responseEnd, total, totalKnown)) {
                error = "HTTP Content-Range is malformed.";
                CloseRequestLocked();
                return false;
            }
            if (responseStart != offset) {
                error = "HTTP Content-Range does not match the requested offset.";
                CloseRequestLocked();
                return false;
            }
            // Content-Length is optional on a 206 (chunked/HTTP2 origins often
            // omit it). The authoritative body length is the Content-Range end;
            // deriving rangeBytes here keeps the ledger's continuation rule
            // valid instead of treating every subsequent read as a foreign range.
            rangeBytes = static_cast<std::uint64_t>(responseEnd - responseStart + 1);
            if (totalKnown) {
                if (!sizeKnown) size = total;
                else if (size != total) {
                    error = "HTTP media size changed during the session.";
                    CloseRequestLocked();
                    return false;
                }
                sizeKnown = true;
            }
        } else if (offset != 0) {
            error = "HTTP server does not support Range requests.";
            CloseRequestLocked();
            return false;
        }
        const std::wstring length = QueryHeader(request,
            WINHTTP_QUERY_CONTENT_LENGTH, nullptr);
        std::int64_t parsedLength = 0;
        std::size_t consumed = 0;
        if (ParseLittleEndianNumber(length, 0, parsedLength, consumed) && parsedLength >= 0) {
            if (!rangeResponse) {
                rangeBytes = static_cast<std::uint64_t>(parsedLength);
                size = parsedLength;
                sizeKnown = true;
            } else if (rangeBytes != 0 &&
                static_cast<std::uint64_t>(parsedLength) != rangeBytes) {
                // A 206 whose Content-Length disagrees with its Content-Range is
                // internally inconsistent; handing it to the ledger would turn a
                // server bug into a misleading truncation/EOF later.
                error = "HTTP Content-Length disagrees with Content-Range.";
                CloseRequestLocked();
                return false;
            }
        }
        const std::wstring etag = QueryHeader(request, WINHTTP_QUERY_ETAG, nullptr);
        if (!etag.empty()) {
            std::uint64_t hash = 1469598103934665603ull;
            for (const auto c : etag) {
                hash ^= static_cast<std::uint64_t>(c);
                hash *= 1099511628211ull;
            }
            if (etagHash != 0 && hash != etagHash) {
                error = "HTTP ETag changed during the session.";
                CloseRequestLocked();
                return false;
            }
            etagHash = hash;
        }
        if (aborted.load(std::memory_order_acquire)) {
            error = "HTTP request was cancelled.";
            CloseRequestLocked();
            return false;
        }
        ledger.ResetSource(HttpSourceEpoch, size, etagHash);
        ledger.ResetExpectedOffset(offset);
        return true;
    }
};

HttpMediaReader::HttpMediaReader() : impl_(std::make_unique<Impl>()) {}
HttpMediaReader::~HttpMediaReader() = default;

std::unique_ptr<HttpMediaReader> HttpMediaReader::Open(const std::string& urlUtf8,
    const ULONGLONG deadlineTick, const AVIOInterruptCB* interrupt,
    std::string& error, const DWORD responseTimeoutMs,
    const bool allowReconnect) noexcept {
    try {
        if (interrupt != nullptr && interrupt->callback != nullptr &&
            interrupt->callback(interrupt->opaque) != 0) {
            error = "HTTP media open was cancelled.";
            return nullptr;
        }
        if (deadlineTick != 0 && GetTickCount64() >= deadlineTick) {
            error = "HTTP media open deadline expired.";
            return nullptr;
        }
        ParsedHttpUrl parsed{};
        if (!ParseHttpUrl(FFFText::FromUtf8(urlUtf8.c_str()), parsed, error))
            return nullptr;

        auto reader = std::make_unique<HttpMediaReader>();
        auto& impl = *reader->impl_;
        impl.allowReconnect = allowReconnect;
        impl.https = parsed.https;
        impl.host = std::move(parsed.host);
        impl.port = parsed.port;
        impl.path = std::move(parsed.path);
        impl.user = std::move(parsed.user);
        impl.password = std::move(parsed.password);
        if (!AcquireSharedConnection(impl.host, impl.port, impl.https,
                impl.connection, error))
            return nullptr;
        impl.session = impl.connection->session;
        impl.connect = impl.connection->connect;
        const auto nowTick = GetTickCount64();
        const auto remainingTick = deadlineTick > nowTick ? deadlineTick - nowTick : 1;
        const DWORD baseTimeout = responseTimeoutMs == 0
            ? (deadlineTick == 0 ? DefaultConnectTimeoutMs
                                 : static_cast<DWORD>((std::min<ULONGLONG>)(60000,
                                       remainingTick)))
            : responseTimeoutMs;
        const DWORD timeout = deadlineTick == 0 ? baseTimeout
            : static_cast<DWORD>((std::min<ULONGLONG>)(remainingTick, baseTimeout));
        const auto openDeadline = deadlineTick != 0
            ? deadlineTick : GetTickCount64() + timeout;
        int retryAttempt = 0;
        for (;;) {
            const auto attemptStart = GetTickCount64();
            if (attemptStart >= openDeadline) {
                error = "HTTP media open deadline expired.";
                return nullptr;
            }
            const auto attemptTimeout = static_cast<DWORD>(std::min<ULONGLONG>(
                openDeadline - attemptStart, timeout == 0 ? baseTimeout : timeout));
            if (impl.EnsureRequest(0, attemptTimeout, error)) break;
            if (!impl.retryableFailure || !allowReconnect ||
                impl.aborted.load(std::memory_order_acquire))
                return nullptr;
            DWORD waitMs = impl.retryAfterMs != 0 ? impl.retryAfterMs
                : std::min<DWORD>(250u << std::min(retryAttempt, 3), 2000u);
            if (interrupt != nullptr && interrupt->callback != nullptr &&
                interrupt->callback(interrupt->opaque) != 0) {
                error = "HTTP media open was cancelled.";
                return nullptr;
            }
            const auto now = GetTickCount64();
            const auto waitBudget = openDeadline > now ? openDeadline - now : 0;
            // Retry-After must never consume the whole open budget; leave the
            // other half for the actual reconnect.
            const auto halfBudget = waitBudget / 2;
            waitMs = static_cast<DWORD>(std::min<ULONGLONG>(waitMs, halfBudget));
            if (waitMs == 0) {
                error = "HTTP media open deadline expired while retrying.";
                return nullptr;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
            ++retryAttempt;
        }
        impl.position = 0;
        impl.eof = false;
        return reader;
    } catch (...) {
        error = "Could not prepare the HTTP media input.";
        return nullptr;
    }
}

int HttpMediaReader::Read(std::uint8_t* buffer, const int bufferSize,
    const DWORD timeoutMs, const AVIOInterruptCB& interrupt,
    const std::int64_t position) noexcept {
    if (impl_ == nullptr || buffer == nullptr || bufferSize <= 0) return AVERROR(EINVAL);
    if (impl_->aborted.load(std::memory_order_acquire)) return AVERROR_EXIT;
    if (interrupt.callback != nullptr && interrupt.callback(interrupt.opaque) != 0)
        return AVERROR_EXIT;
    if (impl_->eof) return AVERROR_EOF;
    // Session timeouts below are process-wide for this origin. Serialize reads
    // with request setup on the same shared connection; otherwise one reader's
    // 200 ms wake-up slice becomes another reader's header timeout.
    std::unique_lock<std::recursive_mutex> ioLock;
    if (impl_->connection != nullptr)
        ioLock = std::unique_lock<std::recursive_mutex>(impl_->connection->ioMutex);
    const DWORD receive = timeoutMs == 0 ? DefaultReceiveTimeoutMs : timeoutMs;
    // Keep response/connection timeouts at the caller's budget, but wake a blocking
    // segment read every 200 ms so Abort() can close the request promptly. The
    // resume loop below preserves the caller's overall receive deadline; only the
    // wake-up granularity changes. A shared session timeout is used because
    // per-request WINHTTP_OPTION_RECEIVE_TIMEOUT is not honored by all WinHTTP
    // versions for synchronous reads.
    const DWORD sliceMs = std::min<DWORD>(receive, 200);
    const auto readDeadline = GetTickCount64() + receive;
    constexpr int kMaxResumeAttempts = 4;

    for (int resumeAttempt = 0; resumeAttempt <= kMaxResumeAttempts; ++resumeAttempt) {
        if (impl_->aborted.load(std::memory_order_acquire)) return AVERROR_EXIT;
        if (!impl_->RequestOpen() || position != impl_->position) {
            std::string error;
            const auto remaining = readDeadline > GetTickCount64()
                ? readDeadline - GetTickCount64() : 0;
            const auto attemptTimeout = static_cast<DWORD>(
                std::min<ULONGLONG>(receive, remaining));
            if (!impl_->EnsureRequest(position, attemptTimeout, error)) {
                impl_->lastError = impl_->retryableFailure
                    ? ERROR_WINHTTP_TIMEOUT : ERROR_INVALID_STATE;
                if (impl_->aborted.load(std::memory_order_acquire)) return AVERROR_EXIT;
                // Short 206 bodies and 429/5xx are retryable. Returning EAGAIN
                // keeps the read cursor where it is and lets the input pump back
                // off instead of surfacing an origin hiccup as a terminal failure.
                return impl_->retryableFailure ? AVERROR(EAGAIN) : AVERROR(EIO);
            }
            // EnsureRequest reset the ledger to `position`; keep the reader cursor
            // in the same coordinate system or the next read would be issued from
            // the stale pre-request position.
            impl_->position = position;
            impl_->eof = false;
        }
        WinHttpSetTimeouts(impl_->session, static_cast<int>(receive),
            static_cast<int>(receive), static_cast<int>(sliceMs),
            static_cast<int>(sliceMs));

        DWORD bytesRead = 0;
        DWORD readError = 0;
        bool readDone = false;
        for (;;) {
            HINTERNET h = nullptr;
            {
                // Snapshot the handle under the lock, then release it before the
                // blocking call. Abort() extracts and closes the same handle from
                // another thread; WinHTTP cancels the in-flight synchronous read
                // when the handle is closed. Holding the lock across
                // WinHttpReadData would deadlock Abort() and leave the stalled
                // server unbroken until the receive budget expired.
                std::lock_guard lock(impl_->requestMutex);
                if (impl_->request == nullptr ||
                    impl_->aborted.load(std::memory_order_acquire)) {
                    readError = ERROR_WINHTTP_OPERATION_CANCELLED;
                    break;
                }
                h = impl_->request;
            }
            bytesRead = 0;
            if (WinHttpReadData(h, buffer,
                    static_cast<DWORD>(bufferSize), &bytesRead)) {
                readDone = true;
                break;
            }
            readError = GetLastError();
            if (readError == ERROR_WINHTTP_OPERATION_CANCELLED ||
                readError == ERROR_INVALID_HANDLE) {
                break;
            }
            if (readError == ERROR_WINHTTP_TIMEOUT &&
                GetTickCount64() < readDeadline &&
                !impl_->aborted.load(std::memory_order_acquire)) {
                continue;
            }
            break;
        }
        WinHttpSetTimeouts(impl_->session, static_cast<int>(receive),
            static_cast<int>(receive), static_cast<int>(receive),
            static_cast<int>(receive));
        if (!readDone) {
            if (impl_->aborted.load(std::memory_order_acquire)) return AVERROR_EXIT;
            const bool interruptive = IsInterruptiveTransportError(readError);
            // A timed-out or failed response is not reusable. Drop it so the next
            // attempt issues a fresh Range from the unchanged logical cursor.
            impl_->CloseRequest();
            if (interruptive && impl_->allowReconnect &&
                resumeAttempt < kMaxResumeAttempts &&
                GetTickCount64() < readDeadline) {
                if (!impl_->aborted.load(std::memory_order_acquire)) {
                    const auto backoff = static_cast<DWORD>(
                        std::min<ULONGLONG>(50ull * (resumeAttempt + 1), 500));
                    std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
                }
                continue;
            }
            impl_->lastError = readError;
            return readError == ERROR_WINHTTP_TIMEOUT
                ? AVERROR(ETIMEDOUT) : AVERROR(EIO);
        }
        if (impl_->aborted.load(std::memory_order_acquire)) return AVERROR_EXIT;

        if (impl_->retryableFailure) {
            // 429/5xx is an origin hiccup even if it carried an error body. Do
            // not hand that body to the demuxer or let the ledger classify it
            // as EOF.
            impl_->lastError = ERROR_WINHTTP_TIMEOUT;
            impl_->CloseRequest();
            return AVERROR(EAGAIN);
        }

        if (bytesRead == 0) {
            // A 206 can be a deliberately short but internally consistent range:
            // every byte its Content-Range promised has arrived, yet the resource
            // continues past this range. That is a resume boundary, not corruption
            // and not the end of the media.
            if (impl_->sizeKnown && impl_->rangeResponse &&
                position < impl_->size &&
                position == impl_->rangeStart + static_cast<std::int64_t>(impl_->rangeBytes)) {
                impl_->lastError = ERROR_MORE_DATA;
                // The 206 response is complete. Drop it now; leaving it open makes
                // every retry read zero bytes from the exhausted body forever.
                impl_->CloseRequest();
                return AVERROR(EAGAIN);
            }
            // At a validated end the logical cursor is size, not the start of the
            // last Range response; EOF is the one observation that is not a
            // continuation of that response's Content-Range.
            const ReadObservation eofObservation{HttpSourceEpoch,
                static_cast<std::uint64_t>(position), 0, impl_->etagHash,
                static_cast<std::uint64_t>(position), impl_->rangeBytes,
                impl_->rangeResponse, true};
            if (impl_->ledger.Observe(eofObservation) != LedgerVerdict::Ok) {
                // The body ended early inside an open range: that is a dropped
                // connection, not a deterministic failure. Reopen the Range at
                // the unchanged cursor while the read budget lasts; only a
                // deadline exhaustion surfaces as fatal.
                if (impl_->allowReconnect && resumeAttempt < kMaxResumeAttempts &&
                    GetTickCount64() < readDeadline) {
                    if (!impl_->aborted.load(std::memory_order_acquire)) {
                        const auto backoff = static_cast<DWORD>(
                            std::min<ULONGLONG>(50ull * (resumeAttempt + 1), 500));
                        std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
                    }
                    continue;
                }
                if (GetEnvironmentVariableW(L"FFF_HTTP_TRACE", nullptr, 0))
                    std::fwprintf(stderr, L"[http] ledger reject eof offset=%lld size=%lld\n",
                        static_cast<long long>(position),
                        static_cast<long long>(impl_->size));
                impl_->lastError = ERROR_INVALID_DATA;
                impl_->CloseRequest();
                return AVERROR(EIO);
            }
            impl_->eof = true;
            return AVERROR_EOF;
        }
        const ReadObservation observation{HttpSourceEpoch,
            static_cast<std::uint64_t>(position), bytesRead, impl_->etagHash,
            static_cast<std::uint64_t>(impl_->rangeStart), impl_->rangeBytes,
            impl_->rangeResponse, false};
        if (impl_->ledger.Observe(observation) != LedgerVerdict::Ok) {
            if (GetEnvironmentVariableW(L"FFF_HTTP_TRACE", nullptr, 0))
                std::fwprintf(stderr, L"[http] ledger reject read offset=%lld start=%lld bytes=%llu rangeBytes=%llu\n",
                    static_cast<long long>(position), static_cast<long long>(impl_->rangeStart),
                    static_cast<unsigned long long>(bytesRead),
                    static_cast<unsigned long long>(impl_->rangeBytes));
            impl_->lastError = ERROR_INVALID_DATA;
            impl_->CloseRequest();
            return AVERROR(EIO);
        }
        impl_->position += bytesRead;
        impl_->requestBytes += bytesRead;
        const auto elapsed = GetTickCount64() - impl_->requestStartedTick;
        if (elapsed >= 100 && impl_->requestBytes >= 16384) {
            // Goodput is reported in bits/s, matching the budget math and the
            // HLS ABR layer that all divide the rate by 8 to derive bytes.
            const auto sample = impl_->requestBytes > (std::numeric_limits<std::uint64_t>::max)() / 8000
                ? (std::numeric_limits<std::uint64_t>::max)()
                : impl_->requestBytes * 8000ull / elapsed;
            impl_->goodputBps = impl_->goodputBps == 0 ? sample
                : (impl_->goodputBps * 3 + sample) / 4;
        }
        return static_cast<int>(bytesRead);
    }
    impl_->lastError = ERROR_WINHTTP_TIMEOUT;
    return AVERROR(ETIMEDOUT);
}

bool HttpMediaReader::ReadAtExact(const std::int64_t offset, std::uint8_t* buffer,
    const int bufferSize, const DWORD timeoutMs, const AVIOInterruptCB& interrupt,
    std::string& error) noexcept {
    if (impl_ == nullptr || buffer == nullptr || bufferSize <= 0 || offset < 0) {
        error = "Invalid bounded HTTP read.";
        return false;
    }
    if (impl_->aborted.load(std::memory_order_acquire)) {
        error = "HTTP bounded read was cancelled.";
        return false;
    }
    if (interrupt.callback != nullptr && interrupt.callback(interrupt.opaque) != 0) {
        error = "HTTP bounded read was cancelled.";
        return false;
    }
    const auto endOffset = offset + static_cast<std::int64_t>(bufferSize) - 1;
    const DWORD receive = timeoutMs == 0 ? DefaultReceiveTimeoutMs : timeoutMs;
    const auto deadline = GetTickCount64() + receive;
    int total = 0;
    int retryAttempt = 0;
    for (;;) {
        if (impl_->aborted.load(std::memory_order_acquire)) {
            error = "HTTP bounded read was cancelled.";
            return false;
        }
        if (interrupt.callback != nullptr && interrupt.callback(interrupt.opaque) != 0) {
            error = "HTTP bounded read was cancelled.";
            return false;
        }
        const auto now = GetTickCount64();
        if (now >= deadline) {
            error = impl_->retryableFailure
                ? "HTTP bounded read was temporarily unavailable."
                : "HTTP bounded read ended before the requested range was complete.";
            return false;
        }
        if (!impl_->RequestOpen() || impl_->position != offset + total) {
            std::string requestError;
            const auto attemptTimeout = static_cast<DWORD>(std::min<ULONGLONG>(
                receive, deadline - now));
            if (!impl_->EnsureRequest(offset + total, attemptTimeout, requestError, endOffset)) {
                impl_->lastError = impl_->retryableFailure
                    ? ERROR_WINHTTP_TIMEOUT : ERROR_INVALID_STATE;
                if (impl_->aborted.load(std::memory_order_acquire)) {
                    error = "HTTP bounded read was cancelled.";
                    return false;
                }
                if (impl_->retryableFailure && impl_->allowReconnect &&
                    GetTickCount64() < deadline) {
                    // 429/5xx is an origin hiccup, not a truncated body. Keep
                    // the exact range pending until the caller's deadline.
                    const auto remaining = deadline > GetTickCount64()
                        ? deadline - GetTickCount64() : 0;
                    const auto halfBudget = remaining / 2;
                    const auto wait = impl_->retryAfterMs != 0
                        ? static_cast<DWORD>(std::min<ULONGLONG>(impl_->retryAfterMs, halfBudget))
                        : std::min<DWORD>(10u << std::min(retryAttempt, 4), 160u);
                    ++retryAttempt;
                    if (wait != 0 && remaining != 0)
                        Sleep(static_cast<DWORD>(std::min<ULONGLONG>(wait, remaining)));
                    continue;
                }
                error = requestError;
                return false;
            }
            impl_->position = offset + total;
            impl_->eof = false;
        }
        const auto read = Read(buffer + total, bufferSize - total, receive,
            interrupt, offset + total);
        if (read > 0) {
            total += read;
            if (total == bufferSize) return true;
            continue;
        }
        if (read == AVERROR(EAGAIN) && GetTickCount64() < deadline &&
            (!impl_->retryableFailure || impl_->allowReconnect) &&
            !impl_->aborted.load(std::memory_order_acquire)) {
            // A short 206 or a transient 429/5xx is retryable. Drop the response
            // and ask for the remaining slice with an explicit end.
            impl_->CloseRequest();
            Sleep(10);
            continue;
        }
        error = impl_->retryableFailure
            ? "HTTP bounded read was temporarily unavailable."
            : "HTTP bounded read ended before the requested range was complete.";
        return false;
    }
}

bool HttpMediaReader::Seek(const std::int64_t target, const DWORD timeoutMs,
    const AVIOInterruptCB& interrupt, std::string& error) noexcept {
    if (impl_ == nullptr) return false;
    if (impl_->aborted.load(std::memory_order_acquire)) {
        error = "HTTP seek was cancelled.";
        return false;
    }
    if (interrupt.callback != nullptr && interrupt.callback(interrupt.opaque) != 0) {
        error = "HTTP seek was cancelled.";
        return false;
    }
    if (target < 0) {
        error = "The HTTP seek target is negative.";
        return false;
    }
    if (impl_->sizeKnown && target > impl_->size) {
        error = "The HTTP seek target is beyond the media size.";
        return false;
    }
    if (impl_->sizeKnown && target == impl_->size) {
        impl_->CloseRequest();
        impl_->position = target;
        impl_->eof = true;
        impl_->ledger.ResetExpectedOffset(static_cast<std::uint64_t>(target));
        return true;
    }
    const auto receive = timeoutMs == 0 ? DefaultReceiveTimeoutMs : timeoutMs;
    const auto deadline = GetTickCount64() + receive;
    int retryAttempt = 0;
    for (;;) {
        const auto now = GetTickCount64();
        if (now >= deadline) {
            impl_->lastError = ERROR_WINHTTP_TIMEOUT;
            error = "HTTP seek deadline expired.";
            return false;
        }
        const auto attemptTimeout = static_cast<DWORD>(std::min<ULONGLONG>(
            receive, deadline - now));
        if (impl_->EnsureRequest(target, attemptTimeout, error)) break;
        if (!impl_->retryableFailure || !impl_->allowReconnect ||
            impl_->aborted.load(std::memory_order_acquire)) {
            impl_->lastError = impl_->retryableFailure
                ? ERROR_WINHTTP_TIMEOUT : ERROR_INVALID_STATE;
            return false;
        }
        // A seek is a bounded operation too: retry 429/5xx within the caller's
        // deadline instead of surfacing an origin hiccup as a failed seek.
        const auto remaining = deadline > GetTickCount64()
            ? deadline - GetTickCount64() : 0;
        // Retry-After must not consume the whole seek budget; leave the other
        // half for the reconnect.
        const auto halfBudget = remaining / 2;
        const auto wait = impl_->retryAfterMs != 0
            ? static_cast<DWORD>(std::min<ULONGLONG>(impl_->retryAfterMs, halfBudget))
            : std::min<DWORD>(10u << std::min(retryAttempt, 4), 160u);
        ++retryAttempt;
        if (wait != 0 && remaining != 0)
            Sleep(static_cast<DWORD>(std::min<ULONGLONG>(wait, remaining)));
    }
    impl_->position = target;
    impl_->eof = false;
    return true;
}

void HttpMediaReader::Abort() noexcept {
    if (impl_ == nullptr) return;
    impl_->aborted.store(true, std::memory_order_release);
    // Extract the handle under the lock, then close it outside the lock. The
    // in-flight WinHttpReadData snapshots the handle before blocking, so closing
    // it here is the documented way to cancel a synchronous read from another
    // thread. Closing under the lock would deadlock against the reader and leave
    // a server that never answers blocked until its full receive budget.
    HINTERNET h = nullptr;
    {
        std::lock_guard lock(impl_->requestMutex);
        h = impl_->request;
        impl_->request = nullptr;
    }
    if (h != nullptr) WinHttpCloseHandle(h);
}

void HttpMediaReader::ClearAbort() noexcept {
    if (impl_ == nullptr) return;
    impl_->aborted.store(false, std::memory_order_release);
}

std::int64_t HttpMediaReader::Size() const noexcept { return impl_ ? impl_->size : -1; }
std::int64_t HttpMediaReader::Position() const noexcept { return impl_ ? impl_->position : -1; }
bool HttpMediaReader::Seekable() const noexcept { return impl_ && impl_->rangeResponse; }
bool HttpMediaReader::SizeKnown() const noexcept { return impl_ && impl_->sizeKnown; }
DWORD HttpMediaReader::LastError() const noexcept { return impl_ ? impl_->lastError : 0; }
DWORD HttpMediaReader::LastHttpStatus() const noexcept { return impl_ ? impl_->httpStatus : 0; }
bool HttpMediaReader::RetryableFailure() const noexcept {
    return impl_ && impl_->retryableFailure;
}
bool HttpMediaReader::IsEof() const noexcept { return impl_ && impl_->eof; }
std::uint32_t HttpMediaReader::RttMs() const noexcept { return impl_ ? impl_->rttMs : 0; }

std::uint32_t HttpMediaReader::InFlightElapsedMs() const noexcept {
    if (impl_ == nullptr) return 0;
    std::lock_guard lock(impl_->requestMutex);
    if (impl_->request == nullptr || impl_->requestStartedTick == 0) return 0;
    const auto elapsed = GetTickCount64() - impl_->requestStartedTick;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(elapsed, UINT32_MAX));
}
std::uint64_t HttpMediaReader::GoodputBps() const noexcept {
    return impl_ ? impl_->goodputBps : 0;
}
