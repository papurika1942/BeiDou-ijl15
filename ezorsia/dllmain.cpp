// dllmain.cpp : Defines the entry point for the DLL application.
#include "stdafx.h"
#include "NMCO.h"
#include "ijl15.h"
#include "INIReader.h"
#include "ReplacementFuncs.h"
#include <comutil.h>
#include "BossHP.h"
#include "HpMpAlert.h"
#include "SelectCharMacFix.h"
#include "CombatDamage.h"
#include "WeatherWind.h"
#include "Weather/WeatherMod.h"
#include "Weather/weather.h"
#include "fusion_tier.h"
#pragma comment(lib, "ws2_32.lib")

// config.ini can use IP or hostname (ServerIP_Address=...).
// The patch expects an IPv4 dotted string; resolve hostnames to IPv4.
// On failure, fall back to the original value.
static std::string ResolveToIpv4String(const std::string& hostOrIp)
{
	if (hostOrIp.empty()) return hostOrIp;

	IN_ADDR parsedAddr{};
	if (InetPtonA(AF_INET, hostOrIp.c_str(), &parsedAddr) == 1) {
		return hostOrIp;
	}

	WSADATA wsaData{};
	if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
		return hostOrIp;
	}

	addrinfo hints{};
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;

	addrinfo* result = nullptr;
	const int gaiRc = getaddrinfo(hostOrIp.c_str(), nullptr, &hints, &result);
	if (gaiRc != 0 || result == nullptr) {
		WSACleanup();
		return hostOrIp;
	}

	char ipBuf[INET_ADDRSTRLEN]{};
	const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(result->ai_addr);
	const PCSTR ipStr = InetNtopA(AF_INET, const_cast<IN_ADDR*>(&ipv4->sin_addr), ipBuf, sizeof(ipBuf));

	freeaddrinfo(result);
	WSACleanup();

	if (ipStr == nullptr) {
		return hostOrIp;
	}

	return std::string(ipStr);
}

// [optional] damageInject: 0 = off (default), 1 = multiply only,
// 2 = multiply + DebugView probe. Kept in the ini so the cave can be
// switched off without rebuilding if it ever misbehaves again.
// damageProbe caps the number of PRINTED rows (amplified rows only; the first
// hit of the session is always printed; no-op rows never spend the budget).
// A NEGATIVE value prints EVERY row including no-op rows, which exposes the
// raw `in` distribution for the native-crit check (R18 5). Uses strtol, so the
// minus sign parses fine.
static int g_damageInject = 0;
static int g_damageProbe = 40;
// [optional] damageSites: bitmask of landing zones.
//   1 = 0x00790586 PDamage, 2 = 0x00791F8B C1,
//   4 = 0x0079343F C3,       8 = 0x00793668 C4
// Default 1 keeps the 11-13 tested configuration. Set 15 to cover every
// top-level exit (the two nested compares must never be patched).
static int g_damageSites = 1;
// [optional] damageCrit (R23): 0=off, 1=legacy per-row crit roll (SECOND
// roll, 4 tiers, A/B only), 2=native-entry scheme B: add critRate/critDmg
// to PDamage's native accumulators before its single roll (see R23).
// Default 0 keeps the finalDamage baseline bit-identical to the 11-13 run.
// Read once at DLL_PROCESS_ATTACH: change requires a full client restart.
static int g_damageCrit = 0;
// [optional] shadowMelee (R33): 1 = let PDamage add shadow-partner rows for
// non-ranged attacks (short-knife melee). The native ranged path already folds
// its own rows, so the cave only acts when [ebp+0x34] == 0 and the SHADOWPARTNER
// buff is up. Default 0 = untouched baseline.
static int g_shadowMelee = 0;
// [optional] shadowBcast (R36 U1): 1 = when shadowMelee is on, also double the
// upper-layer row count (A 0x951C0C, B 0x954C63) so the damage-number loop and
// the apply/packet call follow the extra rows. 0 = compute only, no broadcast.
// The packet then carries 2n rows: the server side must accept them.
static int g_shadowBcast = 1;
// [optional] mesoFinal (R33): 1 = apply finalDamagePercent to Meso Explosion
// (4211006), which computes damage in its own routine (0x791FBC) and therefore
// never passes the four PDamage/C1 exits. Default 0.
static int g_mesoFinal = 0;
// [optional] mesoAttack (R39): 1 = 4111004 (money attack) STACKS the native
// crit aggregate on top of its own WZ pair inside its private branch
// (0x78F897..0x78F9FA), so the description's "10% chance / +50% damage" stays
// real while passive + sharp eyes + stun mastery + war god + C2 are added on
// top. 0 = untouched 10% / x1.0. Default 0.
static int g_mesoAttack = 0;
// [optional] mesoAttackCd (R39): WZ half of the 4111004 multiplier while the
// `criticalDamage` node is still missing (lv30 has none, hence the original
// x1.0 "crit" that only drew a yellow number). A real node always wins.
//   > 0 fixed value | = 0 no supplement | < 0 follow the skill's WZ `x`
// `x` is also the damage base (u in [0.5x,1.5x], then ftol(u)*10), so raising
// x scales the base and this multiplier together. Default -1.
static int g_mesoAttackCd = -1;
// [optional] critFix (R40 A5): 1 = scale the LIVE row total by cd/100 instead
// of the native `dmg += [ebp-8] * (cd-100)/100`. [ebp-8] is a snapshot taken
// before any earlier multiplier, so when the two diverge a crit row prints
// BELOW an uncritted one. Default 1.
static int g_critFix = 1;
// [optional] assassinCharge (R51 A6): >0 = force the 4221001 follow-up charge
// multiplier to this fixed integer percent (130 => x1.30), 0 = native. Quick
// test for the time=0 theory: the final blow reads [ebx+0xec]=1 and loses x1.30.
static int g_assassinCharge = 0;
// [optional] R55 experiment gates, all default 0 (nothing is patched).
//   assassinChargeProbe = 1 : arm the three 4221001 samplers (0x7901DD /
//                             0x79028F / 0x790312) that print CPROBE lines.
//   assassinPreProbe    = 1 : arm the two pre-requisite observers
//                             (0x950747 dispatch / 0x97DD39 skill send).
//   assassinPreBypass   = 1 : NOP the skill-scoped `je 0x950AE8` at 0x950C8C.
static int g_assassinChargeProbe = 0;
static int g_assassinPreProbe = 0;
static int g_assassinPreBypass = 0;
// [optional] assassinGuard (R65 A15): 1 = when [obj+0x200] (the integrity
// check value 0x416563 compares against) is 0, skip the whole 4221001 charge
// block instead of letting 0xA60BB7 throw (that throw is the CODE5 crash).
// 0 = untouched. The native path is preserved whenever the value is present.
static int g_assassinGuard = 0;
// [optional] assassinBonus (R56 A11): 0 = observe only. >0 = for 4221001 rows
// whose [ebp-8] is still the charge value (the finisher, which skips the WZ
// 130% block at 0x790362), multiply the damage by assassinBonus/100 so the
// fourth hit matches the other three. 130 reproduces the native 1.30.
static int g_assassinBonus = 0;
// [optional] skillBufProbe (R58 A13): 1 = hook 0x96004b (the only site that
// reads BOTH a skill id and a buff value) and log {id, value, caller}. Pure
// observer, no writes; used to decide whether the Dark Sight admission gate is
// the data-driven buff query or something earlier. 0 = off.
static int g_skillBufProbe = 0;
// [optional] mistBoxCheck (CPI 7B.3, default 0): 1 = the poison-mist bonus is
// only granted when the hit mob stands inside that mist's box. Mob pointer is
// taken from the damage entry caves ([ebp+0x18]-0x1A0, R217 22:19 paired CE
// proof). 0 = old behaviour (own mist + whitelisted skill => bonus).
static int g_mistBoxCheck = 0;
// [optional] bossDmgLocal (CPI 7B.4, default 0): local predicted BOSS damage.
//   0 = off (byte-for-byte baseline)
//   1 = x(1 + boss%/100)                    -- equals the broadcast value
//   2 = x(1 + boss%/100) x (1 + growth%/100) -- equals the HP the mob loses
// Boss identity is decoded from CMobTemplate (id triple at +0xC) and matched
// against kBossMobIds (server WZ info/boss=1, 861 ids) -> no packet change.
static int g_bossDmgLocal = 0;
// [optional] debuffPctClient (12-14 B1): 1 = apply per-mob defense-buff pct
// (1+pct/10000) on the local damage prediction. Must match server
// debuff_pct_client_applied=true; default 0 keeps the old behaviour.
static int g_debuffPctClient = 0;
// [optional] bossAttackIntentUnderControl (R243 D): 1 = a controlled BOSS still
// reports the action code the native state machine already decided into
// CMob+0x3C8, instead of the hardcoded -1 at 0x6685A8. Default 0 = untouched.
static int g_bossAttackIntentUnderControl = 0;
// [optional] bossAttackIntentGenFallback (R243e diag): 1 = call 0x668AAD for a
// BOSS hit with invalid stored decision (r243d behaviour). Default 0.
static int g_bossAttackIntentGenFallback = 0;
// [optional] bossAttackIntentBcTap (R243e diag): 1 = arm the 0x6EC9CE tap.
// Default 0 (r243d crash happened before any [BC-CTOR] line).
static int g_bossAttackIntentBcTap = 0;
// [optional] bossAttackIntentNativePick (R251 D2): 1 = replay the native
// attack pickers 0x66E7AF / 0x66A517(type 3) at the controlled hook 0x6685A8.
static int g_bossAttackIntentNativePick = 0;
// [optional] bossAttackIntentForceRaw (R252): 0 = off; 12..29 = when the
// pickers fail and no activity is in flight, emit this client raw directly
// (0x667BE5 9-arg shape: arg2=0, arg3=0, arg4=1). Only when NativePick=1.
static int g_bossAttackIntentForceRaw = 0;
// [optional] bossAttackIntentAllowNoState (R254): 1 = let the D hook run when
// CMob+0x528==0 (12-20 controlled runs all had +0x528==0/+0x538==0; the handle
// is an async mob resource, not the control flag). Still restricted to BOSS
// templates. Default 0 = r243j behaviour.
static int g_bossAttackIntentAllowNoState = 0;
// [optional] bossAttackIntentProbeModes (R263): 1 = in the controlled hook
// try 0x66A517 target modes 3/2/1/0 (native first) and feed the first success
// into 0x66B6FC; logs [D-PROBE]. Only when UnderControl=1 && NativePick=1.
static int g_bossAttackIntentProbeModes = 0;
// [optional] bossAttackIntentGate234 (R266 probe): 1 = temporarily clear the
// CMob+0x234 picker gate (save/restore around 0x66E7AF + 0x66A517 calls only)
// when it is non-zero under control. Default 0 = untouched.
static int g_bossAttackIntentGate234 = 0;
// [optional] bossAttackIntentGate240 (R285): 1 = temporarily clear CMob+0x240
// (FREEZE counter) around the native picker calls and the 0x66B6FC emit.
static int g_bossAttackIntentGate240 = 0;
// [optional] bossAttackIntentCalm (R271): 1 = slower controlled-BOSS attack
// pacing (picker 1400->2200 ms, busy-reset 450->1200 ms) so the attack
// animation finishes before the next one starts. Default 0 = r267a pacing.
static int g_bossAttackIntentCalm = 0;
// [optional] bossAttackIntentRejectBadArg3 (R271): 1 = reject native picker
// hits whose arg3 is outside [0,0xFFFF] (uninitialised stack garbage that
// plays an attack animation with no effect/damage). Default 0 = untouched.
static int g_bossAttackIntentRejectBadArg3 = 0;
// [optional] R273: unified 5s cadence, FREEZE animation skip, phoenix weakness remap.
static int g_bossAttackIntentUnifiedCd = 0;
static int g_bossFreezeAnimFix = 0;
static int g_bossFreezeAnimType = -1;
static int g_phoenixElementWeakFix = 0;
static int g_phoenixWeakSlotFire = 20;   // 0x14 = poison slot
static int g_phoenixWeakSlotIce = 16;    // 0x10 = lightning slot
static int g_phoenixWeakSticky = 0;      // R274: keep phoenix weakness across status refreshes
static int g_phoenixWeakStickyMs = 30000;
static int g_phoenixWeakFireMs = 10000;  // R278: fire phoenix real debuff lifetime (ms)
static int g_bossActionUnstickMs = 0;    // R281: release foreign busy lock (FREEZE pin) after N ms
static int g_bossFreezeVisualSkip = 0;   // R287: skip 0x66B562 freeze work (9BBD88+6642B0) for BOSS
static int g_bossFreezeEffectSkip = 0;   // R287: skip 0x6642B0 freeze effect rebuild for BOSS
static int g_bossFreezePoseClear = 0;    // R290: clear +0x240/+0x528/+0x52c for BOSS while frozen
static int g_bossStatusAnimGate = 0;     // R291: skip status-apply pose lock (0x67205F) for BOSS
static int g_bossIdleAnimFix = 0;        // R292: skip BOSS local wander gen (0x6684B0) that resets SetAnim every tick
static int g_bossNativeAtkGate = 0;      // R296: BOSS native raw 12..29 -> 6 (wander) unless emitted by Decide
static int g_bossFxDedupe = 0;           // R299: skip native every-frame 0x66D9C0 empty skill fx for BOSS
static int g_bossFxDedupeMs = 400;       // R299: same-(mob,raw) window for non-Decide 0x66D9C0 callers
static int g_bossFreezeTintHold = 0;     // R299: hold last BOSS tint across white frames of 0x66E9F7
static int g_bossFreezeTintHoldMs = 600; // R299: hold window (ms) for the tint guard
static int g_bossNativeAiUnderControl = 0; // R301: read-side BOSS gate bypass, native AI cadence
// [optional] assassinNative (R38 AN1): 1 = 4221001 also takes the weapon-typed
// native crit base (0x765095) on top of its WZ 90/250, so it eats passive +
// sharp eyes + stun mastery 5110000 + war-god 21110000 + C2 like any other
// skill. Daggers return 0/0 from that call, so a 420 is unchanged. Default 1.
static int g_assassinNative = 1;
// R68 rush probe: log command=8 dash segments in client movement packets.
static int g_assassinRushProbe = 0;
static int g_assassinDashClamp = 1;   // R111: 1 = clamp the 150px final-hit lunge
// R123: how much of the 150px lunge to keep. 0 = stay on the spot, 150 = stock.
// The destination is the encrypted pair at player+0x20/+0x38; both that pair and
// the outgoing element are rewritten together so the server agrees.
static int g_assassinDashMax = 0;
// R133: the frame-top clamp is read-only until this is 1.  Keeps the external
// WAND_EXT offsets (CUserLocal+0x116C) inspectable on a live client before any
// write is allowed; flipping the ini key needs no rebuild.
static int g_assassinDashApply = 0;
// R137 weather wind: standalone module, off by default. All knobs are config-only.
static int g_weatherWind       = 0;   // 0=off (native drift), 1=install wind cave
static int g_weatherWindSpread = 150; // per-particle +/- px (native=100)
static int g_weatherWindGust   = 300; // prevailing wind max px (0=no gust)
static int g_weatherWindCalm   = 0;   // 1=force native +/-100 regardless of sky
static int g_weatherWindProbe  = 0;   // 1=DebugView one-shot diagnostics
// R138d: per-sky wind overrides (see WeatherWind.h). sandMin/Max/default restore
// the kaentake sandstorm that R137's gust-600 formula flattened to zero.
static int g_weatherWindSandMin = 1200;
static int g_weatherWindSandMax = 1800;
static int g_weatherWindSandSpread = 260;
static int g_weatherWindBlizzMin = 150;
static int g_weatherWindSnowSlantMin = 45;
static int g_weatherWindSnowSlantMax = 75;
static int g_weatherWindSnowSpread = 90;
// R142: shared drift direction for blizzard flakes and the fixed-rx fog bands.
static int g_windDriftDir = -1;
// R138: full weather system (day/night + 9 skies + lamps + sway + ground fx).
// Off by default. NOTE: the full system does NOT compile weatherwind.cpp (that
// module was excluded to avoid a duplicate WeatherWind_NextDrift symbol), so the
// standalone wind cave above must still be armed when weatherFull=1, otherwise
// sandstorm/blizzard/leaf drift falls back to the native +/-100 straight down.
static int g_weatherFull = 0;         // 1=attach the full ported weather system
static int g_weatherDiag = 0;         // R138b: 1=bundled module log macros -> client.log
static bool g_rememberPassword = false; // R188: 0262 记住密码（默认关，需上机冒烟）
// R138d sway tuning, config-driven so "slides instead of bends" is fixable
// without a rebuild. Defaults match the compiled weathersway.cpp constants.
static float g_swayLeanMax = 0.060f;
static float g_swayPeriodCalm = 1300.0f;
static float g_swayPeriodRough = 700.0f;
static float g_backdropAlpha = 1.0f;   // R142: 1=opaque injected sky/dust backdrop
// R138d rain slant: whole rain sheet is a type-7 back whose rx is IGNORED by the
// engine (0x63DEE0: flagA=0 -> horizontal delta=0, byte-verified). This injects a
// per-sheet horizontal scroll on the capture path; 0 = off (native vertical rain).
static int g_rainSlant = 0;
static int g_snowSlant = 0;   // R141: snowflake slant (type-7 back ignores rx)
// R140: opt-in frame drivers + sandstorm tint override. All default off/neutral.
static int g_groundFx = 0;      // 1=drive puddle/splash/accum/move _Frame() each tick
static int g_swayBend = 0;      // 1=canvas-bend sway (root fixed, crown moves most)
// R142: the stock sandstorm canvas (nightDesert/19) is intrinsically orange-red.
// R141's 0,0,0 default left it that way and the user still saw red on wx7, so the
// default is now a yellow-sand MULTIPLIER: red reduced, green kept, blue suppressed.
static int g_sandTintR = 175;
static int g_sandTintG = 255;
static int g_sandTintB = 75;
static int g_dustSeamFlip = 1;
static int g_frontBackNoTint = 1;  // R143: rope-ladder rectangles on 104040000/1/2
static int g_hideDesertGlowNight = 1;  // R144: hide desert.img 22..28 sun/halo at night
static int g_dustParallax = -12;  // R146: injected dust sky ry (orig tuned -12); 100 caused Y-scroll
static int g_skyParallax = -15;   // R146: injected gradient ry (orig tuned -15)
static int g_coverParallax = 0;   // R147: g_back0 opaque cover ry; 0=pinned (no Y-scroll)
static int g_forceHideNativeSky = 1;  // R147: hide map's own sky at night (kills reverse clouds)
static int g_skyRepeatAsSky = 1;      // R148: repeat-no back is sky (fixes Magatia split cloud)
// R149: native-sky fields, golden hour and sandstorm scenery dye.
static std::string g_nativeSkyFields = "261000000";
static std::string g_keepNativeSkyFields = "100000000";  // R150: Henesys cloud at dusk
static std::string g_noSkyFields = "";                   // R150: opt-in full-stock fields
// R151
static std::string g_keepNativeSkyBanks = "grassySoil";  // 170 maps share this backdrop
static int g_cloudMode = 1;                              // 0 stock / 1 native cloud / 2 injected opaque
static int g_swayRope = 1, g_swayLadder = 0;             // player doesn't ride a ladder
static int g_swayTreeMaxW = 300, g_swayTreeMaxH = 250;   // historical foliage band
static int g_dawnR = 0xF2, g_dawnG = 0x9E, g_dawnB = 0xB8;
static int g_duskR = 0xFF, g_duskG = 0x78, g_duskB = 0x28;   // warmer orange than R140 gold
static float g_goldenStrength = 0.92f;
static int g_sandTintScenery = 1;
static int g_assassinBGateProbe = 0;  // R138c: 1=log type-3 predecessor at AddItem 0x68AB85 (route-B gate 3)
// R152 route-B no-lunge: 0=off (probe-only behavior), 2=rewrite the type-3/+150
// lunge to its type-8 origin at the AddItem entry (0x68AB85). Min/max |dx|
// window and whether the window is required are config-tunable so lowering the
// WZ lt.x lunge distance later only needs a config change, not a recompile.
static int g_assassinDashMode = 0;
static int g_assassinDashMinDist = 100;
static int g_assassinDashMaxDist = 220;
static int g_assassinDashRequireWindow = 1;
static int g_assassinLungeMaxDy = 200; // R154: vertical lunge gate (cross-platform dy)
// R166 (final): the assassination finisher (4221001) always lands on the spot.
// One cave at 0x950DB4; the kill switch defaults to 1 because this is now the
// shipped behaviour (teleport + flash-back + terrain gate + phantom touch gone).
static int g_assassinFinisherInPlace = 1;
// R167 diag (all default 0): read-only movement/attack tracing for the two
// open reports (finisher missing nearby mobs, dash pulling back to a mob).
static int g_assassinPosProbe = 0;
static int g_assassinDashProbe = 0;
static int g_assassinAtkProbe = 0;
// R168 diag (default 0): landing-point probe 0x958096 + attack-data probe
// 0x9529F4.  Read only; with the key at 0 the build behaves like j4.
static int g_assassinSceneProbe = 0;
// R169: finisher re-targeting (default 0 -- diagnostic build until verified).
static int g_assassinFinisherRetarget = 0;
extern "C" void WeatherLog_SetDiag(int v);
extern "C" bool RememberPassword_Install(bool enable); // R188: 0262 记住密码（默认关）
// R74: assassinNoRush 0=off (default), nonzero=cancel the 4221001 dash by
// rewriting the packet endpoint + local coordinate back to the segment start.
static int g_assassinNoRush = 0;
// R99: the R95/R96 dash cave switches (assassinLungeProbe / assassinNoLunge)
// are retired. The cave target was proven dead in R96 and the R97 rewrite
// crashed the client, so both keys are now ignored if still present in a
// stale config.
// R42 (ZiMo v2 native patches): all four are gameplay-changing exe byte
// patches lifted from ZiMo ijl15.dll 0x10011820. They are OFF by default so a
// merged dll + stock config stays bit-identical to the R41 baseline. Every
// site is verified against the shipped exe bytes before writing; a different
// client build is skipped instead of crashing. Set the matching [optional]
// key to true to enable, then restart the client (read once at attach).
static bool g_banFist = false;
static bool g_strengthenSewer = false;
static bool g_unStopAttack = false;
static bool g_unlockSP = false;
// R182b: [optional] SnipeFix -- one-shot snipe (3221007) client-side branch.
// 0x0078E4DB jne(0x75) -> jmp(0xEB), 2 bytes, no codecave. Off by default.
static bool g_snipeFix = false;
static bool g_autoFlashJump = false; // R105: [flashjump] AutoFlashJump, off by default
// R184: job gate removal + dual-skill fallback + experimental up-jump.
static bool g_fjAllowAllJobs = true;  // false = keep the historical 411/412-only gate
static int  g_fjSkillId = 0;          // 0 = probe 4111006 then 14101004; else force that id
static bool g_fjKeyProbe = false;     // R185: dump CInputSystem key state on each jump
// R186: 上跳（↑ + 二段跳 = 垂直上冲）。0x96C031 是跳跃垂直速度计算点。
// 键源改 Windows API：R185 keyprobe 实测 0xBEC33C 不是输入系统（w0=堆指针、
// 索引读值不像键状态），[player+0x570] bit0 也证伪了（那是左右朝向，±350）。
static bool g_fjUpJump = false;       // master switch for the up-jump cave
static int  g_fjUpSpeed = -450;       // vertical speed used when up-jumping (more negative = higher)
// R184: split the old all-or-nothing StrengthenSewer into per-skill keys.
// 0 ms = leave the exe byte alone; >0 = verified immediate write.
static int  g_horseStaggerMs = 0;      // 回马硬直  push imm16 @0x953055 (exe 480)
static int  g_horseRushCdMs = 0;       // 回马 CD   add edi,imm32 @0x9530FD (exe 1960)
static int  g_risingDragonCdMs = 0;    // 升龙 CD   mov eax,imm32 @0x953689 (exe 1000)
static bool g_boneChargeSkip = false;  // 贯骨免蓄力 @0x968278 (免蓄力组第一项)
static bool g_doubleSwingTerrain = false; // 一出双击无视地形 @0x950D96
static bool g_doubleSwingNoLock = false;  // 一出双击取消复用锁 @0x950D48
static bool g_standAttackNoLimit = false; // 站立重复攻击限制 @0x9536E0 (unStopAttack 同址)
// R185: 连锁闪电/穿透箭无伤害衰减 + 穿透箭无蓄力（与 #10 同批）
static bool g_noDamageDecay = false;      // 0x75C004 mov[esi],eax(89 06) -> jmp short(EB 00)
static bool g_pierceNoCharge = false;     // 0x968048 jmp rel32 0x10EE -> 0x0007

