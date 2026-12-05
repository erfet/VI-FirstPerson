// VI-FirstPerson - a drop-in dxgi.dll for GTA VI (Xbox Series build 1.0.2.1)
// running on PC through any VIctory-family runtime (Darner, ReVIctory, VIctory,
// victory-amd, xmem forks). No ScriptHook VI, no patched victory.exe, no runtime
// adapter: the dll is loaded because the host asks Windows for dxgi.dll, and it
// forwards every DXGI export to the real one in System32.
//
// What it does, all of it by writing the game's own memory:
//   F6            first person on / off  (the game's built-in first-person mode)
//   = / numpad +  widen the view by 0.1 (up to 3.0x)
//   - / numpad -  narrow the view by 0.1
//   F7            write the camera fields to the log
//
// A short caption flashes over the game on F6 and on a FOV change, and the
// rendered view angle is written to the log every few seconds.
//
// The game's camera controller keeps the current view mode at +0x98 and the
// requested one at +0xA8. Its update function switches modes itself whenever the
// two differ, so first person needs nothing but writing 2 into +0xA8 every frame.
// The FOV is widened by hooking the store that copies a camera frame's FOV, and
// scaling tan(fov/2) so the picture zooms out evenly instead of stretching.
//
// Addresses, offsets and the hook technique come from ChuangHoward902's
// gta6-fov-wheel (MIT), which in turn credits ZiZc3 for finding that the game has
// a built-in first-person mode. This file is an independent reimplementation for
// a dxgi proxy host; see THIRD_PARTY.md.
//
// Story mode only, offline only. It writes to the game's memory and code.

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>

#ifndef VIFP_VERSION
#define VIFP_VERSION "0.1.0"
#endif

namespace {

// ---------------------------------------------------------------- build facts

// The Xbox Series build this mod knows. Every patch site is verified against the
// bytes below before anything is written, so another build is left untouched.
constexpr std::uint32_t TITLE_TIMESTAMP = 1794606036;
constexpr std::uint32_t TITLE_SIZE      = 0x0B06D000;

constexpr std::uintptr_t RVA_CALL_SITE        = 0x04224457;  // call camera_update
constexpr std::uintptr_t RVA_CAM_UPDATE       = 0x00AA00F0;  // camera_update(this)
constexpr std::uintptr_t RVA_FRAME_FOV_STORE  = 0x053AFAC5;  // vmovss [rcx+0x50], xmm0
constexpr std::uintptr_t RVA_FINAL_FOV_GETTER = 0x053D3CD0;  // reads the final frame's FOV

constexpr std::size_t OFF_MODE      = 0x98;  // current view mode (2 = first person)
constexpr std::size_t OFF_PREV_MODE = 0x9C;
constexpr std::size_t OFF_OVERRIDE  = 0xA4;  // one-frame request (-1 = none)
constexpr std::size_t OFF_REQUESTED = 0xA8;  // requested mode
constexpr int MODE_FIRST_PERSON = 2;

constexpr std::size_t FRAME_FOV_OFFSET = 0x50;
constexpr std::size_t STUB_SIZE = 25;
constexpr std::size_t CAVE_MIN  = 48;


// The lens multiplier the view is scaled by, in both the ini and the +/- keys.
// Past about 3.0 the picture barely opens up any further (tan scaling flattens
// out) while the edge stretch keeps growing, so that is where this stops.
constexpr float FOV_MIN = 1.0f;
constexpr float FOV_MAX = 3.0f;

// ------------------------------------------------------------------- platform

// 8- and 16-byte compare-exchange, for MSVC and for GCC/clang (MinGW needs -mcx16).
inline bool Cas64(volatile std::int64_t* p, std::int64_t expected, std::int64_t desired) {
#if defined(_MSC_VER)
    return _InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(p), desired, expected) == expected;
#else
    return __atomic_compare_exchange_n(p, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
#endif
}

inline bool Cas128(volatile void* p, const std::uint8_t expected[16], const std::uint8_t desired[16]) {
#if defined(_MSC_VER)
    LONG64 cmp[2];
    std::memcpy(cmp, expected, 16);
    LONG64 lo, hi;
    std::memcpy(&lo, desired, 8);
    std::memcpy(&hi, desired + 8, 8);
    return _InterlockedCompareExchange128(reinterpret_cast<volatile LONG64*>(p), hi, lo, cmp) != 0;
#else
    // cmpxchg16b: rdx:rax is what we expect to find, rcx:rbx what we write.
    // Emitted directly, because the generic 16-byte builtin becomes a libatomic
    // call that MinGW does not ship.
    std::uint64_t expLo, expHi, desLo, desHi;
    std::memcpy(&expLo, expected, 8);
    std::memcpy(&expHi, expected + 8, 8);
    std::memcpy(&desLo, desired, 8);
    std::memcpy(&desHi, desired + 8, 8);
    unsigned char ok = 0;
    __asm__ __volatile__("lock cmpxchg16b %[mem]\n\tsete %[ok]"
                         : [ok] "=q"(ok), "+a"(expLo), "+d"(expHi), [mem] "+m"(*reinterpret_cast<volatile char(*)[16]>(
                                                                        const_cast<void*>(p)))
                         : "b"(desLo), "c"(desHi)
                         : "cc", "memory");
    return ok != 0;
#endif
}

// ------------------------------------------------------------- safe reading

// Every read of the game's image and objects goes through ReadProcessMemory,
// which returns false instead of faulting. VIctory-NVIDIA forks reprotect pages
// on other threads while a scan runs, and a raw read there ends the process with
// 0xc0000005 - the same crash VI-Ultrawide had to fix for Darner.
bool ReadMem(std::uintptr_t addr, void* out, std::size_t size) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), out, size, &got) && got == size;
}

// ------------------------------------------------------------------ own paths

std::wstring NextToSelf(const wchar_t* name) {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&NextToSelf), &self);
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring p(path);
    const auto slash = p.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? std::wstring() : p.substr(0, slash + 1)) + name;
}

// ---------------------------------------------------------------------- state

std::atomic<std::uintptr_t> g_lastObject{0};   // the camera object, caught by the stub
std::atomic<const void*> g_finalFrame{nullptr};
std::atomic<const float*> g_finalFovAddr{nullptr};  // where the rendered view angle lives
std::atomic<float> g_rawFov{0.0f};  // what the game asked for, before any widening
std::atomic<float> g_fovScale{1.0f};
std::atomic<bool> g_wantFirstPerson{false};
std::atomic<bool> g_toggled{false};
std::atomic<bool> g_dumpNow{false};
std::atomic<int>  g_fovStep{0};

// FOVs this filter produced lately: a copy of an already widened frame is left alone.
// Angles this filter has handed out lately. The game copies a frame's FOV
// around and some of those copies come back through the same store, so without
// this the widened angle would be widened again, and again - the picture then
// flickers between two values. The match has to allow a little slack: the game
// returns 125.2 for an angle written as 125.1, most likely a trip through
// radians, and a bit-exact check misses that completely.
constexpr int RECENT = 128;
constexpr float RECENT_SLACK = 0.25f;  // degrees: the observed drift is 0.1
// How long an output of ours is still worth recognising. It has to outlast the
// frame an echo takes to come back round - a frame is some 50 ms at the rates in
// hand - and fall well short of the seconds between a key press and the next
// time the game moves its camera.
constexpr std::uint32_t RECENT_AGE = 40;  // ticks of 8 ms, so about 320 ms
// Each entry is the angle this filter handed back, with the tick it handed it
// back on. Age is what tells our own work from the game's, and nothing else can:
// by value alone an output of ours is an ordinary angle, and the multiplier it
// was made under says nothing either - it slides in steps of 0.08, so an echo
// arrives tagged with a multiplier that is already out of date, and tagging was
// how a slide-time output came to be widened a second time, landing in the
// eighties where the ceiling lets everything through and the view stuck fast.
std::atomic<std::uint64_t> g_recent[RECENT];
std::atomic<std::uint32_t> g_recentAt{0};
// Stepped on by the worker, once every tick. A counter rather than the clock:
// the filter runs on the render thread, where this is a single load.
std::atomic<std::uint32_t> g_tick{0};

std::uint64_t PackRecent(float fov, std::uint32_t tick) {
    std::uint32_t bits;
    std::memcpy(&bits, &fov, 4);
    return (static_cast<std::uint64_t>(tick) << 32) | bits;
}

void UnpackRecent(std::uint64_t packed, float& fov, std::uint32_t& tick) {
    const auto lo = static_cast<std::uint32_t>(packed);
    std::memcpy(&fov, &lo, 4);
    tick = static_cast<std::uint32_t>(packed >> 32);
}

// No camera of the game's own asks for more than this. Anything above it on the
// way in is this filter's own output coming back round, so it is left alone.
std::atomic<float> g_rawCeiling{75.0f};

// Diagnosis only. When an angle is turned away by one of the guards above the
// picture keeps whatever width it had, and a guard that turns away an angle the
// game really did ask for shows up as a one-frame lurch. The filter runs on the
// render thread, where writing to a file is out of the question, so a turned
// away angle is left here for the worker to write down. Each entry is one
// atomic: the angle in the low 32 bits, the recent output it matched in the
// high 32 (zero when it was the ceiling), so a line can never come out mixed
// from two events.
constexpr int SKIPS = 128;
std::atomic<bool> g_traceSkips{false};
std::atomic<std::uint64_t> g_skips[SKIPS];
std::atomic<std::uint64_t> g_skipAt{0};

void NoteSkip(float fov, float matched) {
    std::uint32_t a, b;
    std::memcpy(&a, &fov, 4);
    std::memcpy(&b, &matched, 4);
    const std::uint64_t packed = (static_cast<std::uint64_t>(b) << 32) | a;
    g_skips[g_skipAt.fetch_add(1, std::memory_order_relaxed) % SKIPS].store(packed,
                                                                           std::memory_order_relaxed);
}

