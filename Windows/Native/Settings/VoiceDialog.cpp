#include "VoiceDialog.h"
#include "resource.h"

#include "VoiceCapture.h"
#include "VoiceProfile.h"
#include "VoiceShortcutHook.h"
#include "VoiceTarget.h"

#include <shellapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <memory>
#include <thread>
#include <utility>

namespace {
using namespace xmjd::voice;
constexpr auto kDialogProperty = L"XMJD.Voice.Dialog.v1";
constexpr UINT_PTR kTick = 1;
constexpr int kSpeak = 1;
constexpr int kCancel = 2;
constexpr UINT kShortcutEvent = WM_APP + 33;
constexpr UINT kTrayEvent = WM_APP + 34;
constexpr UINT kShowSettings = WM_APP + 35;
constexpr UINT kOpenFromTray = 1;
constexpr UINT kExitFromTray = 2;
constexpr unsigned kResultLimit = 64000;
enum class Phase { Preparing, Recording, Recognizing, Done };
enum class MeterMode { Hidden, Listening, Transcribing };

struct HandleCloser { void operator()(HANDLE value) const { CloseHandle(value); } };
using Handle = std::unique_ptr<void, HandleCloser>;

std::wstring readField(HWND dialog, int id) {
    const auto control = GetDlgItem(dialog, id);
    const auto count = GetWindowTextLengthW(control);
    std::wstring value(count + 1, L'\0');
    value.resize(GetWindowTextW(control, value.data(), count + 1));
    return value;
}

void trim(std::wstring& value) {
    const auto first = value.find_first_not_of(L" \t\r\n");
    value = first == std::wstring::npos ? L"" : value.substr(first, value.find_last_not_of(L" \t\r\n") - first + 1);
}

struct Job {
    Handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Handle cancel{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::atomic<Phase> phase{Phase::Preparing};
    std::atomic<unsigned> level{0};
    CaptureError captureError = CaptureError::None;
    bool endedBySilence = false;
    Transcript result;
    std::thread worker;

    bool start(const Profile& profile) {
        if (!stop || !cancel) return false;
        try {
            worker = std::thread([this, config = profile.service, secret = profile.key,
                                  seconds = profile.silenceSeconds]() mutable {
                try {
                    auto audio = captureWav(stop.get(), cancel.get(), {
                        seconds, [this] { phase.store(Phase::Recording); },
                        [this](unsigned value) { level.store(value, std::memory_order_relaxed); }});
                    captureError = audio.error;
                    endedBySilence = audio.endedBySilence;
                    if (audio.error == CaptureError::None) {
                        phase.store(Phase::Recognizing);
                        result = transcribe(config, secret, audio.wav, cancel.get());
                    }
                } catch (...) {
                    result.error = Error::Network;
                }
                eraseSecret(secret);
                phase.store(Phase::Done);
            });
            return true;
        } catch (...) {
            return false;
        }
    }

    ~Job() {
        if (worker.joinable()) {
            SetEvent(cancel.get());
            worker.join();
        }
    }
};

std::wstring failure(const Job& job) {
    if (job.captureError == CaptureError::Device) return L"无法打开麦克风。请检查默认输入设备和 Windows 麦克风权限。";
    if (job.captureError == CaptureError::NoAudio) return L"没有检测到说话，未上传录音。";
    switch (job.result.error) {
    case Error::InvalidConfiguration: return L"接口或密钥配置无效，请核对后保存。";
    case Error::InvalidAudio: return L"没有有效的录音，请重试。";
    case Error::Timeout: return L"转写超时，请检查接口状态后重试。";
    case Error::Http:
        if (job.result.detail == 401 || job.result.detail == 403) return L"转写鉴权失败，请核对密钥、请求头和模型权限。";
        return L"转写接口返回 HTTP " + std::to_wstring(job.result.detail) + L"。";
    case Error::InvalidResponse: return L"接口没有返回可用的转写文本。";
    default: return L"转写失败，请检查网络、接口地址和模型。";
    }
}

struct Meter {
    MeterMode mode = MeterMode::Hidden;
    bool animate = true;
    double level = 0;
    ULONGLONG started = 0;
    double progress = 0;

    void set(MeterMode next, ULONGLONG now) {
        mode = next;
        started = now;
        level = progress = 0;
    }

