#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace xmjd::voice {

inline constexpr unsigned kDefaultSilenceSeconds = 3;
inline constexpr unsigned kMaxSilenceSeconds = 30;
inline constexpr bool validSilenceSeconds(unsigned value) {
    return value >= 1 && value <= kMaxSilenceSeconds;
}

class SilenceEndpoint {
public:
    explicit SilenceEndpoint(unsigned seconds);
    unsigned observe(const std::int16_t* samples, std::size_t count);
    bool heardVoice() const { return heardVoice_; }
    bool ended() const { return ended_; }
private:
    std::size_t limit_, quiet_ = 0, voiced_ = 0;
    bool heardVoice_ = false, ended_ = false;
};

enum class CaptureError { None, Cancelled, NoAudio, Device };
struct CapturedAudio {
    std::string wav;
    CaptureError error = CaptureError::None;
    unsigned detail = 0; // WinMM error code, not captured content
    bool endedBySilence = false;
};

struct CaptureOptions {
    unsigned silenceSeconds = kDefaultSilenceSeconds;
    std::function<void()> onRecording;
    std::function<void(unsigned)> onLevel;
};

// Blocking microphone capture for a worker. Finish is either manual or
// silence-driven. Cancel discards the entire clip. No audio is written to disk.
CapturedAudio captureWav(HANDLE finish, HANDLE cancel, const CaptureOptions& options = {});

} // namespace xmjd::voice