void Log(const char* fmt, ...) {
    static std::wstring path = NextToSelf(L"vi-firstperson.log");
    char buf[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (FILE* f = _wfopen(path.c_str(), L"a")) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        std::fprintf(f, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, buf);
        std::fclose(f);
    }
}

// ------------------------------------------------------------------- FOV math

float WidenFov(float degrees, float scale) {
    const double half = degrees * 3.14159265358979 / 360.0;
    return static_cast<float>(std::atan(std::tan(half) * scale) * 360.0 / 3.14159265358979);
}

// Called from the hook on whatever thread copies a camera frame: the FOV in xmm0,
// the destination frame in rdx. Returns the FOV the game then stores.
extern "C" float FovFilter(float fov, const void* dst) {
    // Only the angle that goes to the screen. The game eases its camera towards
    // its target, starting each frame from whatever the frame it works on holds,
    // so a widened angle written into those working frames makes the next frame
    // ease from our own output and the view walks away by itself - worst while
    // firing, when the camera moves fastest. This one the game does not read back.
    if (dst != g_finalFrame.load(std::memory_order_relaxed)) return fov;
    const float s = g_fovScale.load(std::memory_order_relaxed);
    if (s == 1.0f || !(fov > 1.0f && fov < 170.0f)) return fov;
    // Wider than any camera of the game's own: our own output, back for a
    // second helping.
    if (fov > g_rawCeiling.load(std::memory_order_relaxed)) {
        if (g_traceSkips.load(std::memory_order_relaxed)) NoteSkip(fov, 0.0f);
        return fov;
    }
    const std::uint32_t now = g_tick.load(std::memory_order_relaxed);
    for (const auto& r : g_recent) {
        const std::uint64_t packed = r.load(std::memory_order_relaxed);
        if (!packed) continue;
        float prev;
        std::uint32_t when;
        UnpackRecent(packed, prev, when);
        if (now - when > RECENT_AGE) continue;  // too old to be an echo of ours
        if (prev > 0.0f && std::fabs(prev - fov) <= RECENT_SLACK) {  // already widened
            if (g_traceSkips.load(std::memory_order_relaxed)) NoteSkip(fov, prev);
            return fov;
        }
    }
    // Recorded only once an angle has passed every guard above, so the trace
    // shows what the game really asked for, not our own output coming back.
    g_rawFov.store(fov, std::memory_order_relaxed);
    const float out = WidenFov(fov, s);
    g_recent[g_recentAt.fetch_add(1, std::memory_order_relaxed) % RECENT].store(PackRecent(out, now),
                                                                               std::memory_order_relaxed);
    return out;
}

// ------------------------------------------------------- finding the game image

// Checks one address for the title's PE header. Used by both searches below.
bool IsTitleAt(std::uintptr_t base) {
    IMAGE_DOS_HEADER dos{};
    if (!ReadMem(base, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) return false;
    if (dos.e_lfanew <= 0 || dos.e_lfanew > 0x1000) return false;
    IMAGE_NT_HEADERS64 nt{};
    if (!ReadMem(base + dos.e_lfanew, &nt, sizeof(nt))) return false;
    return nt.Signature == IMAGE_NT_SIGNATURE && nt.FileHeader.TimeDateStamp == TITLE_TIMESTAMP &&
           nt.OptionalHeader.SizeOfImage == TITLE_SIZE;
}

// Hosts that load the title with their own loader rather than LoadLibrary - larp
// maps and relocates it by hand with MapViewOfFile3 - leave nothing in the module
// list, so the image is looked for by walking the address space instead. Only the
// start of each reservation is tested, which is where a mapped image's headers sit.
std::uintptr_t ScanForTitle() {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    auto at = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
    const auto end = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);
    MEMORY_BASIC_INFORMATION mbi{};
    while (at < end && VirtualQuery(reinterpret_cast<LPCVOID>(at), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const auto region = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const auto step = mbi.RegionSize ? mbi.RegionSize : si.dwPageSize;
        if (mbi.State == MEM_COMMIT && mbi.AllocationBase == mbi.BaseAddress &&
            !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && IsTitleAt(region)) {
            return region;
        }
        at = region + step;
    }
    return 0;
}

// VIctory and its forks map the title as a dll from their cache, under a name of
// their own, so it is found by its PE timestamp and size, never by file name.
std::uintptr_t FindTitleBase() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    std::uintptr_t found = 0;
    for (BOOL ok = Module32FirstW(snap, &me); ok && !found; ok = Module32NextW(snap, &me)) {
        if (me.modBaseSize != TITLE_SIZE) continue;
        const auto base = reinterpret_cast<std::uintptr_t>(me.modBaseAddr);
        if (IsTitleAt(base)) found = base;
    }
    CloseHandle(snap);
    return found;
}

// ----------------------------------------------------------- the camera capture

// A run of int3 padding in the game's .text with room for `need` bytes, searched
// forward from `from` so it stays within rel32 reach of it. The .text is read a
// page at a time with ReadProcessMemory, which cannot fault: on NVIDIA-tuned
// forks the host reprotects pages on other threads while this runs, and a raw
// read there takes the game down with 0xc0000005.
std::uint8_t* FindCave(std::uintptr_t base, std::uintptr_t from, std::size_t need = 0) {
    const std::size_t minRun = need ? need + 8 + 15 : CAVE_MIN;
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    if (!ReadMem(base, &dos, sizeof(dos)) || !ReadMem(base + dos.e_lfanew, &nt, sizeof(nt))) return nullptr;
    const auto first = base + dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                       nt.FileHeader.SizeOfOptionalHeader;
    for (unsigned i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER sec{};
        if (!ReadMem(first + i * sizeof(sec), &sec, sizeof(sec))) continue;
        if (std::memcmp(sec.Name, ".text", 5) != 0) continue;
        const std::uintptr_t lo = base + sec.VirtualAddress;
        const std::uintptr_t hi = lo + sec.Misc.VirtualSize;
        std::uintptr_t p = (from > lo && from < hi) ? from : lo;
        constexpr std::size_t CHUNK = 64 * 1024;
        std::vector<std::uint8_t> buf(CHUNK + minRun);
        while (p + minRun < hi) {
            const std::size_t want = static_cast<std::size_t>(std::min<std::uintptr_t>(CHUNK + minRun, hi - p));
            if (!ReadMem(p, buf.data(), want)) { p += CHUNK; continue; }
            for (std::size_t k = 0; k + minRun <= want; ++k) {
                if (buf[k] != 0xCC) continue;
                std::size_t n = 0;
                while (k + n < want && buf[k + n] == 0xCC) ++n;
                if (n >= minRun) {
                    // Leave the first 8 int3s alone (they may belong to the function
                    // before it), then align the stub to 16.
                    const std::uintptr_t at = p + k + 8;
                    return reinterpret_cast<std::uint8_t*>(at + ((16 - (at & 15)) & 15));
                }
                k += n;
            }
            p += CHUNK;
        }
    }
    return nullptr;
}

bool InstallCapture(std::uintptr_t base) {
    auto* site = reinterpret_cast<std::uint8_t*>(base + RVA_CALL_SITE);
    const std::uintptr_t target = base + RVA_CAM_UPDATE;

    std::uint8_t head[5] = {};
    if (!ReadMem(reinterpret_cast<std::uintptr_t>(site), head, sizeof(head))) {
        Log("capture: the call site cannot be read; nothing changed");
        return false;
    }
    std::int32_t rel;
    std::memcpy(&rel, head + 1, 4);
    if (head[0] != 0xE8 || reinterpret_cast<std::uintptr_t>(site) + 5 + rel != target) {
        Log("capture: call site does not match this build (%02X); nothing changed", head[0]);
        return false;
    }
    static const std::uint8_t prologue[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE};
    std::uint8_t got[sizeof(prologue)] = {};
    if (!ReadMem(target, got, sizeof(got)) || std::memcmp(got, prologue, sizeof(prologue)) != 0) {
        Log("capture: camera update does not match this build; nothing changed");
        return false;
    }

    std::uint8_t* c = FindCave(base, reinterpret_cast<std::uintptr_t>(site));
    if (!c) { Log("capture: no int3 padding found for the stub; nothing changed"); return false; }
    std::uint8_t free_[STUB_SIZE] = {};
    if (!ReadMem(reinterpret_cast<std::uintptr_t>(c), free_, STUB_SIZE)) return false;
    for (std::size_t i = 0; i < STUB_SIZE; ++i) {
        if (free_[i] != 0xCC) { Log("capture: padding at %p is not free; nothing changed", c); return false; }
    }

    // mov rax, &g_lastObject ; mov [rax], rcx ; mov rax, target ; jmp rax
    std::uint8_t code[STUB_SIZE];
    const auto slot = reinterpret_cast<std::uintptr_t>(&g_lastObject);
    code[0] = 0x48; code[1] = 0xB8; std::memcpy(code + 2, &slot, 8);
    code[10] = 0x48; code[11] = 0x89; code[12] = 0x08;
    code[13] = 0x48; code[14] = 0xB8; std::memcpy(code + 15, &target, 8);
    code[23] = 0xFF; code[24] = 0xE0;

    DWORD oldCave;
    if (!VirtualProtect(c, STUB_SIZE, PAGE_EXECUTE_READWRITE, &oldCave)) {
        Log("capture: VirtualProtect on the padding failed; nothing changed");
        return false;
    }
    std::memcpy(c, code, STUB_SIZE);
    VirtualProtect(c, STUB_SIZE, oldCave, &oldCave);
    FlushInstructionCache(GetCurrentProcess(), c, STUB_SIZE);

    const std::int64_t newRel64 = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(c)) -
                                  static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(site) + 5);
    if (newRel64 < INT32_MIN || newRel64 > INT32_MAX) { Log("capture: stub out of rel32 reach"); return false; }
    const auto newRel = static_cast<std::int32_t>(newRel64);

    // The rel32 starts on an 8-byte boundary, so it is swapped in with one atomic
    // 8-byte write and the game thread never sees half of it.
    auto* q = reinterpret_cast<volatile std::int64_t*>(site + 1);
    if ((reinterpret_cast<std::uintptr_t>(q) & 7) != 0) { Log("capture: call site not aligned"); return false; }
    DWORD old;
    if (!VirtualProtect(site, 16, PAGE_EXECUTE_READWRITE, &old)) { Log("capture: VirtualProtect failed"); return false; }
    for (;;) {
        const std::int64_t cur = *q;
        const std::int64_t next =
            (cur & ~static_cast<std::int64_t>(0xFFFFFFFF)) | static_cast<std::uint32_t>(newRel);
        if (Cas64(q, cur, next)) break;
    }
    VirtualProtect(site, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 16);
    Log("capture: installed (title %p, stub %p)", reinterpret_cast<void*>(base), c);
    return true;
}

