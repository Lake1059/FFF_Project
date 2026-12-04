#pragma once

#include "framework.h"

extern "C" {
#include <libavformat/avformat.h>
}

#include <cstdint>
#include <memory>
#include <string>

class IocpMediaReader;
class HttpMediaReader;
struct SharedFileInputEventReadRequest;

class SharedFileInput final {
public:
    SharedFileInput();
    ~SharedFileInput();
    SharedFileInput(const SharedFileInput&) = delete;
    SharedFileInput& operator=(const SharedFileInput&) = delete;

    static std::unique_ptr<SharedFileInput> Open(const char* pathUtf8,
        std::string& error, ULONGLONG deadlineTick = 0,
        bool probe = false, const AVIOInterruptCB* interrupt = nullptr,
        bool allowReconnect = true) noexcept;

    // Serves a copy of `data` instead of a file on disk, for the callers that
    // have to hand FFmpeg bytes they had to repair first (see AvifIlocShim).
    static std::unique_ptr<SharedFileInput> OpenMemory(const std::uint8_t* data,
        std::size_t size, std::string& error) noexcept;
    // P0-2: fetch a small HLS/DASH manifest once and let both the top-level
    // open and FFmpeg's immediate nested reload use the same bytes. This
    // removes one serial RTT from a high-latency manifest startup.
    static bool PrefetchHttpManifest(const char* urlUtf8, std::string& error,
        bool allowReconnect = true) noexcept;

    AVIOContext* Context() const noexcept { return context_; }
    bool HasWriter() const noexcept;
    bool IsHttp() const noexcept { return http_ != nullptr || cachedNetwork_; }
    bool HttpSeekable() const noexcept;
    // Bounded HTTP read for the keyframe preview path. Local/memory inputs
    // return false so the caller can keep using the AVIO buffer.
    bool ReadAtExact(std::int64_t offset, std::uint8_t* buffer, int bufferSize,
        std::string& error) noexcept;
    // Last measured HTTP round-trip and goodput. Zero means not measured yet;
    // the session treats zero as "use the declared bitrate only", never as a
    // zero-latency link.
    std::uint32_t NetworkRttMs() const noexcept;
    // Network goodput in bits/s; 0 for local inputs or before first sample.
    std::uint64_t NetworkGoodputBps() const noexcept;
    // Lower bound on the current link latency: max(measured RTT, elapsed time
    // of the request still in flight). When no request is in flight this is
    // just the measured RTT. Seek admission uses it to reject a slow link even
    // before the first response has arrived.
    std::uint32_t NetworkRttLowerBoundMs() const noexcept;
    void SetInterrupt(AVIOInterruptCB interrupt) noexcept { interrupt_ = interrupt; }
    void DetectUnwrittenData(bool enabled) noexcept { detectUnwrittenData_ = enabled; }

    // Feed-forward hint for the IOCP read-ahead window. `bitsPerSecond` is the
    // container/stream bitrate; the reader converts it to a slot target.
    void SetNetworkWindowHint(std::int64_t bitsPerSecond) noexcept;
    // OpenEx seam: 0 keeps the adaptive RTT-derived timeout. A non-zero value
    // is clamped by the same 2..30 s / 3..30 s contract as Deadline.h.
    void SetHttpTimeouts(DWORD readIdleTimeoutMs, DWORD seekDeadlineMs) noexcept;

    // P2: break a currently blocked HTTP read without closing the AVIO context.
    // Call this before joining the input thread so a slow server cannot keep the
    // session worker inside StopInputPump.
    void Abort() noexcept;
    void ClearAbort() noexcept;

    // P0: nested AVIO for virtual demuxers (HLS/DASH). FFmpeg opens each child
    // playlist/segment through AVFormatContext::io_open when a custom callback is
    // installed. Routing those opens through the same HTTP reader gives the
    // session one abort path for the manifest, every segment, and every retry.
    // The owner token is opaque to this layer; the session uses `this`.
    static AVIOContext* OpenNestedIo(void* owner, const char* urlUtf8,
        const AVIOInterruptCB& interrupt, std::string& error,
        bool allowReconnect = true) noexcept;
    static int CloseNestedIo(AVIOContext* context) noexcept;
    static void AbortNestedIo(void* owner) noexcept;
    static void ClearNestedAbortIo(void* owner) noexcept;
    static void CloseAllNestedIo(void* owner) noexcept;

private:
    static constexpr DWORD NetworkReadTimeoutMs = 8000;
    static constexpr DWORD NetworkOpenTimeoutMs = 60000;
    static constexpr DWORD NetworkSeekTimeoutMs = 3000;
    static constexpr int NetworkReadRetryCount = 2;

    bool InitializeContext(std::string& error);
    static int Read(void* opaque, std::uint8_t* buffer, int bufferSize) noexcept;
    static std::int64_t Seek(void* opaque, std::int64_t offset, int whence) noexcept;
    static bool IsNetworkPath(const std::wstring& path) noexcept;
    static bool IsTransientNetworkError(DWORD error) noexcept;
    static bool Interrupted(const AVIOInterruptCB& interrupt) noexcept;
    DWORD HttpReadTimeoutMs(int bytes) const noexcept;
    DWORD HttpSeekTimeoutMs() const noexcept;

    int ReadFileOnce(std::uint8_t* buffer, int bufferSize,
        ULONGLONG deadlineTick) noexcept;
    bool IsUnwrittenBlock(const std::uint8_t* buffer, int bytes) const noexcept;
    void CloseHandles() noexcept;

    HANDLE file_{INVALID_HANDLE_VALUE};
    std::unique_ptr<SharedFileInputEventReadRequest> eventRead_;
    std::unique_ptr<IocpMediaReader> iocpReader_;
    std::unique_ptr<HttpMediaReader> http_;
    AVIOContext* context_{};
    std::uint8_t* data_{};      // owned copy of the in-memory media, when used
    std::int64_t position_{};   // logical read cursor for file and memory media
    std::int64_t size_{};
    bool sizeKnown_{false};
    bool network_{false};
    bool overlapped_{false};
    // Manifest bytes served from the prefetch cache are still logically HTTP:
    // the HLS demuxer must install the nested IO callback and keep the HTTP
    // protocol whitelist, even though this SharedFileInput itself is memory-backed.
    bool cachedNetwork_{false};
    std::uint32_t cachedRttMs_{0};
    DWORD lastError_{0};
    std::wstring path_;
    DWORD httpReadTimeoutMs_ = 0;
    DWORD httpSeekTimeoutMs_ = 0;
    bool detectUnwrittenData_ = false;
    bool allowHttpReconnect_ = true;
    AVIOInterruptCB interrupt_{};
};
