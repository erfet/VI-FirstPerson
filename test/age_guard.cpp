// The two failure modes the guard has to cover at once:
//   * an echo of our own output, back a frame later, under a multiplier that has
//     moved on since - must be recognised, or it is widened twice and sticks
//   * a slide-time output still sitting in the array seconds later - must be
//     forgotten, or it turns away an angle the game really did ask for
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <iterator>

constexpr int RECENT = 128;
constexpr float RECENT_SLACK = 0.25f;
constexpr std::uint32_t RECENT_AGE = 40;
constexpr float CEILING = 75.0f;

std::uint64_t g_recent[RECENT];
std::uint32_t g_recentAt = 0;
std::uint32_t g_tick = 0;
float g_scale = 1.0f;

// 0 = tagged by age (this build), 1 = tagged by multiplier (0.10.0),
// 2 = untagged (0.9.0)
int g_mode = 0;
float g_entryScale[RECENT];

std::uint64_t Pack(float f, std::uint32_t t) {
    std::uint32_t b;
    std::memcpy(&b, &f, 4);
    return (static_cast<std::uint64_t>(t) << 32) | b;
}
void Unpack(std::uint64_t p, float& f, std::uint32_t& t) {
    const auto lo = static_cast<std::uint32_t>(p);
    std::memcpy(&f, &lo, 4);
    t = static_cast<std::uint32_t>(p >> 32);
}
float Widen(float d, float s) {
    const double h = d * 3.14159265358979 / 360.0;
    return static_cast<float>(std::atan(std::tan(h) * s) * 360.0 / 3.14159265358979);
}

float Filter(float fov) {
    const float s = g_scale;
    if (s == 1.0f || !(fov > 1.0f && fov < 170.0f)) return fov;
    if (fov > CEILING) return fov;
    for (int i = 0; i < RECENT; ++i) {
        if (!g_recent[i]) continue;
        float prev;
        std::uint32_t when;
        Unpack(g_recent[i], prev, when);
        if (g_mode == 0 && g_tick - when > RECENT_AGE) continue;
        if (g_mode == 1 && g_entryScale[i] != s) continue;
        if (prev > 0.0f && std::fabs(prev - fov) <= RECENT_SLACK) return fov;
    }
    const float out = Widen(fov, s);
    const int at = g_recentAt++ % RECENT;
    g_recent[at] = Pack(out, g_tick);
    g_entryScale[at] = s;
    return out;
}

void Reset(int mode) {
    std::fill(std::begin(g_recent), std::end(g_recent), 0ull);
    std::fill(std::begin(g_entryScale), std::end(g_entryScale), 0.0f);
    g_recentAt = 0;
    g_tick = 0;
    g_scale = 1.0f;
    g_mode = mode;
}

// Slides the multiplier up to `target` in 0.08 steps, one per tick, asking for
// `base` every tick on the way. Returns the width the last tick put on screen.
float Slide(float target, float base) {
    float shown = base;
    while (g_scale < target - 1e-6f) {
        ++g_tick;
        g_scale = std::fmin(target, g_scale + 0.08f);
        shown = Filter(base);
    }
    return shown;
}
void Wait(int ticks) { g_tick += static_cast<std::uint32_t>(ticks); }

int fails = 0;
void Check(bool ok, const char* what) {
    std::printf("%-66s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) ++fails;
}

int main() {
    const char* names[] = {"this build, tagged by age", "0.10.0, tagged by multiplier", "0.9.0, untagged"};
    // Only the age tag is meant to pass both rows.
    const bool wantEcho[] = {true, false, true};
    const bool wantWiden[] = {true, true, false};
    for (int mode = 0; mode < 3; ++mode) {
        std::printf("--- %s ---\n", names[mode]);

        // the echo: a frame after the slide settles, an intermediate comes back
        Reset(mode);
        Slide(1.6f, 54.0f);
        const float mid = Widen(54.0f, 1.16f);   // an output from early in the slide, under the ceiling
        Wait(6);                                 // a frame at ~20 fps is about six ticks
        const float back = Filter(mid);
        const bool echoHeld = std::fabs(back - mid) < 0.01f;
        std::printf("   an echo of %.1f deg comes back -> %.1f deg%s\n", mid, back,
                    (!echoHeld && back > CEILING) ? "  (over the ceiling: it would stick here)" : "");
        Check(echoHeld == wantEcho[mode], "the echo is left alone");

        // the stale entry: the same output, but seconds later
        Reset(mode);
        Slide(1.4f, 44.1f);
        float stale = 0.0f;
        for (int i = 0; i < RECENT; ++i) {
            if (!g_recent[i]) continue;
            float f; std::uint32_t t;
            Unpack(g_recent[i], f, t);
            if (f > 46.0f && f < 52.0f) stale = f;   // one that sits where real angles live
        }
        Wait(250);                                   // two seconds later, the player fires
        const float real = Filter(stale);
        const bool widened = std::fabs(real - Widen(stale, 1.4f)) < 0.01f;
        std::printf("   a real %.1f deg angle two seconds later -> %.1f deg%s\n", stale, real,
                    widened ? "" : "  (turned away: the lurch when firing)");
        Check(widened == wantWiden[mode], "a real angle is still widened seconds later");
        std::printf("\n");
    }

    // and the loop the guard is for is still broken: straight back, same tick
    Reset(0);
    g_scale = 1.4f;
    const float out = Filter(54.0f);
    Check(Filter(out) == out, "an output handed straight back is still turned away");
    Check(Filter(out + 0.1f) == out + 0.1f, "and so is the 0.1 deg drift the game adds");

    std::printf("\n%s\n", fails ? "FAILURES" : "all checks passed");
    return fails != 0;
}
