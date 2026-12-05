#include "VoiceTranscription.h"

#include <objbase.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>

namespace xmjd::voice {
namespace {
constexpr DWORD kRequestTimeoutMs = 120000;

struct CloseInternet {
    void operator()(HINTERNET handle) const { WinHttpCloseHandle(handle); }
};
using InternetHandle = std::unique_ptr<void, CloseInternet>;

struct CloseEvent {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using Event = std::unique_ptr<void, CloseEvent>;

class AsyncRequest {
public:
    explicit AsyncRequest(HINTERNET handle) : handle_(handle) {}
    ~AsyncRequest() {
        // Only this worker calls WinHTTP on this request. Closing cancels
        // outstanding work; HANDLE_CLOSING means the callback context and
        // buffers can finally be released.
        if (handle_) WinHttpCloseHandle(handle_);
        if (callbackRegistered_) WaitForSingleObject(closed_.get(), INFINITE);
    }
    AsyncRequest(const AsyncRequest&) = delete;
    AsyncRequest& operator=(const AsyncRequest&) = delete;

    bool initialize() {
        if (!ready_ || !closed_ || !handle_) return false;
        DWORD_PTR context = reinterpret_cast<DWORD_PTR>(this);
        if (!WinHttpSetOption(handle_, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context))) return false;
        callbackRegistered_ = WinHttpSetStatusCallback(handle_, callback,
            WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) != WINHTTP_INVALID_STATUS_CALLBACK;
        return callbackRegistered_;
    }

    HINTERNET get() const { return handle_; }
    DWORD received() const { return detail_.load(); }

    Transcript waitFor(DWORD expected, HANDLE cancelEvent, ULONGLONG deadline) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) return {{}, Error::Timeout};
        const HANDLE events[] = {ready_.get(), cancelEvent};
        const DWORD wait = WaitForMultipleObjects(cancelEvent ? 2u : 1u, events, FALSE,
                                                   static_cast<DWORD>(deadline - now));
        if (cancelEvent && WaitForSingleObject(cancelEvent, 0) == WAIT_OBJECT_0) return {{}, Error::Cancelled};
        if (wait == WAIT_TIMEOUT) return {{}, Error::Timeout};
        if (wait != WAIT_OBJECT_0) return {{}, Error::Network, GetLastError()};
        if (status_.load() == expected) return {};
        const DWORD code = detail_.load();
        return {{}, code == ERROR_WINHTTP_TIMEOUT ? Error::Timeout : Error::Network, code};
    }

private:
    static void CALLBACK callback(HINTERNET, DWORD_PTR context, DWORD status, LPVOID info, DWORD length) {
        auto* self = reinterpret_cast<AsyncRequest*>(context);
        if (!self) return;
        if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
            SetEvent(self->closed_.get());
            return;
        }
        if (status != WINHTTP_CALLBACK_STATUS_REQUEST_ERROR && status != WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE &&
            status != WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE && status != WINHTTP_CALLBACK_STATUS_READ_COMPLETE) return;
        DWORD detail = length;
        if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
            detail = info && length >= sizeof(WINHTTP_ASYNC_RESULT)
                ? static_cast<const WINHTTP_ASYNC_RESULT*>(info)->dwError : ERROR_GEN_FAILURE;
        }
        self->detail_.store(detail);
        self->status_.store(status);
        SetEvent(self->ready_.get());
    }

    HINTERNET handle_;
    Event ready_{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    Event closed_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::atomic<DWORD> status_{0};
    std::atomic<DWORD> detail_{0};
    bool callbackRegistered_ = false;
};

Transcript networkError() {
    const DWORD code = GetLastError();
    return {{}, code == ERROR_WINHTTP_TIMEOUT ? Error::Timeout : Error::Network, code};
}

bool cancelled(HANDLE event) {
    return event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
}
} // namespace

