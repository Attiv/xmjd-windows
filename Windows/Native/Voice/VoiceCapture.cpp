#include "VoiceCapture.h"
#include "VoiceTranscription.h"

#include <mmsystem.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

namespace xmjd::voice {
namespace {
constexpr unsigned kBufferSamples = kSampleRate / 20; // 50 ms for level feedback
constexpr unsigned kVoiceOnset = kSampleRate / 10;     // reject isolated clicks
constexpr double kVoiceThresholdDb = -42.0;            // same floor as the Mac recorder
constexpr DWORD kDeviceStallMs = 2000;

struct AudioEvent {
    void operator()(HANDLE event) const { CloseHandle(event); }
};

struct InputBuffer {
    std::array<std::int16_t, kBufferSamples> samples{};
    WAVEHDR header{};
};

class InputDevice {
public:
    ~InputDevice() {
        if (!device_) return;
        reset();
        for (auto& buffer : buffers_) {
            if (buffer.header.dwFlags & WHDR_PREPARED)
                waveInUnprepareHeader(device_, &buffer.header, sizeof(WAVEHDR));
        }
        waveInClose(device_);
    }

    MMRESULT start(HANDLE event) {
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = 1;
        format.nSamplesPerSec = kSampleRate;
        format.wBitsPerSample = 16;
        format.nBlockAlign = 2;
        format.nAvgBytesPerSec = kSampleRate * 2;
        const auto opened = waveInOpen(&device_, WAVE_MAPPER, &format,
            reinterpret_cast<DWORD_PTR>(event), 0, CALLBACK_EVENT);
        if (opened != MMSYSERR_NOERROR) return opened;
        for (auto& buffer : buffers_) {
            buffer.header.lpData = reinterpret_cast<LPSTR>(buffer.samples.data());
            buffer.header.dwBufferLength = static_cast<DWORD>(buffer.samples.size() * sizeof(std::int16_t));
            auto result = waveInPrepareHeader(device_, &buffer.header, sizeof(WAVEHDR));
            if (result != MMSYSERR_NOERROR) return result;
            result = waveInAddBuffer(device_, &buffer.header, sizeof(WAVEHDR));
            if (result != MMSYSERR_NOERROR) return result;
        }
        return waveInStart(device_);
    }

    MMRESULT reset() {
        if (reset_) return MMSYSERR_NOERROR;
        const auto result = waveInReset(device_);
        reset_ = result == MMSYSERR_NOERROR;
        return result;
    }

