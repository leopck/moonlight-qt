#include <Limelight.h>
#include "SDL_compat.h"
#include "streaming/session.h"
#include "settings/mappingmanager.h"
#include "path.h"
#include "utils.h"

#include <QtGlobal>

#include <utility>

static bool sdlKeysFromHotkeyKey(const std::string& key,
                                 SDL_Keycode& keyCode,
                                 SDL_Scancode& scanCode)
{
    if (key.size() == 1) {
        const char c = key[0];
        if (c >= 'A' && c <= 'Z') {
            keyCode = static_cast<SDL_Keycode>(SDLK_a + (c - 'A'));
            scanCode = static_cast<SDL_Scancode>(SDL_SCANCODE_A + (c - 'A'));
            return true;
        }
        if (c >= '0' && c <= '9') {
            keyCode = static_cast<SDL_Keycode>(c);
            scanCode = c == '0' ? SDL_SCANCODE_0 :
                       static_cast<SDL_Scancode>(SDL_SCANCODE_1 + (c - '1'));
            return true;
        }
        return false;
    }

    if (key.size() >= 2 && key[0] == 'F') {
        int number = 0;
        bool digits = true;
        for (std::size_t i = 1; i < key.size(); ++i) {
            if (key[i] < '0' || key[i] > '9') {
                digits = false;
                break;
            }
            number = number * 10 + (key[i] - '0');
        }
        if (digits && number >= 1 && number <= 24) {
            if (number <= 12) {
                keyCode = static_cast<SDL_Keycode>(SDLK_F1 + (number - 1));
                scanCode = static_cast<SDL_Scancode>(SDL_SCANCODE_F1 + (number - 1));
            }
            else {
                // SDL places F13-F24 after a gap in its scancode table.
                keyCode = static_cast<SDL_Keycode>(SDLK_F13 + (number - 13));
                scanCode = static_cast<SDL_Scancode>(SDL_SCANCODE_F13 + (number - 13));
            }
            return true;
        }
    }

    struct NamedKey {
        const char* name;
        SDL_Keycode keyCode;
        SDL_Scancode scanCode;
    };
    static const NamedKey kNamedKeys[] = {
        {"Space", SDLK_SPACE, SDL_SCANCODE_SPACE},
        {"Tab", SDLK_TAB, SDL_SCANCODE_TAB},
        {"Enter", SDLK_RETURN, SDL_SCANCODE_RETURN},
        {"Esc", SDLK_ESCAPE, SDL_SCANCODE_ESCAPE},
        {"Backspace", SDLK_BACKSPACE, SDL_SCANCODE_BACKSPACE},
        {"Up", SDLK_UP, SDL_SCANCODE_UP},
        {"Down", SDLK_DOWN, SDL_SCANCODE_DOWN},
        {"Left", SDLK_LEFT, SDL_SCANCODE_LEFT},
        {"Right", SDLK_RIGHT, SDL_SCANCODE_RIGHT},
        {"Home", SDLK_HOME, SDL_SCANCODE_HOME},
        {"End", SDLK_END, SDL_SCANCODE_END},
        {"PageUp", SDLK_PAGEUP, SDL_SCANCODE_PAGEUP},
        {"PageDown", SDLK_PAGEDOWN, SDL_SCANCODE_PAGEDOWN},
        {"Insert", SDLK_INSERT, SDL_SCANCODE_INSERT},
        {"Delete", SDLK_DELETE, SDL_SCANCODE_DELETE},
        {"PrintScreen", SDLK_PRINTSCREEN, SDL_SCANCODE_PRINTSCREEN},
        {"Pause", SDLK_PAUSE, SDL_SCANCODE_PAUSE},
        {"CapsLock", SDLK_CAPSLOCK, SDL_SCANCODE_CAPSLOCK},
        {"NumLock", SDLK_NUMLOCKCLEAR, SDL_SCANCODE_NUMLOCKCLEAR},
        {"ScrollLock", SDLK_SCROLLLOCK, SDL_SCANCODE_SCROLLLOCK},
        {"Minus", SDLK_MINUS, SDL_SCANCODE_MINUS},
        {"Equals", SDLK_EQUALS, SDL_SCANCODE_EQUALS},
        {"Comma", SDLK_COMMA, SDL_SCANCODE_COMMA},
        {"Period", SDLK_PERIOD, SDL_SCANCODE_PERIOD},
        {"Slash", SDLK_SLASH, SDL_SCANCODE_SLASH},
        {"Backslash", SDLK_BACKSLASH, SDL_SCANCODE_BACKSLASH},
        {"Semicolon", SDLK_SEMICOLON, SDL_SCANCODE_SEMICOLON},
        {"Apostrophe", SDLK_APOSTROPHE, SDL_SCANCODE_APOSTROPHE},
        {"Grave", SDLK_GRAVE, SDL_SCANCODE_GRAVE},
        {"LeftBracket", SDLK_LEFTBRACKET, SDL_SCANCODE_LEFTBRACKET},
        {"RightBracket", SDLK_RIGHTBRACKET, SDL_SCANCODE_RIGHTBRACKET},
    };
    for (const NamedKey& named : kNamedKeys) {
        if (key == named.name) {
            keyCode = named.keyCode;
            scanCode = named.scanCode;
            return true;
        }
    }
    return false;
}

