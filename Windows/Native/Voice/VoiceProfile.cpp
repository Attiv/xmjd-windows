#include "VoiceProfile.h"

#include <wincred.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace xmjd::voice {
namespace {
constexpr auto kCredential = L"XMJD/Voice/API.v1";

std::optional<unsigned> parseSilence(std::wstring_view setting) {
    if (setting.empty()) return kDefaultSilenceSeconds;
    if (setting.size() > 2) return {};
    unsigned seconds = 0;
    for (const auto ch : setting) {
        if (ch < L'0' || ch > L'9') return {};
        seconds = seconds * 10 + (ch - L'0');
    }
    return validSilenceSeconds(seconds) ? std::optional<unsigned>(seconds) : std::nullopt;
}

std::wstring encodeCaptureSettings(const Profile& profile) {
    std::wstring value = profile.holdToTalk ? L"1" : L"0";
    if (profile.silenceSeconds != kDefaultSilenceSeconds)
        value += L":" + std::to_wstring(profile.silenceSeconds);
    return value;
}

struct Credential {
    PCREDENTIALW value = nullptr;
    ~Credential() {
        if (value) {
            if (value->CredentialBlob) SecureZeroMemory(value->CredentialBlob, value->CredentialBlobSize);
            CredFree(value);
        }
    }
};
} // namespace

void eraseSecret(std::wstring& value) noexcept {
    if (!value.empty()) SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
    value.clear();
}

bool validProfile(const Profile& profile) {
    const auto endpoint = parseEndpoint(profile.service.url);
    return endpoint && validModelName(profile.service.model) && validShortcut(profile.shortcut) &&
        validSilenceSeconds(profile.silenceSeconds) &&
        (endpoint->tls || profile.key.empty()) &&
        std::none_of(profile.key.begin(), profile.key.end(), [](wchar_t c) { return c <= L' ' || c > 0x7e; }) &&
        (profile.service.url.size() + profile.service.model.size() + profile.key.size() +
            encodeShortcut(profile.shortcut).size() + encodeCaptureSettings(profile).size() + 6) *
            sizeof(wchar_t) <= CRED_MAX_CREDENTIAL_BLOB_SIZE;
}

ProfileStatus loadProfile(Profile& profile) {
    Credential credential;
    if (!CredReadW(kCredential, CRED_TYPE_GENERIC, 0, &credential.value))
        return GetLastError() == ERROR_NOT_FOUND ? ProfileStatus::Missing : ProfileStatus::Unavailable;
    const auto size = credential.value->CredentialBlobSize;
    if (!credential.value->CredentialBlob || size % sizeof(wchar_t) != 0 || size > CRED_MAX_CREDENTIAL_BLOB_SIZE)
        return ProfileStatus::Unavailable;
    std::wstring buffer(size / sizeof(wchar_t), L'\0');
    std::memcpy(buffer.data(), credential.value->CredentialBlob, size);
    std::array<std::wstring_view, 6> rows{};
    std::wstring_view remaining(buffer);
    bool valid = true;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto end = remaining.find(L'\n');
        if ((end == std::wstring_view::npos) != (i == rows.size() - 1)) {
            valid = false;
            break;
        }
        rows[i] = remaining.substr(0, end);
        remaining.remove_prefix(end == std::wstring_view::npos ? remaining.size() : end + 1);
    }
    Profile parsed;
    const auto shortcut = decodeShortcut(rows[2]);
    const auto separator = rows[1].find(L':');
    const auto mode = rows[1].substr(0, separator);
    const auto seconds = separator == rows[1].npos ? std::optional<unsigned>(kDefaultSilenceSeconds)
        : (separator + 1 < rows[1].size() ? parseSilence(rows[1].substr(separator + 1)) : std::nullopt);
    if (valid && shortcut && seconds && (rows[0] == L"0" || rows[0] == L"1") && (mode == L"0" || mode == L"1")) {
        parsed.service = {std::wstring(rows[3]), std::wstring(rows[4]),
            rows[0] == L"1" ? Authentication::ApiKey : Authentication::Bearer};
        parsed.holdToTalk = mode == L"1";
        parsed.silenceSeconds = *seconds;
        parsed.shortcut = *shortcut;
        parsed.key.assign(rows[5]);
        valid = validProfile(parsed);
    } else valid = false;
    eraseSecret(buffer);
    if (!valid) {
        eraseSecret(parsed.key);
        return ProfileStatus::Unavailable;
    }
    eraseSecret(profile.key);
    profile = std::move(parsed);
    return ProfileStatus::Ready;
}

bool saveProfile(const Profile& profile) {
    if (!validProfile(profile)) return false;
    std::wstring buffer;
    const auto shortcut = encodeShortcut(profile.shortcut);
    const auto captureSettings = encodeCaptureSettings(profile);
    buffer.reserve(profile.service.url.size() + profile.service.model.size() + profile.key.size() +
        shortcut.size() + captureSettings.size() + 6);
    buffer += profile.service.authentication == Authentication::ApiKey ? L"1\n" : L"0\n";
    buffer += captureSettings;
    buffer += L'\n';
    buffer += shortcut;
    buffer += L'\n';
    buffer += profile.service.url;
    buffer += L'\n';
    buffer += profile.service.model;
    buffer += L'\n';
    buffer += profile.key;
    std::wstring target(kCredential);
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = target.data();
    credential.CredentialBlobSize = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
    credential.CredentialBlob = reinterpret_cast<LPBYTE>(buffer.data());
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    const bool saved = CredWriteW(&credential, 0) != FALSE;
    eraseSecret(buffer);
    return saved;
}
} // namespace xmjd::voice
