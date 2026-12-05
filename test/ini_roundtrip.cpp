// Models the key press -> ini -> re-read round trip with the profile API's
// cached copy lagging behind, and with the float drift the old code carried.
#include <cmath>
#include <cstdio>
#include <string>
#include <algorithm>

constexpr float FOV_MIN = 1.0f, FOV_MAX = 3.0f;

// A file that answers from a copy one write behind, as the profile API does
// until it is told to flush, and that can be caught mid-write with nothing in it.
struct FakeIni {
    std::string live = "1.40", cached = "1.40";
    bool flushes = false;
    int blankEvery = 0, writes = 0;
    void Write(float v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.2f", v);
        cached = live;            // the reader is still on the previous copy
        live = buf;
        ++writes;
        if (flushes) cached = live;
    }
    // Returns the empty string now and then, standing in for a read that lands
    // while the file is being rewritten.
    std::string Read() {
        if (blankEvery && writes && writes % blankEvery == 0) return "";
        return cached;
    }
};

float OnGrid(float v) { return std::round(v * 100.0f) / 100.0f; }

struct Run {
    float scale;      // where the multiplier ended up
    int clobbers;     // how often the re-read took a key press back
};

// `newWay` switches on all four changes at once: the grid, the flush, the
// fallback to what is running, and comparing the file against itself.
Run Tap(const int* taps, int n, bool newWay) {
    FakeIni ini;
    ini.flushes = newWay;
    ini.blankEvery = 7;
    float v = 1.40f, onDisk = 1.40f;
    int clobbers = 0;
    for (int tick = 0; tick < n; ++tick) {
        if (taps[tick]) {
            v = std::clamp(v + 0.1f * static_cast<float>(taps[tick]), FOV_MIN, FOV_MAX);
            if (newWay) v = OnGrid(v);
            ini.Write(v);
            if (newWay) onDisk = v;
        }
        if (tick % 8 == 7) {                       // the periodic re-read
            const std::string s = ini.Read();
            const float fallback = newWay ? v : 1.40f;   // old: the built-in default
            float read = fallback;
            if (!s.empty()) {
                const float parsed = std::stof(s);
                read = (parsed >= FOV_MIN && parsed <= FOV_MAX) ? parsed : fallback;
            }
            const float against = newWay ? onDisk : v;
            if (read != against) {
                if (std::fabs(read - v) > 0.001f) ++clobbers;
                v = read;
                onDisk = read;
            }
        }
    }
    return {v, clobbers};
}

int fails = 0;
void Check(bool ok, const char* what) {
    std::printf("%-62s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) ++fails;
}

int main() {
    // + tapped on sixteen ticks running, which is about a second of nudging
    int taps[64] = {};
    for (int i = 0; i < 16; ++i) taps[i * 2] = 1;
    const float want = 1.40f + 0.1f * 16;   // clamped at 3.00, so 3.00 is the answer
    const float target = std::min(want, FOV_MAX);

    const Run before = Tap(taps, 64, false);
    const Run after = Tap(taps, 64, true);
    std::printf("   sixteen taps on + from x1.40 should reach x%.2f\n", target);
    std::printf("   old way: x%.2f, the re-read took a press back %d times\n", before.scale, before.clobbers);
    std::printf("   new way: x%.2f, %d times\n\n", after.scale, after.clobbers);

    Check(before.clobbers > 0, "the old round trip really does take key presses back");
    Check(std::fabs(before.scale - target) > 0.05f, "and leaves the multiplier somewhere it should not be");
    Check(after.clobbers == 0, "the new one never takes a key press back");
    Check(std::fabs(after.scale - target) < 0.001f, "and lands exactly on target");

    // a hand edit of the file must still win
    {
        FakeIni ini;
        ini.flushes = true;
        float v = 1.40f, onDisk = 1.40f;
        ini.live = ini.cached = "2.20";          // somebody edits the file
        const float read = std::stof(ini.Read());
        if (read != onDisk) { v = read; onDisk = read; }
        Check(std::fabs(v - 2.20f) < 0.001f, "a hand edit of the ini is still picked up");
    }

    // and the grid keeps memory and file in step over a long run
    {
        float v = 1.0f;
        for (int i = 0; i < 20; ++i) v = OnGrid(std::clamp(v + 0.1f, FOV_MIN, FOV_MAX));
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.2f", v);
        Check(std::stof(buf) == v, "after twenty steps the file and the multiplier still agree");
    }

    std::printf("\n%s\n", fails ? "FAILURES" : "all checks passed");
    return fails != 0;
}
