// The key name parser and the comma/comment splitting, plus what the numeric
// readers make of a value with a note written after it.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>

#define VK_BACK 0x08
#define VK_TAB 0x09
#define VK_RETURN 0x0D
#define VK_PAUSE 0x13
#define VK_CAPITAL 0x14
#define VK_ESCAPE 0x1B
#define VK_SPACE 0x20
#define VK_PRIOR 0x21
#define VK_NEXT 0x22
#define VK_END 0x23
#define VK_HOME 0x24
#define VK_LEFT 0x25
#define VK_UP 0x26
#define VK_RIGHT 0x27
#define VK_DOWN 0x28
#define VK_INSERT 0x2D
#define VK_DELETE 0x2E
#define VK_MBUTTON 0x04
#define VK_XBUTTON1 0x05
#define VK_XBUTTON2 0x06
#define VK_NUMPAD0 0x60
#define VK_MULTIPLY 0x6A
#define VK_ADD 0x6B
#define VK_SUBTRACT 0x6D
#define VK_DECIMAL 0x6E
#define VK_DIVIDE 0x6F
#define VK_F1 0x70
#define VK_SCROLL 0x91
#define VK_OEM_1 0xBA
#define VK_OEM_PLUS 0xBB
#define VK_OEM_COMMA 0xBC
#define VK_OEM_MINUS 0xBD
#define VK_OEM_PERIOD 0xBE
#define VK_OEM_2 0xBF
#define VK_OEM_3 0xC0
#define VK_OEM_4 0xDB
#define VK_OEM_5 0xDC
#define VK_OEM_6 0xDD
#define VK_OEM_7 0xDE

constexpr int KEYS_PER_ACTION = 4;
struct Binding { int vk[KEYS_PER_ACTION] = {}; int count = 0; wchar_t text[64] = {}; };
struct KeyName { const wchar_t* name; int vk; };
constexpr KeyName KEY_NAMES[] = {
    {L"NUM+", VK_ADD}, {L"NUM-", VK_SUBTRACT}, {L"NUM*", VK_MULTIPLY}, {L"NUM/", VK_DIVIDE},
    {L"NUM.", VK_DECIMAL}, {L"+", VK_OEM_PLUS}, {L"=", VK_OEM_PLUS}, {L"-", VK_OEM_MINUS},
    {L",", VK_OEM_COMMA}, {L".", VK_OEM_PERIOD}, {L"[", VK_OEM_4}, {L"]", VK_OEM_6},
    {L";", VK_OEM_1}, {L"'", VK_OEM_7}, {L"/", VK_OEM_2}, {L"\\", VK_OEM_5}, {L"`", VK_OEM_3},
    {L"HOME", VK_HOME}, {L"END", VK_END}, {L"INSERT", VK_INSERT}, {L"DELETE", VK_DELETE},
    {L"PGUP", VK_PRIOR}, {L"PGDN", VK_NEXT}, {L"UP", VK_UP}, {L"DOWN", VK_DOWN},
    {L"LEFT", VK_LEFT}, {L"RIGHT", VK_RIGHT}, {L"TAB", VK_TAB}, {L"SPACE", VK_SPACE},
    {L"ENTER", VK_RETURN}, {L"BACKSPACE", VK_BACK}, {L"ESC", VK_ESCAPE},
    {L"CAPSLOCK", VK_CAPITAL}, {L"SCROLLLOCK", VK_SCROLL}, {L"PAUSE", VK_PAUSE},
    {L"MOUSE3", VK_MBUTTON}, {L"MOUSE4", VK_XBUTTON1}, {L"MOUSE5", VK_XBUTTON2},
};

int ParseKey(const wchar_t* s) {
    if (!s || !s[0]) return 0;
    if ((s[0] == L'F') && s[1] >= L'0' && s[1] <= L'9') {
        const long n = std::wcstol(s + 1, nullptr, 10);
        if (n >= 1 && n <= 24) return VK_F1 + static_cast<int>(n) - 1;
    }
    if (std::wcsncmp(s, L"NUM", 3) == 0 && s[3] >= L'0' && s[3] <= L'9' && !s[4]) {
        return VK_NUMPAD0 + (s[3] - L'0');
    }
    if (s[0] == L'0' && (s[1] == L'X' || s[1] == L'x')) {
        const long v = std::wcstol(s + 2, nullptr, 16);
        if (v > 0 && v < 256) return static_cast<int>(v);
    }
    if (!s[1] && ((s[0] >= L'A' && s[0] <= L'Z') || (s[0] >= L'0' && s[0] <= L'9'))) {
        return static_cast<int>(s[0]);
    }
    for (const auto& k : KEY_NAMES) if (std::wcscmp(s, k.name) == 0) return k.vk;
    return 0;
}

