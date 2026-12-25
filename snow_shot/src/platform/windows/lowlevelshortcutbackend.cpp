// SPDX-License-Identifier: GPL-3.0-or-later
#include "globalshortcutbackend_p.h"
#include "shortcutvirtualkey.h"

#include <QCoreApplication>
#include <QHash>
#include <QMetaObject>
#include <QSet>

#include <memory>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace snow_shot::presentation {
namespace {

using platform::windows::NativeShortcut;
using platform::windows::parseNativeShortcut;

constexpr UINT kModifierMask = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN;

// Fallback backend for combinations another component already owns: the hook
// sees the key before the shell does, so the combination can be claimed
// without a global registration.
class WindowsLowLevelShortcutBackend final : public GlobalShortcutBackend {
  public:
    WindowsLowLevelShortcutBackend() {
        s_active = this;
        m_alive = std::make_shared<bool>(true);
    }
    ~WindowsLowLevelShortcutBackend() override {
        *m_alive = false;
        if (m_hook != nullptr) {
            UnhookWindowsHookEx(m_hook);
            m_hook = nullptr;
        }
        s_active = nullptr;
    }
    void setActivationHandler(ActivationHandler handler) override {
        m_handler = std::move(handler);
    }
    [[nodiscard]] GlobalShortcutValidationResult
    validateShortcut(const shortcuts::ShortcutBinding& binding) const override {
        NativeShortcut native;
        const bool supported = parseNativeShortcut(binding, &native);
        GlobalShortcutValidationResult result;
        result.binding = binding;
        result.shortcut = binding.portableText;
        result.supported = supported;
        result.failureReason = supported ? GlobalShortcutFailureReason::None
                                         : GlobalShortcutFailureReason::InvalidShortcut;
        return result;
    }
    [[nodiscard]] GlobalShortcutBackendResult
    registerShortcut(int registrationId, const shortcuts::ShortcutBinding& binding) override {
        NativeShortcut native;
        if (!parseNativeShortcut(binding, &native) || (native.modifiers & kModifierMask) == 0) {
            return {false, GlobalShortcutFailureReason::InvalidShortcut, 0};
        }
        ensureHook();
        if (m_hook == nullptr) {
            return {false, GlobalShortcutFailureReason::SystemError,
                    static_cast<qint64>(GetLastError())};
        }
        m_shortcuts.insert(registrationId, native);
        return {true, GlobalShortcutFailureReason::None, 0};
    }
    void unregisterShortcut(int registrationId) override { m_shortcuts.remove(registrationId); }
    [[nodiscard]] std::optional<GlobalShortcutInputState> inputState(int id) const override {
        if (id != 0 && !m_shortcuts.contains(id))
            return std::nullopt;
        const auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
        const NativeShortcut native = m_shortcuts.value(id);
        GlobalShortcutInputState state;
        state.escapeDown = down(VK_ESCAPE);
        state.escapeIsShortcutKey = native.virtualKey == VK_ESCAPE;
        state.anyShortcutKeyDown =
            id != 0 && (down(static_cast<int>(native.virtualKey)) ||
                        ((native.modifiers & MOD_CONTROL) != 0 && down(VK_CONTROL)) ||
                        ((native.modifiers & MOD_SHIFT) != 0 && down(VK_SHIFT)) ||
                        ((native.modifiers & MOD_ALT) != 0 && down(VK_MENU)) ||
                        ((native.modifiers & MOD_WIN) != 0 && (down(VK_LWIN) || down(VK_RWIN))));
        return state;
    }

