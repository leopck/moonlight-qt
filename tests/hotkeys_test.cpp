#include "streaming/hotkeys.h"

#include <cstdio>
#include <string>

static int s_Failures = 0;

#define CHECK(expr) \
    do { \
        if (!(expr)) { \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            s_Failures++; \
        } \
    } while (0)

using namespace productivity;

static HotkeyChord parseOk(const char* text)
{
    HotkeyChord chord;
    std::string error;
    const bool ok = parseHotkeyChord(text, chord, &error);
    if (!ok) {
        std::fprintf(stderr, "parseHotkeyChord(%s) failed: %s\n", text, error.c_str());
    }
    CHECK(ok);
    return chord;
}

static void parseAndFormatRoundTrip()
{
    {
        HotkeyChord chord = parseOk("Ctrl+Alt+Shift+Win+Q");
        CHECK(chord.modifiers == (ModCtrl | ModAlt | ModShift | ModWin));
        CHECK(chord.key == "Q");
        CHECK(formatHotkeyChord(chord) == "Ctrl+Alt+Shift+Win+Q");
        CHECK(chord.valid());
    }
    {
        HotkeyChord chord = parseOk("shift + ctrl + m");
        CHECK(formatHotkeyChord(chord) == "Ctrl+Shift+M");
    }
    {
        HotkeyChord chord = parseOk("Control+Meta+Space");
        CHECK(formatHotkeyChord(chord) == "Ctrl+Win+Space");
    }
    {
        HotkeyChord chord = parseOk("Win+Shift+PageDown");
        CHECK(formatHotkeyChord(chord) == "Shift+Win+PageDown");
    }
    {
        HotkeyChord chord = parseOk("ALT+F2");
        CHECK(formatHotkeyChord(chord) == "Alt+F2");
    }
    {
        HotkeyChord chord = parseOk("Ctrl+Alt+7");
        CHECK(formatHotkeyChord(chord) == "Ctrl+Alt+7");
    }
    {
        HotkeyChord chord = parseOk("Ctrl+Alt+PgDn");
        CHECK(formatHotkeyChord(chord) == "Ctrl+Alt+PageDown");
    }
    {
        HotkeyChord chord = parseOk("Ctrl+Alt+Ins");
        CHECK(formatHotkeyChord(chord) == "Ctrl+Alt+Insert");
    }
    {
        HotkeyChord chord = parseOk("Ctrl+Shift+Del");
        CHECK(formatHotkeyChord(chord) == "Ctrl+Shift+Delete");
    }
    {
        HotkeyChord chord = parseOk("Ctrl+Alt+Minus");
        CHECK(formatHotkeyChord(chord) == "Ctrl+Alt+Minus");
    }
    {
        HotkeyChord chord = parseOk("Ctrl+Alt+LeftBracket");
        CHECK(formatHotkeyChord(chord) == "Ctrl+Alt+LeftBracket");
    }
    {
        HotkeyChord chord = parseOk("F1");
        CHECK(chord.modifiers == ModNone);
        CHECK(formatHotkeyChord(chord) == "F1");
        CHECK(chord.valid());
    }
    {
        HotkeyChord chord = parseOk("f9");
        CHECK(formatHotkeyChord(chord) == "F9");
        HotkeyChord reparsed = parseOk(formatHotkeyChord(chord).c_str());
        CHECK(reparsed == chord);
    }
    {
        HotkeyChord chord = parseOk("F24");
        CHECK(formatHotkeyChord(chord) == "F24");
        HotkeyChord reparsed = parseOk(formatHotkeyChord(chord).c_str());
        CHECK(reparsed == chord);
    }
    {
        HotkeyChord chord;
        std::string error;
        CHECK(!parseHotkeyChord("Ctrl+Alt+Del", chord, &error));
        CHECK(error.find("Delete") != std::string::npos);
    }
}