SdlInputHandler::SdlInputHandler(StreamingPreferences& prefs, int streamWidth, int streamHeight)
    : m_Window(nullptr),
      m_MultiController(prefs.multiController),
      m_GamepadMouse(prefs.gamepadMouse),
      m_SwapMouseButtons(prefs.swapMouseButtons),
      m_ReverseScrollDirection(prefs.reverseScrollDirection),
      m_SwapFaceButtons(prefs.swapFaceButtons),
      m_MouseWasInVideoRegion(false),
      m_PendingMouseButtonsAllUpOnVideoRegionLeave(false),
      m_PointerRegionLockActive(false),
      m_PointerRegionLockToggledByUser(false),
      m_FakeMouseCaptureActive(false),
      m_KeyboardCaptureActive(false),
      m_OverrodeIgnoreDevices(false),
      m_OverrodeIgnoreDevicesExcept(false),
      m_CaptureSystemKeysMode(prefs.captureSysKeysMode),
      m_MouseCursorCapturedVisibilityState(SDL_DISABLE),
      m_Secondary(prefs.isSecondary()),
      m_HasDisplayMap(false),
      m_HasDisplayAssignment(false),
      m_WindowOwnsDrag(false),
      m_ForwardedMouseButtons(0),
      m_StreamWidth(streamWidth),
      m_StreamHeight(streamHeight),
      m_AbsoluteMouseMode(prefs.absoluteMouseMode),
      m_AbsoluteTouchMode(prefs.absoluteTouchMode),
      m_DisabledTouchFeedback(false),
      m_CombinedDisplayMode(false)
{
    static_assert(static_cast<int>(KeyComboMax) == productivity::kHotkeyActionCount,
                  "hotkey action count must match KeyCombo");
    static_assert(static_cast<int>(KeyComboQuit) ==
                  static_cast<int>(productivity::HotkeyAction::Quit),
                  "KeyCombo order must match hotkey actions");
    static_assert(static_cast<int>(KeyComboToggleQuickHud) ==
                  static_cast<int>(productivity::HotkeyAction::Hud),
                  "KeyCombo order must match hotkey actions");
    // System keys are always captured when running without a DE
    if (!WMUtils::isRunningDesktopEnvironment()) {
        m_CaptureSystemKeysMode = StreamingPreferences::CSK_ALWAYS;
    }

    // SDL3 breaks our auto-capture-on-leave logic because the mouse focus has already
    // been lost by the time we attempt to call SDL_CaptureMouse(). Fortunately, SDL3's
    // own auto-capture logic seems to be stable now (unlike SDL2), so we can rely on
    // that instead of our own hack when running on sdl2-compat.
    // https://github.com/libsdl-org/SDL/commit/e54001b02809dcebbb822bd0297919c8c76976a1
    SDL_version ver;
    SDL_GetVersion(&ver);
    m_NeedsManualCaptureOnLeave = !(ver.major == 2 && ver.minor >= 30 && ver.patch >= 50) && !SDL_GetHint("SDL3_VERSION");
    if (m_NeedsManualCaptureOnLeave) {
        // Disable the buggy auto-capture on earlier SDL2 builds
        SDL_SetHint(SDL_HINT_MOUSE_AUTO_CAPTURE, "0");
    }

    // Allow gamepad input when the app doesn't have focus if requested
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, prefs.backgroundGamepad ? "1" : "0");