// R187: forum 0254 '能抄未上机' batch. Each site gets its own switch, default
// OFF, with exact-byte verification before any write (foreign build => skip).
static bool g_instantFinal    = false; // 0x95795E add eax,[ebp+0x14] -> add eax,0 (83 C0 00)
static bool g_noTargetRush    = false; // 0x951348 -> 0x1C (落叶斩无需索敌/原地)
static bool g_teleportAir     = false; // 0x957C2D je rel32 -> 6x NOP (瞬移空中)
static bool g_boomerangAir    = false; // 0x950B4F rel32 -> 0x100 (一出双击空中)
static bool g_dropCashItem    = false; // 0x4F350C/0x4F351E jne rel32 -> 6x NOP
static bool g_npcFastText     = false; // 0x9A4482 jle short -> 2x NOP
// R188: HurricaneFix 回滚——服主实测 banFist=1 已阻止暴风箭雨/速射击挥拳，此 patch 不再需要。
static bool g_worldMapCap     = false; // 0x9EA032 0x8E(142) -> 0xB4(180)（服主闭合，保留键但暂不投入）
static bool g_jumpCastMagic   = false; // 0x9539FA jnz(75 0F) -> jmp(EB 0F) 跳跃时魔法攻击
static bool g_jumpCastArrow   = false; // 0x9559E5 jnz(75 2E) -> jmp(EB 2E) 跳跃时射箭

// R200: legacy ChainHits (0x9828A5) removed -- CE proved that dispatch chain
// is not on the chain-lightning path (five breakpoints all silent).
// R193: real segment table at 0x955F16, driven by chainHitCount/chainHitCap.
static bool g_chainHitCount = false;
// R199: per-target hit cap for chain lightning (default 6). The kTable value
// is clamped to this, so N=1 gives 6 instead of 12 (max x3 instead of x6).
// Set 12 in config.ini to restore the original 12-hit behaviour.
static long g_chainHitCap = 6;
// R199: 5110000 Stun Mastery also applies to mage magic (C1 pipeline at
// 0x79184E). Off by default; effect is NOT discounted (full WZ prop/damage).
static bool g_magicStunCrit = false;
// R201: opt-in stage probe for magicStunCrit. Off by default; when on, each
// C1 hit logs [msc] hit/stage/level/prop/damage to DebugView.
static bool g_magicStunDiag = false;

