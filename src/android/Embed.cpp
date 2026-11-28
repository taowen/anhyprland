#ifdef __ANDROID__
#include "Embed.h"
#include "../../android/omarchy-titlebars/AndroidCompositor.hpp"
#include "../Compositor.hpp"
#include "../animation/AnimationManager.hpp"
#include "../config/shared/animation/AnimationTree.hpp"
#include "../managers/SeatManager.hpp"
#include "../pointer/PointerManager.hpp"
#include "../layout/algorithm/tiled/yibu/YibuAlgorithm.hpp"
#include "../config/supplementary/executor/Executor.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowMetadata.hpp"
#include "../layout/space/Space.hpp"
#include "../layout/LayoutManager.hpp"
#include "../managers/fullscreen/FullscreenController.hpp"
#include "../managers/input/InputManager.hpp"
#include "../render/OpenGL.hpp"
#include "../render/Renderer.hpp"
#include "../render/decorations/DecorationPositioner.hpp"
#include <aquamarine/backend/Android.hpp>
#include <android/native_window.h>
#include <android/log.h>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <sys/eventfd.h>
#include <unistd.h>
#include <cerrno>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>

struct SEmbedState {
    std::mutex                        mutex;
    std::deque<std::function<void()>> commands;
    int                               eventFd              = -1;
    bool                              used                 = false;
    std::atomic_uint32_t              cursorShape          = 1;
    std::atomic_uint64_t              cursorPosition       = UINT64_MAX;
    std::atomic_bool                  fullscreen           = false;
    std::atomic_int                   pointerLocks         = 0;
    std::atomic_int                   controlsRightPadding = 0;
    void (*controlsVisibility)(int)                        = nullptr;
    float taskbarLeft = 0, taskbarTop = 0, taskbarRight = 0, taskbarBottom = 0;
    void (*inputFocus)(int) = nullptr;
    int (*activation)(int)  = nullptr;
    bool controlsVisible    = false;
};

static SEmbedState                     embed;
static std::atomic_bool                chinese = false;

extern "C" void anhyprland_configure_language(int enabled) {
    chinese.store(enabled != 0);
}

extern "C" int anhyprland_chinese(void) {
    return chinese.load();
}

static SP<Aquamarine::CAndroidBackend> backend() {
    if (!g_pCompositor || !g_pCompositor->m_aqBackend)
        return nullptr;
    for (const auto& impl : g_pCompositor->m_aqBackend->getImplementations()) {
        if (impl->type() == Aquamarine::AQ_BACKEND_ANDROID)
            return Hyprutils::Memory::dynamicPointerCast<Aquamarine::CAndroidBackend>(impl);
    }
    return nullptr;
}

static int enqueue(std::function<void()> command) {
    std::lock_guard lock(embed.mutex);
    if (embed.eventFd < 0)
        return -ENOTCONN;
    embed.commands.emplace_back(std::move(command));
    const uint64_t one = 1;
    ssize_t        result;
    do {
        result = write(embed.eventFd, &one, sizeof(one));
    } while (result < 0 && errno == EINTR);
    if (result < 0 && errno != EAGAIN) {
        embed.commands.pop_back();
        return -errno;
    }
    return 0;
}

static int dispatchCommands(int fd, uint32_t, void*) {
    uint64_t count;
    while (read(fd, &count, sizeof(count)) < 0 && errno == EINTR) {
        ;
    }
    std::deque<std::function<void()>> commands;
    {
        std::lock_guard lock(embed.mutex);
        commands.swap(embed.commands);
    }
    for (auto& command : commands) {
        if (g_pCompositor->m_isShuttingDown)
            break;
        command();
    }
    return 0;
}

extern "C" void anhyprland_configure_controls(int right_padding, void (*visibility)(int)) {
    {
        std::lock_guard lock(embed.mutex);
        embed.controlsVisibility = visibility;
    }
    if (embed.controlsRightPadding.exchange(std::max(0, right_padding)) == std::max(0, right_padding))
        return;
    enqueue([] {
        if (auto layout = Layout::Tiled::CYibuAlgorithm::active())
            layout->recalculate();
    });
}