#if !SDL_VERSION_ATLEAST(2, 0, 15)
    // For older versions of SDL (2.0.14 and earlier), use SDL_HINT_GRAB_KEYBOARD
    SDL_SetHintWithPriority(SDL_HINT_GRAB_KEYBOARD,
                            m_CaptureSystemKeysMode != StreamingPreferences::CSK_OFF ? "1" : "0",
                            SDL_HINT_OVERRIDE);
#endif

    // Opt-out of SDL's built-in Alt+Tab handling while keyboard grab is enabled
    SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0");

    // Allow clicks to pass through to us when focusing the window. If we're in
    // absolute mouse mode, this will avoid the user having to click twice to
    // trigger a click on the host if the Moonlight window is not focused. In
    // relative mode, the click event will trigger the mouse to be recaptured.
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");

    // Enabling extended input reports allows rumble to function on Bluetooth PS4/PS5
    // controllers, but breaks DirectInput applications. We will enable it because
    // it's likely that working rumble is what the user is expecting. If they don't
    // want this behavior, they can override it with the environment variable.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");

    // Populate per-action hotkey chords from the effective preferences.
    const productivity::HotkeySet& hotkeys = prefs.effectiveHotkeyChords();
    for (int i = 0; i < productivity::kHotkeyActionCount; ++i) {
        m_SpecialKeyCombos[i].keyCombo = static_cast<KeyCombo>(i);
        m_SpecialKeyCombos[i].keyCode = SDLK_UNKNOWN;
        m_SpecialKeyCombos[i].scanCode = SDL_SCANCODE_UNKNOWN;
        m_SpecialKeyCombos[i].modifiers = hotkeys[static_cast<std::size_t>(i)].modifiers;
        m_SpecialKeyCombos[i].enabled = false;
        if (!hotkeys[static_cast<std::size_t>(i)].valid()) {
            continue;
        }
        if (sdlKeysFromHotkeyKey(hotkeys[static_cast<std::size_t>(i)].key,
                                 m_SpecialKeyCombos[i].keyCode,
                                 m_SpecialKeyCombos[i].scanCode)) {
            m_SpecialKeyCombos[i].enabled = true;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Unsupported hotkey key: %s",
                        hotkeys[static_cast<std::size_t>(i)].key.c_str());
        }
    }

    m_OldIgnoreDevices = SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES);
    m_OldIgnoreDevicesExcept = SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT);

    QString streamIgnoreDevices = qgetenv("STREAM_GAMECONTROLLER_IGNORE_DEVICES");

    // STREAM_IGNORE_DEVICE_GUIDS allows to specify additional devices to be ignored when starting
    // the stream in case the scope of STREAM_GAMECONTROLLER_IGNORE_DEVICES is too broad. One such
    // case is "Steam Virtual Gamepad" where everything is under the same VID/PID, but different GUIDs.
    // Multiple GUIDs can be provided, but need to be separated by commas:
    //
    //     <GUID>,<GUID>,<GUID>,...
    //
    QString streamIgnoreDeviceGuids = qgetenv("STREAM_IGNORE_DEVICE_GUIDS");
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    m_IgnoreDeviceGuids = streamIgnoreDeviceGuids.split(',', Qt::SkipEmptyParts);
#else
    m_IgnoreDeviceGuids = streamIgnoreDeviceGuids.split(',', QString::SkipEmptyParts);
