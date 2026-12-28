#pragma once

// Server-authoritative day/night + weather.
//
// The client owns RENDERING only. It holds no opinion about what time it is:
// the world clock lives on the server and arrives as LP 0x373D, so every player
// sees the same sky at the same moment. There are no hotkeys.
//
// Between packets the client advances its own copy of the clock, so the server
// does not have to broadcast every in-game minute. A packet is a re-sync, not a
// tick: one on map entry and one whenever the sky state actually changes is
// enough, and a late or dropped packet only means the clock drifts by the
// scheduling error until the next one.
//
// WIRE (must match server/weather/WeatherPackets.java field for field):
//   short  opcode            0x373D
//   short  minuteOfDay       0..1439, in-game minutes past midnight
//   int    msPerGameMinute   real milliseconds per in-game minute
//   byte   sky               Weather::SKY_*
//   byte   flags             bit0 = snap (no fade), used on map entry
//   int    skyElapsedSec     how long this sky has held, capped at 3600
//   byte   tintR             the region's night colour, a multiply against the map art
//   byte   tintG
//   byte   tintB
//   short  rainbowSecsLeft   seconds of after-the-rain rainbow still owed
//   byte   palette           client-owned dusk/night palette id (optional)
//   int    skyElapsedMs      precise age for synchronized cosmetic lightning (optional)
//   int    skyToken          per-sky cosmetic seed (optional)
// Twenty-six bytes after the opcode. 0x373C is the reserved recv twin under the house
// even-request / odd-reply convention and is unused: the client never asks.
//
// See IMPLEMENTATION.md for the whole model.
namespace Weather {

// Profile ids. THE NUMBERING IS THE WIRE FORMAT and is owned by
// server/server/weather/WeatherProfile.java; the render parameters for
// each are one row of weather_profiles.inc, in the same order.
enum Sky : unsigned char {
    SKY_CLEAR    = 0,
    SKY_RAIN     = 1,
    SKY_SNOW     = 2,
    SKY_OVERCAST = 3,
    SKY_STORM    = 4,
    SKY_BLIZZARD = 5,
    SKY_LEAVES   = 6,
    SKY_BLOSSOM  = 7,
    SKY_SANDSTORM = 8,
    SKY_COUNT    = 9,
};

// Regional palette ids. The order is WeatherPalette.java's wire contract and indexes
// weather_palettes.inc. They are named here because ambience can vary by region while
// every RGB value remains client-owned.
enum PaletteId : unsigned char {
    PALETTE_EL_NATH = 0,
    PALETTE_RIEN,
    PALETTE_MUSHROOM_SHRINE,
    PALETTE_ELLINIA,
    PALETTE_PERION,
    PALETTE_KERNING_CITY,
    PALETTE_SHOWA,
    PALETTE_ORBIS,
    PALETTE_MU_LUNG,
    PALETTE_ARIANT,
    PALETTE_SLEEPYWOOD,
    PALETTE_AQUA_ROAD,
    PALETTE_LEAFRE,
    PALETTE_LUDIBRIUM,
    PALETTE_FLORINA,
    PALETTE_AMORIA,
    PALETTE_LITH_HARBOUR,
    PALETTE_MAGATIA,
    PALETTE_NAUTILUS,
    PALETTE_HENESYS,
    PALETTE_EREVE,
    PALETTE_TEMPLE_OF_TIME,
    PALETTE_ELLIN_FOREST,
    PALETTE_NEW_LEAF_CITY,
    PALETTE_FORMOSA,
    PALETTE_ZIPANGU,
    PALETTE_DEFAULT,
    PALETTE_COUNT,
};

// Which ambient loop a sky plays. Nodes in Sound/Weather.img, built by
// build_weather_sound.py.
enum Ambience : unsigned char {
    SND_NONE = 0,
    SND_RAIN = 1,   // rain, storm
    SND_WIND = 2,   // the windy skies: overcast, leaves, blossom
};

// What a sky looks like. See weather_profiles.inc for the table and the field meanings.
struct Profile {
    const wchar_t* sName;
    float          fCloud;
    float          fRain;
    int            nNativeItem;
    unsigned char  uR, uG, uB;
    float          fBoost;
    float          fFadeStep;
    unsigned char  uSound;      // Weather::Ambience
};

// The profile currently in force on this client, after the field filter. Always a
// valid row: an unrecognised id resolves to clear.
const Profile& CurrentProfile();

enum Flags : unsigned char {
    FLAG_SNAP   = 0x01,   // jump straight to the target instead of fading
    // A GM has frozen the clock. Stop advancing the local copy: otherwise it creeps
    // forward between packets and gets snapped back on every broadcast, which reads
    // as a stutter rather than as a held time.
    FLAG_FROZEN = 0x02,
    // Testing: hide the map's OWN sky and leave only the injected moon and starfields.
    // The map keeps its hills, trees and ground; only the sky itself goes.
    FLAG_BARESKY = 0x04,
};

// Applied by the LP 0x373D handler. Safe to call from the receive thread: it only
// writes the shadow state, which Update() picks up on the next frame.
void SetWorldState(int nMinuteOfDay, int nMsPerGameMinute, unsigned char uSky,
                   unsigned char uFlags, int nSkyElapsedSec, int nRainbowSecsLeft,
                   unsigned char uTintR, unsigned char uTintG, unsigned char uTintB,
                   int nPaletteId, int nSkyElapsedMs, unsigned int uSkyToken);

// True once a world-state packet has been seen this session. Until then the client
// renders a plain noon: the tint is an identity multiply and the injected cloud and
// rain layers sit at alpha 0, so a server that does not speak 0x373D looks stock.
// NOTE the injection itself is NOT gated on this - see LoadMap_hook for why.
bool HasWorldState();

// True only while a weather-aware field owns live scenery/effect state. Frame hooks use
// this to avoid walking stale vectors on login and character-selection stages.
//
// It is true UNDERWATER as well: those fields are tinted and lit like any other. It is
// therefore the wrong gate for anything that falls out of the sky - see HasFallingSky().
bool IsFieldActive();

// True only where there is a sky for things to fall out of. IsFieldActive() also covers
// underwater fields, which are tinted and lit but have no air: rain, snow, sand, puddles,
// drifts, footprints and the slippery-footing physics write all belong behind THIS one.
bool HasFallingSky();

// 0.0 = full day, 1.0 = full night. Derived from the clock by NightLevel(), the
// single place the dusk/dawn curve is defined.
float NightLevel();

// Current in-game clock, for anything that wants to display it.
int MinuteOfDay();

// Current sky, after the field filter (a field with no sky reports SKY_CLEAR
// even while the world is raining).
unsigned char CurrentSky();

// How long the CURRENT sky has held, in seconds, as the server last reported it plus
// the time since. Ground accumulation seeds itself from this so a player walking into a
// map that has been snowing for ten minutes sees ten minutes of drifts rather than bare
// ground. Zero until a world-state packet has arrived.
int SkyElapsedSec();

/** Exact current sky age, for cosmetic events that must agree across clients. */
int SkyElapsedMillis();

/** Per-occurrence sky seed supplied by the server; zero on an older server. */
unsigned int SkyToken();

/** Current regional palette id, or DEFAULT while speaking to an older server. */
unsigned char PaletteId();

// Seconds of after-the-rain rainbow still owed over this map, 0 for none.
//
// Counted DOWN locally from the last report, the mirror of SkyElapsedSec counting up, so
// it keeps ticking between the once-a-minute broadcasts. The deadline itself is the
// server's: a player arriving part way through joins the rainbow already in progress
// rather than starting one of their own.
int RainbowSecsLeft();

}  // namespace Weather