extern "C" void anhyprland_report_taskbar(float x, float y, float width, float height) {
    std::lock_guard lock(embed.mutex);
    embed.taskbarLeft   = x;
    embed.taskbarTop    = y;
    embed.taskbarRight  = x + width;
    embed.taskbarBottom = y + height;
}

extern "C" int anhyprland_taskbar_contains(float x, float y) {
    std::lock_guard lock(embed.mutex);
    return x >= embed.taskbarLeft && x < embed.taskbarRight && y >= embed.taskbarTop && y < embed.taskbarBottom;
}

extern "C" void anhyprland_configure_input_focus(void (*callback)(int), int (*activation)(int)) {
    std::lock_guard lock(embed.mutex);
    embed.inputFocus = callback;
    embed.activation = activation;
}

extern "C" int anhyprland_permit_activation(int pid) {
    int (*callback)(int) = nullptr;
    {
        std::lock_guard lock(embed.mutex);
        callback = embed.activation;
    }
    return callback ? callback(pid) : 1;
}

extern "C" void anhyprland_report_input_focus(int pid) {
    void (*callback)(int) = nullptr;
    {
        std::lock_guard lock(embed.mutex);
        callback = embed.inputFocus;
    }
    if (callback)
        callback(pid);
}

extern "C" int anhyprland_controls_right_padding(void) {
    return embed.controlsRightPadding.load();
}

static void controlsVisibility(bool visible, bool notify = false) {
    if (embed.controlsVisible == visible && !notify)
        return;
    embed.controlsVisible = visible;
    void (*callback)(int) = nullptr;
    {
        std::lock_guard lock(embed.mutex);
        callback = embed.controlsVisibility;
    }
    if (callback)
        callback(visible);
}

extern "C" void anhyprland_report_fullscreen(int fullscreen) {
    const bool FULLSCREEN = fullscreen != 0;
    const bool CHANGED    = embed.fullscreen.exchange(FULLSCREEN) != FULLSCREEN;
    if (CHANGED)
        controlsVisibility(!FULLSCREEN, true);
}

extern "C" int anhyprland_fullscreen(void) {
    return embed.fullscreen.load();
}

static void restoreWindows() {
    if (auto layout = Layout::Tiled::CYibuAlgorithm::active())
        layout->action(1, 0, 0);
}

extern "C" int anhyprland_controls_visible(int visible) {
    return enqueue([visible] { controlsVisibility(visible != 0); });
}

extern "C" int anhyprland_restore_windows(void) {
    return enqueue(restoreWindows);
}

extern "C" int anhyprland_toggle_fullscreen(void) {
    return enqueue([] {
        if (embed.fullscreen.load())
            restoreWindows();
        else if (auto layout = Layout::Tiled::CYibuAlgorithm::active())
            layout->action(0, 0, 0);
    });
}

class CEnvironmentRestore {
  public:
    CEnvironmentRestore() {
        for (const auto name : {"HYPRLAND_NO_RT", "WAYLAND_DISPLAY", "DISPLAY", "HYPRLAND_INSTANCE_SIGNATURE", "XDG_CURRENT_DESKTOP"}) {
            const auto value = getenv(name);
            values.emplace_back(name, value ? std::optional<std::string>(value) : std::nullopt);
        }
    }
    ~CEnvironmentRestore() {
        for (const auto& [name, value] : values) {
            if (value)
                setenv(name.c_str(), value->c_str(), 1);
            else
                unsetenv(name.c_str());
        }
    }

  private:
    std::vector<std::pair<std::string, std::optional<std::string>>> values;
};