#endif

    // For SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, we use the union of SDL_GAMECONTROLLER_IGNORE_DEVICES
    // and STREAM_GAMECONTROLLER_IGNORE_DEVICES while streaming. STREAM_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT
    // overrides SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT while streaming.
    // Use SDL_HINT_OVERRIDE so these can override SDL_GAMECONTROLLER_IGNORE_DEVICES* environment variables.
    if (!streamIgnoreDevices.isEmpty()) {
        if (!m_OldIgnoreDevices.isEmpty()) {
            if (!streamIgnoreDevices.endsWith(',')) {
                streamIgnoreDevices += ',';
            }
            streamIgnoreDevices += m_OldIgnoreDevices;
        }
        SDL_SetHintWithPriority(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, streamIgnoreDevices.toUtf8(), SDL_HINT_OVERRIDE);
        m_OverrodeIgnoreDevices = true;
    }

    if (qEnvironmentVariableIsSet("STREAM_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT")) {
        QString streamIgnoreDevicesExcept = qgetenv("STREAM_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT");
        SDL_SetHintWithPriority(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, streamIgnoreDevicesExcept.toUtf8(), SDL_HINT_OVERRIDE);
        m_OverrodeIgnoreDevicesExcept = true;
    }

    if (!m_Secondary) {
        // We must initialize joystick explicitly before gamecontroller in order
        // to ensure we receive gamecontroller attach events for gamepads where
        // SDL doesn't have a built-in mapping. By starting joystick first, we
        // can allow mapping manager to update the mappings before GC attach
        // events are generated.
        SDL_assert(!SDL_WasInit(SDL_INIT_JOYSTICK));
        if (SDL_InitSubSystem(SDL_INIT_JOYSTICK) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_InitSubSystem(SDL_INIT_JOYSTICK) failed: %s",
                         SDL_GetError());
        }

        MappingManager mappingManager;
        mappingManager.applyMappings();

        // Flush gamepad arrival and departure events which may be queued before
        // starting the gamecontroller subsystem again. This prevents us from
        // receiving duplicate arrival and departure events for the same gamepad.
        SDL_FlushEvent(SDL_CONTROLLERDEVICEADDED);
        SDL_FlushEvent(SDL_CONTROLLERDEVICEREMOVED);

        // We need to reinit this each time, since you only get
        // an initial set of gamepad arrival events once per init.
        SDL_assert(!SDL_WasInit(SDL_INIT_GAMECONTROLLER));
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) failed: %s",
                         SDL_GetError());
        }

#if !SDL_VERSION_ATLEAST(2, 0, 9)
        SDL_assert(!SDL_WasInit(SDL_INIT_HAPTIC));
        if (SDL_InitSubSystem(SDL_INIT_HAPTIC) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_InitSubSystem(SDL_INIT_HAPTIC) failed: %s",
                         SDL_GetError());
        }
#endif

        // Initialize the gamepad mask with currently attached gamepads to avoid
        // causing gamepads to unexpectedly disappear and reappear on the host
        // during stream startup as we detect currently attached gamepads one at a time.
        m_GamepadMask = getAttachedGamepadMask();
    }
    else {
        // Secondary sessions never open or grab gamepads.
        m_GamepadMask = 0;
    }

    SDL_zero(m_GamepadState);
    SDL_zero(m_AbsTouch);
    SDL_zero(m_RelTouch);
}

SdlInputHandler::~SdlInputHandler()
{
    if (!m_Secondary) {
        for (int i = 0; i < MAX_GAMEPADS; i++) {
            if (m_GamepadState[i].mouseEmulationTimer != 0) {
                Session::get()->notifyMouseEmulationMode(false);
                SDL_RemoveTimer(m_GamepadState[i].mouseEmulationTimer);
            }
#if !SDL_VERSION_ATLEAST(2, 0, 9)
            if (m_GamepadState[i].haptic != nullptr) {
                SDL_HapticClose(m_GamepadState[i].haptic);
            }
#endif
            if (m_GamepadState[i].controller != nullptr) {
                SDL_GameControllerClose(m_GamepadState[i].controller);
            }
        }
    }

    cancelTouchTimer(m_AbsTouch.longPressTimer);
    cancelTouchTimer(m_RelTouch.dragTimer);
    cancelTouchTimer(m_RelTouch.tapReleaseTimer);

    if (!m_Secondary) {
#if !SDL_VERSION_ATLEAST(2, 0, 9)
        SDL_QuitSubSystem(SDL_INIT_HAPTIC);
        SDL_assert(!SDL_WasInit(SDL_INIT_HAPTIC));
#endif

        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
        SDL_assert(!SDL_WasInit(SDL_INIT_GAMECONTROLLER));

        SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
        SDL_assert(!SDL_WasInit(SDL_INIT_JOYSTICK));

        // Return background event handling to off
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "0");
    }

    // Restore the ignored devices
    if (m_OverrodeIgnoreDevices) {
#if SDL_VERSION_ATLEAST(2, 24, 0)
        if (m_OldIgnoreDevices.isNull()) {
            SDL_ResetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES);
        }
        else