// ------------------------------------------------------------- the FOV hook

// Address of the final rendered FOV in degrees, read out of the getter's own
// rip-relative load and checked against its bytes.
float* FindFinalFov(std::uintptr_t base) {
    const std::uintptr_t g = base + RVA_FINAL_FOV_GETTER;
    std::uint8_t b[9] = {};
    if (!ReadMem(g, b, sizeof(b))) return nullptr;
    static const std::uint8_t vmovss[] = {0xC5, 0xFA, 0x10, 0x05};
    if (std::memcmp(b, vmovss, sizeof(vmovss)) != 0 || b[8] != 0xC3) return nullptr;
    std::int32_t disp;
    std::memcpy(&disp, b + 4, 4);
    return reinterpret_cast<float*>(g + 8 + disp);
}

bool InstallFovHook(std::uintptr_t base, float* finalFov) {
    auto* site = reinterpret_cast<std::uint8_t*>(base + RVA_FRAME_FOV_STORE);
    static const std::uint8_t store[] = {0xC5, 0xFA, 0x11, 0x41, 0x50};  // vmovss [rcx+0x50], xmm0
    std::uint8_t got[sizeof(store)] = {};
    if (!ReadMem(reinterpret_cast<std::uintptr_t>(site), got, sizeof(got)) ||
        std::memcmp(got, store, sizeof(store)) != 0) {
        Log("fov: the frame FOV store does not match; FOV left alone");
        return false;
    }
    // The 5 bytes must sit inside one aligned 16-byte block, so they can be
    // swapped for the jump in a single 16-byte compare-exchange.
    const std::uintptr_t block = reinterpret_cast<std::uintptr_t>(site) & ~static_cast<std::uintptr_t>(15);
    if (reinterpret_cast<std::uintptr_t>(site) + sizeof(store) > block + 16) {
        Log("fov: the store crosses a 16-byte block; FOV left alone");
        return false;
    }

    // pushfq; save the volatile GPRs; align the stack; save xmm1-xmm5;
    // FovFilter(xmm0 = fov, rdx = rcx = destination frame) -> xmm0; restore;
    // run the original store; jump back.
    std::uint8_t code[160];
    std::size_t n = 0;
    auto put = [&](std::initializer_list<std::uint8_t> bytes) { for (auto b : bytes) code[n++] = b; };
    put({0x9C, 0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});
    put({0x55, 0x48, 0x89, 0xE5, 0x48, 0x83, 0xE4, 0xF0, 0x48, 0x83, 0xEC, 0x70});
    put({0xC5, 0xF8, 0x11, 0x4C, 0x24, 0x20, 0xC5, 0xF8, 0x11, 0x54, 0x24, 0x30, 0xC5, 0xF8, 0x11, 0x5C, 0x24, 0x40,
         0xC5, 0xF8, 0x11, 0x64, 0x24, 0x50, 0xC5, 0xF8, 0x11, 0x6C, 0x24, 0x60});
    put({0x48, 0x89, 0xCA, 0x48, 0xB8});
    const auto fn = reinterpret_cast<std::uintptr_t>(&FovFilter);
    std::memcpy(code + n, &fn, 8); n += 8;
    put({0xFF, 0xD0});
    put({0xC5, 0xF8, 0x10, 0x4C, 0x24, 0x20, 0xC5, 0xF8, 0x10, 0x54, 0x24, 0x30, 0xC5, 0xF8, 0x10, 0x5C, 0x24, 0x40,
         0xC5, 0xF8, 0x10, 0x64, 0x24, 0x50, 0xC5, 0xF8, 0x10, 0x6C, 0x24, 0x60});
    put({0x48, 0x89, 0xEC, 0x5D, 0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58, 0x9D});
    put({0xC5, 0xFA, 0x11, 0x41, 0x50});  // the original store
    put({0xFF, 0x25, 0, 0, 0, 0});        // jmp [rip+0] -> back into the game
    const std::uintptr_t ret = reinterpret_cast<std::uintptr_t>(site) + sizeof(store);
    std::memcpy(code + n, &ret, 8); n += 8;

    // The hook body lives in its own page (absolute jumps both ways); the game's
    // int3 padding only holds the 14-byte jump to it, in rel32 reach of the site.
    auto* body = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!body) { Log("fov: no memory for the hook; FOV left alone"); return false; }
    std::memcpy(body, code, n);
    DWORD old;
    VirtualProtect(body, 4096, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), body, n);

    std::uint8_t tramp[14] = {0xFF, 0x25, 0, 0, 0, 0};  // jmp [rip+0] -> body
    const auto bodyAddr = reinterpret_cast<std::uintptr_t>(body);
    std::memcpy(tramp + 6, &bodyAddr, 8);

    std::uint8_t* cave = FindCave(base, reinterpret_cast<std::uintptr_t>(site), sizeof(tramp));
    if (!cave) { Log("fov: no int3 padding for the hook; FOV left alone"); return false; }
    std::uint8_t free_[sizeof(tramp)] = {};
    if (!ReadMem(reinterpret_cast<std::uintptr_t>(cave), free_, sizeof(free_))) return false;
    for (std::size_t i = 0; i < sizeof(tramp); ++i) {
        if (free_[i] != 0xCC) { Log("fov: the padding is not free; FOV left alone"); return false; }
    }
    const std::int64_t into = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(cave)) -
                              static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(site) + 5);
    if (into < INT32_MIN || into > INT32_MAX) { Log("fov: the hook is out of reach; FOV left alone"); return false; }
    const auto into32 = static_cast<std::int32_t>(into);

    g_finalFrame = reinterpret_cast<const std::uint8_t*>(finalFov) - FRAME_FOV_OFFSET;

    if (!VirtualProtect(cave, sizeof(tramp), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(cave, tramp, sizeof(tramp));
    VirtualProtect(cave, sizeof(tramp), old, &old);
    FlushInstructionCache(GetCurrentProcess(), cave, sizeof(tramp));

    // Swap the vmovss for `jmp cave` with one 16-byte compare-exchange.
    if (!VirtualProtect(reinterpret_cast<void*>(block), 16, PAGE_EXECUTE_READWRITE, &old)) return false;
    const std::size_t at = reinterpret_cast<std::uintptr_t>(site) - block;
    for (;;) {
        alignas(16) std::uint8_t cur[16];
        std::memcpy(cur, reinterpret_cast<const void*>(block), 16);
        alignas(16) std::uint8_t next[16];
        std::memcpy(next, cur, 16);
        next[at] = 0xE9;
        std::memcpy(next + at + 1, &into32, 4);
        if (Cas128(reinterpret_cast<volatile void*>(block), cur, next)) break;
    }
    VirtualProtect(reinterpret_cast<void*>(block), 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 16);
    Log("fov: hook installed (final frame %p, jump %p, body %p)", g_finalFrame.load(), cave, body);
    return true;
}

// ------------------------------------------------------------- camera fields

template <class T> T Field(std::uintptr_t obj, std::size_t off) {
    T v{};
    ReadMem(obj + off, &v, sizeof(T));
    return v;
}
template <class T> void SetField(std::uintptr_t obj, std::size_t off, T v) {
    *reinterpret_cast<volatile T*>(obj + off) = v;
}

void Dump(std::uintptr_t obj, const char* why) {
    std::uint8_t raw[0x60] = {};
    ReadMem(obj + 0x90, raw, sizeof(raw));
    char hex[3 * 0x60 + 1] = {};
    for (int i = 0; i < 0x60; ++i) std::snprintf(hex + i * 3, 4, "%02X ", raw[i]);
    Log("%s: obj %p mode %d prev %d override %d requested %d | +0x90: %s", why, reinterpret_cast<void*>(obj),
        Field<std::int32_t>(obj, OFF_MODE), Field<std::int32_t>(obj, OFF_PREV_MODE),
        Field<std::int32_t>(obj, OFF_OVERRIDE), Field<std::int32_t>(obj, OFF_REQUESTED), hex);
}

// --------------------------------------------------------------- the ini file

struct Settings {
    float firstPerson = 1.4f;
    float thirdPerson = 1.0f;
};

float ReadScale(const std::wstring& ini, const wchar_t* key, float fallback) {
    wchar_t buf[32] = {};
    if (!GetPrivateProfileStringW(L"fov", key, L"", buf, 32, ini.c_str()) || !buf[0]) return fallback;
    const float v = static_cast<float>(std::wcstod(buf, nullptr));
    return (v >= FOV_MIN && v <= FOV_MAX) ? v : fallback;
}

// The file keeps two decimals, so the multiplier is held to the same grid. Left
// to drift, 1.4 + 0.1 + 0.1 comes out a hair above 1.60, the file says 1.60, and
// nothing ever compares equal again - which had the re-read below treating every
// pass as a fresh edit.
float OnGrid(float v) { return std::round(v * 100.0f) / 100.0f; }

void WriteScale(const std::wstring& ini, const wchar_t* key, float v) {
    wchar_t buf[32];
    std::swprintf(buf, 32, L"%.2f", v);
    WritePrivateProfileStringW(L"fov", key, buf, ini.c_str());
    // The profile API answers from a cached copy of a file it has only just
    // written. Without this a read moments later can hand back the old value.
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, ini.c_str());
}