extern "C" int anhyprland_run(ANativeWindow* window, int width, int height, const char* config, void (*ready)(void*), void* userdata) {
    if (!window || width <= 0 || height <= 0 || !config || !*config)
        return -EINVAL;
    const auto runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || runtime[0] != '/')
        return -EINVAL;
    {
        std::lock_guard lock(embed.mutex);
        if (embed.used)
            return -EALREADY;
        embed.eventFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (embed.eventFd < 0)
            return -errno;
        embed.used = true;
    }
    ANativeWindow_acquire(window);
    CEnvironmentRestore environment;
    setenv("HYPRLAND_NO_RT", "1", 1);
    wl_event_source* commands = nullptr;
    int              result   = 0;
    try {
        g_pCompositor                       = makeUnique<CCompositor>();
        g_pCompositor->m_explicitConfigPath = config;
        g_pCompositor->m_androidWindow      = window;
        g_pCompositor->m_androidWidth       = width;
        g_pCompositor->m_androidHeight      = height;
        g_pCompositor->initServer("wayland-0", -1);
        commands = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, embed.eventFd, WL_EVENT_READABLE, dispatchCommands, nullptr);
        if (!commands)
            throw std::runtime_error("Cannot register Android command queue");
        if (ready)
            ready(userdata);
        g_pCompositor->startCompositor();
    } catch (const std::exception& error) {
        __android_log_print(ANDROID_LOG_ERROR, "anhyprland", "Compositor failed: %s", error.what());
        result = -EIO;
    }
    {
        std::lock_guard lock(embed.mutex);
        close(embed.eventFd);
        embed.eventFd = -1;
        embed.commands.clear();
    }
    if (commands)
        wl_event_source_remove(commands);
    if (g_pCompositor) {
        g_pCompositor->cleanup();
        g_pCompositor.reset();
    }
    ANativeWindow_release(window);
    return result;
}

extern "C" int anhyprland_window(ANativeWindow* window, int width, int height) {
    if (window && (width <= 0 || height <= 0))
        return -EINVAL;
    if (window)
        ANativeWindow_acquire(window);
    auto retained = std::shared_ptr<ANativeWindow>(window, [](ANativeWindow* value) {
        if (value)
            ANativeWindow_release(value);
    });
    return enqueue([retained, width, height] {
        if (auto output = backend(); output && !output->setWindow(retained.get(), width, height))
            __android_log_print(ANDROID_LOG_ERROR, "anhyprland", "Cannot attach replacement Surface");
    });
}

