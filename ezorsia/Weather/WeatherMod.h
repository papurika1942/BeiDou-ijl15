#pragma once

// R138: top-level entry for the fully ported weather system.
namespace WeatherMod {
// Attach all weather render hooks (CMapLoadable pipeline + lamps) and the
// CWvsApp::CallUpdate frame driver. No-op when disabled by config.
bool Install(bool enabled);

// Feed LP 0x373D (world state) from the recv hook's raw packet bytes.
// Parses the same 12 fields as Weather_HandleWorldState, without needing the
// kaentake CInPacket layout. Safe on the receive thread (SetWorldState writes
// shadow atomics only).
void OnWorldState(const unsigned char* data, unsigned long len);

// R138d runtime tuning, config-driven. Call before or after Install; values are
// read by the sway/update paths each frame.
// leanMax: storm shear as a fraction of plant height (default 0.060).
// periodCalm/periodRough: ms for one lean-out-and-back (default 1300/700).
void SetSwayTuning(float leanMax, float periodCalm, float periodRough);
// rainSlant: horizontal engine scroll injected into each rain back sheet
// (see weatherfx.cpp). 0 = off / native vertical rain. Negative = leftward.
void SetRainSlant(int px, int snowPx);
// R142: alternate vertical mirror on odd sandstorm rows so abutting copies of
// nightDesert/19 meet like-coloured edges. Call before the first map load.
void SetDustSeamFlip(int mode);  // 0=off, 1=flip=2, 2=flip=1
// R146: injected sky/dust parallax; defaults -12/-15 (the original tuned values).
void SetBackdropParallax(long dust, long sky);
// R147: g_back0 opaque cover parallax (default 0 = pinned) and native-sky night hide.
void SetCoverParallax(long cover);
void SetForceHideNativeSky(int b);
void SetSkyRepeatAsSky(int b);   // R148
// R149: native-sky field list (csv), golden-hour colours and sandstorm scenery dye.
void SetNativeSkyFields(const char* csv);
void SetKeepNativeSkyFields(const char* csv);   // R150
void SetNoSkyFields(const char* csv);           // R150
void SetKeepNativeSkyBanks(const char* csv);    // R151
void SetCloudMode(int mode);                    // R151
void SetSwayClimb(int rope, int ladder);        // R151
void SetSwayTreeLimits(int maxW, int maxH);     // R151
void SetGoldenTint(int dawnR, int dawnG, int dawnB, int duskR, int duskG, int duskB, float strength);
void SetSandTintScenery(int b);
}