static void rejectsInvalidText()
{
    const char* invalid[] = {
        "",
        "   ",
        "Ctrl",
        "Ctrl+Alt+Shift+Win",
        "M",
        "Space",
        "Ctrl+Alt+NotAKey",
        "Ctrl+Alt+F0",
        "Ctrl+Alt+F25",
        "F25",
        "Ctrl+Alt+A+B",
        "Ctrl++M",
        "+Ctrl+M",
        "Ctrl+M+",
        "Ctrl+Control+M",
        "Ctrl+Alt+Delete",
        "Alt+Ctrl+Delete",
        "Ctrl+Alt+Del",
        "Ctrl+Alt+Delete+",
        "Ctrl+Alt+Foo",
    };
    for (const char* text : invalid) {
        HotkeyChord chord;
        std::string error;
        CHECK(!parseHotkeyChord(text, chord, &error));
        CHECK(!error.empty());
    }

    // F1-F24 may be used alone, other keys still require a modifier.
    HotkeyChord chord;
    std::string error;
    CHECK(parseHotkeyChord("F9", chord, &error));
    CHECK(!parseHotkeyChord("Delete", chord, &error));
    CHECK(parseHotkeyChord("Ctrl+Shift+Delete", chord, &error));
    CHECK(parseHotkeyChord("Ctrl+Alt+Shift+Delete", chord, &error));
}

static void duplicateChordsAreRejected()
{
    HotkeySet set = legacyHotkeys(0);
    std::string error;
    CHECK(validateHotkeySet(set, &error));
    CHECK(error.empty());

    const HotkeyChord original = set[static_cast<int>(HotkeyAction::MouseMode)];
    CHECK(!setHotkey(set, HotkeyAction::MouseMode, "Ctrl+Alt+Shift+Q", &error));
    CHECK(!error.empty());
    CHECK(error.find("Duplicate") != std::string::npos);
    CHECK(set[static_cast<int>(HotkeyAction::MouseMode)] == original);

    // Setting an action to its own current chord is not a duplicate.
    CHECK(setHotkey(set, HotkeyAction::MouseMode, "Ctrl+Alt+Shift+M", &error));
    CHECK(error.empty());

    // Disabling an action allows its old chord to be reused.
    CHECK(setHotkey(set, HotkeyAction::Quit, "", &error));
    CHECK(!set[static_cast<int>(HotkeyAction::Quit)].valid());
    CHECK(formatHotkeyChord(set[static_cast<int>(HotkeyAction::Quit)]).empty());
    CHECK(setHotkey(set, HotkeyAction::Stats, "Ctrl+Alt+Shift+Q", &error));
    CHECK(error.empty());

    // Manual duplicate detection through the set validator.
    HotkeySet duplicate = legacyHotkeys(1);
    duplicate[static_cast<int>(HotkeyAction::Hud)] =
        duplicate[static_cast<int>(HotkeyAction::Quit)];
    CHECK(!validateHotkeySet(duplicate, &error));
    CHECK(error.find("Duplicate") != std::string::npos);

    // Invalid text must leave the existing chord untouched.
    CHECK(!setHotkey(set, HotkeyAction::Hud, "Ctrl+Alt+Delete", &error));
    CHECK(set[static_cast<int>(HotkeyAction::Hud)].valid());
}

static void cliOverrides()
{
    HotkeySet set = legacyHotkeys(0);
    std::string error;

    CHECK(applyHotkeyOverrides(set, "quit=Ctrl+Alt+Q;hud=F9", &error));
    CHECK(error.empty());
    CHECK(formatHotkeyChord(set[static_cast<int>(HotkeyAction::Quit)]) == "Ctrl+Alt+Q");
    CHECK(formatHotkeyChord(set[static_cast<int>(HotkeyAction::Hud)]) == "F9");
    CHECK(formatHotkeyChord(set[static_cast<int>(HotkeyAction::Stats)]) == "Ctrl+Alt+Shift+S");

    CHECK(applyHotkeyOverrides(set, " quit = ", &error));
    CHECK(!set[static_cast<int>(HotkeyAction::Quit)].valid());

    // Swapping two chords is valid because the final set has no duplicates.
    CHECK(applyHotkeyOverrides(set,
                               "quit=Ctrl+Alt+Shift+E;quitexit=Ctrl+Alt+Shift+Q",
                               &error));
    CHECK(error.empty());
    CHECK(formatHotkeyChord(set[static_cast<int>(HotkeyAction::Quit)]) == "Ctrl+Alt+Shift+E");
    CHECK(formatHotkeyChord(set[static_cast<int>(HotkeyAction::QuitExit)]) == "Ctrl+Alt+Shift+Q");

    const char* invalid[] = {
        "",
        "   ",
        "quit",
        "quit=Ctrl+Alt+Q;",
        ";quit=Ctrl+Alt+Q",
        "quit=Ctrl+Alt+Q;;hud=F9",
        "unknown=Ctrl+Alt+Q",
        "quit=Ctrl+Alt+Q;quit=Ctrl+Alt+W",
        "quit=NotAChord",
        "quit=Ctrl+Alt+Delete",
        "quit=Ctrl+Alt+Q;stats=Ctrl+Alt+Q",
        "hud=F9;mousemode=F9",
    };
    for (const char* spec : invalid) {
        HotkeySet target = legacyHotkeys(0);
        std::string overrideError;
        CHECK(!applyHotkeyOverrides(target, spec, &overrideError));
        CHECK(!overrideError.empty());
        // Failed overrides must not partially apply.
        HotkeyChord expected = legacyHotkeys(0)[0];
        CHECK(target[0] == expected);
    }
}