// The night tint as one ARGB dword, with the darkness supplied by the caller instead of
// taken from the world clock. For anything that needs a LOCAL night level: lamps.cpp
// uses it to lift the tint back toward daylight in the pool of light around a lamp.
// Pass EffectiveNight() to get exactly what the map itself is rendering.
unsigned int Weather_TintColor(float fAlpha, float fNight);

// The darkness actually being rendered: the day/night curve floored by the active sky
// profile's boost. NOT the same as Weather::NightLevel(), which is the clock alone --
// a storm at noon renders dark while NightLevel() still says day. Anything that has to
// match what is on screen must read this.
float Weather_EffectiveNight();

// R140: runtime override of the sandstorm tint (the profile multiplier is compile-time).
// Pass r=g=b=0 to disable and fall back to the profile row. Values are the multiplier
// bytes in the same space as Profile.uR/uG/uB (clear = 0x4A,0x5A,0x8C).
void Weather_SetSandstormTint(int r, int g, int b);
// R142: 1.0 = opaque injected backdrop (default). Lower it to let the map's
// native sky show through a rope/ladder drawn in front of the backdrop.
void Weather_SetBackdropAlpha(float a);
// R143: 1 (default) = do not write tint colour onto a map's FRONT back layers,
// which otherwise turn their transparent rope-ladder surroundings into rectangles.
void Weather_SetFrontBackNoTint(int b);