// The default file is written out by hand rather than key by key: the profile
// API appends without blank lines or comments, which runs the sections together
// and leaves nobody any the wiser about what a key does. no_tearing is not
// written any more - the overlay drops the tearing flag per present instead -
// but it is still read, so a hand-added line keeps working.
const char* const DEFAULT_INI =
    "[fov]\r\n"
    "first_person = 1.40\r\n"
    "third_person = 1.00\r\n"
    "raw_ceiling = 75 (Any angle arriving above this is the mod's own output coming back round)\r\n"
    "\r\n"
    "[screen]\r\n"
    "no_dark_edges = 1 (vignette effect remover)\r\n"
    "\r\n"
    "[keys]\r\n"
    "toggle = F6 (F1-F24, a letter, NUM+, HOME, MOUSE4, 0x75; commas for more than one key)\r\n"
    "wider = NUM+\r\n"
    "narrower = NUM-\r\n"
    "start_in_first_person = 0\r\n"
    "\r\n"
    "[debug]\r\n"
    "camera = 1\r\n"
    "fov = 1\r\n"
    "overlay = 1\r\n"
    "trace_fov = 0 (Writes down every move of the game's own view angle)\r\n"
    "dump = F7 (writes the camera object to the log)\r\n";

void WriteDefaultIni(const std::wstring& ini) {
    const HANDLE h = CreateFileW(ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, DEFAULT_INI, static_cast<DWORD>(std::strlen(DEFAULT_INI)), &written, nullptr);
    CloseHandle(h);
}

// `current` is what is in force now, and is what an unreadable or missing key
// falls back to. Falling back to the built-in default instead meant a single
// unlucky read - the file is written on every key press, and the profile API is
// not above handing back nothing while that happens - snapped the view to x1.40.
Settings LoadSettings(const std::wstring& ini, Settings current = {}) {
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) WriteDefaultIni(ini);
    Settings s = current;
    s.firstPerson = ReadScale(ini, L"first_person", s.firstPerson);
    s.thirdPerson = ReadScale(ini, L"third_person", s.thirdPerson);
    return s;
}

// ---------------------------------------------------------------- dark edges

// The game draws a dark gradient over the top, bottom and sides of the picture.
// Its post-processing setup copies two gradient parameter blocks out of globals
// into the frame constants every frame; pointing those loads at a table of our
// own, which mirrors the globals with the strengths zeroed, takes the gradient
// away and leaves everything else the game computes untouched.
//
// Addresses and method from ChuangHoward902's no-dark-edges (MIT), which credits
// OverkillLabs3 for the research on a console build. Here it follows first
// person rather than running on its own.
namespace edges {

constexpr std::uintptr_t RVA_GLOBALS = 0x0AB49820;
constexpr std::size_t GLOBALS_SIZE = 0xA0;

struct Site {
    std::uintptr_t rva;
    std::uint8_t dispAt;
    std::uint8_t len;
    std::uintptr_t target;
};
constexpr Site SITES[] = {
    {0x0162FA9A, 4, 8, 0x0AB49830},   // vmovaps   xmm0, [block 1 + 4]
    {0x0162FAA2, 4, 8, 0x0AB4982C},   // vunpcklpd xmm1, xmm0, [block 1]
    {0x0162FAAF, 5, 10, 0x0AB49844},  // vinsertps xmm0, xmm0, [block 1 + 0x18]
    {0x0162FAC9, 4, 8, 0x0AB49848},   // vmovss    xmm0, [block 1 strength]
    {0x0162FADB, 4, 9, 0x0AB4984C},   // vshufps   xmm0, xmm0, [block 1 strength + 4]
    {0x0162FBB8, 4, 8, 0x0AB498A0},   // vmovss    xmm0, [block 2 strength]
    {0x0162FBC6, 4, 9, 0x0AB498A4},   // vshufps   xmm0, xmm0, [block 2 strength + 4]
};
constexpr struct { std::size_t off; float value; } OVERRIDES[] = {
    {0x0C, 1.1f},                              // block 1 edge level = its centre level
    {0x28, 0.0f}, {0x2C, 0.0f}, {0x30, 0.0f},  // block 1 strengths
    {0x80, 0.0f}, {0x84, 0.0f}, {0x88, 0.0f},  // block 2 strengths
};
constexpr std::size_t COUNT = sizeof(SITES) / sizeof(SITES[0]);

std::uintptr_t g_base = 0;
std::uint8_t* g_table = nullptr;
std::int32_t g_orig[COUNT] = {};
std::int32_t g_moved[COUNT] = {};
bool g_on = false;

// Four-byte displacements are written with the game's other threads paused, so
// none of them can execute an instruction while its bytes are half replaced.
void WriteDisps(const std::int32_t* values) {
    HANDLE threads[512];
    int count = 0;
    const DWORD self = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok && count < 512; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
            if (HANDLE t = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID)) {
                if (SuspendThread(t) != static_cast<DWORD>(-1)) {
                    threads[count++] = t;
                } else {
                    CloseHandle(t);
                }
            }
        }
        CloseHandle(snap);
    }
    for (std::size_t i = 0; i < COUNT; ++i) {
        auto* at = reinterpret_cast<std::uint8_t*>(g_base + SITES[i].rva + SITES[i].dispAt);
        DWORD old = 0;
        if (VirtualProtect(at, 4, PAGE_EXECUTE_READWRITE, &old)) {
            std::memcpy(at, &values[i], 4);
            VirtualProtect(at, 4, old, &old);
        }
    }
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    for (int i = 0; i < count; ++i) {
        ResumeThread(threads[i]);
        CloseHandle(threads[i]);
    }
}

// Mirrors the game's own values into the table each pass, with the gradient
// strengths zeroed, so anything else the game changes there still gets through.
void Refresh() {
    if (!g_on || !g_table) return;
    if (!ReadMem(g_base + RVA_GLOBALS, g_table, GLOBALS_SIZE)) return;
    for (const auto& o : OVERRIDES) std::memcpy(g_table + o.off, &o.value, 4);
}

bool Prepare(std::uintptr_t base) {
    for (std::size_t i = 0; i < COUNT; ++i) {
        const auto& s = SITES[i];
        const std::uintptr_t ins = base + s.rva;
        if (!ReadMem(ins + s.dispAt, &g_orig[i], 4)) return false;
        if (ins + s.len + g_orig[i] != base + s.target) {
            Log("edges: the gradient code does not match at RVA 0x%llX; the edges are left alone",
                static_cast<unsigned long long>(s.rva));
            return false;
        }
    }
    // The table has to be in rel32 reach of the code, so it goes just past the image.
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    for (std::uintptr_t p = base + TITLE_SIZE; p < base + 0x7F000000; p += si.dwAllocationGranularity) {
        if (void* m = VirtualAlloc(reinterpret_cast<void*>(p), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
            g_table = static_cast<std::uint8_t*>(m) + 0x20;  // keeps the 16-byte alignment the loads expect
            break;
        }
    }
    if (!g_table) {
        Log("edges: no memory near the game for the table; the edges are left alone");
        return false;
    }
    for (std::size_t i = 0; i < COUNT; ++i) {
        const auto& s = SITES[i];
        const std::uintptr_t next = base + s.rva + s.len;
        const std::uintptr_t to = reinterpret_cast<std::uintptr_t>(g_table) + (s.target - RVA_GLOBALS);
        const std::int64_t d = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(next);
        if (d < INT32_MIN || d > INT32_MAX) {
            Log("edges: the table is out of rel32 reach; the edges are left alone");
            return false;
        }
        g_moved[i] = static_cast<std::int32_t>(d);
    }
    g_base = base;
    Log("edges: ready (removed while first person is on)");
    return true;
}

void Set(bool on) {
    if (!g_base || on == g_on) return;
    if (on) {
        g_on = true;
        Refresh();
    }
    WriteDisps(on ? g_moved : g_orig);
    g_on = on;
    Log("edges: dark screen edges %s", on ? "removed" : "back to the game's");
}

}  // namespace edges

// -------------------------------------------------------------------- overlay

