#include "VoiceTranscription.h"

#include <roapi.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <cwctype>

#include "Protocol.h"

namespace xmjd::voice {
namespace {
constexpr std::wstring_view kDashHost = L"dashscope.aliyuncs.com";
constexpr std::wstring_view kDashPath = L"api/v1/services/aigc/multimodal-generation/generation";

std::wstring lower(std::wstring_view value) {
    std::wstring result(value);
    for (auto& ch : result) if (ch >= L'A' && ch <= L'Z') ch += L'a' - L'A';
    return result;
}

void littleEndian(std::string& out, std::uint32_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) {
        out += static_cast<char>(value & 0xffu);
        value >>= 8;
    }
}

std::string base64(std::string_view wav) {
    constexpr DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    const auto* data = reinterpret_cast<const BYTE*>(wav.data());
    const auto length = static_cast<DWORD>(wav.size());
    DWORD size = 0;
    if (!CryptBinaryToStringA(data, length, flags, nullptr, &size) || !size) return {};
    std::string encoded(size, '\0');
    if (!CryptBinaryToStringA(data, length, flags, encoded.data(), &size)) return {};
    encoded.resize(size);
    return encoded;
}

std::string wavHeader(std::uint32_t count) {
    std::string header = "RIFF";
    littleEndian(header, count + 36, 4);
    header += "WAVEfmt ";
    littleEndian(header, 16, 4);
    littleEndian(header, 1, 2); // PCM
    littleEndian(header, 1, 2); // mono
    littleEndian(header, kSampleRate, 4);
    littleEndian(header, kSampleRate * 2, 4);
    littleEndian(header, 2, 2);
    littleEndian(header, 16, 2);
    header += "data";
    littleEndian(header, count, 4);
    return header;
}

bool isNormalizedWav(std::string_view wav) {
    // Frame counts cannot claim more data than was actually captured.
    return wav.size() > 44 && wav.size() <= kMaximumWavBytes && (wav.size() - 44) % 2 == 0 &&
           wav.substr(0, 44) == wavHeader(static_cast<std::uint32_t>(wav.size() - 44));
}

struct JsonApartment {
    HRESULT initialized = RoInitialize(RO_INIT_MULTITHREADED);
    ~JsonApartment() { if (SUCCEEDED(initialized)) RoUninitialize(); }
    bool available() const { return SUCCEEDED(initialized) || initialized == RPC_E_CHANGED_MODE; }
};

using namespace winrt::Windows::Data::Json;

IJsonValue find(const JsonObject& object, std::wstring_view name) {
    if (!object || !object.HasKey(name)) return nullptr;
    return object.GetNamedValue(name);
}

JsonObject objectAt(const JsonObject& object, std::wstring_view name) {
    const auto value = find(object, name);
    return value && value.ValueType() == JsonValueType::Object ? value.GetObject() : nullptr;
}

winrt::hstring textAt(const JsonObject& object, std::wstring_view name) {
    const auto value = find(object, name);
    if (value && value.ValueType() == JsonValueType::String) return value.GetString();
    return {};
}
} // namespace

std::optional<Endpoint> parseEndpoint(std::wstring_view url) {
    if (url.empty() || url.size() > 2048 ||
        url.find_first_of(L"#\\") != std::wstring_view::npos ||
        std::any_of(url.begin(), url.end(), [](wchar_t c) { return c <= L' ' || c == 0x7f; })) return {};

    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUserNameLength = parts.dwPasswordLength =
        parts.dwUrlPathLength = parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.data(), static_cast<DWORD>(url.size()), ICU_REJECT_USERPWD, &parts) ||
        !parts.dwHostNameLength || !parts.nPort ||
        parts.dwUserNameLength || parts.dwPasswordLength) return {};

    Endpoint endpoint;
    endpoint.tls = parts.nScheme == INTERNET_SCHEME_HTTPS;
    if (!endpoint.tls && parts.nScheme != INTERNET_SCHEME_HTTP) return {};
    endpoint.host = lower(std::wstring_view(parts.lpszHostName, parts.dwHostNameLength));
    if (!endpoint.tls && endpoint.host != L"localhost" && endpoint.host != L"127.0.0.1" &&
        endpoint.host != L"[::1]" && endpoint.host != L"::1") return {};
    endpoint.port = parts.nPort;
    if (parts.dwUrlPathLength) endpoint.resource.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (endpoint.resource.empty()) endpoint.resource = L"/";
    std::wstring path = lower(endpoint.resource);
    const auto first = path.find_first_not_of(L'/');
    const auto last = path.find_last_not_of(L'/');
    if (endpoint.host == kDashHost && first != std::wstring::npos &&
        path.compare(first, last - first + 1, kDashPath) == 0) endpoint.provider = Provider::DashScope;
    if (parts.dwExtraInfoLength) endpoint.resource.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    return endpoint;
}

