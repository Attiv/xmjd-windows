#pragma once

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace xmjd::voice {

inline constexpr unsigned kSampleRate = 16000;
inline constexpr unsigned kMaximumSeconds = 60;
inline constexpr std::size_t kMaximumSamples = kSampleRate * kMaximumSeconds;
inline constexpr std::size_t kMaximumWavBytes = 44 + kMaximumSamples * 2;
inline constexpr std::size_t kMaximumResponseBytes = 4 * 1024 * 1024;

enum class Provider { Multipart, DashScope };
enum class Authentication { Bearer, ApiKey };
enum class Error { None, InvalidConfiguration, InvalidAudio, Cancelled, Timeout, Network, Http, InvalidResponse };

struct Endpoint {
    std::wstring host;
    std::wstring resource;
    unsigned short port = 0;
    bool tls = false;
    Provider provider = Provider::Multipart;
};

struct Configuration {
    std::wstring url;
    std::wstring model;
    Authentication authentication = Authentication::Bearer;
};

struct RequestBody {
    std::wstring headers;
    std::string bytes;
};

struct Transcript {
    std::wstring text;
    Error error = Error::None;
    // HTTP status or system error code; never includes a URL, response body or key.
    unsigned detail = 0;
};

std::optional<Endpoint> parseEndpoint(std::wstring_view url);
bool validModelName(std::wstring_view model);
std::string encodeWav(const std::vector<std::int16_t>& samples);
std::optional<RequestBody> makeRequestBody(Provider provider, std::wstring_view model,
                                           std::string_view wav, std::wstring_view boundary);
Transcript extractTranscript(Provider provider, unsigned status, std::string_view response);

// Call from a companion worker, never an input or UI thread. A signalled
// manual-reset cancel event aborts an outstanding request. The caller must
// still check its operation token immediately before delivering the result.
Transcript transcribe(const Configuration& configuration, std::wstring_view key,
                      std::string_view wav, HANDLE cancelEvent);

} // namespace xmjd::voice