    MMRESULT collect(std::vector<std::int16_t>& samples, bool queueAgain, SilenceEndpoint& endpoint,
                     const std::function<void(unsigned)>& onLevel) {
        // WinMM returns queued blocks in order. After reset this also
        // collects the partial block from the instant the user pressed stop.
        for (std::size_t i = 0; i < buffers_.size() && samples.size() < kMaximumSamples && !endpoint.ended(); ++i) {
            auto& buffer = buffers_[next_];
            if (!(buffer.header.dwFlags & WHDR_DONE)) break;
            const auto count = std::min({static_cast<std::size_t>(buffer.header.dwBytesRecorded / 2),
                buffer.samples.size(), kMaximumSamples - samples.size()});
            samples.insert(samples.end(), buffer.samples.data(), buffer.samples.data() + count);
            if (count) {
                const auto level = endpoint.observe(buffer.samples.data(), count);
                if (queueAgain && onLevel) onLevel(level);
            }
            if (queueAgain && samples.size() < kMaximumSamples && !endpoint.ended()) {
                buffer.header.dwBytesRecorded = 0;
                const auto result = waveInAddBuffer(device_, &buffer.header, sizeof(WAVEHDR));
                if (result != MMSYSERR_NOERROR) return result;
            }
            next_ = (next_ + 1) % buffers_.size();
        }
        return MMSYSERR_NOERROR;
    }

private:
    HWAVEIN device_ = nullptr;
    std::array<InputBuffer, 3> buffers_{};
    std::size_t next_ = 0;
    bool reset_ = false;
};
} // namespace

SilenceEndpoint::SilenceEndpoint(unsigned seconds)
    : limit_((validSilenceSeconds(seconds) ? seconds : kDefaultSilenceSeconds) * kSampleRate) {}

unsigned SilenceEndpoint::observe(const std::int16_t* samples, std::size_t count) {
    if (!count || ended_) return 0;
    double squared = 0;
    for (std::size_t i = 0; i < count; ++i) squared += double(samples[i]) * samples[i];
    const double rms = std::sqrt(squared / double(count)) / 32768.0;
    const double db = 20.0 * std::log10(std::max(rms, 0.000001));
    const bool aboveFloor = db >= kVoiceThresholdDb;
    voiced_ = aboveFloor ? std::min<std::size_t>(kVoiceOnset, voiced_ + count) : 0;
    if (voiced_ >= kVoiceOnset) {
        heardVoice_ = true;
        quiet_ = 0;
    } else quiet_ += count;
    // Wait for the next block at the deadline if a possible utterance has
    // just begun. A short click cannot keep a silent recording open.
    ended_ = !aboveFloor && quiet_ >= limit_;
    return static_cast<unsigned>(std::lround(100 * std::clamp((db + 55.0) / 43.0, 0.0, 1.0)));
}

CapturedAudio captureWav(HANDLE finish, HANDLE cancel, const CaptureOptions& options) {
    if (!finish || !cancel || !validSilenceSeconds(options.silenceSeconds))
        return {{}, CaptureError::Device, MMSYSERR_INVALPARAM};
    if (WaitForSingleObject(cancel, 0) == WAIT_OBJECT_0) return {{}, CaptureError::Cancelled};
    if (WaitForSingleObject(finish, 0) == WAIT_OBJECT_0) return {{}, CaptureError::NoAudio};
    const std::unique_ptr<void, AudioEvent> ready(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!ready) return {{}, CaptureError::Device, MMSYSERR_ERROR};
    InputDevice mic;
    if (const auto result = mic.start(ready.get()); result != MMSYSERR_NOERROR)
        return {{}, CaptureError::Device, result};
    if (WaitForSingleObject(cancel, 0) == WAIT_OBJECT_0) return {{}, CaptureError::Cancelled};
    if (options.onRecording) options.onRecording();

    std::vector<std::int16_t> samples;
    samples.reserve(kMaximumSamples);
    SilenceEndpoint endpoint(options.silenceSeconds);
    const HANDLE events[] = {cancel, finish, ready.get()};
    const auto deadline = GetTickCount64() + kMaximumSeconds * 1000;
    while (samples.size() < kMaximumSamples && !endpoint.ended()) {
        const auto now = GetTickCount64();
        if (now >= deadline) break;
        const auto wait = std::min<DWORD>(kDeviceStallMs, static_cast<DWORD>(deadline - now));
        const auto signal = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, wait);
        if (signal == WAIT_OBJECT_0) return {{}, CaptureError::Cancelled};
        if (signal == WAIT_OBJECT_0 + 1) break;
        if (signal == WAIT_TIMEOUT && GetTickCount64() >= deadline) break;
        if (signal != WAIT_OBJECT_0 + 2) return {{}, CaptureError::Device, MMSYSERR_ERROR};
        if (const auto result = mic.collect(samples, true, endpoint, options.onLevel); result != MMSYSERR_NOERROR)
            return {{}, CaptureError::Device, result};
    }

    if (const auto result = mic.reset(); result != MMSYSERR_NOERROR) return {{}, CaptureError::Device, result};
    const bool autoStopped = endpoint.ended();
    if (const auto result = mic.collect(samples, false, endpoint, {}); result != MMSYSERR_NOERROR)
        return {{}, CaptureError::Device, result};
    if (WaitForSingleObject(cancel, 0) == WAIT_OBJECT_0) return {{}, CaptureError::Cancelled};
    if (samples.empty() || !endpoint.heardVoice()) return {{}, CaptureError::NoAudio, 0, autoStopped};
    return {encodeWav(samples), CaptureError::None, 0, autoStopped};
}
} // namespace xmjd::voice