std::string encodeWav(const std::vector<std::int16_t>& samples) {
    if (samples.empty() || samples.size() > kMaximumSamples) return {};
    const auto count = static_cast<std::uint32_t>(samples.size() * 2);
    std::string wav = wavHeader(count);
    wav.reserve(wav.size() + count);
    for (const auto sample : samples) littleEndian(wav, static_cast<std::uint16_t>(sample), 2);
    return wav;
}

bool validModelName(std::wstring_view model) {
    return !model.empty() && model.size() <= 160 &&
        std::none_of(model.begin(), model.end(), [](wchar_t ch) { return ch < 0x20 || ch == 0x7f; }) &&
        !std::all_of(model.begin(), model.end(), [](wchar_t ch) { return std::iswspace(ch); });
}

std::optional<RequestBody> makeRequestBody(Provider provider, std::wstring_view model,
                                           std::string_view wav, std::wstring_view boundary) {
    if (!isNormalizedWav(wav) || !validModelName(model)) return {};
    try {
        RequestBody result;
        if (provider == Provider::DashScope) {
            const JsonApartment apartment;
            if (!apartment.available()) return {};
            const auto audio = base64(wav);
            if (audio.empty()) return {};
            // Keep the factory inside this apartment instead of using the
            // projection's static cache across short-lived worker calls.
            const auto factory = winrt::get_activation_factory<IJsonValueStatics>(winrt::name_of<JsonValue>());
            const auto modelJson = winrt::to_string(factory.CreateStringValue(winrt::hstring(model)).Stringify());
            result.headers = L"Content-Type: application/json\r\nX-DashScope-SSE: disable\r\n";
            result.bytes = "{\"model\":" + modelJson +
                ",\"input\":{\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"input_audio\","
                "\"input_audio\":{\"data\":\"data:audio/wav;base64,";
            result.bytes += audio;
            result.bytes += "\"}}]}]},\"parameters\":{\"format\":\"wav\",\"sample_rate\":\"16000\"}}";
        } else {
            if (boundary.empty() || boundary.size() > 70 ||
                std::any_of(boundary.begin(), boundary.end(), [](wchar_t c) {
                    return !((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                             (c >= L'0' && c <= L'9') || c == L'-');
                })) return {};
            result.headers = L"Content-Type: multipart/form-data; boundary=" + std::wstring(boundary) + L"\r\n";
            const std::string delimiter = "--" + winrt::to_string(boundary);
            const auto part = [&](std::string_view name, std::string_view value) {
                result.bytes += delimiter + "\r\nContent-Disposition: form-data; name=\"";
                result.bytes.append(name);
                result.bytes += "\"\r\n\r\n";
                result.bytes.append(value);
                result.bytes += "\r\n";
            };
            part("model", winrt::to_string(model));
            part("language", "zh");
            part("response_format", "json");
            result.bytes += delimiter + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"voice.wav\""
                "\r\nContent-Type: audio/wav\r\n\r\n";
            result.bytes.append(wav);
            result.bytes += "\r\n" + delimiter + "--\r\n";
        }
        return result;
    } catch (const winrt::hresult_error&) {
        return {};
    }
}

Transcript extractTranscript(Provider provider, unsigned status, std::string_view response) {
    if (status < 200 || status >= 300) return {{}, Error::Http, status};
    if (response.empty() || response.size() > kMaximumResponseBytes || !xmjd::validUtf8(response))
        return {{}, Error::InvalidResponse};
    try {
        const JsonApartment apartment;
        if (!apartment.available()) return {{}, Error::InvalidResponse};
        JsonObject root{nullptr};
        const auto factory = winrt::get_activation_factory<IJsonObjectStatics>(winrt::name_of<JsonObject>());
        if (!factory.TryParse(winrt::to_hstring(response), root)) return {{}, Error::InvalidResponse};
        winrt::hstring text;
        if (provider == Provider::DashScope) {
            const auto output = objectAt(root, L"output");
            const auto direct = find(output, L"text");
            text = direct && direct.ValueType() == JsonValueType::String
                ? direct.GetString() : textAt(objectAt(objectAt(output, L"output"), L"sentence"), L"text");
        } else text = textAt(root, L"text");
        if (std::find(text.begin(), text.end(), L'\0') != text.end() ||
            std::all_of(text.begin(), text.end(), [](wchar_t ch) { return std::iswspace(ch); }))
            return {{}, Error::InvalidResponse};
        return {std::wstring(text)};
    } catch (const winrt::hresult_error&) {
        return {{}, Error::InvalidResponse};
    }
}

} // namespace xmjd::voice