static void legacyMigrationForAllModifierValues()
{
    const char* prefixes[] = {
        "Ctrl+Alt+Shift+",
        "Ctrl+Alt+",
        "Alt+Shift+",
        "Ctrl+Shift+",
    };
    const char* letters[kHotkeyActionCount] = {
        "Q", "Z", "X", "S", "M", "C", "D", "V", "L", "E", "K", "H",
    };

    for (int value = 0; value < 4; ++value) {
        HotkeySet set = legacyHotkeys(value);
        std::string error;
        CHECK(validateHotkeySet(set, &error));
        CHECK(error.empty());
        for (int i = 0; i < kHotkeyActionCount; ++i) {
            const std::string expected = std::string(prefixes[value]) + letters[i];
            CHECK(formatHotkeyChord(set[static_cast<std::size_t>(i)]) == expected);
            // Every migrated chord parses back to the same text.
            HotkeyChord reparsed;
            CHECK(parseHotkeyChord(expected, reparsed, &error));
            CHECK(formatHotkeyChord(reparsed) == expected);
        }
    }

    // Out-of-range legacy values fall back to the old default.
    HotkeySet fallback = legacyHotkeys(99);
    CHECK(formatHotkeyChord(fallback[static_cast<int>(HotkeyAction::Quit)]) == "Ctrl+Alt+Shift+Q");
}

static void actionKeysAndNames()
{
    const char* expectedKeys[kHotkeyActionCount] = {
        "quit", "ungrab", "fullscreen", "stats", "mousemode", "cursor",
        "minimize", "pastetext", "regionlock", "quitexit", "keyboardgrab", "hud",
    };
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        const HotkeyAction action = static_cast<HotkeyAction>(i);
        CHECK(hotkeyActionKey(action) == expectedKeys[i]);
        CHECK(!hotkeyActionDisplayName(action).empty());
        const auto parsed = parseHotkeyActionKey(expectedKeys[i]);
        CHECK(parsed.has_value());
        CHECK(*parsed == action);
    }
    CHECK(!parseHotkeyActionKey("seconddesk_action").has_value());
    CHECK(!parseHotkeyActionKey("").has_value());

    HotkeyChord disabled;
    CHECK(!disabled.valid());
    CHECK(formatHotkeyChord(disabled).empty());
}

static void altGrTypingNeverMatchesAChord()
{
    const HotkeySet defaults = legacyHotkeys(1); // Ctrl+Alt chords
    const std::uint8_t altGr = pressedHotkeyModifiers(true, false, false, true, false, false);
    const std::uint8_t altGrShift = pressedHotkeyModifiers(true, false, false, true, true, false);
    for (const HotkeyChord& chord : defaults) {
        CHECK(chord.modifiers != altGr);
        CHECK(chord.modifiers != altGrShift);
    }
    CHECK(altGr != ModNone);

    // Real Ctrl+Alt still works from either side of the keyboard.
    CHECK(pressedHotkeyModifiers(true, false, true, false, false, false) == (ModCtrl | ModAlt));
    CHECK(pressedHotkeyModifiers(false, true, false, true, false, false) == (ModCtrl | ModAlt));
    CHECK(pressedHotkeyModifiers(false, false, false, true, true, false) == (ModAlt | ModShift));
    CHECK(pressedHotkeyModifiers(false, false, false, false, false, false) == ModNone);
}

int main()
{
    altGrTypingNeverMatchesAChord();
    parseAndFormatRoundTrip();
    rejectsInvalidText();
    duplicateChordsAreRejected();
    cliOverrides();
    legacyMigrationForAllModifierValues();
    actionKeysAndNames();

    if (s_Failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", s_Failures);
        return 1;
    }
    std::puts("hotkeys: 7/7 cases passed");
    return 0;
}