// A caption that flashes over the game for a moment whenever a key changes
// something. It is a layered, click-through, top-most window of our own, drawn
// with GDI into its own bitmap: it never touches the game's renderer, so it
// cannot upset D3D12 or cost a frame. The trade-off is that a layered window is
// invisible under exclusive fullscreen; borderless, which these runtimes use,
// is fine.
namespace toast {

constexpr int SHOW_MS = 1300;  // held fully visible
constexpr int FADE_MS = 500;   // then faded out over this

CRITICAL_SECTION g_lock;
wchar_t g_text[96] = {};
std::atomic<unsigned long long> g_until{0};
std::atomic<bool> g_dirty{false};
std::atomic<bool> g_ready{false};
std::atomic<bool> g_live{false};  // keep the angle on the caption up to date

// `text` is the fixed part. With withAngle the caption also carries the view
// angle the game is rendering right now, refreshed while the caption is up:
// the multiplier eases into place over a few frames, so reading it once at the
// key press would show the angle we are leaving, not the one we are going to.
// True from the moment a caption is asked for until a little after it has
// faded. The present hook reads this: while a caption is on screen the host's
// window is in the compositor's hands and a tearing present would be refused.
// The grace period covers the compositor handing the window back.
bool OnScreen() {
    const unsigned long long until = g_until.load();
    return until != 0 && GetTickCount64() < until + 700;
}

void Show(const wchar_t* text, bool withAngle) {
    if (!g_ready.load()) return;
    EnterCriticalSection(&g_lock);
    std::wcsncpy(g_text, text, 95);
    g_text[95] = L'\0';
    LeaveCriticalSection(&g_lock);
    g_live = withAngle;
    g_dirty = true;
    g_until = GetTickCount64() + SHOW_MS + FADE_MS;
}

struct Found { DWORD pid; HWND best; long long area; };

BOOL CALLBACK PickWindow(HWND h, LPARAM lp) {
    auto* f = reinterpret_cast<Found*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != f->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    RECT r{};
    if (!GetWindowRect(h, &r)) return TRUE;
    const long long area = static_cast<long long>(r.right - r.left) * (r.bottom - r.top);
    if (area > f->area) { f->area = area; f->best = h; }
    return TRUE;
}

// The game's own window, so the caption can sit over it rather than over the
// whole desktop. Falls back to the primary monitor before the window exists.
RECT HostRect() {
    Found f{GetCurrentProcessId(), nullptr, 0};
    EnumWindows(&PickWindow, reinterpret_cast<LPARAM>(&f));
    RECT r{};
    if (f.best && GetWindowRect(f.best, &r) && r.right > r.left) return r;
    r = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    return r;
}

// The caption is drawn once per message and kept, so fading it out costs only
// an UpdateLayeredWindow call per frame instead of re-rendering the glyphs.
struct Canvas {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HBITMAP oldBmp = nullptr;
    int w = 0;
    int h = 0;
};
Canvas g_canvas;

void Free(Canvas& c) {
    if (c.dc) {
        if (c.oldBmp) SelectObject(c.dc, c.oldBmp);
        DeleteDC(c.dc);
    }
    if (c.bmp) DeleteObject(c.bmp);
    c = Canvas{};
}

// The host window, re-read when a new caption appears rather than every frame,
// since the game's window does not move while a caption is up.
RECT g_host{};

// The horizontal view angle the game is rendering, in whole degrees, worked out
// from the window's real shape instead of assuming 16:9. Returns 0 when there
// is nothing sensible to show.
int HorizontalDeg() {
    const float* src = g_finalFovAddr.load();
    if (!src) return 0;
    float vert = 0.0f;
    if (!ReadMem(reinterpret_cast<std::uintptr_t>(src), &vert, sizeof(vert))) return 0;
    if (!(vert > 1.0f && vert < 175.0f)) return 0;
    double aspect = 16.0 / 9.0;
    const double w = g_host.right - g_host.left;
    const double h = g_host.bottom - g_host.top;
    if (w > 0 && h > 0) {
        const double a = w / h;
        if (a > 0.5 && a < 6.0) aspect = a;
    }
    const double half = vert * 3.14159265358979 / 360.0;
    return static_cast<int>(std::lround(2.0 * std::atan(std::tan(half) * aspect) * 180.0 / 3.14159265358979));
}

// White text with a soft dark halo, so it reads over any scene. GDI leaves the
// alpha channel at zero, so the glyphs are drawn twice into two scratch
// bitmaps - once spread out for the halo, once in place for the text - and the
// two coverage masks are combined into the premultiplied image the layered
// window wants.
bool Build(const wchar_t* text) {
    Free(g_canvas);
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    HFONT font = CreateFontW(-30, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, VARIABLE_PITCH, L"Segoe UI");
    auto* oldFont = static_cast<HFONT>(SelectObject(dc, font));

    RECT calc{0, 0, 0, 0};
    DrawTextW(dc, text, -1, &calc, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    constexpr int HALO = 3;
    constexpr int PAD = 6;
    const int w = calc.right + 2 * (HALO + PAD);
    const int h = calc.bottom + 2 * (HALO + PAD);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* textBits = nullptr;
    void* haloBits = nullptr;
    HBITMAP textBmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &textBits, nullptr, 0);
    HDC haloDc = CreateCompatibleDC(screen);
    HBITMAP haloBmp = CreateDIBSection(haloDc, &bmi, DIB_RGB_COLORS, &haloBits, nullptr, 0);
    if (!textBmp || !haloBmp) {
        if (textBmp) DeleteObject(textBmp);
        if (haloBmp) DeleteObject(haloBmp);
        SelectObject(dc, oldFont);
        DeleteObject(font);
        DeleteDC(haloDc);
        DeleteDC(dc);
        ReleaseDC(nullptr, screen);
        return false;
    }
    auto* oldText = static_cast<HBITMAP>(SelectObject(dc, textBmp));
    auto* oldHalo = static_cast<HBITMAP>(SelectObject(haloDc, haloBmp));
    auto* oldHaloFont = static_cast<HFONT>(SelectObject(haloDc, font));
    std::memset(textBits, 0, static_cast<std::size_t>(w) * h * 4);
    std::memset(haloBits, 0, static_cast<std::size_t>(w) * h * 4);

    SetBkMode(dc, TRANSPARENT);
    SetBkMode(haloDc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    SetTextColor(haloDc, RGB(255, 255, 255));

    RECT at{HALO + PAD, HALO + PAD, w - HALO - PAD, h - HALO - PAD};
    for (int dy = -HALO; dy <= HALO; ++dy) {
        for (int dx = -HALO; dx <= HALO; ++dx) {
            if (dx * dx + dy * dy > HALO * HALO) continue;
            RECT o{at.left + dx, at.top + dy, at.right + dx, at.bottom + dy};
            DrawTextW(haloDc, text, -1, &o, DT_SINGLELINE | DT_NOPREFIX);
        }
    }
    DrawTextW(dc, text, -1, &at, DT_SINGLELINE | DT_NOPREFIX);
    GdiFlush();

    auto* px = static_cast<std::uint8_t*>(textBits);
    const auto* hp = static_cast<const std::uint8_t*>(haloBits);
    for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
        const int t = px[i * 4];                   // glyph coverage
        const int halo = (hp[i * 4] * 200) / 255;  // the dark halo under it
        const int a = std::max(t, halo);
        px[i * 4 + 0] = static_cast<std::uint8_t>(t);  // premultiplied: white where the glyph is,
        px[i * 4 + 1] = static_cast<std::uint8_t>(t);  // black (but opaque) where only the halo is
        px[i * 4 + 2] = static_cast<std::uint8_t>(t);
        px[i * 4 + 3] = static_cast<std::uint8_t>(a);
    }

    // The halo bitmap and the font were only needed while drawing; the text
    // bitmap stays selected in its DC, ready to be blitted again while fading.
    SelectObject(haloDc, oldHaloFont);
    SelectObject(haloDc, oldHalo);
    SelectObject(dc, oldFont);
    DeleteObject(haloBmp);
    DeleteObject(font);
    DeleteDC(haloDc);
    ReleaseDC(nullptr, screen);

    g_canvas.dc = dc;
    g_canvas.bmp = textBmp;
    g_canvas.oldBmp = oldText;
    g_canvas.w = w;
    g_canvas.h = h;
    return true;
}

void Blit(HWND hwnd, int alpha) {
    if (!g_canvas.dc) return;
    HDC screen = GetDC(nullptr);
    const RECT& host = g_host;
    POINT dst{host.left + ((host.right - host.left) - g_canvas.w) / 2,
              host.top + static_cast<int>((host.bottom - host.top) * 0.78) - g_canvas.h / 2};
    SIZE size{g_canvas.w, g_canvas.h};
    POINT src{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, static_cast<BYTE>(std::clamp(alpha, 0, 255)), AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd, screen, &dst, &size, g_canvas.dc, &src, 0, &blend, ULW_ALPHA);
    ReleaseDC(nullptr, screen);
}

DWORD WINAPI Thread(LPVOID) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"VIFirstPersonToast";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { Log("overlay: the window could not be created; captions are off (the log still has everything)"); return 0; }
    // Deliberately left hidden until there is something to say. A visible
    // window over the game - even an empty one pixel across - takes the game
    // out of independent flip, and a host presenting with the tearing flag
    // then shows nothing at all.
    g_ready = true;
    Log("overlay: ready (a caption flashes on F6 and on a FOV change)");

    bool visible = false;
    int lastAlpha = -1;
    int shownDeg = -1;
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const unsigned long long now = GetTickCount64();
        const unsigned long long until = g_until.load();
        if (now < until) {
            const auto left = static_cast<int>(until - now);
            const int alpha = left >= FADE_MS ? 255 : std::clamp(left * 255 / FADE_MS, 0, 255);
            const bool fresh = g_dirty.exchange(false);
            if (fresh) g_host = HostRect();
            // While the caption is up the angle is re-read, so it follows the
            // multiplier easing into place instead of freezing on the old value.
            const int deg = g_live.load() ? HorizontalDeg() : 0;
            if (fresh || deg != shownDeg) {
                wchar_t prefix[96];
                EnterCriticalSection(&g_lock);
                std::wcsncpy(prefix, g_text, 96);
                LeaveCriticalSection(&g_lock);
                prefix[95] = L'\0';
                wchar_t line[128];
                if (deg > 0) {
                    std::swprintf(line, 128, L"%ls  ·  %d°", prefix, deg);
                } else {
                    std::swprintf(line, 128, L"%ls", prefix);
                }
                Build(line);
                shownDeg = deg;
                lastAlpha = -1;  // force one blit with the new bitmap
            }
            if (alpha != lastAlpha) {
                Blit(hwnd, alpha);
                lastAlpha = alpha;
            }
            if (!visible) { ShowWindow(hwnd, SW_SHOWNOACTIVATE); visible = true; }
        } else if (visible) {
            ShowWindow(hwnd, SW_HIDE);
            visible = false;
            lastAlpha = -1;
            shownDeg = -1;
        }
        Sleep(16);
    }
}

