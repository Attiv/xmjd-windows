#pragma once

#include "VoiceTranscription.h"
#include "VoiceCapture.h"
#include "VoiceShortcut.h"

namespace xmjd::voice {

struct Profile {
    Configuration service{L"", L"whisper-1"};
    std::wstring key;
    bool holdToTalk = false;
    unsigned silenceSeconds = kDefaultSilenceSeconds;
    VoiceShortcut shortcut;
};

enum class ProfileStatus { Missing, Ready, Unavailable };
ProfileStatus loadProfile(Profile& profile);
bool validProfile(const Profile& profile);
bool saveProfile(const Profile& profile);
void eraseSecret(std::wstring& value) noexcept;

} // namespace xmjd::voice