extern "C" int anhyprland_pointer(float x, float y, uint32_t button, int pressed) {
    return enqueue([=] {
        if (auto layout = Layout::Tiled::CYibuAlgorithm::active(); layout && layout->pointer(x, y, button, pressed))
            return;
        if (auto output = backend())
            output->pointer(x, y, button, pressed);
    });
}
extern "C" int anhyprland_refresh_rate(int millihertz) {
    if (millihertz < 1000 || millihertz > 1000000)
        return -EINVAL;
    return enqueue([=] {
        if (auto output = backend())
            output->setRefreshRate(millihertz);
    });
}
extern "C" int anhyprland_open_apps() {
    return enqueue([] {
        if (auto layout = Layout::Tiled::CYibuAlgorithm::active())
            layout->action(6, 0, 0);
        else
            Config::Supplementary::executor()->spawn("python3 /usr/lib/arlinux/guest/yibu-launcher.py");
    });
}
extern "C" int anhyprland_relative_pointer(float dx, float dy, int button, int pressed) {
    return enqueue([=] {
        auto output = backend();
        if (!output)
            return;
        if (dx != 0.f || dy != 0.f)
            output->relativePointer(dx, dy, 0, -1);
        // Relative input uses the same shell hit testing as absolute input,
        // at the compositor's current position rather than an Android copy.
        const auto POSITION = Pointer::mgr()->position();
        if (auto layout = Layout::Tiled::CYibuAlgorithm::active(); layout && layout->pointer(POSITION.x, POSITION.y, button > 0 ? sc<uint32_t>(button) : 0, pressed))
            return;
        if (button > 0 && pressed >= 0)
            output->relativePointer(0, 0, sc<uint32_t>(button), pressed);
    });
}
extern "C" int anhyprland_cursor_shape() {
    return sc<int>(embed.cursorShape.load(std::memory_order_relaxed));
}
extern "C" int anhyprland_pointer_locked() {
    return embed.pointerLocks.load(std::memory_order_relaxed) > 0;
}
extern "C" uint64_t anhyprland_cursor_position() {
    return embed.cursorPosition.load(std::memory_order_relaxed);
}
extern "C" void anhyprland_report_cursor_position(int32_t x, int32_t y) {
    embed.cursorPosition.store((sc<uint64_t>(sc<uint32_t>(x)) << 32) | sc<uint32_t>(y), std::memory_order_relaxed);
}
extern "C" void anhyprland_report_pointer_lock(int acquired) {
    embed.pointerLocks.fetch_add(acquired ? 1 : -1, std::memory_order_relaxed);
}
extern "C" void anhyprland_report_cursor_shape(uint32_t shape) {
    embed.cursorShape.store(shape, std::memory_order_relaxed);
}
extern "C" int anhyprland_axis(float dx, float dy) {
    return enqueue([=] {
        if (auto output = backend())
            output->axis(dx, dy);
    });
}
extern "C" int anhyprland_touch(int id, int action, float x, float y) {
    if (id < 0 || id >= 32 || action < 0 || action > 3)
        return -EINVAL;
    return enqueue([=] {
        // Yibu's controls are compositor chrome, not client surfaces. Capture
        // contacts starting there; never repick a client during its swipe.
        static uint32_t chromeTouches = 0;
        const uint32_t  bit           = 1U << id;
        auto            layout        = Layout::Tiled::CYibuAlgorithm::active();
        if (action == 0 && layout && layout->pointer(x, y, 0, false)) {
            layout->pointer(x, y, 0x110, true);
            chromeTouches |= bit;
        }
        if (chromeTouches & bit) {
            if (layout && action != 0)
                layout->pointer(action == 3 ? -1 : x, action == 3 ? -1 : y, action == 2 ? 0 : 0x110, false);
            if (action == 1 || action == 3)
                chromeTouches &= ~bit;
            return;
        }
        if (auto output = backend())
            output->touch(id, action, x, y);
    });
}
extern "C" int anhyprland_key(uint32_t evdev, int pressed) {
    return enqueue([=] {
        if (auto output = backend())
            output->key(evdev, pressed);
    });
}
extern "C" int anhyprland_unicode(uint32_t codepoint) {
    if (codepoint > 0x10ffff || (codepoint >= 0xd800 && codepoint <= 0xdfff))
        return -EINVAL;
    return enqueue([=] {
        auto output   = backend();
        auto keyboard = g_pSeatManager ? g_pSeatManager->m_keyboard.lock() : nullptr;
        if (!output || !keyboard || !keyboard->m_xkbKeymap || !keyboard->m_xkbState)
            return;
        auto       map    = keyboard->m_xkbKeymap;
        const auto layout = keyboard->getActiveLayoutIndex().value_or(0);
        const auto wanted = xkb_utf32_to_keysym(codepoint);
        if (wanted == XKB_KEY_NoSymbol)
            return;
        for (auto code = xkb_keymap_min_keycode(map); code <= xkb_keymap_max_keycode(map); ++code) {
            if (code < 8)
                continue;
            for (xkb_level_index_t level = 0; level < std::min<xkb_level_index_t>(2, xkb_keymap_num_levels_for_key(map, code, layout)); ++level) {
                const xkb_keysym_t* symbols = nullptr;
                const int           count   = xkb_keymap_key_get_syms_by_level(map, code, layout, level, &symbols);
                bool                found   = false;
                for (int i = 0; i < count; ++i)
                    found = found || symbols[i] == wanted;
                if (!found)
                    continue;
                const bool leftShift  = keyboard->getPressed(42);
                const bool rightShift = keyboard->getPressed(54);
                const bool shifted    = leftShift || rightShift;
                if (level && !shifted)
                    output->key(42, true);
                if (!level && leftShift)
                    output->key(42, false);
                if (!level && rightShift)
                    output->key(54, false);
                output->key(code - 8, true);
                output->key(code - 8, false);
                if (level && !shifted)
                    output->key(42, false);
                if (!level && leftShift)
                    output->key(42, true);
                if (!level && rightShift)
                    output->key(54, true);
                return;
            }
        }

        // Characters such as CJK are not present in the physical US keymap.
        // Use the standard Linux Ctrl+Shift+U hexadecimal input sequence, as
        // the anlabwc backend does, so Android IME composition has the same
        // Unicode transport on both compositors.
        const bool leftCtrl   = keyboard->getPressed(29);
        const bool rightCtrl  = keyboard->getPressed(97);
        const bool leftShift  = keyboard->getPressed(42);
        const bool rightShift = keyboard->getPressed(54);
        const auto tap        = [&](uint32_t key) {
            output->key(key, true);
            output->key(key, false);
        };
        if (!leftCtrl && !rightCtrl)
            output->key(29, true);
        if (!leftShift && !rightShift)
            output->key(42, true);
        tap(22); // U
        if (leftShift || (!leftShift && !rightShift))
            output->key(42, false);
        if (rightShift)
            output->key(54, false);
        if (leftCtrl || (!leftCtrl && !rightCtrl))
            output->key(29, false);
        if (rightCtrl)
            output->key(97, false);

        char               hex[9];
        const int          length    = std::snprintf(hex, sizeof(hex), "%x", codepoint);
        constexpr uint32_t letters[] = {30, 48, 46, 32, 18, 33};
        for (int index = 0; index < length; ++index) {
            const unsigned digit = hex[index] <= '9' ? hex[index] - '0' : hex[index] - 'a' + 10;
            tap(digit < 10 ? (digit == 0 ? 11 : digit + 1) : letters[digit - 10]);
        }
        tap(57); // Space commits the Unicode sequence.
        if (leftCtrl)
            output->key(29, true);
        if (rightCtrl)
            output->key(97, true);
        if (leftShift)
            output->key(42, true);
        if (rightShift)
            output->key(54, true);
    });
}