Transcript transcribe(const Configuration& configuration, std::wstring_view key,
                      std::string_view wav, HANDLE cancelEvent) {
    if (cancelled(cancelEvent)) return {{}, Error::Cancelled};
    const auto endpoint = parseEndpoint(configuration.url);
    if (!endpoint || !validModelName(configuration.model) || key.size() > 2048 ||
        std::any_of(key.begin(), key.end(), [](wchar_t ch) { return ch <= L' ' || ch > 0x7e; }) ||
        (!endpoint->tls && !key.empty()))
        return {{}, Error::InvalidConfiguration};

    GUID id{};
    wchar_t guid[39]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, guid, ARRAYSIZE(guid)))
        return {{}, Error::Network};
    auto body = makeRequestBody(endpoint->provider, configuration.model, wav, std::wstring_view(guid + 1, 36));
    if (!body) return {{}, Error::InvalidAudio};
    if (cancelled(cancelEvent)) return {{}, Error::Cancelled};
    const auto deadline = GetTickCount64() + kRequestTimeoutMs;

    InternetHandle session(WinHttpOpen(L"XMJD Voice/1.0",
        endpoint->tls ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC));
    if (!session || !WinHttpSetTimeouts(session.get(), 5000, 10000, 20000, kRequestTimeoutMs))
        return networkError();
    InternetHandle connection(WinHttpConnect(session.get(), endpoint->host.c_str(), endpoint->port, 0));
    if (!connection) return networkError();
    std::array<char, 16 * 1024> buffer{};
    AsyncRequest request(WinHttpOpenRequest(connection.get(), L"POST", endpoint->resource.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, endpoint->tls ? WINHTTP_FLAG_SECURE : 0));
    if (!request.get()) return networkError();
    DWORD disabled = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)) ||
        !request.initialize()) return networkError();

    body->headers += L"Accept: application/json\r\n";
    if (!key.empty()) {
        body->headers += configuration.authentication == Authentication::ApiKey ? L"X-API-Key: " : L"Authorization: Bearer ";
        body->headers.append(key);
        body->headers += L"\r\n";
    }
    if (cancelled(cancelEvent)) return {{}, Error::Cancelled};
    const auto length = static_cast<DWORD>(body->bytes.size());
    const BOOL sent = WinHttpSendRequest(request.get(), body->headers.c_str(), static_cast<DWORD>(body->headers.size()),
        body->bytes.data(), length, length, reinterpret_cast<DWORD_PTR>(&request));
    const DWORD sendError = sent ? 0 : GetLastError();
    SecureZeroMemory(body->headers.data(), body->headers.size() * sizeof(wchar_t));
    if (!sent) return {{}, sendError == ERROR_WINHTTP_TIMEOUT ? Error::Timeout : Error::Network, sendError};
    auto phase = request.waitFor(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, cancelEvent, deadline);
    if (phase.error != Error::None) return phase;
    if (!WinHttpReceiveResponse(request.get(), nullptr)) return networkError();
    phase = request.waitFor(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, cancelEvent, deadline);
    if (phase.error != Error::None) return phase;

    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) return networkError();
    if (status < 200 || status >= 300) return {{}, Error::Http, status};
    std::string response;
    for (;;) {
        if (!WinHttpReadData(request.get(), buffer.data(), static_cast<DWORD>(buffer.size()), nullptr))
            return networkError();
        phase = request.waitFor(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, cancelEvent, deadline);
        if (phase.error != Error::None) return phase;
        const auto count = request.received();
        if (!count) break;
        if (count > buffer.size() || count > kMaximumResponseBytes - response.size()) return {{}, Error::InvalidResponse};
        response.append(buffer.data(), count);
    }
    if (cancelled(cancelEvent)) return {{}, Error::Cancelled};
    auto result = extractTranscript(endpoint->provider, status, response);
    if (cancelled(cancelEvent)) return {{}, Error::Cancelled};
    return result;
}
} // namespace xmjd::voice
