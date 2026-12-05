#include "VoiceShortcutHook.h"

#include <array>
#include <atomic>
#include <future>
#include <thread>
#include <utility>

namespace xmjd::voice {
struct VoiceShortcutHook::Thread {
    Thread(HWND receiver, UINT message, unsigned generation, VoiceShortcut shortcut, bool hold, bool recording)
        : receiver(receiver), message(message), generation(generation), recording(recording),
          trackMouse(!recording && modifierOnly(shortcut)), timedHold(trackMouse && hold),
          keys(shortcut, hold, recording) {}

    ~Thread() {
        if (worker.joinable()) {
            if (id) PostThreadMessageW(id, WM_QUIT, 0, 0);
            worker.join();
        }
    }

    bool launch() {
        try {
            std::promise<bool> installed;
            auto ready = installed.get_future();
            worker = std::thread([this, promise = std::move(installed)]() mutable { run(promise); });
            return ready.get();
        } catch (...) {
            return false;
        }
    }

    void run(std::promise<bool>& installed) {
        MSG msg{};
        PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        id = GetCurrentThreadId();
        current = this;
        for (unsigned key = VK_BACK; key < 255; ++key) {
            if (key != VK_SHIFT && key != VK_CONTROL && key != VK_MENU &&
                (GetAsyncKeyState(static_cast<int>(key)) & 0x8000)) keys.seed(key);
        }
        const auto module = GetModuleHandleW(nullptr);
        const auto keyboard = SetWindowsHookExW(WH_KEYBOARD_LL, keyEvent, module, 0);
        const auto mouse = keyboard && trackMouse ? SetWindowsHookExW(WH_MOUSE_LL, mouseEvent, module, 0) : nullptr;
        const auto timer = keyboard && timedHold ? SetTimer(nullptr, 0, 25, nullptr) : 0;
        const bool success = keyboard && (!trackMouse || mouse) && (!timedHold || timer);
        installed.set_value(success);
        if (success) {
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                if (msg.message == WM_TIMER && msg.wParam == timer) emit(keys.tick(GetTickCount64()));
                else DispatchMessageW(&msg);
            }
        }
        if (timer) KillTimer(nullptr, timer);
        if (mouse) UnhookWindowsHookEx(mouse);
        if (keyboard) UnhookWindowsHookEx(keyboard);
        current = nullptr;
    }

    void emit(const ShortcutDecision& decision) {
        if (decision.action == ShortcutAction::None) return;
        const auto at = written.load(std::memory_order_relaxed);
        if (at - read.load(std::memory_order_acquire) >= decisions.size()) {
            overflow.store(true, std::memory_order_release);
        } else {
            decisions[at % decisions.size()] = decision;
            written.store(at + 1, std::memory_order_release);
        }
        // Window messages only wake the UI. The trusted data stays in-process;
        // another window cannot post a fake shortcut payload to start audio.
        PostMessageW(receiver, message, generation, 0);
    }

    std::optional<ShortcutDecision> next() {
        const auto at = read.load(std::memory_order_relaxed);
        const auto end = written.load(std::memory_order_acquire);
        if (overflow.exchange(false, std::memory_order_acq_rel)) {
            read.store(end, std::memory_order_release);
            return ShortcutDecision{recording ? ShortcutAction::CancelCapture : ShortcutAction::Interrupted, false, {}};
        }
        if (at == end) return {};
        const auto decision = decisions[at % decisions.size()];
        read.store(at + 1, std::memory_order_release);
        return decision;
    }

    static LRESULT CALLBACK keyEvent(int code, WPARAM w, LPARAM l) {
        auto* self = current;
        if (code == HC_ACTION && self && (!self->recording || GetForegroundWindow() == self->receiver)) {
            const auto& event = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(l);
            if (!(event.flags & (LLKHF_INJECTED | LLKHF_LOWER_IL_INJECTED))) {
                const auto which = sideKey(event.vkCode, event.scanCode, (event.flags & LLKHF_EXTENDED) != 0);
                const auto decision = self->keys.key(which, (event.flags & LLKHF_UP) == 0, GetTickCount64());
                self->emit(decision);
                if (decision.suppress) return 1;
            } else if (!(event.flags & LLKHF_UP)) self->emit(self->keys.interrupt());
        }
        return CallNextHookEx(nullptr, code, w, l);
    }

    static LRESULT CALLBACK mouseEvent(int code, WPARAM w, LPARAM l) {
        if (code == HC_ACTION && current &&
            (w == WM_LBUTTONDOWN || w == WM_RBUTTONDOWN || w == WM_MBUTTONDOWN ||
             w == WM_XBUTTONDOWN || w == WM_MOUSEWHEEL || w == WM_MOUSEHWHEEL)) {
            current->emit(current->keys.interrupt());
        }
        return CallNextHookEx(nullptr, code, w, l);
    }

    static thread_local Thread* current;
    HWND receiver;
    UINT message;
    unsigned generation;
    bool recording, trackMouse, timedHold;
    ShortcutKeys keys;
    std::array<ShortcutDecision, 16> decisions{};
    std::atomic<unsigned> read{0}, written{0};
    std::atomic<bool> overflow{false};
    DWORD id = 0;
    std::thread worker;
};
thread_local VoiceShortcutHook::Thread* VoiceShortcutHook::Thread::current = nullptr;

VoiceShortcutHook::VoiceShortcutHook() = default;
VoiceShortcutHook::~VoiceShortcutHook() = default;

bool VoiceShortcutHook::start(HWND receiver, UINT message, unsigned generation, VoiceShortcut shortcut, bool hold, bool recording) {
    stop();
    auto thread = std::make_unique<Thread>(receiver, message, generation, shortcut, hold, recording);
    if (!thread->launch()) return false;
    thread_ = std::move(thread);
    return true;
}

void VoiceShortcutHook::stop() { thread_.reset(); }

std::optional<ShortcutDecision> VoiceShortcutHook::next() {
    return thread_ ? thread_->next() : std::nullopt;
}
} // namespace xmjd::voice
