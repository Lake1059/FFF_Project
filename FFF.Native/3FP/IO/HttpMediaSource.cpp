#include "pch.h"
#include "3FP/IO/HttpMediaSource.h"

extern "C" {
#include <libavutil/error.h>
}

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdint>

namespace FFFPlayer::Io {
namespace {
Result MapReadResult(const int result, const DWORD lastError) noexcept {
    if (result >= 0) return MakeOk(true);
    if (result == AVERROR_EOF) return MakeEof();
    // EAGAIN covers a short-206 resume boundary and a 429/5xx hiccup; both are
    // retried by re-issuing the Range from the unchanged cursor, not surfaced
    // as a non-retryable WouldBlock.
    if (result == AVERROR(EAGAIN)) return MakeRetryable(Error::Disconnected);
    if (result == AVERROR(ETIMEDOUT) || lastError == ERROR_WINHTTP_TIMEOUT)
        return MakeRetryable(Error::Timeout);
    if (result == AVERROR_EXIT) return MakeWouldBlock();
    switch (lastError) {
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
    case ERROR_WINHTTP_CONNECTION_ERROR:
    case ERROR_WINHTTP_CANNOT_CONNECT:
    case ERROR_MORE_DATA:
        return MakeRetryable(Error::Disconnected);
    case ERROR_INVALID_DATA:
        return MakeFatal(Error::IntegrityMismatch);
    default:
        return MakeFatal(Error::Internal);
    }
}
// Classify a failed open. The reader destroys itself when EnsureRequest fails
// permanently, so its LastHttpStatus()/RetryableFailure() accessors are not
// reachable here; the only surviving signal is the reader's stable error
// message. This mapping labels the condition only — whether to retry stays
// with the upper layer.
Result MapOpenFailure(const std::string& error) noexcept {
    if (error.find("authentication") != std::string::npos)
        return MakeFatal(Error::AuthRequired);
    if (error.find("gone") != std::string::npos)
        return MakeFatal(Error::Gone);
    if (error.find("not found") != std::string::npos)
        return MakeFatal(Error::NotFound);

    // Extract an embedded "(status N)" for transient HTTP conditions.
    DWORD status = 0;
    const auto tag = error.find("(status ");
    if (tag != std::string::npos) {
        for (auto i = tag + 8; i < error.size() &&
            error[i] >= '0' && error[i] <= '9'; ++i)
            status = status * 10 + static_cast<DWORD>(error[i] - '0');
    }
    if (status == 408) return MakeRetryable(Error::Timeout);
    if (status == 429) return MakeRetryable(Error::Http429);
    if (status >= 500 && status < 600) return MakeRetryable(Error::Http5xx);

    if (error.find("cancelled") != std::string::npos) return MakeWouldBlock();
    if (error.find("deadline") != std::string::npos) return MakeRetryable(Error::Timeout);
    // Connect/send/receive transport failures are network- or origin-side
    // transients; they are not a missing resource.
    if (error.find("response failed") != std::string::npos ||
        error.find("request failed") != std::string::npos ||
        error.find("prepare the HTTP") != std::string::npos ||
        error.find("connection") != std::string::npos)
        return MakeRetryable(Error::Disconnected);
    // Unknown condition: deliberately do not collapse it to NotFound.
    return MakeFatal(Error::Internal);
}
} // namespace

std::unique_ptr<HttpMediaSource> HttpMediaSource::Create(const std::string& urlUtf8,
    const IoOptions& options, Result& result, std::string& error) noexcept {
    auto source = std::unique_ptr<HttpMediaSource>(new HttpMediaSource());
    const auto openBudget = std::max<std::uint32_t>(options.openDeadlineMs, 1000);
    const auto deadline = GetTickCount64() + static_cast<ULONGLONG>(openBudget);
    source->reader_ = HttpMediaReader::Open(urlUtf8, deadline, &source->interrupt_, error,
        openBudget, options.allowReconnect);
    if (source->reader_ == nullptr) {
        result = MapOpenFailure(error);
        return nullptr;
    }
    result = MakeOk(false);
    return source;
}

SourceCapabilities HttpMediaSource::Capabilities() const noexcept {
    SourceCapabilities capabilities;
    capabilities.domain = SourceDomain::ByteRandomAccess;
    // A 200-only origin is still byte-exact for sequential playback, but it
    // cannot serve a jump: do not advertise RandomAccess/RangeRequests unless
    // the first response was a validated 206. The session uses this to answer
    // Seek with NotSupported instead of failing after Ready.
    capabilities.features = SourceFeature::ByteExact | SourceFeature::Reconnectable;
    if (reader_ && reader_->Seekable())
        capabilities.features = capabilities.features |
            SourceFeature::RandomAccess | SourceFeature::RangeRequests;
    capabilities.sizeBytes = Size();
    return capabilities;
}

std::int64_t HttpMediaSource::Size() const noexcept {
    return reader_ ? reader_->Size() : -1;
}

Result HttpMediaSource::Open(const IoOptions&) noexcept {
    return reader_ ? MakeOk(false) : MakeFatal(Error::Internal);
}

Result HttpMediaSource::Read(std::uint8_t* destination, const std::uint32_t capacity,
    std::uint32_t& bytesRead, const IoOptions& options) noexcept {
    bytesRead = 0;
    if (reader_ == nullptr) return MakeFatal(Error::Internal);
    if (capacity == 0) return MakeWouldBlock();
    // A Range-backed origin can resume at the exact byte after a dropped
    // connection. OpenEx's FFF3FPIoAllowReconnect flag decides whether that
    // retry is permitted; without it, report the transient failure after the
    // first attempt instead of hiding it behind internal retries.
    const int maxAttempts = options.allowReconnect ? 3 : 0;
    for (int attempt = 0; attempt <= maxAttempts; ++attempt) {
        const auto result = reader_->Read(destination, static_cast<int>(capacity),
            options.readIdleTimeoutMs, interrupt_, position_);
        if (result > 0) {
            bytesRead = static_cast<std::uint32_t>(result);
            position_ += result;
            return MakeOk(true);
        }
        const auto mapped = MapReadResult(result, reader_->LastError());
        if (result == AVERROR_EXIT) return MakeWouldBlock();
        // A valid 206 may end before the resource does (origin-side short
        // range). EOF is then a range boundary, not the media end; resume at
        // the exact next byte with a new Range request.
        if (result == AVERROR_EOF && reader_->Seekable() && reader_->SizeKnown() &&
            position_ < reader_->Size() && attempt < maxAttempts) {
            if (interrupt_.callback != nullptr && interrupt_.callback(interrupt_.opaque) != 0)
                return MakeWouldBlock();
            std::string error;
            const DWORD seekBudget = options.seekDeadlineMs == 0
                ? 3000 : options.seekDeadlineMs;
            if (!reader_->Seek(position_, seekBudget, interrupt_, error))
                return MapReadResult(AVERROR(EIO), reader_->LastError());
            continue;
        }
        if (mapped.status != Status::Retryable || attempt == maxAttempts || !reader_->Seekable())
            return mapped.status == Status::Ok ? MakeFatal(Error::Internal) : mapped;
        if (interrupt_.callback != nullptr && interrupt_.callback(interrupt_.opaque) != 0)
            return MakeWouldBlock();
        Sleep(static_cast<DWORD>(50 * (attempt + 1)));
        if (interrupt_.callback != nullptr && interrupt_.callback(interrupt_.opaque) != 0)
            return MakeWouldBlock();
        std::string error;
        const DWORD seekBudget = options.seekDeadlineMs == 0
            ? 3000 : options.seekDeadlineMs;
        if (!reader_->Seek(position_, seekBudget, interrupt_, error))
            return MapReadResult(AVERROR(EIO), reader_->LastError());
    }
    return MakeRetryable(Error::Disconnected);
}

Result HttpMediaSource::Seek(const std::int64_t offset, const IoOptions& options) noexcept {
    if (reader_ == nullptr) return MakeFatal(Error::Internal);
    if (offset < 0) return MakeFatal(Error::Internal);
    if (reader_->SizeKnown() && offset > reader_->Size())
        return MakeFatal(Error::RangeUnsupported);
    if (!reader_->Seekable() && offset != position_)
        return MakeFatal(Error::RangeUnsupported);
    std::string error;
    if (!reader_->Seek(offset, options.seekDeadlineMs, interrupt_, error)) {
        const auto mapped = MapReadResult(AVERROR(EIO), reader_->LastError());
        return mapped.status == Status::Ok ? MakeFatal(Error::Internal) : mapped;
    }
    position_ = offset;
    return MakeOk(false);
}

void HttpMediaSource::Close() noexcept { reader_.reset(); }

} // namespace FFFPlayer::Io
