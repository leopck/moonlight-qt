#pragma once

#include <array>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// Hotkey chord parsing and formatting shared by settings, CLI and input.
// This header has no Qt or SDL types so it can be tested on any platform.
namespace productivity {

constexpr int kHotkeyActionCount = 12;

enum class HotkeyAction : int {
    Quit = 0,
    Ungrab,
    Fullscreen,
    Stats,
    MouseMode,
    Cursor,
    Minimize,
    PasteText,
    RegionLock,
    QuitExit,
    KeyboardGrab,
    Hud,
    Count
};

static_assert(static_cast<int>(HotkeyAction::Count) == kHotkeyActionCount,
              "hotkey action count must match");

enum HotkeyModifier : std::uint8_t {
    ModNone = 0,
    ModCtrl = 1u << 0,
    ModAlt = 1u << 1,
    ModShift = 1u << 2,
    ModWin = 1u << 3,
};

struct HotkeyChord {
    std::uint8_t modifiers = ModNone;
    std::string key;

    bool valid() const
    {
        if (key.empty()) {
            return false;
        }
        return modifiers != ModNone || isFunctionKey(key);
    }

    bool operator==(const HotkeyChord& other) const
    {
        return modifiers == other.modifiers && key == other.key;
    }

    bool operator!=(const HotkeyChord& other) const
    {
        return !(*this == other);
    }