// R211: skip the CLIENT LOCAL TICK number draw at 0x667684, keeping the 0xF6
// server broadcast (one F6 per DOT, correct per-DOT values and expiry). Fixes
// the multi-DOT case where the single-slot local tick only announced the last
// DOT. Off by default; [optional] dotLocalTickNumberHide=1 to enable.
// R214: that broadcaster has FOUR structurally identical groups (0x24C/ts45C,
// 0x300/ts460, 0x2F0/ts464, linked list 0x39C). The Sin (fly) poison writes
// BOTH 0x24C and 0x300 with the same 0xF2 short value, so r211 killed only one
// of the two local copies and a 32767 stayed on screen next to F6's real
// number (measured: both slots == 0x7FFF, sid 0x406465). Groups 1+2 now share
// this key. Group 3 (call 0x667720) and group 4 (call 0x667794) untouched.
static int g_dotLocalTickNumberHide = 0;

// R212: force new fire-DOT skills onto the native orange tint path.
// 0x66F193 loads skillId from [ebp-0x3c], then a switch maps a few hardcoded
// IDs to an RGB colour in [ebp-0x10]. 2121003 (Fire Phoenix) and 5211004
// (Flame Jet) land on 0x66F27A (orange 0x00FFA0A0); the new fire DOTs fall
// through to the no-colour branch, which is why a later fire DOT wipes the
// previous tint. The cave checks a 14-ID list and redirects those IDs to
// 0x66F27A. skillId register/[ebp-0x3c] is left untouched, so the separate
// mob mini-animation lookup still uses the original ID.
// Off by default; config key [optional] fireDotTint=1.
int g_fireDotTint = 0;   // R276: shared with CombatDamage.cpp (0x66F193 now owned by PhoenixTickCave)

// R105: auto flash-jump (double-tap jump -> DoActiveSkill 4111006).
// Lifted from flarum 0321 (post 2525) verbatim in mechanism; only jobs 411/412.
// Off by default; hook is only installed when [flashjump] AutoFlashJump=1.
// NOTE: the up-arrow instant-rise half (0x96C031) is NOT implemented here:
// 0321 author confirmed no code for it and there is no arrow-key state source.
namespace FlashJump {
	constexpr DWORD kJump = 0x0094C383;          // CUserLocal::Jump (hook target)
	constexpr DWORD kDoActiveSkill = 0x00966F7A; // called, not hooked (PatchSite owns it)
	constexpr DWORD kClientTick = 0x00987257;
	constexpr size_t kJobCodeVtableOffset = 16;
	constexpr int kSkillA = 4111006; // 飞侠系二段跳
	constexpr int kSkillB = 14101004; // 另一分支二段跳（同一「二段跳」名）
	constexpr int kMinGapMs = 40;
	constexpr int kMaxGapMs = 320;
	constexpr int kRearmGapMs = 120;

	using GetJobCodeFn = int(__thiscall*)(void*);
	using JumpFn = int(__thiscall*)(void*, int);
	using DoActiveSkillFn = int(__thiscall*)(void*, int, int, int*);
	using ClientTickFn = int(*)();

	static JumpFn s_jump = reinterpret_cast<JumpFn>(kJump);
	static DoActiveSkillFn s_doActiveSkill = reinterpret_cast<DoActiveSkillFn>(kDoActiveSkill);
	static ClientTickFn s_clientTick = reinterpret_cast<ClientTickFn>(kClientTick);
	static void* s_lastUser = nullptr;
	static int s_lastJumpTick = 0;
	static int s_lastFlashTick = 0;
	// R186: armed = the next jump-speed calculation (0x96C031) should turn the
	// jump into a straight vertical rise. Set right before casting the dash
	// skill, consumed (and zeroed) by the cave, cleared on a failed cast.
	static volatile int s_upArmed = 0;
	static int s_upSpeed = -450;

	static int GetJobCode(void* pUser) {
		if (!pUser) return -1;
		auto vtable = *reinterpret_cast<uintptr_t**>(pUser);
		if (!vtable) return -1;
		auto fn = reinterpret_cast<GetJobCodeFn>(vtable[kJobCodeVtableOffset]);
		return fn ? fn(pUser) : -1;
	}

	static int s_cachedSkillId = 0; // 0 = not probed; reset when the local user changes

	static bool CastSkill(void* pUser, int skillId) {
		int nativeResult = 0;
		const int r = s_doActiveSkill(pUser, skillId, 0, &nativeResult);
		return (r != 0 || nativeResult == 3);
	}

	static void TryFlashJump(void* pUser) {
		const int job = GetJobCode(pUser);
		// R184: the 411/412 gate is now config-controlled. 服主实测这两个职业码可用，
		// 但其他分支同样有 14101004 二段跳，故默认放开（AllowAllJobs=true）。
		if (!g_fjAllowAllJobs && job != 411 && job != 412) {
			s_lastUser = pUser;
			s_lastJumpTick = 0;
			return;
		}
		(void)job;
		if (s_lastUser != pUser) {
			s_lastUser = pUser;
			s_lastJumpTick = 0;
			s_lastFlashTick = 0;
			s_cachedSkillId = 0;
		}
		const int now = s_clientTick();
		if (now - s_lastFlashTick < kRearmGapMs) {
			s_lastJumpTick = now;
			return;
		}
		const int gap = now - s_lastJumpTick;
		s_lastJumpTick = now;
		if (s_lastJumpTick <= 0 || gap < kMinGapMs || gap > kMaxGapMs) return;

		// R184: skill selection. Forced id wins; otherwise probe 4111006 then
		// 14101004 once and cache which one the local client accepted.
		// R186: arm the up-jump cave when ↑ is held at the moment of the cast.
		// GetAsyncKeyState, not the client's input system: keyprobe proved
		// 0xBEC33C is not a usable key-state root in this exe.
		s_upArmed = (g_fjUpJump && (GetAsyncKeyState(VK_UP) & 0x8000)) ? 1 : 0;
		int usedId = 0;
		bool ok = false;
		if (g_fjSkillId == kSkillA || g_fjSkillId == kSkillB) {
			usedId = g_fjSkillId;
			ok = CastSkill(pUser, usedId);
		} else if (s_cachedSkillId) {
			usedId = s_cachedSkillId;
			ok = CastSkill(pUser, usedId);
		} else {
			usedId = kSkillA;
			ok = CastSkill(pUser, usedId);
			if (!ok) {
				usedId = kSkillB;
				ok = CastSkill(pUser, usedId);
			}
			if (ok) s_cachedSkillId = usedId;
		}
		if (ok) {
			s_lastFlashTick = now;
			s_lastJumpTick = 0;
		} else {
			s_upArmed = 0; // no dash happened -> never convert a later normal jump
		}
	}

	// R185: key-state probe for the up-jump prerequisite. WAND_EXT lists
	// CInputSystem @0xBEC33C with key state at +0x824[vk], but MEMORY warns the
	// global roots in this exe are unreliable, so we print both interpretations
	// (0xBEC33C as a pointer to the object, and as the object itself) plus both
	// indexing conventions: Set1 scan code vs Windows VK. ↑ = scan 0x48 / VK 0x26,
	// space = scan 0x39 / VK 0x20.
	static constexpr DWORD kInputSystem = 0xBEC33C;
	static void KeyProbe() {
		static DWORD last = 0;
		const DWORD now = GetTickCount();
		if (now - last < 150) return;
		last = now;
		char b[176];
		const unsigned char* raw = reinterpret_cast<const unsigned char*>(kInputSystem);
		unsigned int word0 = 0;
		memcpy(&word0, raw, 4);
		const unsigned char* asPtr = reinterpret_cast<const unsigned char*>(word0);
		unsigned int up48 = 0, up26 = 0, sp39 = 0, sp20 = 0;
		unsigned int a48 = 0, a26 = 0, a39 = 0, a20 = 0;
		if (asPtr) {
			up48 = asPtr[0x824 + 0x48]; up26 = asPtr[0x824 + 0x26];
			sp39 = asPtr[0x824 + 0x39]; sp20 = asPtr[0x824 + 0x20];
		}
		// second interpretation: 0xBEC33C is the object base itself
		a48 = raw[0x824 + 0x48]; a26 = raw[0x824 + 0x26];
		a39 = raw[0x824 + 0x39]; a20 = raw[0x824 + 0x20];
		wsprintfA(b,
			"[keyprobe] w0=%08X ptr(48=%u 26=%u 39=%u 20=%u) self(48=%u 26=%u 39=%u 20=%u)\r\n",
			word0, up48, up26, sp39, sp20, a48, a26, a39, a20);
		OutputDebugStringA(b);
	}

	static int __fastcall JumpHook(void* pUser, void* /*edx*/, int a2) {
		const int result = s_jump(pUser, a2);
		if (!pUser) return result;
		__try { TryFlashJump(pUser); }
		__except (EXCEPTION_EXECUTE_HANDLER) { }
		if (g_fjKeyProbe) {
			__try { KeyProbe(); }
			__except (EXCEPTION_EXECUTE_HANDLER) { }
		}
		return result;
	}

	// R186: up-jump cave at 0x0096C031. Original 5 bytes are B9 06 FF FF FF
	// (mov ecx, 0xFFFFFF06 = -250). Per the surrounding code:
	//   0x96c02b lea eax,[eax+eax*4] / shl eax,2   -> eax = jump-force * 20
	//   0x96c031 mov ecx,-250 / sub ecx,eax        -> ecx = vertical speed
	//   0x96c039 mov [ebp+8],ecx                   -> vertical (negative = up)
	//   [ebp+0xc]                                  -> horizontal speed
	// When armed: horizontal := 0, vertical := s_upSpeed - eax. Resume at
	// 0x96c038 (push ecx / mov [ebp+8],ecx) with the exact same stack shape.
	__declspec(naked) void FlashJumpUpCave(void) {
		__asm {
			push edx
			mov  edx, dword ptr [s_upArmed]
			test edx, edx
			jz   short uj_native
			mov  dword ptr [s_upArmed], 0
			mov  dword ptr [ebp + 0xc], 0
			pop  edx
			mov  ecx, dword ptr [s_upSpeed]
			sub  ecx, eax
			push 0x0096C038
			ret
		uj_native:
			pop  edx
			mov  ecx, 0xFFFFFF06
			sub  ecx, eax
			push 0x0096C038
			ret
		}
	}

	static void Install() {
		Memory::SetHook(true, reinterpret_cast<void**>(&s_jump),
			reinterpret_cast<void*>(JumpHook));
	}
}

// R190: chain lightning 2221006 extra hits. Native code at 0x9828A5:
//   8B 4D 0C              mov ecx,[ebp+0xC]        ; skill object
//   81 39 4A 1C 23 00     cmp dword ptr [ecx],0x231C4A ; HEAL
//   8B 45 B8              mov eax,[ebp-0x48]
//   75 09                 jne 0x9828BC
//   C7 45 08 01 00 00 00  mov dword ptr [ebp+8],1   ; HEAL = 1 segment
//   33 C0                 xor eax,eax
//   0x9828BC              and dword ptr [ebp-0x4C],0
// Cave replaces the first 5 bytes, reproduces HEAL and all other skills, and
// adds one case: skill 0x21E3CE -> [ebp+8] = kTable[N-1] with N in [1,6].
// kTable = {12,6,4,3,2,2}: N=5 floor(10/5)=2 (服主 11-25 拍板).
static bool R42VerifyBytes(DWORD va, const unsigned char* expected, int n); // fwd decl
// R193: real chain-lightning segment hook. 0x955F16 is the 6-byte
// `jle 0x956731` immediately after `mov [ebp-0x2C],eax` (eax = target count
// returned by 0x67886D). [ebp-0x64] is the per-target hit count = attackCount
// clamped to 15 (set at 0x955B8C), consumed by the repeat loop 0x956951..0x956ACC
// and passed to C1 at 0x956879. kTable{N-1} keeps total hits at 12 for N=1..6.
// The final `cmp [ebp-0x2C],0` exactly reproduces the flags of the original
// `test eax,eax` at 0x955F11, so the relocated jle behaves identically.
namespace ChainHitCount {
	static const unsigned char kTable[6] = { 12, 6, 4, 3, 2, 2 };

	__declspec(naked) static void Cave(void) {
		__asm {
			cmp  byte ptr [g_chainHitCount], 0
			je   short chc_native
			mov  eax, dword ptr [ebp - 0x2C]     ; N targets (0x67886D result)
			test eax, eax
			jle  short chc_native
			cmp  eax, 6
			jle  short chc_ok
			mov  eax, 6
		chc_ok:
			dec  eax
			movzx eax, byte ptr [kTable + eax]
			; R199: clamp per-target hits to g_chainHitCap (default 6).
			; N=1: 12 -> 6 (max x3); N=2..6 unchanged (6/4/3/2/2).
			; Set chainHitCap=12 to restore the full 12-hit behaviour.
			mov  ecx, dword ptr [g_chainHitCap]
			test ecx, ecx
			jle  short chc_store               ; cap<=0: keep kTable value
			cmp  eax, ecx
			jle  short chc_store
			mov  eax, ecx
		chc_store:
			mov  dword ptr [ebp - 0x64], eax     ; per-target hit count
		chc_native:
			cmp  dword ptr [ebp - 0x2C], 0       ; replay 0x955F11 flags
			jle  short chc_skip
			push 0x00955F1C
			ret
		chc_skip:
			push 0x00956731
			ret
		}
	}

	static void Install() {
		static const unsigned char exp[] = {
			0x0F, 0x8E, 0x15, 0x08, 0x00, 0x00
		};
		if (!R42VerifyBytes(0x955F16, exp, 6)) return; // foreign build: skip
		Memory::CodeCave(reinterpret_cast<void*>(Cave), 0x955F16, 6);
	}
}

