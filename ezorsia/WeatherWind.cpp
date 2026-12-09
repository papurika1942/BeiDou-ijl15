#include "stdafx.h"
#include "Memory.h"
#include "WeatherWind.h"
#include <atomic>

// WeatherWind.cpp - R137. Standalone wind for v083 engine-native weather particles.
//
// Ported from weather-time-systems/client/weatherwind.cpp. That module was written
// for the kaentake injector (PatchCall + Weather::CurrentSky()); neither exists in
// ezorsia. This port keeps only the ALGORITHM and rewires:
//   - sky/token  -> fed from the existing 0x373D recv dispatcher (OnWorldState)
//   - PatchCall  -> Memory::CodeCave (jmp rel32 + NOP, replay skipped, jump to +0x107)
//   - LOG macros -> OutputDebugStringA guarded by g_probe
//
// ENGINE SITE (byte-exact against our BeiDou.exe, verified 2026-11-21):
//   006406BD  call rand       ; builder branch 0, "direction"=0 for every ambient sky
//   006406E9  mov ecx,0xc8
//   006406EE  idiv ecx        ; edx = rand()%200
//   006406F0  mov eax,[ebp-0x20]              ; eax = startX
//   006406F3  8D 44 02 9C     lea eax,[edx+eax-0x64]   <- CAVE (7 bytes)
//   006406F7  89 45 D4        mov [ebp-0x2c],eax       ; endX
//   006406FA  8D 83 2C 01 00 00  lea eax,[ebx+0x12c]   ; endY; resume here
// Registers dead at the cave: eax/ecx/edx (cdecl volatile). Live: ebx(startY),
// esi/edi(half-screen), ebp(frame). The cave stores endX itself and jumps to
// 0x6406FA, so the two stolen instructions are NOT replayed (their only effect was
// that store). Client.cpp::UpdateResolution rewrites 0x6406C3/0x6406D5/0x6406FA+2
// and 0x640656 -- none overlap 0x6406F3..0x6406F9. Install AFTER UpdateResolution.

#define ADDR_WIND_SITE   0x006406F3
#define WIND_SITE_LEN    7
#define WIND_RESUME      0x006406FA