#endif
        {
            SDL_SetHintWithPriority(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, m_OldIgnoreDevices.toUtf8(), SDL_HINT_OVERRIDE);
        }
    }
    if (m_OverrodeIgnoreDevicesExcept) {
#if SDL_VERSION_ATLEAST(2, 24, 0)
        if (m_OldIgnoreDevicesExcept.isNull()) {
            SDL_ResetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT);
        }
        else
#endif
        {
            SDL_SetHintWithPriority(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, m_OldIgnoreDevicesExcept.toUtf8(), SDL_HINT_OVERRIDE);
        }
    }

#ifdef STEAM_LINK
    // Hide SDL's cursor on Steam Link after quitting the stream.
    // FIXME: We should also do this for other situations where SDL
    // and Qt will draw their own mouse cursors like KMSDRM or RPi
    // video backends.
    SDL_ShowCursor(SDL_DISABLE);
#endif
}

void SdlInputHandler::setWindow(SDL_Window *window)
{
    m_Window = window;
}

void SdlInputHandler::setCombinedDisplayMode(bool active, int streamWidth, int streamHeight)
{
    m_CombinedDisplayMode = active;
    if (active) {
        m_AbsoluteMouseMode = false;
        m_StreamWidth = streamWidth;
        m_StreamHeight = streamHeight;
    }
}

void SdlInputHandler::setProductivityDisplayMap(std::vector<productivity::HostDisplay> hosts,
                                                std::vector<productivity::LocalDisplay> locals,
                                                productivity::DisplayMapping mapping,
                                                productivity::HostDisplayAssignment assignment)
{
    m_HostDisplays = std::move(hosts);
    m_LocalDisplays = std::move(locals);
    m_DisplayMapping = std::move(mapping);
    m_DisplayAssignment = std::move(assignment);
    m_HasDisplayMap = !m_HostDisplays.empty() && !m_LocalDisplays.empty() &&
                      m_DisplayMapping.hostToLocal.size() == m_HostDisplays.size();
    m_HasDisplayAssignment = m_DisplayAssignment.present;
}

void SdlInputHandler::notifyFocusLost()
{
    // Release mouse cursor when another window is activated (e.g. by using ALT+TAB).
    // This lets user to interact with our window's title bar and with the buttons in it.
    // Doing this while the window is full-screen breaks the transition out of FS
    // (desktop and exclusive), so we must check for that before releasing mouse capture.
    if (!(SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN) && !m_AbsoluteMouseMode) {
        setCaptureActive(false);
    }

    // Raise all keys that are currently pressed. If we don't do this, certain keys
    // used in shortcuts that cause focus loss (such as Alt+Tab) may get stuck down.
    raiseAllKeys();

    // Reset touch gesture state and release any held touch-emulated mouse buttons
    // in case the OS drops SDL_FINGERUP events across focus loss.
    resetTouchState();
}

void SdlInputHandler::notifyFocusGained()
{
}

bool SdlInputHandler::isCaptureActive()
{
    if (SDL_GetRelativeMouseMode()) {
        return true;
    }

    // Some platforms don't support SDL_SetRelativeMouseMode
    return m_FakeMouseCaptureActive;
}

void SdlInputHandler::updateKeyboardGrabState()
{
    bool shouldGrab = m_CaptureSystemKeysMode != StreamingPreferences::CSK_OFF && isCaptureActive();
    if (shouldGrab) {
        Uint32 windowFlags = SDL_GetWindowFlags(m_Window);
        if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_FULLSCREEN &&
            !(windowFlags & SDL_WINDOW_FULLSCREEN) && !m_CombinedDisplayMode) {
            // Ungrab if it's fullscreen only and we left fullscreen
            shouldGrab = false;
        }
    }

    // Don't close the window on Alt+F4 when keyboard grab is enabled
    SDL_SetHint(SDL_HINT_WINDOWS_NO_CLOSE_ON_ALT_F4, shouldGrab ? "1" : "0");