// R199: 5110000 Stun Mastery for mage magic. C1 (0x791617) has an identical
// passive-crit injection block at 0x7917F1..0x79184B for skill 22140000, but
// its roster lacks 5110000. We extend at 0x79184E, right after [ebp-0x24]
// (crit damage total) is finalised and before the single crit roll.
// Structure mirrors PDamage's 0x78E1D3..0x78E253 block verbatim:
//   stun gate [target+0x94]!=0 (target = [ebp+0x18], user CE-confirmed),
//   getSkillLevel(0x4DF8F0=5110000) via 0x7616F6, 0x416563 protected reads,
//   prop(+0xF4) clamped <=100 -> [ebp+0xC] (crit rate),
//   damage(+0xD0) raw -> [ebp-0x24] (crit damage). No discount.
// Native path replays 0x79184E..0x791853 byte-exact; EAX/ECX preserved.
// R201: stage counters, only printed when magicStunDiag=1.
static volatile long g_mscStage = 0;
static volatile long g_mscHits = 0;
static volatile long g_mscLevel = 0;
static volatile long g_mscProp = 0;
static volatile long g_mscDamage = 0;
// R201b: raw values even on the failing path (pointers printed as low 32-bit hex).
static volatile long g_mscRawLevel = 0;
static volatile long g_mscChr = 0;
static volatile long g_mscMgr = 0;
static volatile long g_mscTarget = 0;

static void MscTrace(void)
{
	if (!g_magicStunDiag) return;
	char b[256];
	wsprintfA(b, "[msc] hit=%d stage=%d lvl=%d raw=%d chr=%08X mgr=%08X tgt=%08X prop=%d dmg=%d\r\n",
		g_mscHits, g_mscStage, g_mscLevel, g_mscRawLevel,
		g_mscChr, g_mscMgr, g_mscTarget, g_mscProp, g_mscDamage);
	OutputDebugStringA(b);
}

namespace MagicStunCrit {
	__declspec(naked) static void Cave(void) {
		__asm {
			cmp  byte ptr [g_magicStunCrit], 0
			je   short msc_native
			push ebx
			push esi
			push edi
			mov  dword ptr [g_mscStage], 0
			inc  dword ptr [g_mscHits]
			mov  dword ptr [g_mscLevel], 0
			mov  dword ptr [g_mscProp], 0
			mov  dword ptr [g_mscDamage], 0
			; stun gate: [ebp+0x18] is the mob (CE-confirmed in R198); +0x94 is the stun flag
			mov  ecx, dword ptr [ebp + 0x18]
			test ecx, ecx
			jz   short msc_done
			mov  dword ptr [g_mscTarget], ecx
			cmp  dword ptr [ecx + 0x94], 0
			je   short msc_done
			mov  dword ptr [g_mscStage], 1
			; getSkillLevel(5110000, chr=[ebp+8]) -> level in eax.
			; Use [ebp+0x40] as the level-out slot: same slot the native
			; 22140000 block uses at 0x7917F7, and it is overwritten again
			; at 0x791861 right after our hook, so it is safe here.
			; Do NOT use [ebp+0x24] -- that is C1's 8th stack argument.
			and  dword ptr [ebp + 0x40], 0
			lea  eax, [ebp + 0x40]
			push eax                             ; level out
			push 0x4DF8F0                        ; 5110000
			push dword ptr [ebp + 8]             ; chr
			; 🔴 R202a: MASM emits B9 (mov ecx,imm32) for the literal form
			; `mov ecx, dword ptr [0xBE78DC]` -- i.e. the ADDRESS, not the
			; manager pointer. r201b log `mgr=00BE78DC` proved it; getSkillLevel
			; then uses ecx+4 as a table base and returns 0 -> raw=0.
			; Force a real dereference through a register: BA imm32 / 8B 0A.
			push edx
			mov  edx, 0xBE78DC
			mov  ecx, dword ptr [edx]
			pop  edx
			mov  dword ptr [g_mscMgr], ecx
			; 0x7616F6 = ret 0xC (stdcall, 3 args auto-cleaned).
			; 0x760F23 = ret 4   (stdcall, 1 arg auto-cleaned).
			; 0x416563 = cdecl   -- CALLER must clean 2 args.
			; naked asm cannot encode `call imm32` (C2415) -- use
			; register-indirect `mov eax,imm / call eax`.
			mov  eax, 0x7616F6
			call eax                             ; -> eax = level, ret 0xC
			mov  dword ptr [g_mscRawLevel], eax
			mov  ecx, dword ptr [ebp + 8]
			mov  dword ptr [g_mscChr], ecx
			mov  eax, dword ptr [g_mscRawLevel]
			test eax, eax
			jle  short msc_done
			mov  dword ptr [g_mscStage], 2
			mov  dword ptr [g_mscLevel], eax
			mov  edi, eax                        ; level
			; 0x760F23 is fastcall: ecx = level-out value, stack arg = level
			mov  ecx, dword ptr [ebp + 0x40]
			test ecx, ecx
			jz   short msc_done
			push edi
			mov  eax, 0x760F23
			call eax                             ; -> eax = skill entry, ret 4
			test eax, eax
			jz   short msc_done
			mov  dword ptr [g_mscStage], 3
			mov  esi, eax                        ; skill entry
			; prop = [entry+0xF4], clamp <=100, add to [ebp+0xC]
			push dword ptr [esi + 0xFC]
			lea  eax, [esi + 0xF4]
			push eax
			mov  eax, 0x416563
			call eax                             ; -> eax = prop (cdecl)
			add  esp, 8                          ; caller cleans the 2 args
			cmp  eax, 100
			jle  short msc_prop_ok
			mov  eax, 100
		msc_prop_ok:
			mov  dword ptr [g_mscProp], eax
			add  dword ptr [ebp + 0xC], eax
			; damage = [entry+0xD0], raw, add to [ebp-0x24]
			push dword ptr [esi + 0xD8]
			lea  eax, [esi + 0xD0]
			push eax
			mov  eax, 0x416563
			call eax                             ; -> eax = damage (cdecl)
			add  esp, 8                          ; caller cleans the 2 args
			mov  dword ptr [g_mscDamage], eax
			add  dword ptr [ebp - 0x24], eax
			mov  dword ptr [g_mscStage], 4
		msc_done:
			mov  eax, offset MscTrace
			call eax
			pop  edi
			pop  esi
			pop  ebx
		msc_native:
			; replay overwritten 0x79184E..0x791853 (5 bytes):
			; mov ecx,[ebp+0x1C] / test ecx,ecx
			mov  ecx, dword ptr [ebp + 0x1C]
			test ecx, ecx
			push 0x00791853
			ret
		}
	}

	static void Install() {
		// original 5 bytes at 0x79184E: 8B 4D 1C 85 C9
		static const unsigned char exp[] = { 0x8B, 0x4D, 0x1C, 0x85, 0xC9 };
		if (!R42VerifyBytes(0x79184E, exp, 5)) return; // foreign build: skip
		Memory::CodeCave(reinterpret_cast<void*>(Cave), 0x79184E, 5);
	}
}

// R211: skip the CLIENT LOCAL TICK's number draw only.
// 0x667684 is the local 1s-tick call to 0x6691D3 (E8 4A 1B 00 00). The next
// instruction 0x667689 (mov [ebx+0x45C],esi) updates the tick timestamp and is
// deliberately kept, so the state machine still advances normally.
// The F6 pipeline uses a DIFFERENT call site (0x66C6E4), as do all ordinary
// attacks, so patching here cannot touch the authoritative number, tint,
// mini-animation, or any other attack's damage numbers.
namespace DotLocalTickNumberHide {
	// group 1: value mob+0x24C, timestamp +0x45C, call @0x667684
	__declspec(naked) static void Cave1(void) {
		__asm {
			cmp  dword ptr [g_dotLocalTickNumberHide], 0
			je   short g1_native
			; switch on: E9 entry does NOT push a return address, so ESP points
			; straight at the 4 dword args pushed at 0x66767E..0x667681.
			; Drop them, then resume at 0x667689 (timestamp store kept).
			add  esp, 0x10
			push 0x00667689
			ret
		g1_native:
			; replay the original 5-byte call E8 4A 1B 00 00 -> 0x6691D3
			push 0x00667689
			push 0x006691D3
			ret
		}
	}

	// group 2: value mob+0x300, timestamp +0x460, call @0x6676D2
	// R214: mirror slot of group 1; the Sin poison fills both, so both local
	// copies must go or the second one still shows the short-capped 32767.
	__declspec(naked) static void Cave2(void) {
		__asm {
			cmp  dword ptr [g_dotLocalTickNumberHide], 0
			je   short g2_native
			add  esp, 0x10
			push 0x006676D7
			ret
		g2_native:
			; replay the original 5-byte call E8 FC 1A 00 00 -> 0x6691D3
			push 0x006676D7
			push 0x006691D3
			ret
		}
	}

	static void Install() {
		static const unsigned char e1[] = { 0xE8, 0x4A, 0x1B, 0x00, 0x00 };
		static const unsigned char e2[] = { 0xE8, 0xFC, 0x1A, 0x00, 0x00 };
		if (R42VerifyBytes(0x667684, e1, 5))
			Memory::CodeCave(reinterpret_cast<void*>(Cave1), 0x667684, 5);
		if (R42VerifyBytes(0x6676D2, e2, 5))
			Memory::CodeCave(reinterpret_cast<void*>(Cave2), 0x6676D2, 5);
	}
}

// R212: force a new fire DOT onto the native orange tint path.
// 0x66F193 original bytes: 8B 45 C4 (mov eax,[ebp-0x3c] = skillId)
//                         B9 BE BC 21 00 (mov ecx,0x21bcbe)
//                         then cmp eax,ecx at 0x66F19B.
// Cave replays both instructions, then if skillId is one of the 14 new fire
// DOT IDs redirects to 0x66F27A (mov [ebp-0x10],0xFFA0A0 -> orange). Otherwise
// it resumes at 0x66F19B. [ebp-0x3c] is NOT modified, so the mob mini-animation
// lookup in the separate 0x78C7AB/0x78C7E8 path still sees the original ID.
namespace FireDotTint {
	__declspec(naked) static void Cave(void) {
		__asm {
			mov  eax, dword ptr [ebp - 0x3c]   ; replay: skillId
			mov  ecx, 0x21bcbe                 ; replay: mov ecx,0x21bcbe

			; --- 14 new fire DOT IDs -> orange exit 0x66F27A ---
			cmp  eax, 0x00127a7b               ; 1211003
			je   short ft_orange
			cmp  eax, 0x00127a7c               ; 1211004
			je   short ft_orange
			cmp  eax, 0x00200f0c               ; 2101004
			je   short ft_orange
			cmp  eax, 0x0020361a               ; 2111002
			je   short ft_orange
			cmp  eax, 0x00205d2f               ; 2121007
			je   short ft_orange
			cmp  eax, 0x0021e3cd               ; 2221005
			je   short ft_orange
			cmp  eax, 0x002f785b               ; 3111003
			je   short ft_orange
			cmp  eax, 0x002f9f6e               ; 3121006
			je   short ft_orange
			cmp  eax, 0x00b71eec               ; 12001004
			je   short ft_orange
			cmp  eax, 0x00b8a58a               ; 12101002
			je   short ft_orange
			cmp  eax, 0x00b8a58e               ; 12101006
			je   short ft_orange
			cmp  eax, 0x00b8cc9b               ; 12111003
			je   short ft_orange
			cmp  eax, 0x00b8cc9c               ; 12111004
			je   short ft_orange
			cmp  eax, 0x00b8cc9e               ; 12111006
			je   short ft_orange

			push 0x0066f19b                    ; native: cmp eax,ecx
			ret
		ft_orange:
			push 0x0066f27a                    ; mov [ebp-0x10],0xFFA0A0 (橘)
			ret
		}
	}

	static void Install() {
		static const unsigned char exp[] = {
			0x8B, 0x45, 0xC4, 0xB9, 0xBE, 0xBC, 0x21, 0x00
		};
		if (!R42VerifyBytes(0x66F193, exp, 8)) return; // foreign build: skip
		Memory::CodeCave(reinterpret_cast<void*>(Cave), 0x66F193, 8);
	}
}