void Start() {
    InitializeCriticalSection(&g_lock);
    if (HANDLE t = CreateThread(nullptr, 0, &Thread, nullptr, 0, nullptr)) CloseHandle(t);
}

}  // namespace toast

// -------------------------------------------------------------------- hotkeys

// ------------------------------------------------------------------ key names

// Up to this many keys can work one action, so the usual pairs - the number pad
// and the main row - both do the same thing without the ini having to choose.
constexpr int KEYS_PER_ACTION = 4;

struct Binding {
    int vk[KEYS_PER_ACTION] = {};
    int count = 0;
    wchar_t text[64] = {};  // what the ini said, for the log
};

Binding g_keyToggle, g_keyWider, g_keyNarrower, g_keyDump;

struct KeyName { const wchar_t* name; int vk; };

// Only the names that cannot be worked out from their shape. Function keys,
// letters, digits, the number pad digits and raw codes are handled below.
constexpr KeyName KEY_NAMES[] = {
    {L"NUM+", VK_ADD},        {L"NUM-", VK_SUBTRACT},   {L"NUM*", VK_MULTIPLY},
    {L"NUM/", VK_DIVIDE},     {L"NUM.", VK_DECIMAL},
    {L"+", VK_OEM_PLUS},      {L"=", VK_OEM_PLUS},      {L"-", VK_OEM_MINUS},
    {L",", VK_OEM_COMMA},     {L".", VK_OEM_PERIOD},    {L"[", VK_OEM_4},
    {L"]", VK_OEM_6},         {L";", VK_OEM_1},         {L"'", VK_OEM_7},
    {L"/", VK_OEM_2},         {L"\\", VK_OEM_5},        {L"`", VK_OEM_3},
    {L"HOME", VK_HOME},       {L"END", VK_END},         {L"INSERT", VK_INSERT},
    {L"DELETE", VK_DELETE},   {L"PGUP", VK_PRIOR},      {L"PGDN", VK_NEXT},
    {L"UP", VK_UP},           {L"DOWN", VK_DOWN},       {L"LEFT", VK_LEFT},
    {L"RIGHT", VK_RIGHT},     {L"TAB", VK_TAB},         {L"SPACE", VK_SPACE},
    {L"ENTER", VK_RETURN},    {L"BACKSPACE", VK_BACK},  {L"ESC", VK_ESCAPE},
    {L"CAPSLOCK", VK_CAPITAL},{L"SCROLLLOCK", VK_SCROLL},{L"PAUSE", VK_PAUSE},
    {L"MOUSE3", VK_MBUTTON},  {L"MOUSE4", VK_XBUTTON1}, {L"MOUSE5", VK_XBUTTON2},
};

// Returns 0 for anything it does not recognise, so the caller can say so rather
// than leaving an action quietly dead.
int ParseKey(const wchar_t* s) {
    if (!s || !s[0]) return 0;
    // F1 to F24. A bare "F" falls through to the single-letter rule below.
    if ((s[0] == L'F') && s[1] >= L'0' && s[1] <= L'9') {
        const long n = std::wcstol(s + 1, nullptr, 10);
        if (n >= 1 && n <= 24) return VK_F1 + static_cast<int>(n) - 1;
    }
    // NUM0 to NUM9, the number pad digits
    if (std::wcsncmp(s, L"NUM", 3) == 0 && s[3] >= L'0' && s[3] <= L'9' && !s[4]) {
        return VK_NUMPAD0 + (s[3] - L'0');
    }
    // A raw code, so a key with no name here can still be asked for.
    if (s[0] == L'0' && (s[1] == L'X' || s[1] == L'x')) {
        const long v = std::wcstol(s + 2, nullptr, 16);
        if (v > 0 && v < 256) return static_cast<int>(v);
    }
    // One letter or digit stands for itself: the virtual key codes for those are
    // the characters themselves.
    if (!s[1] && ((s[0] >= L'A' && s[0] <= L'Z') || (s[0] >= L'0' && s[0] <= L'9'))) {
        return static_cast<int>(s[0]);
    }
    for (const auto& k : KEY_NAMES) {
        if (std::wcscmp(s, k.name) == 0) return k.vk;
    }
    return 0;
}

Binding ReadBinding(const std::wstring& ini, const wchar_t* section, const wchar_t* key,
                    const wchar_t* fallback) {
    wchar_t buf[128] = {};
    GetPrivateProfileStringW(section, key, fallback, buf, 128, ini.c_str());
    if (!buf[0]) std::swprintf(buf, 128, L"%ls", fallback);

    // A note written after the keys - "toggle = F6 (first person)" - is cut off
    // first of all. Done the other way round, a comma inside the note would be
    // read as a separator and the words after it bound as keys of their own.
    if (wchar_t* note = std::wcschr(buf, L'(')) *note = L'\0';

    Binding b;
    std::swprintf(b.text, 64, L"%ls", buf);
    for (wchar_t* p = buf; p && *p && b.count < KEYS_PER_ACTION;) {
        wchar_t* comma = std::wcschr(p, L',');
        // A comma at the very start is the comma key itself, not a separator.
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
                Log("keys: %ls = %ls is not a key name and is ignored", key, p);
            }
        }
        p = comma;
    }
    if (!b.count) {
        Log("keys: %ls has no key that can be read, falling back to %ls", key, fallback);
        b.vk[b.count++] = ParseKey(fallback);
        std::swprintf(b.text, 64, L"%ls", fallback);
    }
    return b;
}

void LoadKeys(const std::wstring& ini) {
    g_keyToggle = ReadBinding(ini, L"keys", L"toggle", L"F6");
    g_keyWider = ReadBinding(ini, L"keys", L"wider", L"NUM+");
    g_keyNarrower = ReadBinding(ini, L"keys", L"narrower", L"NUM-");
    g_keyDump = ReadBinding(ini, L"debug", L"dump", L"F7");
    Log("keys: toggle %ls, wider %ls, narrower %ls, dump %ls", g_keyToggle.text, g_keyWider.text,
        g_keyNarrower.text, g_keyDump.text);
}

// The host owns the keyboard, so the keys are polled instead of hooked: nothing
// is installed in the game's input path and nothing is swallowed from it.
void PollKeys() {
    static bool held[256] = {};
    auto edge = [&](int vk) {
        const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        const bool fired = down && !held[vk];
        held[vk] = down;
        return fired;
    };
    // Every key of a binding is polled, never short-circuited: `held` has to be
    // kept up to date for all of them or a key that was down when another fired
    // would never report an edge again.
    auto pressed = [&](const Binding& b) {
        bool any = false;
        for (int i = 0; i < b.count; ++i) {
            if (edge(b.vk[i])) any = true;
        }
        return any;
    };
    if (pressed(g_keyToggle)) { g_wantFirstPerson = !g_wantFirstPerson; g_toggled = true; }
    if (pressed(g_keyDump)) g_dumpNow = true;
    if (pressed(g_keyWider)) g_fovStep.fetch_add(1);
    if (pressed(g_keyNarrower)) g_fovStep.fetch_sub(1);
}

// ----------------------------------------------------------------- the worker