  private:
    void ensureHook() {
        if (m_hook != nullptr || QCoreApplication::instance() == nullptr)
            return;
        m_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &WindowsLowLevelShortcutBackend::hookProcedure,
                                   GetModuleHandleW(nullptr), 0);
    }
    [[nodiscard]] int match(UINT virtualKey) const {
        UINT modifiers = 0;
        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0)
            modifiers |= MOD_CONTROL;
        if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)
            modifiers |= MOD_SHIFT;
        if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0)
            modifiers |= MOD_ALT;
        if ((GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
            (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0)
            modifiers |= MOD_WIN;
        for (auto it = m_shortcuts.cbegin(); it != m_shortcuts.cend(); ++it) {
            if (it.value().virtualKey == virtualKey &&
                (it.value().modifiers & kModifierMask) == modifiers)
                return it.key();
        }
        return 0;
    }
    void dispatch(int registrationId) {
        const std::weak_ptr<bool> alive = m_alive;
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [this, alive, registrationId] {
                if (alive.lock() && m_handler)
                    m_handler(registrationId);
            },
            Qt::QueuedConnection);
    }
    static LRESULT CALLBACK hookProcedure(int code, WPARAM wParam, LPARAM lParam) {
        if (code == HC_ACTION && s_active != nullptr && s_active->m_hook != nullptr) {
            const bool keyDown = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
            if (keyDown) {
                const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
                if (info != nullptr && (info->flags & LLKHF_INJECTED) == 0) {
                    const int registrationId = s_active->match(info->vkCode);
                    if (registrationId != 0) {
                        s_active->dispatch(registrationId);
                        return 1;
                    }
                }
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    inline static WindowsLowLevelShortcutBackend* s_active = nullptr;
    HHOOK m_hook = nullptr;
    QHash<int, NativeShortcut> m_shortcuts;
    ActivationHandler m_handler;
    std::shared_ptr<bool> m_alive;
};

} // namespace

std::unique_ptr<GlobalShortcutBackend> createWindowsLowLevelShortcutBackend() {
    return std::make_unique<WindowsLowLevelShortcutBackend>();
}

namespace {

// Keeps the platform registrations untouched and only diverts the combinations
// another component already owns.
class WindowsCompositeShortcutBackend final : public GlobalShortcutBackend {
  public:
    WindowsCompositeShortcutBackend()
        : m_native(createWindowsGlobalShortcutBackend(WindowsHotKeyInputApi{})),
          m_hook(createWindowsLowLevelShortcutBackend()) {}
    void setActivationHandler(ActivationHandler handler) override {
        m_native->setActivationHandler(handler);
        m_hook->setActivationHandler(std::move(handler));
    }
    [[nodiscard]] GlobalShortcutValidationResult
    validateShortcut(const shortcuts::ShortcutBinding& binding) const override {
        return m_native->validateShortcut(binding);
    }
    [[nodiscard]] GlobalShortcutBackendResult
    registerShortcut(int registrationId, const shortcuts::ShortcutBinding& binding) override {
        const auto native = m_native->registerShortcut(registrationId, binding);
        if (native.registered || native.failureReason != GlobalShortcutFailureReason::AlreadyInUse)
            return native;
        const auto hooked = m_hook->registerShortcut(registrationId, binding);
        if (hooked.registered) {
            m_hookedIds.insert(registrationId);
        }
        return hooked;
    }
    void unregisterShortcut(int registrationId) override {
        if (m_hookedIds.remove(registrationId)) {
            m_hook->unregisterShortcut(registrationId);
            return;
        }
        m_native->unregisterShortcut(registrationId);
    }
    [[nodiscard]] std::optional<GlobalShortcutInputState> inputState(int id) const override {
        return m_hookedIds.contains(id) ? m_hook->inputState(id) : m_native->inputState(id);
    }

  private:
    std::unique_ptr<GlobalShortcutBackend> m_native;
    std::unique_ptr<GlobalShortcutBackend> m_hook;
    QSet<int> m_hookedIds;
};

} // namespace

std::unique_ptr<GlobalShortcutBackend> createWindowsCompositeShortcutBackend() {
    return std::make_unique<WindowsCompositeShortcutBackend>();
}

} // namespace snow_shot::presentation