extern "C" int anhyprland_window_orientation(const char* app_id, int axis) {
    if (!app_id || axis < 0 || axis > 2)
        return -EINVAL;
    return enqueue([id = std::string(app_id), axis] {
        for (const auto& window : Desktop::windowState()->windows()) {
            if (window->metadata().appID() != id || window->m_hostOrientation == axis)
                continue;
            window->m_hostOrientation = axis;
            if (window->m_workspace && window->m_workspace->space())
                window->m_workspace->space()->recalculate();
            if (Fullscreen::controller()->isFullscreen(window))
                Fullscreen::controller()->updateWindowFullscreenGeometry(window);
        }
    });
}

extern "C" int anhyprland_stop() {
    return enqueue([] { g_pCompositor->stopCompositor(); });
}

namespace OmarchyTitlebars {
    CDecorationPositioner* decorationPositioner() { return g_pDecorationPositioner.get(); }
    CInputManager* inputManager() { return g_pInputManager.get(); }
    CSeatManager* seatManager() { return g_pSeatManager.get(); }
    Layout::CLayoutManager* layoutManager() { return g_layoutManager.get(); }
    Render::IHyprRenderer* renderer() { return g_pHyprRenderer.get(); }
    Render::GL::CHyprOpenGLImpl* openGL() { return Render::GL::g_pHyprOpenGL.get(); }
    PHLANIMVAR<CHyprColor> createBarColorAnimation(const CHyprColor& color, const PHLWINDOW& window) {
        // Keep the animated variable's RTTI in the library whose tick casts it.
        PHLANIMVAR<CHyprColor> animation;
        Animation::mgr()->createAnimation(color, animation, Config::animationTree()->getAnimationPropertyConfig("border"), window, AVARDAMAGE_NONE);
        return animation;
    }
}
#endif