DWORD WINAPI Worker(LPVOID) {
    Log("VI-FirstPerson " VIFP_VERSION ": waiting for the game image (timestamp %u)", TITLE_TIMESTAMP);

    std::uintptr_t base = 0;
    const char* how = "";
    // The host unpacks and maps the title itself; on a cold cache that can take a
    // while, so this waits up to 30 minutes before giving up. The module list is
    // tried first because it is cheap; hosts with their own loader need the scan.
    for (int i = 0; i < 30 * 60 * 2 && !base; ++i) {
        if ((base = FindTitleBase())) {
            how = "module list";
        } else if ((base = ScanForTitle())) {
            how = "address-space scan";
        } else {
            Sleep(500);
        }
    }
    if (!base) {
        Log("the game image never appeared: either another build is running, or the host keeps it somewhere this "
            "cannot see. Nothing was changed.");
        return 0;
    }
    Log("game image found at %p (%s)", reinterpret_cast<void*>(base), how);

    const std::wstring ini = NextToSelf(L"vi-firstperson.ini");
    Settings fov = LoadSettings(ini);
    Settings onDisk = fov;  // the last thing the ini was seen to hold
    LoadKeys(ini);
    {
        const int ceiling = GetPrivateProfileIntW(L"fov", L"raw_ceiling", 75, ini.c_str());
        if (ceiling >= 40 && ceiling <= 170) g_rawCeiling = static_cast<float>(ceiling);
    }
    if (GetPrivateProfileIntW(L"keys", L"start_in_first_person", 0, ini.c_str()) != 0) g_wantFirstPerson = true;

    const bool partCamera = GetPrivateProfileIntW(L"debug", L"camera", 1, ini.c_str()) != 0;
    const bool partFov = GetPrivateProfileIntW(L"debug", L"fov", 1, ini.c_str()) != 0;
    const bool partOverlay = GetPrivateProfileIntW(L"debug", L"overlay", 1, ini.c_str()) != 0;
    Log("parts: camera %s, fov %s, overlay %s", partCamera ? "on" : "OFF", partFov ? "on" : "OFF",
        partOverlay ? "on" : "OFF");

    const bool haveCamera = partCamera && InstallCapture(base);
    if (!partCamera) Log("camera: off in the ini, the game's code is left alone here");

    float* const finalFov = partFov ? FindFinalFov(base) : nullptr;
    g_finalFovAddr = finalFov;  // the caption reads the angle from here too
    if (!partFov) {
        Log("fov: off in the ini, the game's code is left alone here");
    } else if (finalFov) {
        if (InstallFovHook(base, finalFov)) {
            Log("ready: %ls first person, %ls / %ls the view width. First person x%.2f, third person x%.2f "
                "(now %.1f deg)", g_keyToggle.text, g_keyWider.text, g_keyNarrower.text, fov.firstPerson,
                fov.thirdPerson, *finalFov);
        }
    } else {
        Log("the final FOV getter does not match; FOV left alone (first person still works)");
    }

    if (!haveCamera && !finalFov) {
        Log("nothing is installed: the dll only forwards DXGI from here on");
        return 0;
    }

    if (partOverlay) toast::Start();

    const bool wantNoEdges =
        haveCamera && GetPrivateProfileIntW(L"screen", L"no_dark_edges", 1, ini.c_str()) != 0 && edges::Prepare(base);

    constexpr int TRACE_LIMIT = 600;
    const bool traceFov = GetPrivateProfileIntW(L"debug", L"trace_fov", 0, ini.c_str()) != 0;
    int traceLeft = TRACE_LIMIT;
    float lastRaw = 0.0f;
    std::uint64_t skipRead = g_skipAt.load(std::memory_order_relaxed);
    float lastSkip = 0.0f;
    g_traceSkips = traceFov;
    if (traceFov) Log("trace: on - every change of the game's own view angle is written down, and every "
                      "angle a guard turns away");

    std::uintptr_t lastObj = 0;
    std::int32_t lastMode = -99, savedRequest = 0;
    bool holding = false;
    for (unsigned frame = 0;; ++frame) {
        g_tick.fetch_add(1, std::memory_order_relaxed);  // the clock the feedback guard ages by
        PollKeys();

        // The ini is re-read every few seconds so it can be edited while the game
        // runs. What it says is compared against the last thing the file was seen
        // to hold, not against what is in force: compared against the latter, a
        // value this very thread had just written was read back as somebody
        // else's edit and applied, taking a key press back with it.
        if (frame % 120 == 0) {
            const Settings next = LoadSettings(ini, fov);
            if (next.firstPerson != onDisk.firstPerson || next.thirdPerson != onDisk.thirdPerson) {
                fov = next;
                onDisk = next;
                Log("the ini was edited: first person x%.2f, third person x%.2f", fov.firstPerson,
                    fov.thirdPerson);
            }
        }

        if (const int steps = g_fovStep.exchange(0)) {
            const bool first = g_wantFirstPerson;
            float& v = first ? fov.firstPerson : fov.thirdPerson;
            const float before = v;
            v = OnGrid(std::clamp(v + 0.1f * steps, FOV_MIN, FOV_MAX));
            WriteScale(ini, first ? L"first_person" : L"third_person", v);
            onDisk = fov;  // this is now what the file holds, so the re-read leaves it be
            Log("%s FOV x%.2f", first ? "first person" : "third person", v);
            wchar_t caption[96];
            if (v == before && (v >= FOV_MAX || v <= FOV_MIN)) {
                std::swprintf(caption, 96, L"FOV %.2fx  ·  %ls", v, v >= FOV_MAX ? L"max" : L"min");
            } else {
                std::swprintf(caption, 96, L"FOV %.2fx", v);
            }
            toast::Show(caption, true);
        }

        const std::uintptr_t obj = g_lastObject.load();
        if (obj) {
            if (obj != lastObj) { Dump(obj, "camera object"); lastObj = obj; }

            const auto mode = Field<std::int32_t>(obj, OFF_MODE);
            // Which multiplier applies follows F6, not the camera's own mode.
            // The game drops into its built-in first person by itself - firing a
            // gun, the phone in a car - and reading the mode here made those
            // moments jump to the first-person multiplier and back.
            const float target = g_wantFirstPerson ? fov.firstPerson : fov.thirdPerson;
            const float now = g_fovScale.load();
            constexpr float step = 0.08f;  // ease between the two, so it never snaps
            g_fovScale = now < target ? std::min(target, now + step) : std::max(target, now - step);

            if (mode != lastMode) {
                Log("view mode %d (requested %d)", mode, Field<std::int32_t>(obj, OFF_REQUESTED));
                lastMode = mode;
            }
            if (g_dumpNow.exchange(false)) Dump(obj, "F7");
            if (g_toggled.exchange(false)) {
                const bool on = g_wantFirstPerson;
                Log("F6 -> %s", on ? "first person" : "back");
                toast::Show(on ? L"First person  ·  ON" : L"First person  ·  OFF", true);
            }

            // What the game actually renders, a few seconds apart. With the
            // multiplier at 1.00 this is the view's own angle; above it, the
            // base is what it was before the widening, so both are logged.
            if (finalFov && frame % 400 == 0) {
                float deg = 0.0f;
                if (ReadMem(reinterpret_cast<std::uintptr_t>(finalFov), &deg, sizeof(deg)) && deg > 1.0f &&
                    deg < 170.0f) {
                    const float s = g_fovScale.load();
                    const double half = deg * 3.14159265358979 / 360.0;
                    const double baseDeg = std::atan(std::tan(half) / (s > 0.01f ? s : 1.0f)) * 360.0 / 3.14159265358979;
                    const double horiz = 2.0 * std::atan(std::tan(half) * 16.0 / 9.0) * 180.0 / 3.14159265358979;
                    Log("%s: %.1f deg vertical (%.1f deg horizontal at 16:9) at x%.2f, base %.1f deg",
                        mode == MODE_FIRST_PERSON ? "first person" : "third person", deg, horiz, s, baseDeg);
                }
            }

            if (g_wantFirstPerson) {
                if (!holding) {
                    savedRequest = Field<std::int32_t>(obj, OFF_REQUESTED);
                    holding = true;
                    Dump(obj, "before first person");
                }
                if (Field<std::int32_t>(obj, OFF_REQUESTED) != MODE_FIRST_PERSON) {
                    SetField<std::int32_t>(obj, OFF_REQUESTED, MODE_FIRST_PERSON);
                }
            } else if (holding) {
                SetField<std::int32_t>(obj, OFF_REQUESTED, savedRequest == MODE_FIRST_PERSON ? 0 : savedRequest);
                holding = false;
                Log("request given back (%d)", savedRequest);
            }

            // Trace: every move of the game's own view angle, so it is clear
            // whether a jump comes from the game kicking the camera or from the
            // multiplier switching. Capped, so a forgotten trace cannot fill
            // the disk.
            if (traceFov && traceLeft > 0) {
                const float raw = g_rawFov.load();
                if (raw > 1.0f && std::fabs(raw - lastRaw) >= 0.3f) {
                    const float s = g_fovScale.load();
                    Log("trace: the game asked for %.1f deg (was %.1f), mode %d, x%.2f -> %.1f deg on screen", raw,
                        lastRaw, mode, s, WidenFov(raw, s));
                    lastRaw = raw;
                    if (--traceLeft == 0) Log("trace: that is %d lines, enough; set trace_fov = 0 when you are done",
                                              TRACE_LIMIT);
                }
            }

            // Angles the guards turned away. Drained every tick so a lurch that
            // lasts a single frame is still on the page afterwards. Repeats of
            // the same angle are left out: a camera sitting still would
            // otherwise write the same line a hundred times a second.
            if (traceFov && traceLeft > 0) {
                const std::uint64_t at = g_skipAt.load(std::memory_order_relaxed);
                if (at - skipRead > SKIPS) {
                    Log("trace: %llu turned away angles went past before they could be written down",
                        static_cast<unsigned long long>(at - skipRead - SKIPS));
                    skipRead = at - SKIPS;
                }
                const float s = g_fovScale.load();
                const float shown = g_finalFovAddr ? *g_finalFovAddr : 0.0f;
                while (skipRead < at && traceLeft > 0) {
                    const std::uint64_t packed = g_skips[skipRead++ % SKIPS].load(std::memory_order_relaxed);
                    const auto lo = static_cast<std::uint32_t>(packed);
                    const auto hi = static_cast<std::uint32_t>(packed >> 32);
                    float fov, matched;
                    std::memcpy(&fov, &lo, 4);
                    std::memcpy(&matched, &hi, 4);
                    if (std::fabs(fov - lastSkip) < 0.3f) continue;
                    lastSkip = fov;
                    if (matched == 0.0f) {
                        Log("trace: %.1f deg turned away, over the %.0f deg ceiling (on screen %.1f, x%.2f)", fov,
                            g_rawCeiling.load(), shown, s);
                    } else {
                        Log("trace: %.1f deg turned away as our own %.1f deg coming back - left at %.1f, would have "
                            "been %.1f (on screen %.1f, x%.2f)", fov, matched, fov, WidenFov(fov, s), shown, s);
                    }
                    if (--traceLeft == 0) Log("trace: that is %d lines, enough; set trace_fov = 0 when you are done",
                                              TRACE_LIMIT);
                }
            }

            // The dark edges follow first person: gone while it is on, back as
            // the game drew them the moment it is off.
            if (wantNoEdges) {
                edges::Set(g_wantFirstPerson);
                edges::Refresh();
            }
        }
        Sleep(8);  // ~120 Hz: fast enough to hold the request every frame, cheap
    }
}

}  // namespace

// ------------------------------------------------------------- the dxgi proxy

// This dll is named dxgi.dll so the host loads it; everything is forwarded to the
// real one in System32. A missing export returns E_FAIL instead of calling null.
namespace {
constexpr std::int32_t E_FAIL_ = static_cast<std::int32_t>(0x80004005);

FARPROC Real(const char* name) {
    static HMODULE lib = [] {
        wchar_t path[MAX_PATH] = {};
        const UINT n = GetSystemDirectoryW(path, MAX_PATH);
        std::wstring p(path, n);
        p += L"\\dxgi.dll";
        return LoadLibraryW(p.c_str());
    }();
    return lib ? GetProcAddress(lib, name) : nullptr;
}
}  // namespace

// ------------------------------------------------- telling the host no tearing