#if SDL_VERSION_ATLEAST(2, 0, 15)
    // On SDL 2.0.15+, we can get keyboard-only grab on Win32, X11, and Wayland.
    // SDL 2.0.18 adds keyboard grab on macOS (if built with non-AppStore APIs).
    SDL_SetWindowKeyboardGrab(m_Window, shouldGrab ? SDL_TRUE : SDL_FALSE);
#endif

    m_KeyboardCaptureActive = shouldGrab;
}

bool SdlInputHandler::isSystemKeyCaptureActive()
{
    if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_OFF) {
        return false;
    }

    if (m_Window == nullptr) {
        return false;
    }

    // NB: We used to check SDL_WINDOW_KEYBOARD_GRABBED here, but this isn't
    // always set when capture "fails" on SDL3, even though the user may have
    // configured the compositor to pass through system keys to us anyway.
    // See issues #1776 and #1900 for details.
    Uint32 windowFlags = SDL_GetWindowFlags(m_Window);
    if (!(windowFlags & SDL_WINDOW_INPUT_FOCUS) || !m_KeyboardCaptureActive) {
        return false;
    }

    if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_FULLSCREEN &&
            !(windowFlags & SDL_WINDOW_FULLSCREEN)) {
        return false;
    }

    return true;
}

void SdlInputHandler::setCaptureActive(bool active)
{
    if (active) {
        // If we're in relative mode, try to activate SDL's relative mouse mode
        if (m_AbsoluteMouseMode || SDL_SetRelativeMouseMode(SDL_TRUE) < 0) {
            // Relative mouse mode didn't work or was disabled, so we'll just hide the cursor
            SDL_ShowCursor(m_MouseCursorCapturedVisibilityState);
            m_FakeMouseCaptureActive = true;
        }

        // Synchronize the client and host cursor when activating absolute capture
        if (m_AbsoluteMouseMode) {
            int mouseX, mouseY;
            int windowX, windowY;

            // We have to use SDL_GetGlobalMouseState() because macOS may not reflect
            // the new position of the mouse when outside the window.
            SDL_GetGlobalMouseState(&mouseX, &mouseY);

            // Convert global mouse state to window-relative
            SDL_GetWindowPosition(m_Window, &windowX, &windowY);
            mouseX -= windowX;
            mouseY -= windowY;

            if (isMouseInVideoRegion(mouseX, mouseY)) {
                // Synthesize a mouse event to synchronize the cursor
                SDL_MouseMotionEvent motionEvent = {};
                motionEvent.type = SDL_MOUSEMOTION;
                motionEvent.timestamp = SDL_GetTicks();
                motionEvent.windowID = SDL_GetWindowID(m_Window);
                motionEvent.x = mouseX;
                motionEvent.y = mouseY;
                handleMouseMotionEvent(&motionEvent);
            }
            else {
                // Keep the cursor visible when outside the video region
                m_MouseWasInVideoRegion = false;
                SDL_ShowCursor(SDL_ENABLE);
            }
        }
    }
    else {
        releasePendingMouseCapture();
        m_MouseWasInVideoRegion = false;

        if (m_FakeMouseCaptureActive) {
            // Display the cursor again
            SDL_ShowCursor(SDL_ENABLE);
            m_FakeMouseCaptureActive = false;
        }
        else {
            SDL_SetRelativeMouseMode(SDL_FALSE);
        }
    }

    // Update mouse pointer region constraints
    updatePointerRegionLock();

    // Now update the keyboard grab
    updateKeyboardGrabState();
}