namespace {

// Sky ids -- must match server WeatherProfile.java / weather.h wire order.
enum SkyId : unsigned char {
    SKY_CLEAR = 0, SKY_RAIN = 1, SKY_SNOW = 2, SKY_OVERCAST = 3,
    SKY_STORM = 4, SKY_BLIZZARD = 5, SKY_LEAVES = 6, SKY_BLOSSOM = 7,
    SKY_SANDSTORM = 8,
};

// ---- config knobs (set once at attach) ----
int  g_enabled = 0;     // 0 = don't install, native drift untouched
int  g_spread  = 150;   // per-particle horizontal spread, px (native = 100)
int  g_gust    = 300;   // prevailing wind max, px (0 = no prevailing wind)
int  g_calm    = 0;     // 1 = reproduce native +/-100 regardless of sky
int  g_probe   = 0;
// R138d: per-sky overrides. R137 derived the sandstorm floor as max(0,gust-600)
// and blizzard as gust/2; with the default gust 300 the sandstorm floor was 0,
// so "sand" drifted like gentle rain. Each sky is now independently tunable.
int  g_sandMin     = 1200;  // sandstorm |gust| floor (was max(0, gust-600))
int  g_sandMax     = 1800;  // sandstorm |gust| ceiling
int  g_sandSpread  = 260;   // per-grain spread, kept under g_sandMin
int  g_blizzMin    = 150;   // blizzard |gust| floor (was gust/2)
int  g_snowSlantMin = 45;   // snow path angle, % of fall distance (~24 deg)
int  g_snowSlantMax = 75;   // (~37 deg)
int  g_snowSpread  = 90;    // per-flake jitter, kept under the slant floor
// R142: the blizzard fog bands have a FIXED rx, so their travel direction cannot
// follow a per-occurrence gust. Point the flakes at that same fixed direction
// instead of the old hard-coded rightward slant. -1 matches the injected rx sign.
int  g_driftDir    = -1;

// ---- world state from 0x373D (receive thread writes, render thread reads) ----
std::atomic<unsigned char> g_sky{ SKY_CLEAR };
std::atomic<unsigned int>  g_token{ 0 };
std::atomic<bool>          g_haveState{ false };

// ---- wind state (single-threaded, builder/render thread) ----
bool         g_installed   = false;
int          g_windNow     = 0;
unsigned int g_windToken   = 0;
unsigned char g_windSky    = SKY_CLEAR;
bool         g_haveWind    = false;
unsigned int g_rand        = 0x9E3779B9u;
int          g_calcCalls   = 0;   // probe: how many particles the cave served

inline unsigned int NextRand() {
    g_rand ^= g_rand << 13;
    g_rand ^= g_rand >> 17;
    g_rand ^= g_rand << 5;
    return g_rand;
}

inline int AbsI(int v) { return v < 0 ? -v : v; }

inline bool SkyBlows(unsigned char sky) {
    // R142: RAIN joins so WeatherWind::CurrentDrift() has a live gust for the
    // rain SHEET's slant. Rain is drawn as a scrolling back, not a builder
    // particle, so adding it here affects the shared wind state, not the cave.
    return sky == SKY_LEAVES || sky == SKY_BLOSSOM || sky == SKY_SNOW
        || sky == SKY_BLIZZARD || sky == SKY_STORM || sky == SKY_OVERCAST
        || sky == SKY_SANDSTORM || sky == SKY_RAIN;
}

// Vertical fall the engine is about to use. Resolution rewrites the imm32 of
// `lea eax,[ebx+imm32]` at 0x6406FA (opcode 8D 83, so imm at +2). Read it back
// so snow slant tracks the real fall distance at any resolution.
inline int FallDistance() {
    const int n = *reinterpret_cast<const int*>(ADDR_WIND_SITE + 7); // 0x6406FA+2
    return (n > 0 && n <= 4000) ? n : 300;
}

inline unsigned int Mix(unsigned int v) {
    v ^= v >> 16;
    v *= 0x7FEB352Du;
    v ^= v >> 15;
    v *= 0x846CA68Bu;
    return v ^ (v >> 16);
}

void EnsureWindForSky() {
    const unsigned char sky = g_sky.load();
    if (g_calm || !g_haveState.load() || !SkyBlows(sky)) {
        g_haveWind = false;
        g_windNow = 0;
        return;
    }
    const unsigned int token = g_token.load() ^ ((unsigned int)sky * 0x9E3779B9u);
    if (g_haveWind && g_windToken == token && g_windSky == sky) {
        return;
    }
    unsigned int u = Mix(token);
    const int gust = (g_gust < 0) ? 0 : g_gust;
    if (sky == SKY_SANDSTORM) {
        const int dir = (u & 1u) ? 1 : -1;
        u = Mix(u + 0xA511E9B3u);
        // R138d: independent sand floor/ceiling. The old `gust-600` made the
        // floor 0 at the default gust 300, so sand fell almost vertically.
        int lo = g_sandMin; if (lo < 0) lo = 0;
        int hi = g_sandMax; if (hi < lo) hi = lo;
        g_windNow = dir * (lo + (int)(u % (unsigned int)(hi - lo + 1)));
    } else if (sky == SKY_BLIZZARD) {
        // R142: direction is no longer rolled. The fog is a fixed-rx back sheet, so
        // a random gust here fought it half the time; use the shared drift direction.
        u = Mix(u + 0x2545F491u);
        int lo = g_blizzMin; if (lo < 0) lo = 0;    // blizzard never rolls a calm
        int hi = gust; if (hi < lo) hi = lo;
        g_windNow = g_driftDir * (lo + (int)(u % (unsigned int)(hi - lo + 1)));
    } else {
        g_windNow = (int)(u % (unsigned int)(2 * gust + 1)) - gust;
    }
    g_windToken = token;
    g_windSky = sky;
    g_haveWind = true;
}

} // namespace

