#pragma once

// WeatherWind.h - standalone wind module for v083 engine-native weather particles.
//
// Ported from weather-time-systems/client/weatherwind.cpp (R137). It is INDEPENDENT
// of the kaentake type layer (IWzGr2D/CMapLoadable/PatchCall): it only needs one
// code cave in the weather builder and the current sky id. Sky/token are fed in
// from the existing 0x373D recv dispatcher -- no new detour on 0x4965F1.
//
// The cave at 0x006406F3 replaces the engine's per-particle horizontal drift
//   lea eax,[edx+eax-0x64]   (endX = startX + rand()%200 - 100)
// with a configurable spread + prevailing gust. Byte-exact against our BeiDou.exe
// (verified: 8D 44 02 9C 89 45 D4).

namespace WeatherWind {

// Config-driven knobs. All set once at DLL_PROCESS_ATTACH.
void SetEnabled(int enabled);       // 0=off (native drift), 1=on
void SetSpread(int px);             // per-particle +/- spread (native=100, default 150)
void SetGust(int px);               // prevailing wind max (default 300, 0=no gust)
void SetCalm(int calm);             // 1=force native +/-100 drift regardless of sky
void SetProbe(int probe);           // 1=DebugView one-shot diagnostics
// R138d per-sky overrides (all re-roll the cached gust when changed).
void SetSand(int lo, int hi, int spread);          // sandstorm |gust| floor/ceiling + grain spread
void SetBlizzard(int lo);                          // blizzard |gust| floor
void SetSnowSlant(int loPct, int hiPct, int spread); // blizzard angle % of fall + jitter
// R142: common drift direction shared with the fog bands. -1 (default) matches
// the injected fog's fixed rx, so flakes and fog travel the SAME way.
void SetDriftDir(int dir);
// R142: prevailing drift for the live sky, for modules that want to scale
// their own fall (rain sheets) with the same wind. 0 when nothing blows.
int  CurrentDrift();

// Install the cave. Call once, after Client::UpdateResolution() so the
// resolution rewrites at 0x6406C3/0x6406D5/0x6406FA+2 are already in place.
// Returns true when the byte check passed and the cave was armed.
bool Install();

// Feed world state decoded from LP 0x373D (called from CombatHooks dispatcher).
// sky: Weather::SKY_* (0..8); token: per-sky cosmetic seed.
void OnWorldState(unsigned char sky, unsigned int token, bool hasToken);

// Diagnostics
int Installed();

} // namespace WeatherWind
