// R138: weather top-level wiring. Compiled with PCH off (see vcxproj).
#include "pch.h"
#include "WeatherMod.h"
#include "weather.h"
#include "weatherfx.h"
#include "hook.h"
#include "debug.h"
#include "../Memory.h"
#include <cstring>

// Defined in weather.cpp but not declared in weather.h.
void Weather_Tick();
void AttachWeatherMod();

namespace {

bool g_installed = false;

// CWvsApp::CallUpdate is __thiscall(void* this, int tCurTime): this in ECX,
// tCurTime on the stack, callee pops 4. A __stdcall(int) detour has the same
// stack layout (arg at [esp+4], ret 4), and we recover `this` from ECX.
typedef void(__thiscall* CallUpdateFn)(void*, int);
CallUpdateFn g_realCallUpdate = nullptr;

void __stdcall CallUpdate_Detour(int tCurTime) {
    void* pThis = nullptr;
    __asm { mov pThis, ecx }
    Weather_Tick();
    g_realCallUpdate(pThis, tCurTime);
}

void AttachFrameDriver() {
    // Detours rewrites s_target to a trampoline calling the real function; the
    // detour forwards through it so the original CallUpdate still runs.
    static CallUpdateFn s_target = reinterpret_cast<CallUpdateFn>(0x009F84D0);
    void* detour = reinterpret_cast<void*>(&CallUpdate_Detour);
    if (Memory::SetHook(true, reinterpret_cast<void**>(&s_target), detour)) {
        g_realCallUpdate = s_target;
    }
}

inline unsigned short rd16(const unsigned char* p) {
    unsigned short v;
    memcpy(&v, p, 2);
    return v;
}
inline int rd32(const unsigned char* p) {
    int v;
    memcpy(&v, p, 4);
    return v;
}

} // namespace

namespace WeatherMod {

void SetSwayTuning(float leanMax, float periodCalm, float periodRough) {
    WeatherSway_SetTuning(leanMax, periodCalm, periodRough);
    WeatherDiag("[wx-diag] sway tuning lean=%.4f periodCalm=%.1f periodRough=%.1f\n",
                leanMax, periodCalm, periodRough);
}

void SetRainSlant(int px, int snowPx) {
    WeatherFx_SetRainSlant(px, snowPx);
}

void SetDustSeamFlip(int mode) {
    WeatherFx::SetDustSeamFlip(mode);
}

void SetBackdropParallax(long dust, long sky) {
    WeatherFx_SetBackdropParallax(dust, sky);
}

void SetCoverParallax(long cover) {
    WeatherFx_SetCoverParallax(cover);
}

void SetForceHideNativeSky(int b) {
    Weather_SetForceHideNativeSky(b);
}

void SetSkyRepeatAsSky(int b) {
    Weather_SetSkyRepeatAsSky(b);
}

void SetNativeSkyFields(const char* csv) {
    Weather_SetNativeSkyFields(csv);
}
void SetKeepNativeSkyFields(const char* csv) {
    Weather_SetKeepNativeSkyFields(csv);
}
void SetNoSkyFields(const char* csv) {
    Weather_SetNoSkyFields(csv);
}

void SetKeepNativeSkyBanks(const char* csv) {
    Weather_SetKeepNativeSkyBanks(csv);
}

void SetCloudMode(int mode) {
    Weather_SetCloudMode(mode);
}

void SetSwayClimb(int rope, int ladder) {
    Weather_SetSwayClimb(rope, ladder);
}

void SetSwayTreeLimits(int maxW, int maxH) {
    Weather_SetSwayTreeLimits(maxW, maxH);
}

void SetGoldenTint(int dawnR, int dawnG, int dawnB, int duskR, int duskG, int duskB, float strength) {
    Weather_SetGoldenTint(dawnR, dawnG, dawnB, duskR, duskG, duskB, strength);
}

void SetSandTintScenery(int b) {
    Weather_SetSandTintScenery(b);
}

bool Install(bool enabled) {
    WeatherDiag("[wx-diag] Install called enabled=%d g_installed=%d\n",
                (int)enabled, (int)g_installed);
    if (!enabled || g_installed) {
        return false;
    }
    // Order per IMPLEMENTATION §4c: after the packet dispatcher exists (it does,
    // CombatHooks owns 0x4965F1), after resolution patches (UpdateResolution runs
    // earlier in DllMain), and before the first stage is constructed.
    AttachWeatherMod();       // CMapLoadable pipeline + lamps.cpp MakeObj
    AttachFrameDriver();      // CWvsApp::CallUpdate -> Weather_Tick
    g_installed = true;
    WeatherDiag("[wx-diag] full system attached (LoadMap/Update/MakeObj/MakeBack/MakeObj + NPC + Gr2D + frame driver)\n");
    return true;
}

void OnWorldState(const unsigned char* data, unsigned long len) {
    // data[0..3] header, data[4..5] opcode, payload from data[6].
    // Field order matches WeatherPackets.java / weather.cpp handler.
    static int s_recvCount = 0;
    if (!data || len < 14) {
        WeatherDiag("[wx-diag] 0x373D SHORT len=%lu\n", len);
        return;
    }
    const int nMinute = (int)rd16(data + 6);
    const int nMsPer  = rd32(data + 8);
    const unsigned char uSky   = data[12];
    const unsigned char uFlags = data[13];
    if (s_recvCount < 8) {
        ++s_recvCount;
        WeatherDiag("[wx-diag] 0x373D recv #%d len=%lu minute=%d msPer=%d sky=%u flags=%u\n",
                    s_recvCount, len, nMinute, nMsPer, uSky, uFlags);
    }

    int nElapsed = 0;
    unsigned char uTR = 0, uTG = 0, uTB = 0;
    int nRainbow = 0;
    int nPalette = -1;
    int nElapsedMs = -1;
    unsigned int uSkyToken = 0;

    if (len >= 18) { nElapsed = rd32(data + 14); if (nElapsed < 0) nElapsed = 0; }
    if (len >= 21) { uTR = data[18]; uTG = data[19]; uTB = data[20]; }
    if (len >= 23) { nRainbow = (int)(short)rd16(data + 21); if (nRainbow < 0) nRainbow = 0; }
    if (len >= 24) { nPalette = (int)data[23]; }
    if (len >= 28) { nElapsedMs = rd32(data + 24); }
    if (len >= 32) { uSkyToken = (unsigned int)rd32(data + 28); }

    Weather::SetWorldState(nMinute, nMsPer, uSky, uFlags, nElapsed, nRainbow,
                           uTR, uTG, uTB, nPalette, nElapsedMs, uSkyToken);
}

} // namespace WeatherMod