void SdlInputHandler::handleTouchFingerEvent(SDL_TouchFingerEvent* event)
{
#if SDL_VERSION_ATLEAST(2, 0, 10)
    if (SDL_GetTouchDeviceType(event->touchId) != SDL_TOUCH_DEVICE_DIRECT) {
        // Ignore anything that isn't a touchscreen. We may get callbacks
        // for trackpads, but we want to handle those in the mouse path.
        return;
    }
#elif defined(Q_OS_DARWIN)
    // SDL2 sends touch events from trackpads by default on
    // macOS. This totally screws our actual mouse handling,
    // so we must explicitly ignore touch events on macOS
    // until SDL 2.0.10 where we have SDL_GetTouchDeviceType()
    // to tell them apart.
    return;
#endif

    if (m_AbsoluteTouchMode) {
        handleAbsoluteFingerEvent(event);
    }
    else {
        handleRelativeFingerEvent(event);
    }
}

Uint32 SdlInputHandler::touchTimerCallback(Uint32, void* param)
{
    // Push an event to the main thread so touch timers never race with
    // touch state updates, mouse button releases, or handler teardown.
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_TOUCH_TIMER;
    event.user.data1 = param;
    SDL_PushEvent(&event);

    return 0;
}

bool SdlInputHandler::isTouchFingerLost(SDL_TouchID touchId, SDL_FingerID fingerId)
{
    int numFingers = SDL_GetNumTouchFingers(touchId);
    for (int i = 0; i < numFingers; i++) {
        SDL_Finger* finger = SDL_GetTouchFinger(touchId, i);
        if (finger != nullptr && finger->id == fingerId) {
            return false;
        }
    }

    SDL_Event events[32];
    int count = SDL_PeepEvents(events, (int)SDL_arraysize(events), SDL_PEEKEVENT, SDL_FINGERUP, SDL_FINGERUP);
    if (count < 0 || count == (int)SDL_arraysize(events)) {
        // Conservatively assume a matching SDL_FINGERUP may still be queued
        return false;
    }

    for (int i = 0; i < count; i++) {
        if (events[i].tfinger.touchId == touchId && events[i].tfinger.fingerId == fingerId) {
            return false;
        }
    }

    return true;
}

bool SdlInputHandler::startTouchTimer(TouchTimer& timer, Uint32 delayMs)
{
    static uintptr_t s_NextTouchTimerToken = 0;

    cancelTouchTimer(timer);

    timer.token = ++s_NextTouchTimerToken;
    if (timer.token == 0) {
        timer.token = ++s_NextTouchTimerToken;
    }

    timer.id = SDL_AddTimer(delayMs, touchTimerCallback, (void*)timer.token);
    if (timer.id == 0) {
        timer.token = 0;
        return false;
    }

    return true;
}

void SdlInputHandler::cancelTouchTimer(TouchTimer& timer)
{
    if (timer.id != 0) {
        SDL_RemoveTimer(timer.id);
        timer.id = 0;
    }
    timer.token = 0;
}

bool SdlInputHandler::consumeTouchTimer(TouchTimer& timer, uintptr_t token)
{
    if (token == 0 || timer.token != token) {
        return false;
    }

    timer.id = 0;
    timer.token = 0;
    return true;
}

void SdlInputHandler::resetTouchState()
{
    cancelTouchTimer(m_AbsTouch.longPressTimer);
    if (m_AbsTouch.pressedButton != 0) {
        LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, m_AbsTouch.pressedButton);
    }
    SDL_zero(m_AbsTouch);

    cancelTouchTimer(m_RelTouch.dragTimer);
    cancelTouchTimer(m_RelTouch.tapReleaseTimer);
    if (m_RelTouch.dragButton != 0) {
        LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, m_RelTouch.dragButton);
    }
    if (m_RelTouch.tapReleaseButton != 0) {
        LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, m_RelTouch.tapReleaseButton);
    }
    SDL_zero(m_RelTouch);
}

void SdlInputHandler::handleTouchTimerExpired(uintptr_t token)
{
    if (consumeTouchTimer(m_AbsTouch.longPressTimer, token)) {
        handleLongPressTimerExpired();
    }
    else if (consumeTouchTimer(m_RelTouch.dragTimer, token)) {
        handleDragTimerExpired();
    }
    else if (consumeTouchTimer(m_RelTouch.tapReleaseTimer, token)) {
        handleTapReleaseTimerExpired();
    }
}