    static bool isFunctionKey(std::string_view name)
    {
        if (name.size() < 2 || (name[0] != 'F' && name[0] != 'f')) {
            return false;
        }
        int value = 0;
        for (std::size_t i = 1; i < name.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(name[i]);
            if (std::isdigit(c) == 0) {
                return false;
            }
            value = value * 10 + (name[i] - '0');
            if (value > 24) {
                return false;
            }
        }
        return value >= 1;
    }
};

using HotkeySet = std::array<HotkeyChord, kHotkeyActionCount>;

inline std::string_view hotkeyActionKey(HotkeyAction action)
{
    switch (action) {
    case HotkeyAction::Quit:
        return "quit";
    case HotkeyAction::Ungrab:
        return "ungrab";
    case HotkeyAction::Fullscreen:
        return "fullscreen";
    case HotkeyAction::Stats:
        return "stats";
    case HotkeyAction::MouseMode:
        return "mousemode";
    case HotkeyAction::Cursor:
        return "cursor";
    case HotkeyAction::Minimize:
        return "minimize";
    case HotkeyAction::PasteText:
        return "pastetext";
    case HotkeyAction::RegionLock:
        return "regionlock";
    case HotkeyAction::QuitExit:
        return "quitexit";
    case HotkeyAction::KeyboardGrab:
        return "keyboardgrab";
    case HotkeyAction::Hud:
        return "hud";
    case HotkeyAction::Count:
        break;
    }
    return {};
}

inline std::string_view hotkeyActionDisplayName(HotkeyAction action)
{
    switch (action) {
    case HotkeyAction::Quit:
        return "Quit stream";
    case HotkeyAction::Ungrab:
        return "Release mouse and keyboard";
    case HotkeyAction::Fullscreen:
        return "Toggle fullscreen";
    case HotkeyAction::Stats:
        return "Toggle stats overlay";
    case HotkeyAction::MouseMode:
        return "Toggle mouse mode";
    case HotkeyAction::Cursor:
        return "Toggle cursor visibility";
    case HotkeyAction::Minimize:
        return "Minimize window";
    case HotkeyAction::PasteText:
        return "Paste clipboard text";
    case HotkeyAction::RegionLock:
        return "Toggle pointer region lock";
    case HotkeyAction::QuitExit:
        return "Quit stream and exit app";
    case HotkeyAction::KeyboardGrab:
        return "Toggle system-key capture";
    case HotkeyAction::Hud:
        return "Toggle quick HUD";
    case HotkeyAction::Count:
        break;
    }
    return {};
}

inline std::optional<HotkeyAction> parseHotkeyActionKey(std::string_view key)
{
    while (!key.empty() && std::isspace(static_cast<unsigned char>(key.front())) != 0) {
        key.remove_prefix(1);
    }
    while (!key.empty() && std::isspace(static_cast<unsigned char>(key.back())) != 0) {
        key.remove_suffix(1);
    }
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        const HotkeyAction action = static_cast<HotkeyAction>(i);
        std::string lowered;
        lowered.reserve(key.size());
        for (char c : key) {
            lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (hotkeyActionKey(action) == lowered) {
            return action;
        }
    }
    return std::nullopt;
}

inline std::string trimText(std::string_view text)
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

inline std::string lowerAscii(std::string_view text)
{
    std::string result;
    result.reserve(text.size());
    for (char c : text) {
        result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return result;
}

inline std::string canonicalKeyName(std::string_view rawKey)
{
    const std::string trimmed = trimText(rawKey);
    if (trimmed.empty()) {
        return {};
    }
    if (trimmed.size() == 1) {
        const unsigned char uc = static_cast<unsigned char>(trimmed[0]);
        if (std::isalnum(uc) != 0) {
            return std::string(1, static_cast<char>(std::toupper(uc)));
        }
        return {};
    }

    const std::string lower = lowerAscii(trimmed);
    struct NamedKey {
        const char* alias;
        const char* canonical;
    };
    static constexpr NamedKey kNamedKeys[] = {
        {"space", "Space"},
        {"tab", "Tab"},
        {"enter", "Enter"},
        {"return", "Enter"},
        {"esc", "Esc"},
        {"escape", "Esc"},
        {"backspace", "Backspace"},
        {"up", "Up"},
        {"down", "Down"},
        {"left", "Left"},
        {"right", "Right"},
        {"home", "Home"},
        {"end", "End"},
        {"pageup", "PageUp"},
        {"pgup", "PageUp"},
        {"pagedown", "PageDown"},
        {"pgdn", "PageDown"},
        {"insert", "Insert"},
        {"ins", "Insert"},
        {"delete", "Delete"},
        {"del", "Delete"},
        {"printscreen", "PrintScreen"},
        {"prtsc", "PrintScreen"},
        {"pause", "Pause"},
        {"capslock", "CapsLock"},
        {"numlock", "NumLock"},
        {"scrolllock", "ScrollLock"},
        {"minus", "Minus"},
        {"equals", "Equals"},
        {"comma", "Comma"},
        {"period", "Period"},
        {"slash", "Slash"},
        {"backslash", "Backslash"},
        {"semicolon", "Semicolon"},
        {"apostrophe", "Apostrophe"},
        {"grave", "Grave"},
        {"leftbracket", "LeftBracket"},
        {"rightbracket", "RightBracket"},
    };
    for (const NamedKey& named : kNamedKeys) {
        if (lower == named.alias) {
            return named.canonical;
        }
    }

    if (lower.size() >= 2 && lower[0] == 'f') {
        int value = 0;
        bool digits = true;
        for (std::size_t i = 1; i < lower.size(); ++i) {
            const unsigned char uc = static_cast<unsigned char>(lower[i]);
            if (std::isdigit(uc) == 0) {
                digits = false;
                break;
            }
            value = value * 10 + (lower[i] - '0');
            if (value > 24) {
                return {};
            }
        }
        if (digits && value >= 1 && value <= 24) {
            return "F" + std::to_string(value);
        }
    }

    return {};
}

// Modifier bits to compare with a chord. Many keyboard layouts type characters
// with AltGr, which arrives as left Ctrl plus right Alt. AltGr+Q is '@' on a
// German keyboard, so it must never match a Ctrl+Alt chord.
inline std::uint8_t pressedHotkeyModifiers(bool leftCtrl, bool rightCtrl,
                                           bool leftAlt, bool rightAlt,
                                           bool shift, bool win)
{
    constexpr std::uint8_t typingWithAltGr = 0x80; // matches no chord
    if (leftCtrl && rightAlt && !rightCtrl && !leftAlt) {
        return typingWithAltGr;
    }
    return static_cast<std::uint8_t>((leftCtrl || rightCtrl ? ModCtrl : 0) |
                                     (leftAlt || rightAlt ? ModAlt : 0) |
                                     (shift ? ModShift : 0) |
                                     (win ? ModWin : 0));
}

inline std::string formatHotkeyModifiers(std::uint8_t modifiers)
{
    std::string result;
    auto append = [&result](const char* token) {
        if (!result.empty()) {
            result.push_back('+');
        }
        result += token;
    };
    if ((modifiers & ModCtrl) != 0) {
        append("Ctrl");
    }
    if ((modifiers & ModAlt) != 0) {
        append("Alt");
    }
    if ((modifiers & ModShift) != 0) {
        append("Shift");
    }
    if ((modifiers & ModWin) != 0) {
        append("Win");
    }
    return result;
}

inline bool parseHotkeyChord(std::string_view text, HotkeyChord& out, std::string* error = nullptr)
{
    auto fail = [error](const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };

    const std::string trimmed = trimText(text);
    if (trimmed.empty()) {
        return fail("Hotkey chord is empty");
    }

    std::uint8_t modifiers = ModNone;
    std::string key;
    bool haveKey = false;

    std::size_t start = 0;
    while (start <= trimmed.size()) {
        const std::size_t plus = trimmed.find('+', start);
        const std::size_t end = (plus == std::string::npos) ? trimmed.size() : plus;
        const std::string token = trimText(std::string_view(trimmed).substr(start, end - start));
        if (token.empty()) {
            return fail("Hotkey chord contains an empty token");
        }

        const std::string lower = lowerAscii(token);
        std::uint8_t modifierBit = ModNone;
        if (lower == "ctrl" || lower == "control" || lower == "ctl") {
            modifierBit = ModCtrl;
        } else if (lower == "alt") {
            modifierBit = ModAlt;
        } else if (lower == "shift") {
            modifierBit = ModShift;
        } else if (lower == "win" || lower == "meta" || lower == "super" || lower == "cmd") {
            modifierBit = ModWin;
        }

        if (modifierBit != ModNone) {
            if ((modifiers & modifierBit) != 0) {
                return fail("Hotkey chord has duplicate modifier '" + token + "'");
            }
            modifiers = static_cast<std::uint8_t>(modifiers | modifierBit);
        } else {
            const std::string canonical = canonicalKeyName(token);
            if (canonical.empty()) {
                return fail("Unknown hotkey key '" + token + "'");
            }
            if (haveKey) {
                return fail("Hotkey chord has more than one key");
            }
            key = canonical;
            haveKey = true;
        }

        if (plus == std::string::npos) {
            break;
        }
        start = plus + 1;
    }

    if (!haveKey) {
        return fail("Hotkey chord is missing a key");
    }
    if (modifiers == ModNone && !HotkeyChord::isFunctionKey(key)) {
        return fail("Hotkey chord must include at least one modifier");
    }
    if (key == "Delete" && modifiers == static_cast<std::uint8_t>(ModCtrl | ModAlt)) {
        return fail("Ctrl+Alt+Delete is reserved by Windows");
    }

    out.modifiers = modifiers;
    out.key = key;
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

inline std::string formatHotkeyChord(const HotkeyChord& chord)
{
    if (!chord.valid()) {
        return {};
    }
    if (chord.modifiers == ModNone) {
        return chord.key;
    }
    return formatHotkeyModifiers(chord.modifiers) + "+" + chord.key;
}

inline std::uint8_t legacyModifierBits(int legacyHotkeyModifiers)
{
    // Matches the old StreamingPreferences::HotkeyModifiers values.
    switch (legacyHotkeyModifiers) {
    case 1:
        return static_cast<std::uint8_t>(ModCtrl | ModAlt);
    case 2:
        return static_cast<std::uint8_t>(ModAlt | ModShift);
    case 3:
        return static_cast<std::uint8_t>(ModCtrl | ModShift);
    case 0:
    default:
        return static_cast<std::uint8_t>(ModCtrl | ModAlt | ModShift);
    }
}

inline HotkeySet legacyHotkeys(int legacyHotkeyModifiers)
{
    static constexpr const char* kLegacyLetters[kHotkeyActionCount] = {
        "Q", "Z", "X", "S", "M", "C", "D", "V", "L", "E", "K", "H",
    };
    HotkeySet set;
    const std::uint8_t modifiers = legacyModifierBits(legacyHotkeyModifiers);
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        set[static_cast<std::size_t>(i)].modifiers = modifiers;
        set[static_cast<std::size_t>(i)].key = kLegacyLetters[i];
    }
    return set;
}

inline std::optional<HotkeyAction> findDuplicateAction(const HotkeySet& set,
                                                       const HotkeyChord& chord,
                                                       int ignoreIndex)
{
    if (!chord.valid()) {
        return std::nullopt;
    }
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        if (i == ignoreIndex) {
            continue;
        }
        if (set[static_cast<std::size_t>(i)].valid() &&
            set[static_cast<std::size_t>(i)] == chord) {
            return static_cast<HotkeyAction>(i);
        }
    }
    return std::nullopt;
}

inline bool validateHotkeySet(const HotkeySet& set, std::string* error = nullptr)
{
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        const HotkeyChord& chord = set[static_cast<std::size_t>(i)];
        if (!chord.valid()) {
            continue;
        }
        const std::optional<HotkeyAction> duplicate = findDuplicateAction(set, chord, i);
        if (duplicate.has_value()) {
            if (error != nullptr) {
                *error = "Duplicate hotkey chord '" + formatHotkeyChord(chord) +
                         "' is used by both " +
                         std::string(hotkeyActionDisplayName(static_cast<HotkeyAction>(i))) +
                         " and " + std::string(hotkeyActionDisplayName(*duplicate));
            }
            return false;
        }
    }
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

inline bool setHotkey(HotkeySet& set, HotkeyAction action, std::string_view text,
                      std::string* error = nullptr)
{
    if (action == HotkeyAction::Count || static_cast<int>(action) < 0 ||
        static_cast<int>(action) >= kHotkeyActionCount) {
        if (error != nullptr) {
            *error = "Invalid hotkey action";
        }
        return false;
    }

    const std::string trimmed = trimText(text);
    HotkeyChord parsed;
    if (!trimmed.empty()) {
        if (!parseHotkeyChord(trimmed, parsed, error)) {
            return false;
        }
    }

    const int index = static_cast<int>(action);
    const std::optional<HotkeyAction> duplicate = findDuplicateAction(set, parsed, index);
    if (duplicate.has_value()) {
        if (error != nullptr) {
            *error = "Duplicate hotkey chord '" + formatHotkeyChord(parsed) +
                     "' is already used by " + std::string(hotkeyActionDisplayName(*duplicate));
        }
        return false;
    }

    set[static_cast<std::size_t>(index)] = parsed;
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

// Applies "action=chord;action=chord" overrides atomically. Empty chord values
// disable an action. Every malformed, unknown or duplicate entry is an error.
inline bool applyHotkeyOverrides(HotkeySet& set, std::string_view spec,
                                 std::string* error = nullptr)
{
    auto fail = [error](const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };

    const std::string trimmed = trimText(spec);
    if (trimmed.empty()) {
        return fail("Hotkey override list is empty");
    }

    HotkeySet working = set;
    std::array<bool, kHotkeyActionCount> seen{};

    std::size_t start = 0;
    while (start <= trimmed.size()) {
        const std::size_t semicolon = trimmed.find(';', start);
        const std::size_t end = (semicolon == std::string::npos) ? trimmed.size() : semicolon;
        const std::string entry = trimText(std::string_view(trimmed).substr(start, end - start));
        if (entry.empty()) {
            return fail("Hotkey override list contains an empty entry");
        }

        const std::size_t equals = entry.find('=');
        if (equals == std::string::npos) {
            return fail("Hotkey entry '" + entry + "' must be action=chord");
        }
        const std::optional<HotkeyAction> action =
            parseHotkeyActionKey(std::string_view(entry).substr(0, equals));
        if (!action.has_value()) {
            return fail("Unknown hotkey action '" + trimText(std::string_view(entry).substr(0, equals)) + "'");
        }
        const int index = static_cast<int>(*action);
        if (seen[static_cast<std::size_t>(index)]) {
            return fail("Hotkey action '" + std::string(hotkeyActionKey(*action)) + "' is listed more than once");
        }
        seen[static_cast<std::size_t>(index)] = true;

        const std::string chordText = trimText(std::string_view(entry).substr(equals + 1));
        HotkeyChord parsed;
        if (!chordText.empty()) {
            std::string chordError;
            if (!parseHotkeyChord(chordText, parsed, &chordError)) {
                return fail("Invalid hotkey entry '" + entry + "': " + chordError);
            }
        }
        working[static_cast<std::size_t>(index)] = parsed;

        if (semicolon == std::string::npos) {
            break;
        }
        start = semicolon + 1;
    }

    if (!validateHotkeySet(working, error)) {
        return false;
    }
    set = working;
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

}  // namespace productivity