// Verify n bytes at va match expected. Direct read is safe (exe .text is
// readable); writes go through Memory::WriteXxx which handles VirtualProtect.
static bool R42VerifyBytes(DWORD va, const unsigned char* expected, int n)
{
	const unsigned char* p = reinterpret_cast<const unsigned char*>(va);
	for (int i = 0; i < n; ++i) {
		if (p[i] != expected[i]) return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// R107: equipment comparison in the inventory tooltip.
// Re-implemented from the closed-source ZiMo ijl15.dll, which hooks the very
// same instruction. The original installs a detour at 0x008F5D73 (the four
// instructions that hand the tooltip text off to CUIToolTip), looks up the
// item that occupies the same body part in the equipped slots, and draws a
// SECOND tooltip panel for it.
//
// What the ZiMo build does, decoded from 0x10011B70 / 0x100149D0 / 0x10010B20:
//   itemId  = ToInt(content + 0x0C)            (ZXString member, encrypted)
//   inv     = *(void**)(*(void**)0x00BE7918 + 0x20B8)
//   job     = *(unsigned char*)(inv + 0x11)
//   part    = GetBodyPart(itemId, job, &out, 0)     (exe 0x004606A0)
//   slot    = *(void**)(inv + 0xEB + part * 8)      (part in 1..16)
//   if (slot is an equippable id) SetToolTipItem(this, p1, p2, slot, content,0,0)
//
// Every helper above already lives in BeiDou.exe at a fixed address, so this
// is a port of the CALL GRAPH, not a byte copy of the ZiMo blob. Nothing is
// written to the exe except the single 12-byte detour.
//
// Off by default ([optional] equipCompareInInventory). Guarded by __try: a
// wrong assumption about the content-object layout degrades to "no second
// panel" instead of crashing the client.
static bool g_equipCompare = false;

namespace EquipCompare {
	constexpr DWORD kToolTipSite    = 0x008F5D73; // push eax / push [ebp+0xc] / push [ebp+8] / call
	constexpr DWORD kSiteResume     = 0x008F5D7F; // first instruction after the 12 hooked bytes
	constexpr DWORD kSetToolTipText = 0x008E8252; // CUIToolTip::SetToolTipText(this, p1, p2, content)
	constexpr DWORD kSetToolTipItem = 0x008EBA5B; // CUIToolTip::SetToolTipItem(this, p1, p2, slot, content, 0, 0)
	constexpr DWORD kItemToInt      = 0x0042873D; // encrypted ZXString member -> int
	constexpr DWORD kItemBodyPart   = 0x004606A0; // (itemId, jobByte, &out, 0) -> body part
	constexpr DWORD kCwvsContext    = 0x00BE7918; // global context singleton
	constexpr int   kInventoryOff   = 0x20B8;     // context -> equipped-slot container
	constexpr int   kJobByteOff     = 0x11;       // container -> job code (byte)
	constexpr int   kSlotBase       = 0xEB;       // container -> slot[1]
	constexpr int   kSlotStride     = 8;          // sizeof(slot pointer)
	constexpr int   kContentIdA     = 0x0C;       // content -> itemId (equipped view)
	constexpr int   kContentIdB     = 0x18;       // content -> itemId (inventory view)
	constexpr int   kSelfFromFrame  = -0x1C;      // [ebp-0x1C] holds the CUIToolTip instance

	inline bool IsEquipId(int id) { return id >= 1000000 && id <= 1999999; }

	inline int ReadItemId(int objectAddr, int memberOff) {
		typedef int(__fastcall* ToIntFn)(void*, void*);
		return reinterpret_cast<ToIntFn>(kItemToInt)(
			reinterpret_cast<void*>(objectAddr + memberOff), nullptr);
	}

	inline bool ReadAnyEquipId(void* object, int* out) {
		if (!object) return false;
		const int base = reinterpret_cast<int>(object);
		int id = ReadItemId(base, kContentIdA);
		if (!IsEquipId(id)) id = ReadItemId(base, kContentIdB);
		if (!IsEquipId(id)) return false;
		*out = id;
		return true;
	}
}

// Called from EquipCompareCave with the original eax (content object) and ebp.
// (frame is the caller's ebp; [frame+8] / [frame+0xc] are the two tooltip keys
// and [frame-0x1c] is the CUIToolTip instance the text is being set on.)
extern "C" void EquipCompare_OnToolTip(void* content, void* frame) {
	if (!g_equipCompare || !content || !frame) return;
	__try {
		int itemId = 0;
		if (!EquipCompare::ReadAnyEquipId(content, &itemId)) return;

		void* ctx = *reinterpret_cast<void**>(EquipCompare::kCwvsContext);
		if (!ctx) return;
		void* inv = *reinterpret_cast<void**>(reinterpret_cast<char*>(ctx) + EquipCompare::kInventoryOff);
		if (!inv) return;

		const int job = *reinterpret_cast<unsigned char*>(reinterpret_cast<char*>(inv) + EquipCompare::kJobByteOff);
		int part = 0;
		typedef void(__cdecl* BodyPartFn)(int, int, int*, int);
		reinterpret_cast<BodyPartFn>(EquipCompare::kItemBodyPart)(itemId, job, &part, 0);
		if (part < 1 || part > 16) return;

		void* slot = *reinterpret_cast<void**>(
			reinterpret_cast<char*>(inv) + EquipCompare::kSlotBase + part * EquipCompare::kSlotStride);
		if (!slot) return;

		int equippedId = 0;
		if (!EquipCompare::ReadAnyEquipId(slot, &equippedId)) return;

		void* self = *reinterpret_cast<void**>(reinterpret_cast<char*>(frame) + EquipCompare::kSelfFromFrame);
		if (!self) return;

		const int key1 = *reinterpret_cast<int*>(reinterpret_cast<char*>(frame) + 0x08);
		const int key2 = *reinterpret_cast<int*>(reinterpret_cast<char*>(frame) + 0x0C);

		typedef void(__fastcall* SetItemFn)(void*, void*, int, int, void*, void*, int, int);
		reinterpret_cast<SetItemFn>(EquipCompare::kSetToolTipItem)(
			self, nullptr, key1, key2, slot, content, 0, 0);
	} __except (EXCEPTION_EXECUTE_HANDLER) { }
}

// Naked shim: run the comparison, then replay the four original instructions
// (push eax / push [ebp+0xc] / push [ebp+8] / call SetToolTipText) and resume
// the client at 0x008F5D7F. ecx (the CUIToolTip instance) must survive the
// call, hence pushad/popad; eax is the content object the original pushed.
__declspec(naked) void EquipCompareCave() {
	__asm {
		pushad
		pushfd
		push ebp
		push eax
		call EquipCompare_OnToolTip
		add  esp, 8
		popfd
		popad
		push eax
		push dword ptr[ebp + 0x0c]
		push dword ptr[ebp + 0x08]
		mov  eax, 0x008E8252
		call eax
		mov  eax, 0x008F5D7F
		jmp  eax
	}
}

static void InstallEquipCompare() {
	// The stock client emits exactly these 12 bytes; anything else means a
	// different build, so skip rather than detour into the unknown.
	static const unsigned char kExpected[12] = {
		0x50, 0xFF, 0x75, 0x0C, 0xFF, 0x75, 0x08, 0xE8, 0xD3, 0x24, 0xFF, 0xFF
	};
	if (!R42VerifyBytes(EquipCompare::kToolTipSite, kExpected, 12)) {
		std::cout << "[fusion] equipCompare: site bytes mismatch, skipped" << std::endl;
		return;
	}
	Memory::CodeCave(reinterpret_cast<void*>(EquipCompareCave), EquipCompare::kToolTipSite, 7);
	std::cout << "[fusion] equipCompare armed" << std::endl;
}

static void ApplyNativePatches(bool banFist, bool strengthenSewer,
							   bool unStopAttack, bool unlockSP, bool snipeFix)
{
	// banFist: ranged melee must not draw the fist swing.
	//   0x009516C3  je(0x84) -> jns(0x89)
	if (banFist) {
		static const unsigned char exp[] = { 0x84 };
		if (R42VerifyBytes(0x009516C3, exp, 1)) {
			Memory::WriteByte(0x009516C3, 0x89);
		}
	}
	// unStopAttack: never break the attack loop.
	//   0x009536E0  jle(0x7E) -> jmp(0xEB)
	if (unStopAttack) {
		static const unsigned char exp[] = { 0x7E };
		if (R42VerifyBytes(0x009536E0, exp, 1)) {
			Memory::WriteByte(0x009536E0, 0xEB);
		}
	}
	// unlockSP: jump over the low-tier SP sufficiency check.
	//   ZiMo helper 0x1001bdf0(0x8AD227, 0x8AD01A, nop=0):
	//   0x008AD01A  je 0x8AD227 (0F 84 07 02 00 00) -> E9 rel32(0x208)
	if (unlockSP) {
		static const unsigned char exp[] = { 0x0F, 0x84, 0x07, 0x02, 0x00, 0x00 };
		if (R42VerifyBytes(0x008AD01A, exp, 6)) {
			Memory::WriteByte(0x008AD01A, 0xE9);
			Memory::WriteInt(0x008AD01B, 0x208); // 0x8AD227 - 0x8AD01A - 5
		}
	}
	// R182b SnipeFix: one-shot snipe 3221007. 交付-技改窗-一击要害箭 §6 P4.
	//   0x0078E4DB  jne(0x75) -> jmp(0xEB), 2B, must be WriteByte not codecave.
	//   Static check 11-24: BeiDou.exe bytes @0x78E4DB = 75 7A (PASS).
	//   Server (4ac2be6) + WZ (322.img damage=1000/attackCount=1) already live.
	if (snipeFix) {
		static const unsigned char exp[] = { 0x75, 0x7A };
		if (R42VerifyBytes(0x0078E4DB, exp, 2)) {
			Memory::WriteByte(0x0078E4DB, 0xEB);
		}
	}
	// StrengthenSewer: five byte sites, applied atomically (all match or none).
	//   ZiMo 0x10011923..0x10011966. Values are the exact writes from ZiMo.
	if (strengthenSewer) {
		static const DWORD sites[5] = { 0x00950D96, 0x00968278, 0x00953055, 0x009530FD, 0x00953689 };
		static const unsigned char exps[5][4] = {
			{ 0x0E, 0x00, 0x00, 0x00 }, // je rel8 at 0x950D95+1
			{ 0xE9, 0xBE, 0x0E, 0x00 }, // jmp rel32 dword at 0x968278
			{ 0xE0, 0x01, 0x00, 0x00 }, // push imm16 at 0x953054+1
			{ 0xA8, 0x07, 0x00, 0x00 }, // add edi,imm32 at 0x9530FB+2
			{ 0xE8, 0x03, 0x00, 0x00 }  // call rel32 low word at 0x953689
		};
		static const int lens[5] = { 1, 4, 2, 2, 2 };
		bool allMatch = true;
		for (int i = 0; i < 5; ++i) {
			if (!R42VerifyBytes(sites[i], exps[i], lens[i])) { allMatch = false; break; }
		}
		if (allMatch) {
			Memory::WriteByte(0x00950D96, 0x2A);
			Memory::WriteInt(0x00968278, 0x19E9);
			Memory::WriteShort(0x00953055, 0x00FE);
			Memory::WriteShort(0x009530FD, 0x04B3);
			Memory::WriteShort(0x00953689, 0x0100);
		}
	}
}

// R184: per-skill split of the old all-or-nothing StrengthenSewer. Each site
// verifies the shipped exe bytes (or the already-applied StrengthenSewer value)
// before writing, so a different client build is skipped instead of crashing.
// ms keys: 0 = untouched, >0 = verified 16-bit immediate write.
static void ApplySplitPatches() {
	// 回马硬直: push imm16 at 0x953054+1, exe 0x01E0 = 480ms
	if (g_horseStaggerMs > 0 && g_horseStaggerMs <= 0xFFFF) {
		static const unsigned char exNative[] = { 0xE0, 0x01 };
		static const unsigned char exSewer[]  = { 0xFE, 0x00 };
		if (R42VerifyBytes(0x953055, exNative, 2) || R42VerifyBytes(0x953055, exSewer, 2))
			Memory::WriteShort(0x953055, (unsigned short)g_horseStaggerMs);
	}
	// 回马 CD: add edi,imm32 at 0x9530FB+2, exe 0x07A8 = 1960ms
	if (g_horseRushCdMs > 0 && g_horseRushCdMs <= 0xFFFF) {
		static const unsigned char exNative[] = { 0xA8, 0x07 };
		static const unsigned char exSewer[]  = { 0xB3, 0x04 };
		if (R42VerifyBytes(0x9530FD, exNative, 2) || R42VerifyBytes(0x9530FD, exSewer, 2))
			Memory::WriteShort(0x9530FD, (unsigned short)g_horseRushCdMs);
	}
	// 升龙 CD: mov eax,imm32 at 0x953688+1, exe 0x03E8 = 1000ms
	if (g_risingDragonCdMs > 0 && g_risingDragonCdMs <= 0xFFFF) {
		static const unsigned char exNative[] = { 0xE8, 0x03 };
		static const unsigned char exSewer[]  = { 0x00, 0x01 };
		if (R42VerifyBytes(0x953689, exNative, 2) || R42VerifyBytes(0x953689, exSewer, 2))
			Memory::WriteShort(0x953689, (unsigned short)g_risingDragonCdMs);
	}
	// 贯骨免蓄力: jmp rel32 at 0x968278 (exe E9 BE 0E 00 00 -> E9 E9 19 00 00)
	if (g_boneChargeSkip) {
		static const unsigned char exNative[] = { 0xE9, 0xBE, 0x0E, 0x00 };
		static const unsigned char exSewer[]  = { 0xE9, 0xE9, 0x19, 0x00 };
		if (R42VerifyBytes(0x968278, exNative, 4) || R42VerifyBytes(0x968278, exSewer, 4))
			Memory::WriteInt(0x968278, 0x19E9);
	}
	// 一出双击无视地形: je rel8 0x0E -> 0x2A at 0x950D96
	if (g_doubleSwingTerrain) {
		static const unsigned char exp[] = { 0x0E };
		if (R42VerifyBytes(0x950D96, exp, 1)) Memory::WriteByte(0x950D96, 0x2A);
	}
	// 一出双击取消复用锁: je(0x74) -> jmp(0xEB) at 0x950D48 (0429 post #1)
	if (g_doubleSwingNoLock) {
		static const unsigned char exp[] = { 0x74 };
		if (R42VerifyBytes(0x950D48, exp, 1)) Memory::WriteByte(0x950D48, 0xEB);
	}
	// 站立重复攻击限制: jle(0x7E) -> jmp(0xEB) at 0x9536E0 (same as unStopAttack)
	if (g_standAttackNoLimit) {
		static const unsigned char exp[] = { 0x7E };
		static const unsigned char applied[] = { 0xEB };
		if (R42VerifyBytes(0x9536E0, exp, 1)) Memory::WriteByte(0x9536E0, 0xEB);
		else if (!R42VerifyBytes(0x9536E0, applied, 1)) { /* foreign build: skip */ }
	}
	// R185 连锁闪电/穿透箭无伤害衰减: 0x75C004 mov [esi],eax(89 06) -> jmp short(EB 00).
	// Skipping the store leaves each target's original (undecayed) damage in place.
	if (g_noDamageDecay) {
		static const unsigned char exp[] = { 0x89, 0x06 };
		if (R42VerifyBytes(0x75C004, exp, 2)) {
			Memory::WriteByte(0x75C004, 0xEB);
			Memory::WriteByte(0x75C005, 0x00);
		}
	}
	// R185 穿透箭无蓄力: 0x968048 jmp rel32 0x10EE -> 0x0007 (forum 0254).
	if (g_pierceNoCharge) {
		static const unsigned char exp[] = { 0xE9, 0xEE, 0x10, 0x00, 0x00 };
		if (R42VerifyBytes(0x968048, exp, 5)) {
			Memory::WriteByte(0x968048, 0xE9);
			Memory::WriteInt(0x968049, 0x0007);
		}
	}
	// R186 上跳 cave: 0x96C031 mov ecx,0xFFFFFF06 (B9 06 FF FF FF) -> jmp cave.
	// Cave zeroes the horizontal speed and loads g_fjUpSpeed when armed.
	if (g_fjUpJump) {
		FlashJump::s_upSpeed = g_fjUpSpeed;
		static const unsigned char exp[] = { 0xB9, 0x06, 0xFF, 0xFF, 0xFF };
		if (R42VerifyBytes(0x0096C031, exp, 5)) {
			Memory::CodeCave(reinterpret_cast<void*>(FlashJump::FlashJumpUpCave),
							 0x0096C031, 5);
		}
	}
	// R200: legacy ChainHits removed (dead dispatch chain).
	// R193: new-anchor segment table at 0x955F16 (independent switch).
	if (g_chainHitCount) ChainHitCount::Install();
	// R199: 5110000 Stun Mastery on mage magic (C1 at 0x79184E).
	if (g_magicStunCrit) MagicStunCrit::Install();
	if (g_dotLocalTickNumberHide) DotLocalTickNumberHide::Install();
	if (g_fireDotTint) FireDotTint::Install();
}

// R187: forum 0254 '能抄未上机' batch (8 items). All default OFF. Every site
// verifies the exact exe bytes first; a foreign build silently skips that item.
// Byte references: base-hooks/计划-GMS083能抄基址落地清单-20261124.md §1.2.
static void ApplyForumBatch() {
	// #1 瞬发终极 @0x95795E: add eax,[ebp+0x14] (03 45 14) -> add eax,0 (83 C0 00)
	if (g_instantFinal) {
		static const unsigned char exp[] = { 0x03, 0x45, 0x14 };
		static const unsigned char rep[] = { 0x83, 0xC0, 0x00 };
		if (R42VerifyBytes(0x95795E, exp, 3)) {
			Memory::WriteByte(0x95795E, rep[0]);
			Memory::WriteByte(0x95795F, rep[1]); // 0xC0
			Memory::WriteByte(0x957960, rep[2]); // 0x00
		}
	}
	// #3 落叶斩无需索敌/原地 @0x951348: write 0x1C (exe byte = 0x3D)
	// (verify covers @0x951347..; byte patched is +1 as per forum).
	if (g_noTargetRush) {
		static const unsigned char exp[] = { 0x74, 0x46, 0x3D };
		if (R42VerifyBytes(0x951347, exp, 3)) Memory::WriteByte(0x951348, 0x1C);
	}
	// #6 瞬移空中 @0x957C2D: je rel32 (0F 84 FD 04 00 00) -> 6x NOP
	if (g_teleportAir) {
		static const unsigned char exp[] = { 0x0F, 0x84, 0xFD, 0x04, 0x00, 0x00 };
		unsigned char nops[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
		if (R42VerifyBytes(0x957C2D, exp, 6)) Memory::WriteByteArray(0x957C2D, nops, 6);
	}
	// #8 一出双击空中 @0x950B4F: rel32 -> 0x950C53-(0x950B4D+6) = 0x100
	if (g_boomerangAir) {
		static const unsigned char exp[] = { 0xF3, 0x00, 0x00, 0x00 };
		if (R42VerifyBytes(0x950B4F, exp, 4)) Memory::WriteInt(0x950B4F, 0x100);
	}
	// #11 允许丢弃现金道具 @0x4F350C / @0x4F351E: jne rel32 -> 6x NOP
	if (g_dropCashItem) {
		static const unsigned char exp1[] = { 0x0F, 0x85, 0x6B, 0x03, 0x00, 0x00 };
		static const unsigned char exp2[] = { 0x0F, 0x85, 0x59, 0x03, 0x00, 0x00 };
		unsigned char nops[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
		if (R42VerifyBytes(0x4F350C, exp1, 6)) Memory::WriteByteArray(0x4F350C, nops, 6);
		if (R42VerifyBytes(0x4F351E, exp2, 6)) Memory::WriteByteArray(0x4F351E, nops, 6);
	}
	// #12 NPC 对话速显 @0x9A4482: jle short (7E 1D) -> 2x NOP
	if (g_npcFastText) {
		static const unsigned char exp[] = { 0x7E, 0x1D };
		unsigned char nops[2] = { 0x90, 0x90 };
		if (R42VerifyBytes(0x9A4482, exp, 2)) Memory::WriteByteArray(0x9A4482, nops, 2);
	}
	// R188: #13 HurricaneFix 已回滚——服主实测 banFist=1 已阻止暴风箭雨/速射击挥拳，
	// 这 4 处 je 改写不再需要，代码删除（config 键同步移除）。
	// R188 跳跃时施法: jnz(short) -> jmp(short)，仅第 1 字节 75 -> EB，位移不变。
	//   #A 跳跃时魔法攻击 @0x9539FA: 75 0F -> EB 0F
	//   #B 跳跃时射箭     @0x9559E5: 75 2E -> EB 2E
	if (g_jumpCastMagic) {
		static const unsigned char exp[] = { 0x75, 0x0F };
		if (R42VerifyBytes(0x9539FA, exp, 2)) Memory::WriteByte(0x9539FA, 0xEB);
	}
	if (g_jumpCastArrow) {
		static const unsigned char exp[] = { 0x75, 0x2E };
		if (R42VerifyBytes(0x9559E5, exp, 2)) Memory::WriteByte(0x9559E5, 0xEB);
	}
	// #14 大地图上限 @0x9EA032: 0x8E(142) -> 0xB4(180).
	// exe full = 81 FE 8E 00 00 00 (cmp esi,0x8E). R102 误标已写、R103 订正未生效.
	if (g_worldMapCap) {
		static const unsigned char exp[] = { 0x81, 0xFE, 0x8E, 0x00, 0x00, 0x00 };
		if (R42VerifyBytes(0x9EA030, exp, 6)) Memory::WriteByte(0x9EA032, 0xB4);
	}
}

void CreateConsole() {
	AllocConsole();
	FILE* stream;
	freopen_s(&stream, "CONOUT$", "w", stdout); //CONOUT$
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD  ul_reason_for_call, LPVOID lpReserved)
{
	switch (ul_reason_for_call) {
	case DLL_PROCESS_ATTACH:
	{
		// R92b: unconditional banner, independent of config parsing. If DebugView
		// does not show this line the dll under test is NOT this build (or the
		// capture started too late), and every other conclusion from the run is
		// void. Costs one line per process.
		OutputDebugStringA("[com] ==== dll attach " __DATE__ " " __TIME__ " ====\r\n");
		//CreateConsole();	//console for devs, use this to log stuff if you want
		INIReader reader("config.ini");
		if (reader.ParseError() == 0) {
			Client::m_nGameWidth = reader.GetInteger("general", "width", 1280);
			Client::m_nGameHeight = reader.GetInteger("general", "height", 720);
			Client::MsgAmount = reader.GetInteger("general", "MsgAmount", 26);
			Client::CustomLoginFrame = reader.GetBoolean("general", "CustomLoginFrame", true);
			Client::WindowedMode = reader.GetBoolean("general", "WindowedMode", true);
			Client::RemoveLogos = reader.GetBoolean("general", "RemoveLogos", true);
			Memory::UseVirtuProtect = reader.GetBoolean("general", "UseVirtuProtect", true);
			Client::setDamageCap = reader.GetReal("optional", "setDamageCap", 199999);
			Client::setMAtkCap = reader.GetReal("optional", "setMAtkCap", 1999);
			Client::setAccCap = reader.GetReal("optional", "setAccCap", 999);
			Client::setAvdCap = reader.GetReal("optional", "setAvdCap", 999);
			Client::setAtkOutCap = reader.GetReal("optional", "setAtkOutCap", 199999);
			Client::useTubi = reader.GetBoolean("optional", "useTubi", false);
			Client::bigLoginFrame = reader.GetBoolean("general", "bigLoginFrame", false);
			Client::SwitchChinese = reader.GetBoolean("general", "SwitchChinese", false);
			Client::speedMovementCap = reader.GetInteger("optional", "speedMovementCap", 140);
			Client::jumpCap = reader.GetInteger("optional", "jumpCap", 123);
			Client::debug = reader.GetBoolean("debug", "debug", false);
			Client::noPassword = reader.GetBoolean("debug", "noPassword", false);
			Client::imeType = reader.GetInteger("general", "imeType", 1);
			ownLoginFrame = reader.GetBoolean("optional", "ownLoginFrame", false);
			ownCashShopFrame = reader.GetBoolean("optional", "ownCashShopFrame", false);
			EzorsiaV2WzIncluded = reader.GetBoolean("general", "EzorsiaV2WzIncluded", true);
			Client::ServerIP_AddressFromINI = ResolveToIpv4String(reader.Get("general", "ServerIP_Address", "127.0.0.1"));
			Client::serverIP_Port = reader.GetInteger("general", "serverIP_Port", 8484);
			Client::climbSpeedAuto = reader.GetBoolean("optional", "climbSpeedAuto", false);
			Client::climbSpeed = reader.GetFloat("optional", "climbSpeed", 1.0);
			Client::talkRepeat = reader.GetBoolean("optional", "talkRepeat", false);
			Client::talkTime = reader.GetInteger("optional", "talkTime", 2000);
			g_damageInject = reader.GetInteger("optional", "damageInject", 0);
			g_damageProbe = reader.GetInteger("optional", "damageProbe", 40);
			g_damageSites = reader.GetInteger("optional", "damageSites", 1);
			g_damageCrit = reader.GetInteger("optional", "damageCrit", 0);
			g_shadowMelee = reader.GetInteger("optional", "shadowMelee", 0);
			g_shadowBcast = reader.GetInteger("optional", "shadowBcast", 1);
			g_mesoFinal = reader.GetInteger("optional", "mesoFinal", 0);
			g_mesoAttack = reader.GetInteger("optional", "mesoAttack", 0);
			g_mesoAttackCd = reader.GetInteger("optional", "mesoAttackCd", -1);
			g_critFix = reader.GetInteger("optional", "critFix", 1);
			g_assassinCharge = reader.GetInteger("optional", "assassinCharge", 0);
			g_assassinChargeProbe = reader.GetInteger("optional", "assassinChargeProbe", 0);
			g_assassinPreProbe = reader.GetInteger("optional", "assassinPreProbe", 0);
			g_assassinPreBypass = reader.GetInteger("optional", "assassinPreBypass", 0);
			g_assassinGuard = reader.GetInteger("optional", "assassinGuard", 0);
			g_assassinBonus = reader.GetInteger("optional", "assassinBonus", 0);
			g_skillBufProbe = reader.GetInteger("optional", "skillBufProbe", 0);
			g_mistBoxCheck = reader.GetInteger("optional", "mistBoxCheck", 0);
			g_bossDmgLocal = reader.GetInteger("optional", "bossDmgLocal", 0);
			g_debuffPctClient = reader.GetInteger("optional", "debuffPctClient", 0);
			g_bossAttackIntentUnderControl = reader.GetInteger("optional", "bossAttackIntentUnderControl", 0);
			g_bossAttackIntentGenFallback = reader.GetInteger("optional", "bossAttackIntentGenFallback", 0);
			g_bossAttackIntentBcTap = reader.GetInteger("optional", "bossAttackIntentBcTap", 0);
			g_bossAttackIntentNativePick = reader.GetInteger("optional", "bossAttackIntentNativePick", 0);
			g_bossAttackIntentForceRaw = reader.GetInteger("optional", "bossAttackIntentForceRaw", 0);
			g_bossAttackIntentAllowNoState = reader.GetInteger("optional", "bossAttackIntentAllowNoState", 0);
			g_bossAttackIntentProbeModes = reader.GetInteger("optional", "bossAttackIntentProbeModes", 0);
			g_bossAttackIntentGate234 = reader.GetInteger("optional", "bossAttackIntentGate234", 0);
			g_bossAttackIntentGate240 = reader.GetInteger("optional", "bossAttackIntentGate240", 0);
			g_bossAttackIntentCalm = reader.GetInteger("optional", "bossAttackIntentCalm", 0);
			g_bossAttackIntentRejectBadArg3 = reader.GetInteger("optional", "bossAttackIntentRejectBadArg3", 0);
			g_bossAttackIntentUnifiedCd = reader.GetInteger("optional", "bossAttackIntentUnifiedCd", 0);
			g_bossFreezeAnimFix = reader.GetInteger("optional", "bossFreezeAnimFix", 0);
			g_bossFreezeAnimType = reader.GetInteger("optional", "bossFreezeAnimType", -1);
			g_phoenixElementWeakFix = reader.GetInteger("optional", "phoenixElementWeakFix", 0);
			g_phoenixWeakSlotFire = reader.GetInteger("optional", "phoenixWeakSlotFire", 20);
			g_phoenixWeakSlotIce = reader.GetInteger("optional", "phoenixWeakSlotIce", 16);
			g_phoenixWeakSticky = reader.GetInteger("optional", "phoenixWeakSticky", 0);
			g_phoenixWeakStickyMs = reader.GetInteger("optional", "phoenixWeakStickyMs", 30000);
			g_phoenixWeakFireMs = reader.GetInteger("optional", "phoenixWeakFireMs", 10000);
			g_bossActionUnstickMs = reader.GetInteger("optional", "bossActionUnstickMs", 0);
			g_bossFreezeVisualSkip = reader.GetInteger("optional", "bossFreezeVisualSkip", 0);
			g_bossFreezeEffectSkip = reader.GetInteger("optional", "bossFreezeEffectSkip", 0);
			g_bossFreezePoseClear = reader.GetInteger("optional", "bossFreezePoseClear", 0);
			g_bossStatusAnimGate = reader.GetInteger("optional", "bossStatusAnimGate", 0);
			g_bossIdleAnimFix = reader.GetInteger("optional", "bossIdleAnimFix", 0);
			g_bossNativeAtkGate = reader.GetInteger("optional", "bossNativeAtkGate", 0);
			g_bossFxDedupe = reader.GetInteger("optional", "bossFxDedupe", 0);
			g_bossFxDedupeMs = reader.GetInteger("optional", "bossFxDedupeMs", 400);
			g_bossFreezeTintHold = reader.GetInteger("optional", "bossFreezeTintHold", 0);
			g_bossFreezeTintHoldMs = reader.GetInteger("optional", "bossFreezeTintHoldMs", 600);
			g_bossNativeAiUnderControl = reader.GetInteger("optional", "bossNativeAiUnderControl", 0);
			g_assassinNative = reader.GetInteger("optional", "assassinNative", 1);
			g_assassinRushProbe = reader.GetInteger("optional", "assassinRushProbe", 0);
			g_assassinDashClamp = reader.GetInteger("optional", "assassinDashClamp", 1);
			g_assassinDashMax = reader.GetInteger("optional", "assassinDashMax", 0);
			g_assassinDashApply = reader.GetInteger("optional", "assassinDashApply", 0);
			g_rememberPassword = reader.GetBoolean("optional", "RememberPassword", false);
			g_weatherWind       = reader.GetInteger("weather", "weatherWind", 0);
			g_weatherWindSpread = reader.GetInteger("weather", "weatherWindSpread", 150);
			g_weatherWindGust   = reader.GetInteger("weather", "weatherWindGust", 300);
			g_weatherWindCalm   = reader.GetInteger("weather", "weatherWindCalm", 0);
			g_weatherWindProbe  = reader.GetInteger("weather", "weatherWindProbe", 0);
			g_weatherWindSandMin   = reader.GetInteger("weather", "windSandMin", 1200);
			g_weatherWindSandMax   = reader.GetInteger("weather", "windSandMax", 1800);
			g_weatherWindSandSpread= reader.GetInteger("weather", "windSandSpread", 260);
			g_weatherWindBlizzMin  = reader.GetInteger("weather", "windBlizzMin", 150);
			g_weatherWindSnowSlantMin = reader.GetInteger("weather", "windSnowSlantMin", 45);
			g_weatherWindSnowSlantMax = reader.GetInteger("weather", "windSnowSlantMax", 75);
			g_weatherWindSnowSpread= reader.GetInteger("weather", "windSnowSpread", 90);
			g_windDriftDir      = reader.GetInteger("weather", "windDriftDir", -1);
			g_weatherFull       = reader.GetInteger("weather", "weatherFull", 0);
			g_weatherDiag       = reader.GetInteger("weather", "weatherDiag", 0);
			g_swayLeanMax       = reader.GetFloat("weather", "swayLeanMax", 0.060f);
			g_swayPeriodCalm    = reader.GetFloat("weather", "swayPeriodCalm", 1300.0f);
			g_swayPeriodRough   = reader.GetFloat("weather", "swayPeriodRough", 700.0f);
			g_backdropAlpha     = reader.GetFloat("weather", "backdropAlpha", 1.0f);
			g_rainSlant         = reader.GetInteger("weather", "rainSlant", 0);
			g_snowSlant         = reader.GetInteger("weather", "snowSlant", 0);
			// R140: opt-in frame drivers + sandstorm tint (0,0,0 = profile default).
			g_groundFx   = reader.GetInteger("weather", "groundFx", 0);
			g_swayBend   = reader.GetInteger("weather", "swayBend", 0);
			g_sandTintR  = reader.GetInteger("weather", "sandTintR", 175);
			g_sandTintG  = reader.GetInteger("weather", "sandTintG", 255);
			g_sandTintB  = reader.GetInteger("weather", "sandTintB", 75);
			g_dustSeamFlip = reader.GetInteger("weather", "dustSeamFlip", 1);
			g_frontBackNoTint = reader.GetInteger("weather", "frontBackNoTint", 1);
			g_hideDesertGlowNight = reader.GetInteger("weather", "hideDesertGlowNight", 1);
			g_dustParallax = reader.GetInteger("weather", "dustParallax", -12);
			g_skyParallax  = reader.GetInteger("weather", "skyParallax", -15);
			g_coverParallax = reader.GetInteger("weather", "coverParallax", 0);
			g_forceHideNativeSky = reader.GetInteger("weather", "forceHideNativeSky", 1);
			g_skyRepeatAsSky = reader.GetInteger("weather", "skyRepeatAsSky", 1);
			// R149
			g_nativeSkyFields = reader.Get("weather", "nativeSkyFields", "261000000");
			// R150
			g_keepNativeSkyFields = reader.Get("weather", "keepNativeSkyFields", "100000000");
			g_noSkyFields = reader.Get("weather", "noSkyFields", "");
			// R151
			g_keepNativeSkyBanks = reader.Get("weather", "keepNativeSkyBanks", "grassySoil");
			g_cloudMode = reader.GetInteger("weather", "cloudMode", 1);
			g_swayRope = reader.GetInteger("weather", "swayRope", 1);
			g_swayLadder = reader.GetInteger("weather", "swayLadder", 0);
			g_swayTreeMaxW = reader.GetInteger("weather", "swayTreeMaxW", 300);
			g_swayTreeMaxH = reader.GetInteger("weather", "swayTreeMaxH", 250);
			g_dawnR = reader.GetInteger("weather", "dawnR", 0xF2);
			g_dawnG = reader.GetInteger("weather", "dawnG", 0x9E);
			g_dawnB = reader.GetInteger("weather", "dawnB", 0xB8);
			g_duskR = reader.GetInteger("weather", "duskR", 0xFF);
			g_duskG = reader.GetInteger("weather", "duskG", 0x78);
			g_duskB = reader.GetInteger("weather", "duskB", 0x28);
			g_goldenStrength = reader.GetFloat("weather", "goldenStrength", 0.92f);
			g_sandTintScenery = reader.GetInteger("weather", "sandTintScenery", 1);
			g_assassinNoRush = reader.GetInteger("optional", "assassinNoRush", 0);
			g_assassinBGateProbe = reader.GetInteger("optional", "assassinBGateProbe", 0);
			g_assassinDashMode = reader.GetInteger("optional", "assassinDashMode", 0);
			g_assassinDashMinDist = reader.GetInteger("optional", "assassinDashMinDist", 100);
			g_assassinDashMaxDist = reader.GetInteger("optional", "assassinDashMaxDist", 220);
			g_assassinDashRequireWindow = reader.GetInteger("optional", "assassinDashRequireWindow", 1);
			g_assassinLungeMaxDy = reader.GetInteger("optional", "assassinLungeMaxDy", 200);
			g_assassinFinisherInPlace = reader.GetInteger("optional", "assassinFinisherInPlace", 1);
			g_assassinPosProbe = reader.GetInteger("optional", "assassinPosProbe", 0);
			g_assassinDashProbe = reader.GetInteger("optional", "assassinDashProbe", 0);
			g_assassinAtkProbe = reader.GetInteger("optional", "assassinAtkProbe", 0);
			g_assassinSceneProbe = reader.GetInteger("optional", "assassinSceneProbe", 0);
			g_assassinFinisherRetarget = reader.GetInteger("optional", "assassinFinisherRetarget", 0);
			// R90: PCOM create-object probe. Must be armed BEFORE the
			// PcCreateObject hooks further down, because the WZ namespace is
			// mounted immediately after those hooks go live. Inert by default.
			ComProbe::SetOn(reader.GetInteger("optional", "comProbe", 0) != 0);
			// R91b: say out loud whether the probe is armed. Without this line an
			// empty [com] log is ambiguous -- it could mean "config not replaced"
			// or "hook never installed", and chasing the wrong one costs a run.
			ComProbe::Emit(ComProbe::IsOn()
				? "[com] R92 build " __DATE__ " " __TIME__ " probe ARMED (comProbe=1)\r\n"
				: "[com] R92 build " __DATE__ " " __TIME__ " probe disarmed (comProbe missing or 0)\r\n");
			// R42: gameplay byte patches, default false (紫陌 config sets them true).
			g_banFist = reader.GetBoolean("optional", "banFist", false);
			g_strengthenSewer = reader.GetBoolean("optional", "StrengthenSewer", false);
			g_unStopAttack = reader.GetBoolean("optional", "unStopAttack", false);
			g_unlockSP = reader.GetBoolean("optional", "unlockSP", false);
			g_snipeFix = reader.GetBoolean("optional", "SnipeFix", false);
			// R184: split per-skill native patches. All default OFF (exe untouched).
			g_horseStaggerMs = reader.GetInteger("optional", "HorseStaggerMs", 0);
			g_horseRushCdMs = reader.GetInteger("optional", "HorseRushCdMs", 0);
			g_risingDragonCdMs = reader.GetInteger("optional", "RisingDragonCdMs", 0);
			g_boneChargeSkip = reader.GetBoolean("optional", "BoneChargeSkip", false);
			g_doubleSwingTerrain = reader.GetBoolean("optional", "DoubleSwingTerrain", false);
			g_doubleSwingNoLock = reader.GetBoolean("optional", "DoubleSwingNoLock", false);
			g_standAttackNoLimit = reader.GetBoolean("optional", "StandAttackNoLimit", false);
			g_noDamageDecay = reader.GetBoolean("optional", "NoDamageDecay", false);
			g_pierceNoCharge = reader.GetBoolean("optional", "PierceNoCharge", false);
			// R187: forum 0254 batch, all default OFF.
			g_instantFinal = reader.GetBoolean("optional", "InstantFinal", false);
			g_noTargetRush = reader.GetBoolean("optional", "NoTargetRush", false);
			g_teleportAir = reader.GetBoolean("optional", "TeleportAir", false);
			g_boomerangAir = reader.GetBoolean("optional", "BoomerangAir", false);
			g_dropCashItem = reader.GetBoolean("optional", "DropCashItem", false);
			g_npcFastText = reader.GetBoolean("optional", "NpcFastText", false);
			// R188: HurricaneFix 键已移除（banFist=1 已覆盖）。
			g_worldMapCap = reader.GetBoolean("optional", "WorldMapCap", false);
			g_jumpCastMagic = reader.GetBoolean("optional", "JumpCastMagic", false);
			g_jumpCastArrow = reader.GetBoolean("optional", "JumpCastArrow", false);
			// R200: legacy ChainHits key removed. R193 real segment table:
			g_chainHitCount = reader.GetBoolean("optional", "chainHitCount", false);
			// R199: per-target hit cap for chain lightning (1..12, default 6).
			g_chainHitCap = reader.GetInteger("optional", "chainHitCap", 6);
			if (g_chainHitCap < 1) g_chainHitCap = 1;
			if (g_chainHitCap > 12) g_chainHitCap = 12;
			// R199: 5110000 Stun Mastery on mage magic (full effect, no discount).
			g_magicStunCrit = reader.GetBoolean("optional", "magicStunCrit", false);
			// R201: stage probe for magicStunCrit (0=off, 1=DebugView [msc]).
			g_magicStunDiag = reader.GetBoolean("optional", "magicStunDiag", false);
			// R211/R212: DOT closed-form switches. dotF6NumberHide / dotNumberHide /
			// dotDiag / dotSkipSelfRender / dotVtblDiag removed at R213 (process probes).
			g_dotLocalTickNumberHide = reader.GetInteger("optional", "dotLocalTickNumberHide", 0);
			g_fireDotTint = reader.GetInteger("optional", "fireDotTint", 0);
			// R41 baseline merge: the config keys that already exist in the
			// upstream source as hard-coded constants. Defaults equal the old
			// hard-coded values, so an old config.ini keeps working unchanged.
#if FUSION_TIER >= 41
			// R41 UI tier: read the 11 UI keys from config. Compiled out below
			// tier 41 so the statics keep their hard-coded R39 defaults.
			Client::StatusBarX = reader.GetInteger("statusbar", "StatusBarX", -1);
			Client::MoveBarFrame = reader.GetBoolean("statusbar", "MoveBarFrame", true);
			Client::MoveBarItems = reader.GetBoolean("statusbar", "MoveBarItems", true);
			Client::ChatBoxX = reader.GetInteger("statusbar", "ChatBoxX", 0);
			Client::BackgroundOffsetX = reader.GetInteger("statusbar", "BackgroundOffsetX", 0);
			Client::EnableLongSlot = reader.GetBoolean("quickslot", "EnableLongSlot", true);
			Client::QuickSlotX = reader.GetInteger("quickslot", "QuickSlotX", 0);
			Client::QuickSlotY = reader.GetInteger("quickslot", "QuickSlotY", 0);
			// R104: hit-test Y base micro-adjust; default 0 = old behavior.
			Client::QuickSlotHitY = reader.GetInteger("quickslot", "QuickSlotHitY", 0);
			// R105: auto flash-jump (double-tap), off by default.
			g_autoFlashJump = reader.GetBoolean("flashjump", "AutoFlashJump", false);
			// R184: job gate off by default; skill 0 = probe both; up-jump stays opt-in.
			g_fjAllowAllJobs = reader.GetBoolean("flashjump", "AllowAllJobs", true);
			g_fjSkillId = reader.GetInteger("flashjump", "SkillId", 0);
			// R186: up-jump (↑ held at cast time) via the 0x96C031 cave.
			g_fjUpJump = reader.GetBoolean("flashjump", "UpJump", false);
			g_fjUpSpeed = reader.GetInteger("flashjump", "UpJumpSpeed", -450);
			g_fjKeyProbe = reader.GetBoolean("flashjump", "KeyProbe", false);
			// R107: second tooltip panel comparing against the equipped item.
			g_equipCompare = reader.GetBoolean("optional", "equipCompareInInventory", false);
			BossHP::Enabled = reader.GetBoolean("bosshp", "Enabled", true);
			BossHP::PercentOffsetY = reader.GetInteger("bosshp", "PercentOffsetY", 37);
			// R104: opt-in absolute HP numbers; default 0 keeps old tooltip intact.
			BossHP::ShowHpValue = reader.GetInteger("bosshp", "ShowHpValue", 0);
#endif
		}

		Hook_CreateMutexA(true); //multiclient //ty darter, angel, and alias!
		HookCreateWindowExA(true); //default ezorsia
		HookGetModuleFileName(true); //default ezorsia
		// R92b: Detours attach results. A silent attach failure used to look
		// exactly like "the client never creates these objects", which cost two
		// runs. Report them while we still have the probe armed.
		{
			// R99 baseline: only attached while comProbe=1. R94 proved the WZ
			// property layer never passes through these factories, so with the
			// probe off there is nothing to gain and one Detours trampoline per
			// factory to pay for.
			const bool wantCom = ComProbe::IsOn();
			const bool hResMan = wantCom ? HookPcCreateObject_IWzResMan(true) : false;
			const bool hNameSpace = wantCom ? HookPcCreateObject_IWzNameSpace(true) : false;
			const bool hFileSystem = wantCom ? HookPcCreateObject_IWzFileSystem(true) : false;
			if (ComProbe::IsOn()) {
				char hookLine[160];
				wsprintfA(hookLine, "[com] hooks ResMan=%d NameSpace=%d FileSystem=%d\r\n",
					hResMan ? 1 : 0, hNameSpace ? 1 : 0, hFileSystem ? 1 : 0);
				ComProbe::Emit(hookLine);
			}
		}
		HookCWvsApp__Dir_BackSlashToSlash(true);
		HookCWvsApp__Dir_upDir(true);
		Hookbstr_ctor(true);
		HookIWzFileSystem__Init(true);
		HookIWzNameSpace__Mount(true);
		HookCWvsApp__InitializeResMan(false); //experimental //ty to all the contributors of the ragezone release: Client load .img instead of .wz v62~v92
		Hook_StringPool__GetString(true); //hook stringpool modification //ty !! popcorn //ty darter
		Hook_lpfn_NextLevel(true);
		HookSaveGlobal(true);
		HookHpMpAlertRecv(true);
		// R188: 0262 记住密码——hook CUITitle::OnCreate/SetRet（默认关，需上机验证）。
		if (g_rememberPassword) RememberPassword_Install(true);
		if (g_damageInject != 0) {
			// CPI 7B.3 / 7B.4: must be set before Install() arms the caves.
			CombatDamage::SetMistBoxCheck(g_mistBoxCheck);
			CombatDamage::SetBossLocalMode(g_bossDmgLocal);
			CombatDamage::SetDebuffPctClient(g_debuffPctClient);
			if (!CombatDamage::Install(g_damageInject >= 2, g_damageProbe, g_damageSites, g_damageCrit, g_shadowMelee, g_mesoFinal, g_shadowBcast, g_mesoAttack, g_assassinNative, g_mesoAttackCd, g_critFix, g_assassinCharge, g_assassinChargeProbe, g_assassinPreProbe, g_assassinPreBypass, g_assassinBonus, g_skillBufProbe, g_assassinGuard)) {
				std::cout << "[combat] damage cave install FAILED" << std::endl;
			}
		} else {
			std::cout << "[combat] damage cave disabled (optional:damageInject=0)" << std::endl;
		}
		// R243 D-line: independent of damageInject. Default 0 leaves 0x6685A8
		// byte-for-byte native; switching it on arms the controlled-BOSS
		// action-intent cave without touching +0x528 or any soft-stun path.
		CombatDamage::SetBossAttackIntentOpts(g_bossAttackIntentGenFallback, g_bossAttackIntentBcTap, g_bossAttackIntentNativePick, g_bossAttackIntentForceRaw, g_bossAttackIntentAllowNoState, g_bossAttackIntentProbeModes, g_bossAttackIntentGate234, g_bossAttackIntentCalm, g_bossAttackIntentRejectBadArg3, g_bossAttackIntentGate240);
		if (!CombatDamage::InstallMobAttackIntent(g_bossAttackIntentUnderControl)) {
			std::cout << "[D-RAW] cave install FAILED" << std::endl;
		}
		CombatDamage::SetBossExtraOpts(g_bossAttackIntentUnifiedCd, g_bossFreezeAnimFix,
			g_bossFreezeAnimType, g_phoenixElementWeakFix,
			g_phoenixWeakSlotFire, g_phoenixWeakSlotIce,
			g_phoenixWeakSticky, g_phoenixWeakStickyMs,
			g_phoenixWeakFireMs, g_bossActionUnstickMs, g_bossFreezeVisualSkip,
			g_bossFreezeEffectSkip, g_bossFreezePoseClear, g_bossStatusAnimGate, g_bossIdleAnimFix,
			g_bossNativeAtkGate, g_bossFxDedupe, g_bossFxDedupeMs,
			g_bossFreezeTintHold, g_bossFreezeTintHoldMs,
			g_bossNativeAiUnderControl);
		CombatDamage::InstallBossExtraCaves();
#if FUSION_TIER >= 42
		// R42: four gameplay byte patches. Physically compiled out below tier 42
		// so a staged build cannot write them even if a stale config sets them true.
		ApplyNativePatches(g_banFist, g_strengthenSewer, g_unStopAttack, g_unlockSP, g_snipeFix);
		ApplySplitPatches(); // R184: independent per-skill keys (all default off)
		ApplyForumBatch();   // R187: forum 0254 batch (8 items, all default off)
		std::cout << "[fusion] TIER=42 native patches armed" << std::endl;
#else
		std::cout << "[fusion] TIER=" << FUSION_TIER
#if FUSION_TIER < 41
			<< " native patches COMPILED OUT + UI tier COMPILED OUT (R39 hard-coded)"
#else
			<< " native patches COMPILED OUT, UI tier active"
#endif
			<< std::endl;
#endif
		HookSelectCharMacFix(true);
		// R171: the dash-clamp / route-B / probe line is retired. None of those
		// caves are armed any more, so ordinary translation dashes are untouched
		// (the old default assassinDashClamp=1 + assassinDashMax=0 was pulling
		// them back to the origin). The only assassin switch is the R166
		// finisher-in-place cave, which also enables the R171 multi-target patch.
		SetAssassinFinisherInPlace(g_assassinFinisherInPlace);
		// R99 baseline: the R95~R97 dash probes (multi-row builder cave, packet
		// site cave, hardware write breakpoints) are gone. R97's Dr/VEH scheme
		// crashed the client on landing, and R95/R96 proved the builder is not
		// even on the assassinate path. Nothing to arm here.
		//Hook_get_unknown(true);
		//Hook_get_resource_object(true); //helper function hooks  //ty teto for helping me get started
		//Hook_com_ptr_t_IWzProperty__ctor(true);
		//Hook_com_ptr_t_IWzProperty__dtor(true);

		Client::UpdateGameStartup();

		std::cout << "Applying resolution " << Client::m_nGameWidth << "x" << Client::m_nGameHeight << std::endl;
		Client::UpdateResolution();
		// R137: install AFTER UpdateResolution -- the cave reads back the imm32
		// at 0x6406FA+2 that resolution rewrites (snow slant follows real fall).
		// R138d: the full system does NOT compile weatherwind.cpp (excluded to avoid
		// a duplicate WeatherWind_NextDrift symbol), so there is no double-patch:
		// the R137 cave is the ONLY wind implementation and must be armed in both
		// modes. Without it, sandstorm/blizzard/leaves fall straight down.
		WeatherLog_SetDiag(g_weatherDiag);   // R138b: enable bundle logs before any weather hook fires
		if (g_weatherFull) {
			bool ok = WeatherMod::Install(true);
			std::cout << "[weather] FULL system " << (ok ? "attached" : "attach FAILED") << std::endl;
		}
		// Wind cave: independent of weatherFull. Config always configures it;
		// install only when weatherWind=1 (explicit opt-in, default off).
		WeatherWind::SetEnabled(g_weatherWind);
		WeatherWind::SetSpread(g_weatherWindSpread);
		WeatherWind::SetGust(g_weatherWindGust);
		WeatherWind::SetCalm(g_weatherWindCalm);
		WeatherWind::SetProbe(g_weatherWindProbe);
		WeatherWind::SetSand(g_weatherWindSandMin, g_weatherWindSandMax, g_weatherWindSandSpread);
		WeatherWind::SetBlizzard(g_weatherWindBlizzMin);
		WeatherWind::SetSnowSlant(g_weatherWindSnowSlantMin, g_weatherWindSnowSlantMax, g_weatherWindSnowSpread);
		WeatherWind::SetDriftDir(g_windDriftDir);
		if (g_weatherWind) {
			bool wxOk = WeatherWind::Install();
			std::cout << "[weather] wind cave " << (wxOk ? "armed" : "FAILED") << std::endl;
		} else {
			std::cout << "[weather] wind disabled (weather.weatherWind=0)" << std::endl;
		}
		// R138d/R140: sway tuning, rain slant, opt-in frame drivers and sandstorm tint
		// are applied through the full system (all live in weather.cpp/h).
		if (g_weatherFull) {
			WeatherMod::SetSwayTuning(g_swayLeanMax, g_swayPeriodCalm, g_swayPeriodRough);
			WeatherMod::SetRainSlant(g_rainSlant, g_snowSlant);
			Weather_SetFrameDrivers(g_groundFx != 0, g_swayBend != 0);
			Weather_SetSandstormTint(g_sandTintR, g_sandTintG, g_sandTintB);
			Weather_SetBackdropAlpha(g_backdropAlpha);
			Weather_SetFrontBackNoTint(g_frontBackNoTint);
			Weather_SetHideDesertGlowNight(g_hideDesertGlowNight);
			WeatherMod::SetDustSeamFlip(g_dustSeamFlip);
			WeatherMod::SetBackdropParallax(g_dustParallax, g_skyParallax);
			WeatherMod::SetCoverParallax(g_coverParallax);
			WeatherMod::SetForceHideNativeSky(g_forceHideNativeSky);
			WeatherMod::SetSkyRepeatAsSky(g_skyRepeatAsSky);
			WeatherMod::SetNativeSkyFields(g_nativeSkyFields.c_str());
			WeatherMod::SetKeepNativeSkyFields(g_keepNativeSkyFields.c_str());
			WeatherMod::SetNoSkyFields(g_noSkyFields.c_str());
			// R151
			WeatherMod::SetKeepNativeSkyBanks(g_keepNativeSkyBanks.c_str());
			WeatherMod::SetCloudMode(g_cloudMode);
			WeatherMod::SetSwayClimb(g_swayRope, g_swayLadder);
			WeatherMod::SetSwayTreeLimits(g_swayTreeMaxW, g_swayTreeMaxH);
			WeatherMod::SetGoldenTint(g_dawnR, g_dawnG, g_dawnB,
			                          g_duskR, g_duskG, g_duskB, g_goldenStrength);
			WeatherMod::SetSandTintScenery(g_sandTintScenery);
			std::cout << "[weather] frame drivers groundFx=" << g_groundFx
			          << " swayBend=" << g_swayBend
			          << " sandTint=" << g_sandTintR << "," << g_sandTintG << "," << g_sandTintB << std::endl;
		}
		Client::FixMouseWheel();
		Client::Chinese();
#if FUSION_TIER >= 41
		if (Client::EnableLongSlot) {
			Client::LongQuickSlot();
		}
#else
		Client::LongQuickSlot(); // R39 baseline: unconditional
#endif
		Client::FixDateFormat();
		Client::FixItemType();
		Client::JumpCap();
		Client::FixChatPosHook();
		Client::NoPassword();
		Client::MoreHook();
#if FUSION_TIER >= 41
		if (BossHP::Enabled) {
			BossHP::Hook();
		}
		// R105: opt-in auto flash-jump. Off by default (no hook = bit-identical).
		if (g_autoFlashJump) {
			FlashJump::Install();
		}
		// R107: opt-in equipment comparison panel. Off by default (no detour).
		if (g_equipCompare) {
			InstallEquipCompare();
		}
#else
		BossHP::Hook(); // R39 baseline: unconditional
#endif
		Client::WorldMap();
		Client::RefreshRate(); 
		Client::DeleteChar();
		std::cout << "GetModuleFileName hook created" << std::endl;
		ijl15::CreateHook(); //NMCO::CreateHook();

		std::cout << "NMCO hook initialized" << std::endl;
		break;
	}
	default: break;
	case DLL_PROCESS_DETACH:
		ExitProcess(0);
	}
	return TRUE;
}