    bool update(unsigned value, ULONGLONG now) {
        if (!animate || mode == MeterMode::Hidden) return false;
        if (mode == MeterMode::Transcribing) {
            progress = double((now - started) % 960) / 960.0;
            return true;
        }
        const double goal = value / 100.0;
        const double delta = goal - level;
        if (std::abs(delta) < 0.008) return false;
        level += delta * (delta > 0 ? 0.70 : 0.30);
        return true;
    }

    double barHeight(int bar) const {
        constexpr std::array<double, 5> weight{0.43, 0.72, 1.0, 0.74, 0.46};
        if (mode == MeterMode::Transcribing && animate)
            return 0.40 + 0.25 * std::cos(6.28318530718 * (progress - 0.16 * bar));
        return 0.14 + 0.75 * (animate ? level : 0.55) * weight[bar];
    }

    void paint(const DRAWITEMSTRUCT& item) const {
        const RECT rect = item.rcItem;
        FillRect(item.hDC, &rect, GetSysColorBrush(COLOR_3DFACE));
        if (mode == MeterMode::Hidden) return;
        const int width = rect.right - rect.left, height = rect.bottom - rect.top;
        const int barWidth = std::max(1, width / 10);
        const int step = std::max(1, width / 6);
        const int left = rect.left + (width - 4 * step - barWidth) / 2;
        const auto oldPen = SelectObject(item.hDC, GetStockObject(NULL_PEN));
        const auto oldBrush = SelectObject(item.hDC, GetSysColorBrush(COLOR_HIGHLIGHT));
        for (int i = 0; i < 5; ++i) {
            const int length = std::clamp(int(std::lround(height * barHeight(i))),
                1, std::max(1, height));
            const int x = left + i * step, y = rect.top + (height - length) / 2;
            RoundRect(item.hDC, x, y, x + barWidth, y + length, barWidth, barWidth);
        }
        SelectObject(item.hDC, oldBrush);
        SelectObject(item.hDC, oldPen);
    }
};

INT_PTR CALLBACK bubbleProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(window, DWLP_USER, l);
        return TRUE;
    }
    if (message == WM_DRAWITEM && w == IDC_VOICE_METER) {
        const auto* meter = reinterpret_cast<const Meter*>(GetWindowLongPtrW(window, DWLP_USER));
        if (meter) meter->paint(*reinterpret_cast<const DRAWITEMSTRUCT*>(l));
        return TRUE;
    }
    return FALSE;
}

class Dialog;
Dialog* g_voice = nullptr;

class Dialog {
public:
    Dialog(HINSTANCE instance, bool selfTest, std::function<bool(HWND)> preview, bool backgroundTest)
        : instance_(instance), selfTest_(selfTest), preview_(std::move(preview)), backgroundTest_(backgroundTest) {}

    int run() {
        const auto value = DialogBoxParamW(instance_, MAKEINTRESOURCEW(IDD_VOICE), nullptr, procedure,
            reinterpret_cast<LPARAM>(this));
        return value == -1 || (selfTest_ && value != 1) ? 1 : 0;
    }

private:
    static INT_PTR CALLBACK procedure(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
        if (message == WM_INITDIALOG) {
            auto* self = reinterpret_cast<Dialog*>(l);
            self->window_ = hwnd;
            SetWindowLongPtrW(hwnd, DWLP_USER, l);
            return self->initialize();
        }
        auto* self = reinterpret_cast<Dialog*>(GetWindowLongPtrW(hwnd, DWLP_USER));
        return self ? self->message(message, w, l) : FALSE;
    }