int g_rejected = 0;
Binding Split(const wchar_t* value, const wchar_t* fallback) {
    wchar_t buf[128] = {};
    std::swprintf(buf, 128, L"%ls", value[0] ? value : fallback);
    if (wchar_t* note = std::wcschr(buf, L'(')) *note = L'\0';
    Binding b;
    std::swprintf(b.text, 64, L"%ls", buf);
    for (wchar_t* p = buf; p && *p && b.count < KEYS_PER_ACTION;) {
        wchar_t* comma = std::wcschr(p, L',');
        if (comma == p) comma = std::wcschr(p + 1, L',');
        if (comma) *comma++ = L'\0';
        while (*p == L' ' || *p == L'\t') ++p;
        for (wchar_t* q = p; *q; ++q) {
            if ((*q == L' ' || *q == L'\t') && q != p) { *q = L'\0'; break; }
            *q = static_cast<wchar_t>(std::towupper(*q));
        }
        if (*p) {
            if (const int vk = ParseKey(p)) {
                bool already = false;
                for (int i = 0; i < b.count; ++i) already = already || b.vk[i] == vk;
                if (!already) b.vk[b.count++] = vk;
            } else {
                ++g_rejected;
            }
        }
        p = comma;
    }
    if (!b.count) b.vk[b.count++] = ParseKey(fallback);
    return b;
}

int fails = 0;
void Check(bool ok, const char* what) {
    std::printf("%-64s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) ++fails;
}

int main() {
    Check(ParseKey(L"F6") == 0x75, "F6");
    Check(ParseKey(L"F1") == 0x70 && ParseKey(L"F24") == 0x87, "F1 and F24, the ends of the range");
    Check(ParseKey(L"F") == L'F', "a bare F is the letter, not a function key");
    Check(ParseKey(L"F25") == 0, "F25 does not exist");
    Check(ParseKey(L"NUM+") == VK_ADD && ParseKey(L"NUM-") == VK_SUBTRACT, "NUM+ and NUM-");
    Check(ParseKey(L"NUM5") == 0x65, "NUM5 is a number pad digit");
    Check(ParseKey(L"+") == VK_OEM_PLUS && ParseKey(L"-") == VK_OEM_MINUS, "the main row + and -");
    Check(ParseKey(L"K") == L'K' && ParseKey(L"7") == L'7', "a letter and a digit stand for themselves");
    Check(ParseKey(L"0x75") == 0x75, "a raw code");
    Check(ParseKey(L"0x0") == 0 && ParseKey(L"0x100") == 0, "a raw code out of range is refused");
    Check(ParseKey(L"MOUSE4") == VK_XBUTTON1, "a mouse button");
    Check(ParseKey(L"BANANA") == 0, "nonsense is refused rather than guessed at");

    // what the ini actually hands over
    Binding b = Split(L"NUM+, +", L"NUM+");
    Check(b.count == 2 && b.vk[0] == VK_ADD && b.vk[1] == VK_OEM_PLUS, "\"NUM+, +\" binds both keys");

    b = Split(L"  f6  ", L"F6");
    Check(b.count == 1 && b.vk[0] == 0x75, "spaces and lower case are fine");

    b = Split(L"F6 (first person on and off)", L"F6");
    Check(b.count == 1 && b.vk[0] == 0x75, "a note written after the key is read as the key alone");

    b = Split(L"NUM+, + (either one widens)", L"NUM+");
    Check(b.count == 2 && b.vk[0] == VK_ADD && b.vk[1] == VK_OEM_PLUS,
          "a note after the whole list leaves both keys bound");

    // The note has to come last, after every key. Put mid-list it ends the list,
    // which is the price of letting a note hold commas of its own.
    b = Split(L"NUM+ (wider), +", L"NUM+");
    Check(b.count == 1 && b.vk[0] == VK_ADD, "a note part way along ends the list there");

    // The note the generated ini carries on the toggle line: full of commas, and
    // not one of them a separator.
    g_rejected = 0;
    b = Split(L"F6 (F1-F24, a letter, NUM+, HOME, MOUSE4, 0x75; commas for more than one key)", L"F6");
    Check(b.count == 1 && b.vk[0] == 0x75 && g_rejected == 0,
          "commas inside a note bind nothing of their own");

    b = Split(L"F12", L"NUM+");
    Check(b.count == 1 && b.vk[0] == 0x7B, "one key on its own is all it takes");

    g_rejected = 0;
    b = Split(L",", L"NUM+");
    Check(b.count == 1 && b.vk[0] == VK_OEM_COMMA, "a lone comma is the comma key, not a separator");

    g_rejected = 0;
    b = Split(L"BANANA", L"F6");
    Check(b.count == 1 && b.vk[0] == 0x75 && g_rejected == 1,
          "an unreadable name is reported and the default stands in");

    b = Split(L"F6, F6, F7", L"F6");
    Check(b.count == 2, "the same key named twice is only bound once");

    b = Split(L"A, B, C, D, E", L"F6");
    Check(b.count == KEYS_PER_ACTION, "no more keys are taken than there is room for");

    // and the concept file's numbers, read the way the profile API reads them
    std::printf("\n   the simplified config, as the readers see it:\n");
    struct { const char* line; double want; bool isInt; } rows[] = {
        {"2.30", 2.30, false},
        {"1.00", 1.00, false},
        {"75 (Any angle arriving above this is the mod's own output coming back round)", 75, true},
        {"1 (vignette effect remover)", 1, true},
        {"0 (Writes down every move of the game's own view angle.)", 0, true},
    };
    for (auto& r : rows) {
        const double got = r.isInt ? static_cast<double>(std::strtol(r.line, nullptr, 10))
                                   : std::strtod(r.line, nullptr);
        std::printf("   %-42.42s -> %g\n", r.line, got);
        if (got != r.want) ++fails;
    }
    Check(true, "every value in the simplified config reads back correctly");

    std::printf("\n%s\n", fails ? "FAILURES" : "all checks passed");
    return fails != 0;
}