// Prevailing wind for a sky. Exposed for potential sway module; currently internal use.
extern "C" int __cdecl WeatherWind_NextDrift() {
    ++g_calcCalls;
    const unsigned char sky = g_sky.load();
    if (g_calm || !g_haveState.load() || !SkyBlows(sky)) {
        return (int)(NextRand() % 200u) - 100;   // exact native behaviour
    }
    EnsureWindForSky();
    const int spread = (sky == SKY_SANDSTORM)
        ? ((g_sandSpread < 0) ? 0 : g_sandSpread)
        : ((g_spread < 0) ? 0 : g_spread);
    const bool bSnowy = (sky == SKY_SNOW || sky == SKY_BLIZZARD);
    const int jr = bSnowy ? ((g_snowSpread < 0) ? 0 : g_snowSpread) : spread;
    const int jitter = (int)(NextRand() % (unsigned int)(2 * jr + 1)) - jr;

    if (sky == SKY_SNOW) {
        // R142: an ordinary SNOW is NOT a blizzard. The user wants vertical,
        // wobbling flakes here; the old code forced a 24..37 degree rightward
        // slant on every snowfall. Keep a small wind bias (a quarter of the gust)
        // so it still answers the sky, with the per-flake jitterdominating.
        return g_windNow / 4 + jitter;
    }
    if (sky == SKY_BLIZZARD) {
        // Pin the angle to the LIVE fall distance, but send it in the same
        // direction as the fixed-rx fog bands instead of always to the right.
        const int fall = FallDistance();
        int mag = AbsI(g_windNow);
        int loPct = g_snowSlantMin; if (loPct < 0) loPct = 0;
        int hiPct = g_snowSlantMax; if (hiPct < loPct) hiPct = loPct;
        const int lo = fall * loPct / 100;
        const int hi = fall * hiPct / 100;
        if (mag < lo) mag = lo;
        if (mag > hi) mag = hi;
        return g_driftDir * mag + jitter;
    }
    return g_windNow + jitter;
}

// Naked cave: compute drift, add startX, store endX, resume at 0x6406FA.
// pushad/pushfd preserve everything; ebp still addresses the builder frame.
extern "C" __declspec(naked) void WeatherWindCave(void) {
    __asm {
        pushfd
        pushad
        call  WeatherWind_NextDrift
        add   eax, [ebp - 0x20]       ; + startX
        mov   [ebp - 0x2c], eax       ; endX (the store we replaced)
        popad
        popfd
        push  WIND_RESUME
        ret
    }
}

namespace WeatherWind {

void SetEnabled(int v)  { g_enabled = v ? 1 : 0; }
void SetSpread(int v)   { g_spread = v; }
void SetGust(int v)     { g_gust = v; }
void SetCalm(int v)     { g_calm = v ? 1 : 0; }
void SetProbe(int v)    { g_probe = v ? 1 : 0; }
void SetSand(int lo, int hi, int spread) {
    g_sandMin = lo; g_sandMax = hi; g_sandSpread = spread;
    g_haveWind = false;  // force re-roll for the current sky
}
void SetBlizzard(int lo) { g_blizzMin = lo; g_haveWind = false; }
void SetSnowSlant(int loPct, int hiPct, int spread) {
    g_snowSlantMin = loPct; g_snowSlantMax = hiPct; g_snowSpread = spread;
    g_haveWind = false;
}
void SetDriftDir(int dir) { g_driftDir = (dir < 0) ? -1 : 1; g_haveWind = false; }

int CurrentDrift() {
    if (g_calm || !g_haveState.load()) return 0;
    const unsigned char sky = g_sky.load();
    if (!SkyBlows(sky)) return 0;
    EnsureWindForSky();
    return g_haveWind ? g_windNow : 0;
}

int  Installed()        { return g_installed ? 1 : 0; }

void OnWorldState(unsigned char sky, unsigned int token, bool hasToken) {
    if (sky > SKY_SANDSTORM) return;
    g_sky.store(sky);
    if (hasToken) g_token.store(token);
    g_haveState.store(true);
    // Invalidate the cached gust so the next particle recomputes for this sky.
    g_haveWind = false;
}

bool Install() {
    if (!g_enabled) return false;
    static const unsigned char kExpect[WIND_SITE_LEN] = {
        0x8D, 0x44, 0x02, 0x9C,   // lea eax,[edx+eax-0x64]
        0x89, 0x45, 0xD4          // mov [ebp-0x2c],eax
    };
    const unsigned char* p = reinterpret_cast<const unsigned char*>(ADDR_WIND_SITE);
    for (int i = 0; i < WIND_SITE_LEN; ++i) {
        if (p[i] != kExpect[i]) {
            char line[192];
            wsprintfA(line, "[wx] wind cave byte mismatch @%08X idx=%d got=%02X want=%02X (NOT installed)\r\n",
                      ADDR_WIND_SITE, i, p[i], kExpect[i]);
            OutputDebugStringA(line);
            return false;
        }
    }
    Memory::CodeCave(reinterpret_cast<void*>(WeatherWindCave), ADDR_WIND_SITE, WIND_SITE_LEN);
    g_installed = true;
    if (g_probe) {
        char line[160];
        wsprintfA(line, "[wx] wind cave armed @%08X spread=%d gust=%d calm=%d\r\n",
                  ADDR_WIND_SITE, g_spread, g_gust, g_calm);
        OutputDebugStringA(line);
    }
    return true;
}

} // namespace WeatherWind