// R144: hide a desert map's own sun/halo backs (desert.img 22..28) at night so the
// injected moon is not joined by a second sun. 1 = hide at night (default), 0 = stock.
void Weather_SetHideDesertGlowNight(int b);
// R147: 1 (default) = hide the map's own sky back while it is night and our opaque
// backdrop covers it, killing the reverse-scrolling native cloud that shows through seams.
// 0 = stock (native sky always visible). A clear day is unaffected either way.
void Weather_SetForceHideNativeSky(int b);
// R148: 1 (default) = a back repeating a no first seen at index<2 is sky (fixes
// Magatia's split cloud nightDesert/1). 0 = strict same-no-as-backmost rule.
void Weather_SetSkyRepeatAsSky(int b);
// R149: comma-separated field ids that suppress ONLY the injected night sky band
// (opaque cover + gradient + moon + two starfields), leaving dust/clouds/rain/fog
// and the night TIMP/lamps intact. Default "261000000" (Magatia: a permanently
// night map whose own sky is correct, so leaking native back through our band's
// top edge is the seam). Set empty to restore the full injected night sky.
void Weather_SetNativeSkyFields(const char* csv);
// R150: fields whose OWN sky must stay visible even at night. Henesys (100000000)
// files its town cloud as a sky back (grassySoil/1); forceHideNativeSky hid that
// cloud the moment night crossed 0.5, so at 06:00/18:00 the cloud vanished instead
// of taking the golden tint. Our opaque cover still hides it in deep night.
void Weather_SetKeepNativeSkyFields(const char* csv);
// R150: fields taken fully OUT of the weather pipeline (no injection, no tint, no
// lamps, no weather). The one-shot fix for a map whose own sky is already correct
// and where even a suppressed injected band leaves a trace. Empty = none.
void Weather_SetNoSkyFields(const char* csv);
// R151: same keep-native rule by BACK BANK name (csv), so every map using a
// shared backdrop such as grassySoil (170 fields) is covered by one switch.
// cloudMode: 0 = stock (native + injected cloud), 1 = suppress the FADED
// injected cloud on keep banks so only the native cloud shows, 2 = injected
// cloud at full alpha with the native sky hidden (the "don't fade it" route).
void Weather_SetKeepNativeSkyBanks(const char* csv);
void Weather_SetCloudMode(int mode);
unsigned int Weather_CloudColor(float fAlpha);
// R151: independent climb/tree sway gates. Ladder defaults OFF (a player does
// not ride the sway, so a rigid ladder bending looks wrong); rope stays ON.
// Tree limits default to the historical 300x250 foliage band; raising them
// admits larger canvases such as Showa's nature trees.
void Weather_SetSwayClimb(int rope, int ladder);
void Weather_SetSwayTreeLimits(int maxW, int maxH);
// R149: golden-hour tint, config-driven. Defaults are the historical pink dawn /
// gold dusk; the shipped config uses a warmer orange dusk. strength 0 = no warmth.
void Weather_SetGoldenTint(int dawnR, int dawnG, int dawnB,
                           int duskR, int duskG, int duskB, float strength);
// R149: 1 (default) = during a sandstorm apply the sand tint to scenery backs too,
// so daytime mountain silhouettes take the dust colour instead of staying blue.
void Weather_SetSandTintScenery(int b);
// R141: multiply colour for the dust backdrop itself (0xAARRGGBB). Unlike the
// profile tint this applies in DAYLIGHT too, which is the only way to shift the
// stock orange-red nightDesert/19 art toward sand yellow. Alpha = render alpha.
unsigned int Weather_DustColor(float fAlpha);

// R140: opt-in per-frame drivers. groundFx=puddles/splashes/accumulation/slope-move;
// swayBend=canvas-bend sway replacing the whole-layer translate sweep. Both default off.
void Weather_SetFrameDrivers(bool groundFx, bool swayBend);

// Routed from PacketDispatcher.cpp.
class CInPacket;
void Weather_HandleWorldState(CInPacket* pPacket);