// larp presents with Present(0, DXGI_PRESENT_ALLOW_TEARING), a flag that is only
// valid while the window is in independent flip - which an always-on-top layered
// window (our caption) ends, because the desktop compositor takes the frame back.
// The present then fails with DXGI_ERROR_INVALID_CALL, larp only logs it, and the
// screen keeps the last picture: the white frame.
//
// larp asks this very dll for the factory and then asks the factory whether the
// system supports tearing:
//
//     let asked = factory.cast::<IDXGIFactory5>()
//         .and_then(|f| f.CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, ...));
//     TEARING.store(asked.is_ok() && tearing.as_bool(), ...);
//
// Answering "no tearing" to that one question makes the host build its swap chain
// without the flag and present with Present(0, 0), which the compositor accepts -
// so the caption works. The cost is variable refresh (G-SYNC/FreeSync), which the
// same flag carries, hence the ini switch rather than always doing it.
namespace tearing {

constexpr std::uint32_t FEATURE_PRESENT_ALLOW_TEARING = 0;
constexpr std::uint32_t PRESENT_ALLOW_TEARING = 0x0200;
constexpr std::size_t VT_CHECK_FEATURE_SUPPORT = 28;        // IDXGIFactory5's own first method
constexpr std::size_t VT_CREATE_SWAPCHAIN_FOR_HWND = 15;    // IDXGIFactory2
constexpr std::size_t VT_PRESENT = 8;                       // IDXGISwapChain

// {7632e1f5-ee65-4dca-87fd-84cd75f8838d} and {50c83a1c-e072-4c48-87b0-3630fa36a6d0}
constexpr GUID IID_FACTORY5 = {0x7632e1f5, 0xee65, 0x4dca, {0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d}};
constexpr GUID IID_FACTORY2 = {0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};

using CheckFeatureFn = std::int32_t(WINAPI*)(void*, std::uint32_t, void*, std::uint32_t);
using QueryFn = std::int32_t(WINAPI*)(void*, const GUID*, void**);
using ReleaseFn = std::uint32_t(WINAPI*)(void*);
using PresentFn = std::int32_t(WINAPI*)(void*, std::uint32_t, std::uint32_t);
using MakeSwapChainFn = std::int32_t(WINAPI*)(void*, void*, void*, const void*, const void*, void*, void**);

CheckFeatureFn g_realCheckFeature = nullptr;
PresentFn g_realPresent = nullptr;
MakeSwapChainFn g_realMakeSwapChain = nullptr;

// Replaces one method in a vtable the real dxgi owns, and hands back what was
// there. The table is shared by every object of that class, so each is done once.
void* SwapSlot(void* object, std::size_t index, void* replacement) {
    auto** vtbl = *reinterpret_cast<void***>(object);
    DWORD old = 0;
    if (!VirtualProtect(&vtbl[index], sizeof(void*), PAGE_READWRITE, &old)) return nullptr;
    void* was = vtbl[index];
    vtbl[index] = replacement;
    VirtualProtect(&vtbl[index], sizeof(void*), old, &old);
    return was;
}

// Every present goes through here. The tearing flag is dropped only while a
// caption is up, so variable refresh keeps working the rest of the time - which
// is all of it, apart from a second or so after a key press.
std::int32_t WINAPI Present(void* self, std::uint32_t interval, std::uint32_t flags) {
    if ((flags & PRESENT_ALLOW_TEARING) && toast::OnScreen()) flags &= ~PRESENT_ALLOW_TEARING;
    return g_realPresent(self, interval, flags);
}

void HookSwapChain(void* chain) {
    static std::atomic<bool> done{false};
    bool was = false;
    if (!chain || !done.compare_exchange_strong(was, true)) return;
    if (void* real = SwapSlot(chain, VT_PRESENT, reinterpret_cast<void*>(&Present))) {
        g_realPresent = reinterpret_cast<PresentFn>(real);
        Log("tearing: the swap chain's Present is hooked - the tearing flag is dropped only while a caption shows, "
            "so variable refresh is kept otherwise");
    } else {
        done = false;
        Log("tearing: the swap chain's method table could not be made writable; a caption may freeze the picture");
    }
}

std::int32_t WINAPI MakeSwapChain(void* self, void* device, void* window, const void* desc, const void* fullscreen,
                                  void* output, void** out) {
    const std::int32_t hr = g_realMakeSwapChain(self, device, window, desc, fullscreen, output, out);
    if (hr == 0 && out && *out) HookSwapChain(*out);
    return hr;
}

std::int32_t WINAPI CheckFeature(void* self, std::uint32_t feature, void* data, std::uint32_t size) {
    if (feature == FEATURE_PRESENT_ALLOW_TEARING && data && size >= sizeof(std::int32_t)) {
        *static_cast<std::int32_t*>(data) = 0;  // BOOL FALSE: no tearing here
        return 0;                               // S_OK
    }
    return g_realCheckFeature ? g_realCheckFeature(self, feature, data, size) : E_FAIL_;
}

bool Wanted() {
    static const bool want = [] {
        const std::wstring ini = NextToSelf(L"vi-firstperson.ini");
        return GetPrivateProfileIntW(L"debug", L"no_tearing", 0, ini.c_str()) != 0;
    }();
    return want;
}

// Asks the factory for one of its interfaces; the caller releases what it gets.
void* As(void* object, const GUID& iid) {
    auto** unknown = *reinterpret_cast<void***>(object);
    void* got = nullptr;
    if (reinterpret_cast<QueryFn>(unknown[0])(object, &iid, &got) != 0) return nullptr;
    return got;
}

void Release(void* object) {
    if (object) reinterpret_cast<ReleaseFn>((*reinterpret_cast<void***>(object))[2])(object);
}

// Called with every factory this dll hands out. Normally it only arranges to see
// the swap chain, so the tearing flag can be dropped per present. With
// no_tearing = 1 it also tells the host the system has no tearing at all, which
// is the blunt fallback for a host that makes its swap chain some other way.
void Suppress(void** out) {
    static std::atomic<bool> hookedMaker{false};
    static std::atomic<bool> answeredFeature{false};
    if (!out || !*out) return;
    void* factory = *out;

    bool was = false;
    if (hookedMaker.compare_exchange_strong(was, true)) {
        if (void* two = As(factory, IID_FACTORY2)) {
            if (void* real = SwapSlot(two, VT_CREATE_SWAPCHAIN_FOR_HWND, reinterpret_cast<void*>(&MakeSwapChain))) {
                g_realMakeSwapChain = reinterpret_cast<MakeSwapChainFn>(real);
            } else {
                hookedMaker = false;
                Log("tearing: the factory's method table could not be made writable");
            }
            Release(two);
        } else {
            hookedMaker = false;
            Log("tearing: this factory is not an IDXGIFactory2; the swap chain cannot be watched");
        }
    }

    was = false;
    if (Wanted() && answeredFeature.compare_exchange_strong(was, true)) {
        if (void* five = As(factory, IID_FACTORY5)) {
            if (void* real = SwapSlot(five, VT_CHECK_FEATURE_SUPPORT, reinterpret_cast<void*>(&CheckFeature))) {
                g_realCheckFeature = reinterpret_cast<CheckFeatureFn>(real);
                Log("no_tearing: the factory now answers that the system has no tearing - the caption works, "
                    "variable refresh does not, for the whole run");
            } else {
                answeredFeature = false;
            }
            Release(five);
        } else {
            answeredFeature = false;
            Log("no_tearing: this factory is not an IDXGIFactory5; tearing is left as it is");
        }
    }
}

}  // namespace tearing

#define FORWARD(name, sig, args, fallback)                              \
    extern "C" __declspec(dllexport) std::int32_t WINAPI name sig {     \
        const FARPROC p = Real(#name);                                  \
        if (!p) return fallback;                                        \
        return reinterpret_cast<std::int32_t(WINAPI*)sig>(p) args;      \
    }

// The three factory makers are written out rather than forwarded blindly: a
// factory that comes back is the one chance to answer the tearing question.
extern "C" __declspec(dllexport) std::int32_t WINAPI CreateDXGIFactory(const void* riid, void** out) {
    const FARPROC p = Real("CreateDXGIFactory");
    if (!p) return E_FAIL_;
    const auto hr = reinterpret_cast<std::int32_t(WINAPI*)(const void*, void**)>(p)(riid, out);
    if (hr == 0) tearing::Suppress(out);
    return hr;
}

extern "C" __declspec(dllexport) std::int32_t WINAPI CreateDXGIFactory1(const void* riid, void** out) {
    const FARPROC p = Real("CreateDXGIFactory1");
    if (!p) return E_FAIL_;
    const auto hr = reinterpret_cast<std::int32_t(WINAPI*)(const void*, void**)>(p)(riid, out);
    if (hr == 0) tearing::Suppress(out);
    return hr;
}

extern "C" __declspec(dllexport) std::int32_t WINAPI CreateDXGIFactory2(std::uint32_t flags, const void* riid,
                                                                       void** out) {
    const FARPROC p = Real("CreateDXGIFactory2");
    if (!p) return E_FAIL_;
    const auto hr = reinterpret_cast<std::int32_t(WINAPI*)(std::uint32_t, const void*, void**)>(p)(flags, riid, out);
    if (hr == 0) tearing::Suppress(out);
    return hr;
}

FORWARD(CreateDXGIFactoryInternal, (const void* riid, void** out), (riid, out), E_FAIL_)
FORWARD(DXGIGetDebugInterface1, (std::uint32_t flags, const void* riid, void** out), (flags, riid, out), E_FAIL_)
FORWARD(DXGIDeclareAdapterRemovalSupport, (), (), 0)

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        // Nothing heavy under the loader lock: the worker does the waiting.
        if (HANDLE t = CreateThread(nullptr, 0, &Worker, nullptr, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
