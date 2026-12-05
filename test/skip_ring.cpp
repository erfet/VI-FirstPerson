// Checks the packing and the drain of the turned-away-angle ring.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

constexpr int SKIPS = 128;
std::atomic<std::uint64_t> g_skips[SKIPS];
std::atomic<std::uint64_t> g_skipAt{0};

void NoteSkip(float fov, float matched) {
    std::uint32_t a, b;
    std::memcpy(&a, &fov, 4);
    std::memcpy(&b, &matched, 4);
    g_skips[g_skipAt.fetch_add(1) % SKIPS].store((static_cast<std::uint64_t>(b) << 32) | a);
}

struct Out { float fov, matched; };

std::vector<Out> Drain(std::uint64_t& read, float& lastSkip, int& left, bool& lost, std::uint64_t& lostN) {
    std::vector<Out> out;
    const std::uint64_t at = g_skipAt.load();
    if (at - read > SKIPS) { lost = true; lostN = at - read - SKIPS; read = at - SKIPS; }
    while (read < at && left > 0) {
        const std::uint64_t p = g_skips[read++ % SKIPS].load();
        const auto lo = static_cast<std::uint32_t>(p);
        const auto hi = static_cast<std::uint32_t>(p >> 32);
        float fov, matched;
        std::memcpy(&fov, &lo, 4);
        std::memcpy(&matched, &hi, 4);
        if (std::fabs(fov - lastSkip) < 0.3f) continue;
        lastSkip = fov;
        out.push_back({fov, matched});
        --left;
    }
    return out;
}

int fails = 0;
void Check(bool ok, const char* what) {
    std::printf("%-58s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) ++fails;
}

int main() {
    std::uint64_t read = 0, lostN = 0;
    float lastSkip = 0.0f;
    int left = 600;
    bool lost = false;

    // values survive the round trip, both guard kinds
    NoteSkip(67.2f, 67.19f);
    NoteSkip(96.4f, 0.0f);
    auto got = Drain(read, lastSkip, left, lost, lostN);
    Check(got.size() == 2, "two events come back");
    Check(std::fabs(got[0].fov - 67.2f) < 1e-4 && std::fabs(got[0].matched - 67.19f) < 1e-4,
          "recent-guard event keeps both values");
    Check(got[1].matched == 0.0f && std::fabs(got[1].fov - 96.4f) < 1e-4, "ceiling event has no match value");
    Check(!lost, "nothing reported lost");

    // a camera sitting still writes the move onto that angle and nothing more
    for (int i = 0; i < 100; ++i) NoteSkip(67.2f, 67.19f);
    got = Drain(read, lastSkip, left, lost, lostN);
    Check(got.size() == 1, "a hundred repeats of one angle write a single line");

    // and a second drain of more of the same writes nothing at all
    for (int i = 0; i < 100; ++i) NoteSkip(67.2f, 67.19f);
    got = Drain(read, lastSkip, left, lost, lostN);
    Check(got.empty(), "an angle that has not moved writes nothing");

    // a real move is still written
    NoteSkip(50.8f, 50.79f);
    got = Drain(read, lastSkip, left, lost, lostN);
    Check(got.size() == 1 && std::fabs(got[0].fov - 50.8f) < 1e-4, "a changed angle gets through the dedupe");

    // overrun: the ring is smaller than the burst
    read = g_skipAt.load();
    for (int i = 0; i < SKIPS + 40; ++i) NoteSkip(10.0f + static_cast<float>(i), 1.0f);
    lost = false;
    got = Drain(read, lastSkip, left, lost, lostN);
    Check(lost && lostN == 40, "overrun is reported, with the right count");
    Check(got.size() == SKIPS, "the ring hands back exactly what it still holds");
    Check(std::fabs(got.front().fov - (10.0f + 40.0f)) < 1e-4, "the oldest kept entry is the right one");
    Check(read == g_skipAt.load(), "the read cursor ends level with the write cursor");

    // the budget is respected
    left = 3;
    read = g_skipAt.load();
    for (int i = 0; i < 20; ++i) NoteSkip(200.0f + static_cast<float>(i), 1.0f);
    got = Drain(read, lastSkip, left, lost, lostN);
    Check(got.size() == 3 && left == 0, "the line budget stops the drain");

    std::printf("\n%s\n", fails ? "FAILURES" : "all checks passed");
    return fails != 0;
}