    INT_PTR initialize() {
        SendDlgItemMessageW(window_, IDC_VOICE_URL, EM_SETLIMITTEXT, 1024, 0);
        SendDlgItemMessageW(window_, IDC_VOICE_MODEL, EM_SETLIMITTEXT, 160, 0);
        SendDlgItemMessageW(window_, IDC_VOICE_KEY, EM_SETLIMITTEXT, 1024, 0);
        SendDlgItemMessageW(window_, IDC_VOICE_SILENCE, EM_SETLIMITTEXT, 2, 0);
        SetDlgItemInt(window_, IDC_VOICE_SILENCE, kDefaultSilenceSeconds, FALSE);
        BOOL animate = TRUE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0)) meter_.animate = animate != FALSE;
        bubble_ = CreateDialogParamW(instance_, MAKEINTRESOURCEW(IDD_VOICE_STATUS), nullptr, bubbleProc,
            reinterpret_cast<LPARAM>(&meter_));
        if (selfTest_) {
            SetDlgItemTextW(window_, IDC_VOICE_MODEL, profile_.service.model.c_str());
            showShortcut();
            updateControls();
            bool present = bubble_ && GetDlgItem(bubble_, IDC_VOICE_BUBBLE) && GetDlgItem(bubble_, IDC_VOICE_METER);
            for (int id : {IDC_VOICE_URL, IDC_VOICE_MODEL, IDC_VOICE_KEY, IDC_VOICE_APIKEY, IDC_VOICE_HOLD,
                           IDC_VOICE_SHORTCUT, IDC_VOICE_RECORD_SHORTCUT, IDC_VOICE_STATE, IDC_VOICE_RESULT,
                           IDC_VOICE_COPY, IDC_VOICE_STOP, IDC_VOICE_CANCEL, IDC_VOICE_CLEAR_KEY, IDC_VOICE_SILENCE, IDOK})
                present = present && GetDlgItem(window_, id);
            present = present && readField(window_, IDC_VOICE_SHORTCUT) == shortcutLabel(VoiceShortcut{});
            present = present && readField(window_, IDC_VOICE_SILENCE) == L"3";
            Meter motion;
            motion.set(MeterMode::Transcribing, 1000);
            const double first = motion.barHeight(0);
            present = present && motion.update(0, 1240) && motion.barHeight(0) != first;
            motion.animate = false;
            present = present && !motion.update(0, 1480);
            if (present && preview_) {
                const int outside = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 32;
                const auto inspect = [&](HWND window) {
                    SetWindowPos(window, nullptr, outside, 0, 0, 0,
                        SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE | SWP_SHOWWINDOW);
                    UpdateWindow(window);
                    const bool ok = preview_(window);
                    ShowWindow(window, SW_HIDE);
                    return ok;
                };
                present = inspect(window_);
                meter_.set(MeterMode::Transcribing, 1000);
                meter_.update(0, 1240);
                SetDlgItemTextW(bubble_, IDC_VOICE_BUBBLE, L"静音结束 · 正在转写…");
                present = present && inspect(bubble_);
            }
            if (present && backgroundTest_) present = testBackground();
            EndDialog(window_, present ? 1 : 0);
            return TRUE;
        }
        g_voice = this;
        SetPropW(window_, kDialogProperty, reinterpret_cast<HANDLE>(1));
        taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
        const auto loaded = loadProfile(profile_);
        profileReady_ = loaded == ProfileStatus::Ready;
        draftShortcut_ = profile_.shortcut;
        SetDlgItemTextW(window_, IDC_VOICE_URL, profile_.service.url.c_str());
        SetDlgItemTextW(window_, IDC_VOICE_MODEL, profile_.service.model.c_str());
        CheckDlgButton(window_, IDC_VOICE_APIKEY,
            profile_.service.authentication == Authentication::ApiKey ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window_, IDC_VOICE_HOLD, profile_.holdToTalk ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemInt(window_, IDC_VOICE_SILENCE, profile_.silenceSeconds, FALSE);
        showShortcut();
        if (loaded == ProfileStatus::Unavailable) status(L"无法读取语音凭据，请重新保存配置。", false);
        if (!SetTimer(window_, kTick, 45, nullptr)) {
            timerReady_ = false;
            status(L"无法启动语音状态监控，请关闭窗口后重试。", false);
        } else if (profileReady_) registerShortcut();
        updateControls();
        return TRUE;
    }

    void showShortcut() {
        SetDlgItemTextW(window_, IDC_VOICE_SHORTCUT, shortcutLabel(draftShortcut_).c_str());
        SetDlgItemTextW(window_, IDC_VOICE_RECORD_SHORTCUT, capturingShortcut_ ? L"取消录制" : L"录制…");
    }

    void unregisterShortcut() {
        ++shortcutGeneration_;
        shortcutHook_.stop();
        if (registeredHotKey_) UnregisterHotKey(window_, kSpeak);
        registeredHotKey_ = registered_ = false;
    }

    bool registerShortcut(bool showStatus = true) {
        unregisterShortcut();
        if (!profileReady_ || !timerReady_) return false;
        const auto shortcut = profile_.shortcut;
        if (const auto flags = registerModifiers(shortcut)) {
            registeredHotKey_ = RegisterHotKey(window_, kSpeak, *flags | MOD_NOREPEAT, shortcut.key) != FALSE;
            registered_ = registeredHotKey_;
        } else {
            registered_ = shortcutHook_.start(window_, kShortcutEvent, shortcutGeneration_, shortcut,
                                               profile_.holdToTalk, false);
        }
        SetDlgItemTextW(window_, IDCANCEL, registered_ ? L"收起设置" : L"关闭");
        if (showStatus) {
            if (!registered_) status(L"快捷键被占用或不可用；请录制另一组合后保存。", false);
            else status(L"已启用：" + shortcutLabel(shortcut) +
                (profile_.holdToTalk ? L"。按住说话，松开转写。" :
                    modifierOnly(shortcut) ? L"。单独按下并松开后开始；再按一次结束。" :
                    L"。按一次开始，再按一次转写。"), false);
        }
        return registered_;
    }

    void recordShortcut() {
        if (job_ || !timerReady_) return;
        if (capturingShortcut_) {
            finishShortcutCapture({});
            return;
        }
        unregisterShortcut();
        capturingShortcut_ = shortcutHook_.start(window_, kShortcutEvent, shortcutGeneration_, {}, false, true);
        if (!capturingShortcut_) {
            registerShortcut(false);
            status(L"无法录制快捷键；旧设置未更改。", false);
            return;
        }
        showShortcut();
        updateControls();
        status(L"请按下快捷键。可单按右 Ctrl 等修饰键，或按组合键；Esc 取消。", false);
    }

    void finishShortcutCapture(std::optional<VoiceShortcut> shortcut) {
        if (!capturingShortcut_) return;
        capturingShortcut_ = false;
        if (shortcut) draftShortcut_ = *shortcut;
        const bool restored = registerShortcut(false);
        showShortcut();
        updateControls();
        if (shortcut) status(L"已录制 " + shortcutLabel(*shortcut) + L"，请点击「保存并启用」。", false);
        else status(profileReady_ && !restored ? L"已取消录制；原快捷键当前不可用。" : L"已取消录制；原设置未更改。", false);
    }

    void save() {
        if (job_ || capturingShortcut_ || !timerReady_) return;
        Profile candidate;
        candidate.service.url = readField(window_, IDC_VOICE_URL);
        candidate.service.model = readField(window_, IDC_VOICE_MODEL);
        trim(candidate.service.url);
        trim(candidate.service.model);
        candidate.service.authentication = checked(IDC_VOICE_APIKEY) ? Authentication::ApiKey : Authentication::Bearer;
        candidate.holdToTalk = checked(IDC_VOICE_HOLD);
        BOOL parsed = FALSE;
        candidate.silenceSeconds = GetDlgItemInt(window_, IDC_VOICE_SILENCE, &parsed, FALSE);
        if (!parsed || !validSilenceSeconds(candidate.silenceSeconds)) {
            status(L"静音自动结束时间请输入 1–30 秒。", false);
            SetFocus(GetDlgItem(window_, IDC_VOICE_SILENCE));
            return;
        }
        candidate.shortcut = draftShortcut_;
        candidate.key = readField(window_, IDC_VOICE_KEY);
        if (checked(IDC_VOICE_CLEAR_KEY)) eraseSecret(candidate.key);
        else if (candidate.key.empty() && candidate.service.url == profile_.service.url &&
                 candidate.service.authentication == profile_.service.authentication) candidate.key = profile_.key;
        else if (candidate.key.empty() && !profile_.key.empty()) {
            status(L"接口或鉴权方式已变更。请重新输入密钥，或勾选清除已保存密钥。", false);
            return;
        }
        if (!validProfile(candidate)) {
            eraseSecret(candidate.key);
            status(L"请填写有效的 HTTPS 接口和模型。本机 HTTP 接口不能携带密钥。", false);
            return;
        }
        if (!saveProfile(candidate)) {
            eraseSecret(candidate.key);
            status(L"无法写入 Windows 凭据管理器；旧语音设置未更改。", false);
            return;
        }
        eraseSecret(profile_.key);
        profile_ = std::move(candidate);
        profileReady_ = true;
        SetDlgItemTextW(window_, IDC_VOICE_KEY, L"");
        CheckDlgButton(window_, IDC_VOICE_CLEAR_KEY, BST_UNCHECKED);
        registerShortcut();
    }

    bool checked(int id) const { return IsDlgButtonChecked(window_, id) == BST_CHECKED; }

    void updateControls() {
        for (int id : {IDC_VOICE_URL, IDC_VOICE_MODEL, IDC_VOICE_KEY, IDC_VOICE_APIKEY, IDC_VOICE_CLEAR_KEY,
                       IDC_VOICE_HOLD, IDC_VOICE_SILENCE})
            EnableWindow(GetDlgItem(window_, id), !job_ && !capturingShortcut_);
        EnableWindow(GetDlgItem(window_, IDC_VOICE_RECORD_SHORTCUT), !job_ && !closing_ && timerReady_);
        EnableWindow(GetDlgItem(window_, IDOK), !job_ && !capturingShortcut_ && !closing_ && timerReady_);
        EnableWindow(GetDlgItem(window_, IDC_VOICE_CANCEL), job_ && !closing_);
        EnableWindow(GetDlgItem(window_, IDC_VOICE_STOP), job_ && !closing_ &&
            (seenPhase_ == Phase::Preparing || seenPhase_ == Phase::Recording));
        EnableWindow(GetDlgItem(window_, IDC_VOICE_COPY), !job_ && !lastText_.empty());
    }

    void status(const std::wstring& value, bool notify, bool persistent = false, MeterMode mode = MeterMode::Hidden) {
        SetDlgItemTextW(window_, IDC_VOICE_STATE, value.c_str());
        if (!notify || !bubble_) return;
        meter_.set(mode, GetTickCount64());
        InvalidateRect(GetDlgItem(bubble_, IDC_VOICE_METER), nullptr, FALSE);
        SetDlgItemTextW(bubble_, IDC_VOICE_BUBBLE, value.c_str());
        POINT cursor{};
        GetCursorPos(&cursor);
        MONITORINFO monitor{sizeof(monitor)};
        RECT bounds{};
        GetWindowRect(bubble_, &bounds);
        const auto display = MonitorFromWindow(target_ ? target_->foreground : GetForegroundWindow(), MONITOR_DEFAULTTONULL);
        if (GetMonitorInfoW(display ? display : MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor))
            SetWindowPos(bubble_, HWND_TOPMOST, monitor.rcWork.right - (bounds.right - bounds.left) - 16,
                monitor.rcWork.bottom - (bounds.bottom - bounds.top) - 20, 0, 0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
        hideBubbleAfter_ = persistent ? 0 : GetTickCount64() + 4000;
    }

    static void CALLBACK observed(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG object, LONG child, DWORD, DWORD) {
        auto* self = g_voice;
        if (!self || !self->target_) return;
        const auto& target = *self->target_;
        if (event == EVENT_SYSTEM_FOREGROUND) {
            if (hwnd != target.foreground) self->targetLost_ = true;
        } else if (target.accessible) {
            // Web views share one HWND between many elements. Object events
            // are a signal to recheck the actual editor, not its window alone.
            if (event == EVENT_OBJECT_FOCUS || event == EVENT_OBJECT_VALUECHANGE ||
                event == EVENT_OBJECT_TEXTSELECTIONCHANGED || (event == EVENT_OBJECT_DESTROY && hwnd == target.edit))
                self->targetCheckPending_ = true;
        } else if ((event == EVENT_OBJECT_FOCUS && hwnd != target.edit) ||
            (hwnd == target.edit && (event == EVENT_OBJECT_VALUECHANGE || event == EVENT_OBJECT_TEXTSELECTIONCHANGED ||
                (event == EVENT_OBJECT_DESTROY && object == OBJID_WINDOW && child == 0)))) {
            self->targetLost_ = true;
        }
    }

    void stopWatch() {
        if (foregroundHook_) UnhookWinEvent(foregroundHook_);
        if (fieldHook_) UnhookWinEvent(fieldHook_);
        foregroundHook_ = fieldHook_ = nullptr;
    }

    void speak() {
        if (selfTest_ || closing_ || capturingShortcut_ || !timerReady_) return;
        if (job_) {
            if (!profile_.holdToTalk && (seenPhase_ == Phase::Recording || seenPhase_ == Phase::Preparing)) stop();
            return;
        }
        if (profile_.holdToTalk && !shortcutHeld(profile_.shortcut)) return;
        const auto target = captureTarget(true);
        if (profile_.holdToTalk && !shortcutHeld(profile_.shortcut)) return;
        if (!target.canRecord) {
            status(L"请先点击可访问的文字输入框；密码框不录音。", true);
            return;
        }
        target_ = target.edit;
        targetLost_ = false;
        targetCheckPending_ = false;
        if (target_) {
            foregroundHook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                observed, 0, 0, WINEVENT_OUTOFCONTEXT);
            fieldHook_ = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_TEXTSELECTIONCHANGED,
                nullptr, observed, target_->editProcess, 0, WINEVENT_OUTOFCONTEXT);
            if (!foregroundHook_ || !fieldHook_) targetLost_ = true;
        }
        job_ = std::make_unique<Job>();
        if (!job_->start(profile_)) {
            stopWatch();
            target_.reset();
            job_.reset();
            status(L"无法启动语音录音，请重试。", true);
            return;
        }
        seenPhase_ = Phase::Preparing;
        escapeRegistered_ = RegisterHotKey(window_, kCancel, MOD_NOREPEAT, VK_ESCAPE) != FALSE;
        status(L"正在准备麦克风…", true, true);
        updateControls();
    }

    void stop() {
        if (!job_ || WaitForSingleObject(job_->stop.get(), 0) == WAIT_OBJECT_0) return;
        SetEvent(job_->stop.get());
        EnableWindow(GetDlgItem(window_, IDC_VOICE_STOP), FALSE);
    }

    void cancel() {
        if (!job_) return;
        SetEvent(job_->cancel.get());
        status(L"正在取消…", true, true);
        EnableWindow(GetDlgItem(window_, IDC_VOICE_STOP), FALSE);
        EnableWindow(GetDlgItem(window_, IDC_VOICE_CANCEL), FALSE);
    }

    void finalize() {
        stopWatch();
        if (escapeRegistered_) UnregisterHotKey(window_, kCancel);
        escapeRegistered_ = false;
        if (job_->worker.joinable()) job_->worker.join();
        if (closing_) {
            EndDialog(window_, 0);
            return;
        }
        if (WaitForSingleObject(job_->cancel.get(), 0) == WAIT_OBJECT_0 ||
            job_->captureError == CaptureError::Cancelled || job_->result.error == Error::Cancelled) {
            status(L"已取消；未写入文字或剪贴板。", true);
        } else if (job_->captureError != CaptureError::None || job_->result.error != Error::None) {
            status(failure(*job_), true);
        } else if (job_->result.text.empty() || job_->result.text.size() > kResultLimit) {
            status(L"转写结果为空或过长；未写入文字或剪贴板。", true);
        } else {
            lastText_ = std::move(job_->result.text);
            SetDlgItemTextW(window_, IDC_VOICE_RESULT, lastText_.c_str());
            const auto delivered = target_ && !targetLost_
                ? deliverToEdit(*target_, lastText_, window_) : Delivery::Unchanged;
            if (delivered == Delivery::Inserted) status(L"语音已输入。", true);
            else if (delivered == Delivery::InsertedCaretUnknown) status(L"语音已输入，未能确认光标位置。", true);
            else if (delivered == Delivery::Partial) status(L"上屏已停止，可能只输入了部分文字。完整结果已保留。", true);
            else if (delivered == Delivery::Unconfirmed) status(L"无法确认是否已输入。结果已保留，请先检查原输入框。", true);
            else if (delivered == Delivery::ClipboardOnly || copyVoiceText(window_, lastText_))
                status(targetLost_ ? L"原输入位置已变化。结果已复制，可手动粘贴。" :
                    L"当前输入框未自动写入。结果已复制，可按 Ctrl + V 粘贴。", true);
            else status(L"剪贴板暂不可用。结果已保留，可点击「复制结果」。", true);
        }
        target_.reset();
        job_.reset();
        updateControls();
    }

    void tick() {
        if (hideBubbleAfter_ && GetTickCount64() >= hideBubbleAfter_) {
            if (bubble_) ShowWindow(bubble_, SW_HIDE);
            hideBubbleAfter_ = 0;
        }
        if (!job_) return;
        if (target_ && !targetLost_ && std::exchange(targetCheckPending_, false) && !accessibleTargetUnchanged(*target_))
            targetLost_ = true;
        const auto phase = job_->phase.load();
        if (phase == Phase::Done) {
            finalize();
            return;
        }
        if (WaitForSingleObject(job_->cancel.get(), 0) == WAIT_OBJECT_0) return;
        if (phase != seenPhase_) {
            seenPhase_ = phase;
            if (phase == Phase::Recording)
                status(L"正在聆听 · 静音 " + std::to_wstring(profile_.silenceSeconds) + L" 秒后自动结束",
                    true, true, MeterMode::Listening);
            else if (phase == Phase::Recognizing)
                status(job_->endedBySilence ? L"静音结束 · 正在转写…" : L"正在转写…",
                    true, true, MeterMode::Transcribing);
            updateControls();
        }
        if (bubble_ && IsWindowVisible(bubble_) &&
            meter_.update(job_->level.load(std::memory_order_relaxed), GetTickCount64()))
            InvalidateRect(GetDlgItem(bubble_, IDC_VOICE_METER), nullptr, FALSE);
        if (profile_.holdToTalk && (phase == Phase::Preparing || phase == Phase::Recording) &&
            !shortcutHeld(profile_.shortcut)) stop();
    }

    NOTIFYICONDATAW trayIcon() const {
        NOTIFYICONDATAW icon{sizeof(icon)};
        icon.hWnd = window_;
        icon.uID = 1;
        icon.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
        icon.uCallbackMessage = kTrayEvent;
        icon.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(1));
        if (!icon.hIcon) icon.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wcscpy_s(icon.szTip, L"星猫键道 · 语音输入");
        return icon;
    }

    void removeTray() {
        if (!trayAdded_) return;
        auto icon = trayIcon();
        Shell_NotifyIconW(NIM_DELETE, &icon);
        trayAdded_ = false;
    }

    void showSettings() {
        ShowWindow(window_, SW_RESTORE);
        removeTray();
        SetForegroundWindow(window_);
    }

    void hideSettings() {
        auto icon = trayIcon();
        if (!trayAdded_) trayAdded_ = Shell_NotifyIconW(NIM_ADD, &icon) != FALSE;
        // If Explorer is unavailable, leave a visible taskbar entry to reopen.
        ShowWindow(window_, trayAdded_ ? SW_HIDE : SW_MINIMIZE);
    }

    void trayMenu() {
        const auto menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, kOpenFromTray, L"打开语音设置");
        AppendMenuW(menu, MF_STRING, kExitFromTray, L"退出语音（停用快捷键）");
        POINT cursor{};
        GetCursorPos(&cursor);
        SetForegroundWindow(window_);
        const auto command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
            cursor.x, cursor.y, 0, window_, nullptr);
        DestroyMenu(menu);
        PostMessageW(window_, WM_NULL, 0, 0);
        if (command == kOpenFromTray) showSettings();
        else if (command == kExitFromTray) exitVoice();
    }

    bool testBackground() {
        profileReady_ = true;
        profile_.shortcut = {0, VK_RCONTROL};
        if (!registerShortcut(false)) return false;
        SetWindowPos(window_, nullptr, GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 32,
            0, 0, 0, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE | SWP_SHOWWINDOW);
        const auto generation = shortcutGeneration_;
        SendMessageW(window_, WM_CLOSE, 0, 0);
        const bool hidden = registered_ && shortcutGeneration_ == generation &&
            (trayAdded_ ? !IsWindowVisible(window_) : IsIconic(window_) != FALSE);
        SendMessageW(window_, kShowSettings, 0, 0);
        return hidden && registered_ && shortcutGeneration_ == generation && !trayAdded_ &&
            IsWindowVisible(window_) && !IsIconic(window_);
    }

    void dismissSettings() {
        if (capturingShortcut_) finishShortcutCapture({});
        if (!registered_) return exitVoice();
        if (job_) cancel();
        hideSettings();
    }

    void exitVoice() {
        unregisterShortcut();
        if (!job_) EndDialog(window_, 0);
        else {
            closing_ = true;
            cancel();
        }
    }

    void shortcutEvent(WPARAM generation) {
        while (generation == shortcutGeneration_) {
            const auto decision = shortcutHook_.next();
            if (!decision) return;
            switch (decision->action) {
            case ShortcutAction::Pressed: if (registered_) speak(); break;
            case ShortcutAction::Released: if (registered_ && profile_.holdToTalk) stop(); break;
            case ShortcutAction::Interrupted: if (registered_ && profile_.holdToTalk && job_) cancel(); break;
            case ShortcutAction::Captured:
                if (validShortcut(decision->captured)) finishShortcutCapture(decision->captured);
                break;
            case ShortcutAction::Rejected:
                if (capturingShortcut_) status(L"可单按左／右 Ctrl、Shift、Alt 或功能键；字母等需要搭配修饰键。", false);
                break;
            case ShortcutAction::CancelCapture: finishShortcutCapture({}); break;
            default: break;
            }
        }
    }

    INT_PTR message(UINT message, WPARAM w, LPARAM l) {
        if (taskbarCreated_ && message == taskbarCreated_ && trayAdded_) {
            trayAdded_ = false;
            hideSettings();
            return TRUE;
        }
        switch (message) {
        case kShortcutEvent:
            shortcutEvent(w);
            return TRUE;
        case kShowSettings:
            showSettings();
            return TRUE;
        case kTrayEvent:
            if (w == 1 && l == WM_LBUTTONUP) showSettings();
            else if (w == 1 && l == WM_RBUTTONUP) trayMenu();
            return TRUE;
        case WM_ACTIVATE:
            if (LOWORD(w) == WA_INACTIVE && capturingShortcut_) finishShortcutCapture({});
            return FALSE;
        case WM_HOTKEY:
            if (w == kCancel && escapeRegistered_ && HIWORD(l) == VK_ESCAPE) cancel();
            if (w == kSpeak && registeredHotKey_) {
                const auto flags = registerModifiers(profile_.shortcut);
                if (flags && HIWORD(l) == profile_.shortcut.key &&
                    (static_cast<UINT>(LOWORD(l)) & ~static_cast<UINT>(MOD_NOREPEAT)) == *flags) speak();
            }
            return TRUE;
        case WM_TIMER:
            if (w == kTick) tick();
            return TRUE;
        case WM_COMMAND:
            switch (LOWORD(w)) {
            case IDOK: save(); return TRUE;
            case IDC_VOICE_RECORD_SHORTCUT: recordShortcut(); return TRUE;
            case IDCANCEL:
                if (!l && capturingShortcut_) finishShortcutCapture({});
                else if (job_ && !l && !closing_) cancel(); else dismissSettings();
                return TRUE;
            case IDC_VOICE_STOP: stop(); return TRUE;
            case IDC_VOICE_CANCEL: cancel(); return TRUE;
            case IDC_VOICE_COPY:
                if (!job_) status(copyVoiceText(window_, lastText_) ? L"结果已复制。" : L"剪贴板暂不可用，请重试。", false);
                return TRUE;
            }
            break;
        case WM_CLOSE: dismissSettings(); return TRUE;
        case WM_ENDSESSION:
            if (w) exitVoice();
            return TRUE;
        case WM_DESTROY:
            removeTray();
            KillTimer(window_, kTick);
            stopWatch();
            unregisterShortcut();
            if (escapeRegistered_) UnregisterHotKey(window_, kCancel);
            RemovePropW(window_, kDialogProperty);
            if (bubble_) DestroyWindow(bubble_);
            if (g_voice == this) g_voice = nullptr;
            job_.reset();
            eraseSecret(profile_.key);
            return TRUE;
        }
        return FALSE;
    }

    HINSTANCE instance_;
    HWND window_ = nullptr;
    HWND bubble_ = nullptr;
    Meter meter_;
    bool selfTest_;
    std::function<bool(HWND)> preview_;
    bool backgroundTest_;
    bool trayAdded_ = false;
    UINT taskbarCreated_ = 0;
    bool timerReady_ = true;
    bool registered_ = false;
    bool registeredHotKey_ = false;
    bool profileReady_ = false;
    bool capturingShortcut_ = false;
    bool escapeRegistered_ = false;
    bool closing_ = false;
    bool targetLost_ = false;
    bool targetCheckPending_ = false;
    ULONGLONG hideBubbleAfter_ = 0;
    HWINEVENTHOOK foregroundHook_ = nullptr;
    HWINEVENTHOOK fieldHook_ = nullptr;
    Phase seenPhase_ = Phase::Preparing;
    Profile profile_;
    VoiceShortcut draftShortcut_;
    VoiceShortcutHook shortcutHook_;
    unsigned shortcutGeneration_ = 0;
    std::unique_ptr<Job> job_;
    std::optional<EditSnapshot> target_;
    std::wstring lastText_;
};

BOOL CALLBACK raiseDialog(HWND window, LPARAM) {
    if (!GetPropW(window, kDialogProperty)) return TRUE;
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);
    if (process) AllowSetForegroundWindow(process);
    PostMessageW(window, kShowSettings, 0, 0);
    return FALSE;
}
} // namespace

int runVoiceDialog(HINSTANCE instance, bool selfTest, std::function<bool(HWND)> preview, bool backgroundTest) {
    Handle singleton;
    if (!selfTest) {
        singleton.reset(CreateMutexW(nullptr, TRUE, L"Local\\XMJD.Voice.SingleInstance"));
        if (!singleton) return 1;
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            EnumWindows(raiseDialog, 0);
            return 0;
        }
    }
    return Dialog(instance, selfTest, std::move(preview), backgroundTest).run();
}
