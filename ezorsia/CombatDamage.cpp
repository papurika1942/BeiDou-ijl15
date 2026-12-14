#include "stdafx.h"
#include "fusion_tier.h"
#include "CombatDamage.h"
#include "CombatHooks.h"
#include "BossMobIds.h"   // generated: 861 boss template ids from server WZ (info/boss=1)

// CombatDamage.cpp - damage pipeline injection (client side).
//
// ---------------------------------------------------------------------------
// Landing zones. "fcom qword ptr [0x00AFE8A0]" (the output cap compare) occurs
// exactly 6 times in .text and every one of them is byte-identical:
//
//     DC 15 A0 E8 AF 00   fcom qword ptr [0x00AFE8A0]   6 bytes
//     DF E0               fnstsw ax                     <- resume here (site+6)
//     9E                  sahf
//     72 xx               jb ...
//
// Only four of those six are top-level exits; the other two are downstream of
// one of the four, so patching them would multiply twice:
//
//   site            enclosing function          resume      note
//   0x00790586      PDamage 0x0078DF87          0x0079058C  bit0, tested
//   0x00791F8B      0x00791617 (C1)             0x00791F91  bit1
//   0x0079343F      0x0079309F (C3, ret 0x1C)   0x00793445  bit2
//   0x00793668      0x0079345E (C4, ret 0x18)   0x0079366E  bit3
//   0x007907B7      clamp helper 0x00790782     0x007907BD  DO NOT PATCH
//   0x00792FE4      0x00792FA8, called by C3/C4  0x00792FEA  DO NOT PATCH
//
// Verified by call-graph scan: PDamage / C1 / C3 / C4 never call each other.
// C3 and C4 both call 0x00792FA8 (which owns the 5th/6th compare), so those
// two must stay untouched as long as C3/C4 are patched.
//
// Each top-level exit returns ONE damage value per hit, so a multiplier here
// is a per-hit multiplier, never a per-row accumulator.
//
// Why 6 and not 7: "DC 15 + disp32" is 2 + 4. Patching 7 bytes eats the DF of
// the resume "fnstsw ax" and the cave returns into "90 E0 9E 72" (nop;loopne).
// That mistake cost one evening (23:3x crash), see R16 9.3.
//
// NOT covered here: the eight shadow-partner skill ids branch out at
// 0x0078E3E7 / 0x0078E413 straight to 0x007905A5 / 0x007905B4 and never touch
// 0x00790586. Those rows need the N-batch.
//
// Keep this file pure ASCII: MSVC builds with code page 936 and a non-ASCII
// byte here once swallowed the next declaration (C4819 + bogus C2065).

volatile long g_caveHits = 0;
volatile long g_probePrinted = 0;
volatile long g_bossLocalLogHits = 0;   // R? BOSS-local probe budget (max 20 lines/session)
volatile long g_mistDiagHits = 0;       // R221 mist-bonus diagnostic budget (max 20 lines/session)
volatile long g_idefDiagHits = 0;       // R222 idef diagnostic budget (max 20 lines/session)
volatile long g_debuffPctHits = 0;      // 12-14 B1 debuff-pct diagnostic budget
int g_probeEnabled = 0;
long g_probeBudget = 40;
// damageProbe < 0 means "print every row, including no-op rows", which is the
// only way to see the raw damage distribution BEFORE our multiplier is applied.
// That distribution is the decisive test for a native client-side critical roll.
int g_probeAll = 0;
// critMode (R23):
//   0 = off. Strictly no-op for critRate/critDmg; keeps the 11-13 baseline.
//   1 = legacy per-row random roll (a SECOND crit roll on top of the native
//       one; produces 4 damage tiers and lifts expected damage). A/B only.
//   2 = scheme B: add critRate/critDmg to the NATIVE accumulators inside
//       PDamage 0x78DF87 BEFORE its single roll. Implemented by the N1 cave,
//       NOT here. See CombatNativeCritAdd below and R23.
// Off by default: with a second roll on, a buffed 6-row skill jumps from x3 to
// up to x6 per row, which silently changes the 11-13 regression baseline (and
// can trip the server 5x addPoint line).
int g_critMode = 0;

// CORRECTION (R20 3.1): 0x416563 is NOT an RNG. It is an obfuscated-state
// decoder with an integrity check; the exe's real RNG is 0x4165EC (a
// xorshift-style generator using the global state 0x00BEDD38). R23 found the
// native crit roll: PDamage calls 0x4165EC seven times at 0x78E003 to fill
// [ebp-0x64..-0x4C], then each line uses rand % 10000000 * 1.0000001e-5
// (0x00AFE838) as a 0..100 roll at 0x79018E. Do not hook 0x416563.
// Mode 1 below is therefore a SECOND, INDEPENDENT roll; mode 2 removes it.
volatile long g_rngState = 0;
volatile long g_nativeLogHits = 0;
volatile long g_c1LogHits = 0;   // R31: separate log budget for the C1 cave.

// R33: let 4221001 (Assassinate) crit on every segment. PDamage compares
// [ebp-0x28] against 3211003 / 4111004 / 4221001 at 0x7900EE / 0x7900F7 /
// 0x790100, then all three land on 0x790109 "cmp [ebp+0x30],0x3C"; a segment
// that is not 0x3C takes 0x79010D jne 0x7901B8 and skips the whole crit block,
// so even the C2 values N1 already added are wasted. Rewriting the immediate of
// the 0x790100 compare to an impossible id makes every 4221001 segment fall to
// 0x790113 (native 0x765095 accumulators + N1's C2 add). The final blow is 0x3C
// anyway, so its WZ 90/250 behaviour is untouched. The other two skills keep the
// original skip.
//
// R37 CORRECTION: WZ 4221001 lv30 is prop=90 / criticalDamage=250 (lv1 is
// 32 / 105 -- the "105" in R32/R33 was the LEVEL-1 criticalDamage and must never
// be read as a rate). So an unbuffed Assassinate segment has a 90% crit chance,
// NOT 100%. Only Sharp Eyes pushes it to 90+15=105 >= 100 ("all segments crit"
// in the R37 run). The +15/+140 comes from the Sharp-Eyes stat block at
// 0x78E160 / 0x78E320, NOT from the C2 packet and NOT from N1.
int g_assassinOpen = 0;
// R33 S5: enable the melee shadow-partner row expansion at PDamage entry.
int g_shadowMelee = 0;
// R36 U1: also double the upper-layer row count so that the damage-number loop
// and the apply/packet call follow the extra rows. 0 = compute only (old S5).
int g_shadowBcast = 1;
// R33 M1: apply finalDamagePercent to Meso Explosion (4211006), which has its
// own damage routine at 0x791FBC.
int g_mesoFinal = 0;
// R37 A3: give 4111004 (Shadow Meso, the "money attack") the NATIVE crit chain
// instead of its WZ-fixed prop=10 pair. Two writes, both needed:
//   - 0x7900FA imm32 0x003EBA9C -> 0x7FFFFFFF: 4111004 stops matching the
//     three-skill list, so every row reaches 0x790113 and becomes eligible.
//   - the A2 cave at 0x78E0FF now answers "force NATIVE" for 4111004, so the
//     rate/dmg come from 0x765095 + the Sharp-Eyes block + N1's C2 add.
// WZ 4111004 lv30 has prop=10 and NO criticalDamage node, so untouched it is a
// 10% fixed crit with a x1.0 multiplier -- exactly the "10% chance" in the
// skill text. The server only checks moneyCon*10*1.5 (=8550 at lv30), it never
// recomputes the damage, so scaling the client value cannot be rejected.
int g_mesoAttack = 0;
// R39: 4111004 keeps its own WZ pair and STACKS the native aggregate on top,
// exactly like 4221001 does after AN1. The skill text promises "10% chance,
// +50% damage" but WZ 4111004 has no criticalDamage node at all, so the
// decoded value is 0 and the original code multiplied by (0+100)/100 = x1.0:
// the yellow number showed up but the damage never moved.
//   > 0 : use that number as the WZ half of the multiplier
//   = 0 : supply nothing (pure native multiplier)
//   < 0 : follow the skill's own WZ `x` (lv30 = 50), which is what the text
//         calls the "50%". NOTE: `x` is ALSO the damage base -- the branch
//         computes u in [0.5x, 1.5x] then ftol(u)*10 -- so raising x scales
//         the base AND this multiplier at the same time.
// A real `criticalDamage` node always wins over all three.
int g_mesoAtkCd = -1;

static unsigned int NextRand() {
    long s = InterlockedIncrement(&g_rngState);
    unsigned int x = static_cast<unsigned int>(s) * 1103515245u + 12345u;
    x ^= GetTickCount();
    x ^= x >> 16;
    x *= 2246822519u;
    x ^= x >> 13;
    return x;
}

// Multiplier contract (keep in sync with the WZ nodes):
//   g_combat[0] critRate  : percent. Mode 1 rolls PER ROW (>=100 always hits).
//   g_combat[1] critDmg   : critDamagePercent. Mode 1 factor is
//                          (1 + critDmg/100), i.e. 100 means "crit doubles".
//   g_combat[2] finalPct  : finalDamagePercent, factor (1 + finalPct/100).
//   R23: scheme B adds [0]/[1] to the NATIVE accumulators before the native
//   roll. Those two values must NOT be consumed in this cave.
// idef / mist: per-hit context cached at post-prologue entry caves.
// 0 means "no mob / no valid skill", which disables both P2M multipliers.
volatile int g_curMobLevel = 0;
volatile int g_curSkillId = 0;

// R217 22:19: per-hit mob OBJECT pointer (CMob base), cached next to the level.
// P1/P2 entry caves compute it as [ebp+0x18] - 0x1A0. Paired CE proof on the
// same hit: at 0x95682C EAX = 3169E32C (pool idx2), at 0x791625 the callee's
// [ebp+0x18] = 3169E4CC = EAX + 0x1A0. 0 = unknown / not a mob this frame.
volatile unsigned int g_curMob = 0;

// R222 probe: raw A = [ebp+0x18] captured by the entry caves. P2M cannot see
// the frame, so the caves publish it here and IDEFDIAG prints it. Diagnostic
// only — never read on the behaviour path.
volatile unsigned int g_mobCtxA = 0;

// CMob field offsets (WAND_EXT layout, verified on this exe; see MEMORY/R215).
#define MOB_OFF_X    0x510   // int, world x (plaintext)
#define MOB_OFF_Y    0x514   // int, world y (plaintext, can be negative)
#define MOB_OFF_TPL  0x188   // CMobTemplate*

// Template id triple lives at [tpl + 0xC] (src / raw / chk).
#define MOB_TPL_ID   0x0C

// ---------------------------------------------------------------------------
// Poison-mist linked damage (client-side local prediction only).
//
// Server-side `resolveMistBonus` (AbstractDealDamageHandler) is the authority:
//   - attack skill in MIST_BONUS_SKILLS = {2111002,2111006,2121003,
//     2121006,2121007,12111006}  (all fire/mage skills -> C1/S2 path)
//   - an active MIST owned by the SAME player (owner cid == player cid)
//   - its source skill in MIST_SOURCE_SKILLS = {2111003 poison, 12111005 flame}
//   - monster position inside mist box
//   - bonus = getMistBonusDamage() (WZ level snapshot, LvN=N); packet stores
//     level as ONE byte, so level IS the bonus percentage.
// The server no longer amplifies allDamage (S-04 downgrade), so the dll must
// apply the same multiplier to the LOCAL predicted damage number, once.
// Box test is gated by mistBoxCheck (default 0): the mob world-coordinate
// landing point is not finalised yet, so without it we only use the skill
// whitelist + owner test (same as the agreed conservative baseline).
//
// Local cid source: g_pLiveUserLocal is the live CUserLocal captured every
// frame at CUserLocal::Update (0x0094A144) by BossHP.cpp. CE 12-05 verified
// cid lives at +0x11A8 across relogin (54 -> 55 -> 54) and matches the mist
// packet ownerId byte-for-byte. The old static global 0xBEBF98 is DEAD here.

extern void* g_pLiveUserLocal;  // BossHP.cpp

// Box test is gated by mistBoxCheck (default 0): the mob world-coordinate
// landing point is not finalised yet, so without it we only use the skill
// whitelist + owner test (same as the agreed conservative baseline).
// R217 22:19: the mob pointer is now available (g_curMob, paired CE proof), so
// mistBoxCheck=1 does the real test; see MobInsideMistBox below.
static int g_mistBoxCheck = 0;

// BOSS local prediction (INI optional.bossDmgLocal):
//   0 = off (byte-for-byte baseline)
//   1 = A: x (1 + boss%/100)                     == the broadcast value
//   2 = B: x (1 + boss%/100) x (1 + growth%/100) == the HP-bar loss value
// Server applies boss% inside applyBossDamageFactor (broadcast + HP) and growth
// only in MapleMap.damageMonster (HP only), so 2 is "equal to the number the
// mob's HP actually loses". Boss identity comes from the decoded template id +
// kBossMobIds (server WZ info/boss=1, 861 ids) -- no packet change needed.
static int g_bossLocalMode = 0;

// 12-14 B1: when 1, the P2M wrapper applies the per-mob defense-buff pct
// cached from APPLY_MONSTER_STATUS (server runs debuff_pct_client_applied=true
// and has stopped its own multiplier). Must be enabled in lockstep with the
// server switch; default 0 keeps old behaviour byte-for-byte.
static int g_debuffPctClient = 0;

static inline unsigned int MistLocalCid() {
    const unsigned char* pl = reinterpret_cast<const unsigned char*>(g_pLiveUserLocal);
    if (!pl) return 0;
    __try {
        return *reinterpret_cast<const unsigned int*>(pl + 0x11A8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// MIST_SOURCE_SKILLS: the skill that CREATED the mist (packet +0xC).
static inline bool MistIsSourceSkill(unsigned int skill) {
    return skill == 2111003u || skill == 12111005u;
}

// MIST_BONUS_SKILLS: the ATTACK skill that receives the bonus (g_curSkillId).
// Keep in sync with server AbstractDealDamageHandler.MIST_BONUS_SKILLS.
// R221 add: 2121001 BIG_BANG, 2121005 ELQUINES, 12111004 IFRIT, 12111003 BlazeWizard METEOR_SHOWER.
static inline bool MistIsBonusSkill(int skill) {
    return skill == 2111002 || skill == 2111006 || skill == 2121003 ||
           skill == 2121006 || skill == 2121007 || skill == 12111006 ||
           skill == 2121001 || skill == 2121005 || skill == 12111004 || skill == 12111003;
}

// ---------------------------------------------------------------------------
// BOSS identity from the mob template (no packet involved).
//
// CMob+0x188 points at the loaded CMobTemplate. The template id is stored as an
// obfuscated triple at +0xC (src / raw / chk):
//     id  = ROL(raw, 5) ^ src
//     chk = ROR(src ^ 0xBAADF00D, 5) + raw      (must match, else untrusted)
// Same decoder as 0x4E8152 and as 调试/_tools/moblist.lua decpair().
// The id set comes from the server's own WZ (info/boss == 1, 861 ids), so this
// matches life.isBoss() without the spawn-packet tail (scheme S) at all.
static inline unsigned int Rotl5(unsigned int v) { return (v << 5) | (v >> 27); }

static bool IsBossMobId(unsigned int id) {
    if (id == 0u) return false;
    int lo = 0, hi = kBossMobIdCount - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) >> 1;
        const unsigned int v = kBossMobIds[mid];
        if (v == id) return true;
        if (v < id) lo = mid + 1; else hi = mid - 1;
    }
    return false;
}

// Returns the decoded template id, or 0 when the pointer/triple is untrusted.
static unsigned int MobTemplateId(unsigned int mob) {
    if (!mob) return 0;
    unsigned int src, raw, chk;
    __try {
        const unsigned char* tpl =
            *reinterpret_cast<const unsigned char* const*>(mob + MOB_OFF_TPL);
        if (!tpl) return 0;
        src = *reinterpret_cast<const unsigned int*>(tpl + MOB_TPL_ID);
        raw = *reinterpret_cast<const unsigned int*>(tpl + MOB_TPL_ID + 4);
        chk = *reinterpret_cast<const unsigned int*>(tpl + MOB_TPL_ID + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    const unsigned int x = src ^ 0xBAADF00Du;
    const unsigned int ror = (x >> 5) | (x << 27);
    if ((ror + raw) != chk) return 0;       // untrusted triple -> treat as unknown
    return Rotl5(raw) ^ src;
}

static bool CurMobIsBoss(void) {
    return IsBossMobId(MobTemplateId(g_curMob));
}

// 12-14 B1: decode the current mob's oid with the same 8-byte fusion used by
// CMob+0x17C/+0x180 (0x4E8152): oid = ROL([mob+0x180],5) ^ [mob+0x17C],
// check ROR([mob+0x17C]^0xBAADF00D,5)+[mob+0x180] == [mob+0x184].
// Returns 0 when the pair is untrusted -> no pct applied (fail safe).
static unsigned int MobOid(unsigned int mob) {
    if (!mob) return 0;
    unsigned int src, raw, chk;
    __try {
        src = *reinterpret_cast<const unsigned int*>(mob + 0x17C);
        raw = *reinterpret_cast<const unsigned int*>(mob + 0x180);
        chk = *reinterpret_cast<const unsigned int*>(mob + 0x184);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    const unsigned int x = src ^ 0xBAADF00Du;
    const unsigned int ror = (x >> 5) | (x << 27);
    if ((ror + raw) != chk) return 0;
    return Rotl5(raw) ^ src;
}

// True when the cached mob's world position lands inside any cached own-mist
// box. Invalid rows (x1>=x2 / y1>=y2, i.e. the box was never filled) are
// skipped; an unknown mob yields false so the bonus is withheld.
static bool CurMobPos(int* px, int* py) {
    if (!g_curMob) return false;
    __try {
        // R220: R217 §7.2 sample X=3169D54C was a hit context whose +0x510 was
        // garbage. A live CMob always carries a non-zero template pointer; a
        // zero one means "mid-spawn / not a mob", so withhold the mist bonus
        // instead of testing garbage coordinates.
        if (*reinterpret_cast<const unsigned int*>(g_curMob + MOB_OFF_TPL) == 0) {
            return false;
        }
        *px = *reinterpret_cast<const int*>(g_curMob + MOB_OFF_X);
        *py = *reinterpret_cast<const int*>(g_curMob + MOB_OFF_Y);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// Called from MistCacheCave with the mist object pointer in EAX.
// Caves must stay tiny, so all reads/filters live here.
extern "C" void MistCacheAdd(void* obj) {
    if (!obj) return;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(obj);
    unsigned int objId, type, ownerId, sourceSkill;
    unsigned char level;
    __try {
        objId       = *reinterpret_cast<const unsigned int*>(p + 0x00);
        type        = *reinterpret_cast<const unsigned int*>(p + 0x04);
        ownerId     = *reinterpret_cast<const unsigned int*>(p + 0x08);
        sourceSkill = *reinterpret_cast<const unsigned int*>(p + 0x0C);
        level       = *reinterpret_cast<const unsigned char*>(p + 0x10);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    // Own mist only; source must be poison mist / flame gear; type != 0.
    if (type == 0 || !MistIsSourceSkill(sourceSkill)) return;
    if (ownerId == 0 || ownerId != MistLocalCid()) return;

    // Update existing row by objId, else claim a bounded slot.
    for (int i = 0; i < CombatHooks::g_mistCount; ++i) {
        if (CombatHooks::g_mists[i].objId == objId) {
            CombatHooks::g_mists[i].level = level;
            if (g_mistBoxCheck) {
                __try {
                    const int* box = reinterpret_cast<const int*>(p + 0x20);
                    CombatHooks::g_mists[i].x1 = box[0];
                    CombatHooks::g_mists[i].y1 = box[1];
                    CombatHooks::g_mists[i].x2 = box[2];
                    CombatHooks::g_mists[i].y2 = box[3];
                } __except (EXCEPTION_EXECUTE_HANDLER) { }
            }
            return;
        }
    }
    if (CombatHooks::g_mistCount >= MAX_MIST) return;
    volatile CombatHooks::MistEntry& e = CombatHooks::g_mists[CombatHooks::g_mistCount];
    e.objId = objId; e.type = type; e.ownerId = ownerId;
    e.sourceSkillId = sourceSkill; e.level = level;
    e.x1 = e.y1 = e.x2 = e.y2 = 0;
    if (g_mistBoxCheck) {
        __try {
            const int* box = reinterpret_cast<const int*>(p + 0x20);
            e.x1 = box[0]; e.y1 = box[1]; e.x2 = box[2]; e.y2 = box[3];
        } __except (EXCEPTION_EXECUTE_HANDLER) { }
    }
    ++CombatHooks::g_mistCount;
}

extern "C" void CombatApplyDamageModifiers(double* dmg);
extern "C" void CombatApplyDamageModifiers(double* dmg) {
    const int critRate = CombatHooks::g_combat[0];
    const int critDmg = CombatHooks::g_combat[1];
    const int finalPct = CombatHooks::g_combat[2];

    int critHit = 0;
    double mult = 1.0;
    if (g_critMode == 1 && critRate > 0 &&
        (critRate >= 100 || static_cast<int>(NextRand() % 100u) < critRate)) {
        // Legacy dual-roll path. Kept for A/B comparison only (R21 4).
        critHit = 1;
        if (critDmg > 0) {
            mult *= (1.0 + static_cast<double>(critDmg) / 100.0);
        }
    }
    // R23: scheme B is NOT applied here. critRate/critDmg are added to the
    // native accumulators by the N1 cave before this point. Any crit
    // multiplier applied here would be a second roll and is wrong.
    if (finalPct > 0) {
        mult *= (1.0 + static_cast<double>(finalPct) / 100.0);
    }

    const int before = static_cast<int>(*dmg);
    if (mult != 1.0) {
        *dmg *= mult;
    }

    // Probe policy (see R16 10.2 / R18 5): the very first hit of the session
    // always prints. By default only modified rows print and no-op rows spend
    // no budget; with g_probeAll (negative damageProbe) every row prints so the
    // raw `in` distribution can reveal a native client-side crit roll.
    long hit = 0;
    if (g_probeEnabled != 0) {
        hit = InterlockedIncrement(&g_caveHits);
    }
    // "changed" is more robust than (critHit || finalPct): any future
    // multiplier that is not driven by those two flags still gets logged.
    const bool interesting = (hit == 1) || (g_probeAll != 0) || (mult != 1.0);
    if (g_probeEnabled != 0 && interesting) {
        // Budget must count PRINTED lines only. The old code compared the global
        // hit counter, so a long buff-less warm-up silently used up the whole
        // budget and the buff rows never appeared (R16 10.2 regression).
        const long n = InterlockedIncrement(&g_probePrinted);
        if (n <= g_probeBudget) {
            char line[176];
            // R37: these are the C2 PACKET values, not the crit parameters the
            // frame actually uses -- see CRITFRAME for those. Kept as c2cr/c2cd
            // so nobody reads zeros here as "no crit".
            wsprintfA(line, "[combat] DAMAGECAVE hit=%d c2cr=%d c2cd=%d crit=%d c2pct=%d in=%d out=%d md=%d\r\n",
                      static_cast<int>(hit), critRate, critDmg, critHit, finalPct,
                      before, static_cast<int>(*dmg), g_critMode);
            OutputDebugStringA(line);
        }
    }
}

// P2M wrapper (idef): "fake ignore-def, real damage up" as a 2-b independent
// multiply. K = Lv/210; idef=80 & Lv140 -> x1.5333. No skillId exemption by
// design (the four hard-coded pierce skills are NOT exempt). Gated on both
// idef>0 and a valid cached mob level, so idef=0 / Lv=0 is a strict no-op and
// keeps the pre-patch damage byte-for-byte.
extern "C" void CombatApplyDamageModifiersP2M(double* dmg) {
    CombatApplyDamageModifiers(dmg);          // final/crit keep live behaviour
    const int idef = CombatHooks::g_combat[4];
    int lv = g_curMobLevel;
    if (lv <= 0 && g_curMob != 0) {
        // R222 fallback: A+0 is the WZ level (R217 §2.1b), so mob+0 is too.
        // Covers the case where the entry cave armed but stored 0 (wrong A).
        __try {
            lv = *reinterpret_cast<const int*>(g_curMob);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            lv = 0;
        }
        if (lv < 0 || lv > 255) lv = 0;       // never let garbage inflate damage
    }
    if (idef > 0 && lv > 0) {
        *dmg *= 1.0 + (double)idef * (double)lv / 21000.0;  // 21000 = 210*100
    }

    // 12-14 B1: per-monster defense-buff multiplier. The server stopped its
    // own applyDefenseDebuffFactor when debuff_pct_client_applied=true and
    // sends pct*10000 in the WDEF tail short; we cached it by oid in the recv
    // hook. Decode the current mob's oid and apply 1+pct/10000 so the local
    // prediction, the reported damage and the HP loss all agree. No oid / no
    // pct / switch off = strict no-op.
    if (g_debuffPctClient != 0 && g_curMob != 0) {
        const unsigned int oid = MobOid(g_curMob);
        const unsigned int pct = oid ? CombatHooks::DebuffPct::Get(oid) : 0;
        if (pct > 0 && pct <= 10000) {
            *dmg *= 1.0 + static_cast<double>(pct) / 10000.0;
            if (g_probeEnabled != 0) {
                const long n = InterlockedIncrement(&g_debuffPctHits);
                if (n <= 20) {
                    char line[128];
                    wsprintfA(line, "[combat] B1MUL n=%d oid=%u pct=%u in->out=%.0f\r\n",
                              static_cast<int>(n), oid, pct, *dmg);
                    OutputDebugStringA(line);
                }
            }
        }
    }

    // R222 IDEFDIAG: answers "C2 says idef>0 but nothing changes" in one run.
    // Prints the cached level, the raw A the cave captured and its head dword.
    if (g_probeEnabled != 0 && idef > 0) {
        const long in = InterlockedIncrement(&g_idefDiagHits);
        if (in <= 20) {
            char line[176];
            int head = -1;
            __try {
                head = g_mobCtxA ? *reinterpret_cast<const int*>(g_mobCtxA) : -1;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                head = -2;
            }
            wsprintfA(line, "[combat] IDEFDIAG n=%d idef=%d lv=%d A=%08X head=%d mob=%08X\r\n",
                      static_cast<int>(in), idef, lv, g_mobCtxA, head, g_curMob);
            OutputDebugStringA(line);
        }
    }

    // Poison-mist linked damage. Server only recomputes hitDmgMax now, so the
    // local predicted number needs the same multiplier, applied once.
    // Attack skill must be whitelisted; several own mists never stack (take
    // the single highest level). mistBoxCheck=1 additionally requires the mob
    // to stand inside that mist's box (R217 22:19: mob pointer is available).
    // R221: one-shot diagnostic to explain "whitelisted skill but no mist bonus".
    // R222 fix: the old gate required MistIsBonusSkill(skillId), which is exactly
    // the false case we need to see (off-path skill => skill=0 => no line ever).
    // Now it prints whenever a mist is live, and reports whether the id is in the
    // whitelist, so "skill=0" and "skill=<other>" are both observable.
    if (g_probeEnabled != 0 && CombatHooks::g_mistCount > 0) {
        const long dn = InterlockedIncrement(&g_mistDiagHits);
        if (dn <= 20) {
            char line[160];
            wsprintfA(line, "[combat] MISTDIAG n=%d skill=%d allow=%d mists=%d box=%d\r\n",
                      static_cast<int>(dn), g_curSkillId,
                      MistIsBonusSkill(g_curSkillId) ? 1 : 0,
                      CombatHooks::g_mistCount, g_mistBoxCheck);
            OutputDebugStringA(line);
        }
    }
    if (MistIsBonusSkill(g_curSkillId) && CombatHooks::g_mistCount > 0) {
        int mx = 0, my = 0;
        const bool havePos = g_mistBoxCheck ? CurMobPos(&mx, &my) : false;
        int best = 0;
        for (int i = 0; i < CombatHooks::g_mistCount; ++i) {
            const volatile CombatHooks::MistEntry& e = CombatHooks::g_mists[i];
            if (g_mistBoxCheck) {
                if (!havePos) continue;                      // unknown mob -> no bonus
                const int x1 = e.x1, y1 = e.y1, x2 = e.x2, y2 = e.y2;
                if (x1 >= x2 || y1 >= y2) continue;           // box never filled
                if (mx < x1 || mx > x2 || my < y1 || my > y2) continue;
            }
            if (e.level > best) best = e.level;
        }
        if (best > 0) {
            *dmg *= 1.0 + (double)best / 100.0;   // LvN=N percent per WZ snapshot
        }
    }

    // BOSS damage (CPI 7B.4). Server multiplies boss% inside
    // applyBossDamageFactor (broadcast + HP) and growth% only where the HP is
    // actually taken (MapleMap.damageMonster). Mode 2 therefore makes the local
    // number equal to the HP loss; mode 1 keeps it equal to the broadcast value.
    // A non-boss target is a strict no-op even when both percentages are > 0.
    if (g_bossLocalMode > 0) {
        const int bossPct = CombatHooks::g_combat[3];
        const int growthPct = CombatHooks::g_combat[5];
        if ((bossPct > 0 || growthPct > 0) && CurMobIsBoss()) {
            double f = 1.0 + (double)bossPct / 100.0;
            if (g_bossLocalMode >= 2) f *= 1.0 + (double)growthPct / 100.0;
            *dmg *= f;
            if (g_probeEnabled != 0) {
                const long n = InterlockedIncrement(&g_bossLocalLogHits);
                if (n <= 20) {
                    char line[160];
                    wsprintfA(line, "[combat] BOSSLOCAL n=%d boss=%d growth=%d mode=%d id=%u\r\n",
                              static_cast<int>(n), bossPct, growthPct, g_bossLocalMode,
                              MobTemplateId(g_curMob));
                    OutputDebugStringA(line);
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// R29 / scheme A (R28 2.4): a shadow-partner copy row must NOT be multiplied.
//
// Byte-level root cause of the "final damage counted twice" bug:
//   PDamage's discount branch at 0x7901DD copies the matching front-half row
//     0x790239  mov eax, [ecx+eax]   ; damage[j - n/2]
//   and the array slot it reads was written at
//     0x7905A1  mov [ecx], eax       ; right after call 0xA62018
//   which is immediately AFTER our cave at 0x790586. So the copy source is
//   ALREADY multiplied; applying the cave to the copy squares the multiplier.
//   (R6 1.2: "strictly follows the body hit, never re-rolls".)
//
// Reuse the native branch's own predicate verbatim (R6 1.1):
//   [ebp+0x34] != 0                   discount/shadow flag (parameter 12)
//   [ebp-0x28] != 0x003EE1AB          excluded skill
//   n = [ebp+0x20] (numDamage), j = [ebp+0x24] (current row)
//   j >= n / 2                        back half = copy rows
// One extra safety floor: n >= 2. With n == 1 the native test is trivially
// true (j=0 >= 0), and skipping the only row would silently remove final
// damage from every single-hit skill. Real copy rows always have n >= 2.
//
// Deliberately NOT gated on CombatHooks::g_shadowActive: that mirror has never
// been field-verified (P2-5 buff state machine still open), and the predicate
// above is the definition of a copy row regardless of which buff caused it.
// It is printed in the log as shdw= so the mirror can be checked in passing.
// ---------------------------------------------------------------------------
static int FrameInt(const char* f, int off) {
    return *reinterpret_cast<const int*>(f + off);
}

static bool IsDamageCopyRow(const void* frameEbp) {
    if (frameEbp == 0) {
        return false;
    }
    const char* f = static_cast<const char*>(frameEbp);
    const int shadowFlag = FrameInt(f, 0x34);
    const int numDamage  = FrameInt(f, 0x20);
    const int rowIndex   = FrameInt(f, 0x24);
    const int skillId    = FrameInt(f, -0x28);
    if (shadowFlag == 0 || numDamage < 2 || skillId == 0x003EE1AB) {
        return false;
    }
    return rowIndex >= (numDamage >> 1);
}

// S1 / PDamage only. frameEbp is the game's EBP saved by the cave's pushad,
// NOT our own frame. Site2/3/4 keep calling CombatApplyDamageModifiers as-is:
// shadow partner was measured to travel exclusively through S1 (R29).
//
// R37: the crit numbers a player actually sees are the GAME FRAME slots, not
// the C2 packet. PDamage keeps crit rate at [ebp-0x40], crit damage at
// [ebp-0x34] and the eligibility flag at [ebp-0x80]; the last writer is
// 0x78E364 (and the N1 cave at 0x78E369), after which they are read only
// (0x790113 / 0x790176 / 0x790190). The S1 cave therefore still sees the final
// values. Printing g_combat[] here was the R36 defect: without a C2 packet the
// line read cr=0 cd=0 while the client was in fact critting at 90% from the WZ
// node plus Sharp Eyes. CRITFRAME replaces that inference with the real slots.
volatile long g_frameLogHits = 0;
volatile long g_critHitHits = 0;
// R40 A5: 1 = replace the native crit add with a straight `dmg *= cd/100`.
// The original sequence is `fild cd; add -100; fmul 0.01; fimul [ebp-8];
// fadd [ebp-0x20]`, i.e. it scales a SNAPSHOT of the row value taken before
// any earlier multiplier ran. When [ebp-8] and the live total at [ebp-0x20]
// disagree the crit row lands BELOW an uncritted row -- exactly the 5.5w
// yellow vs 5.0w red the owner reported. Multiplying the live total is
// identical whenever the two agree, so this cannot regress the normal case.
int g_critFix = 1;

static void LogCritFrame(const void* frameEbp, int inDmg, int outDmg) {
    if (g_probeEnabled == 0 || frameEbp == 0) {
        return;
    }
    const long n = InterlockedIncrement(&g_frameLogHits);
    if (n > 80) {
        return;   // first 80 rows only: enough for one attack of every skill
    }
    const char* f = static_cast<const char*>(frameEbp);
    const int j = FrameInt(f, 0x24);
    // R40: [ebp-0x80] is NOT "did this row crit" -- it is the eligibility
    // marker (0x78E123 stores [ebp+0x3c] there on the WZ path, the return of
    // 0x765095 on the weapon path), so it read 0 even on a red number.
    // [ebp+0x44] is the per-row array: 0x7901A2 writes 1 when the row crits.
    int rowv = -1;
    const int* rows = reinterpret_cast<const int*>(FrameInt(f, 0x44));
    if (rows != 0 && j >= 0 && j < 64) {
        rowv = rows[j];
    }
    char line[224];
    wsprintfA(line,
              "[combat] CRITFRAME n=%d skill=%08X j=%d/%d rate=%d cd=%d row=%d base8=%d in=%d out=%d\r\n",
              static_cast<int>(n), static_cast<unsigned>(FrameInt(f, -0x28)),
              j, FrameInt(f, 0x20),
              FrameInt(f, -0x40), FrameInt(f, -0x34), rowv, FrameInt(f, -8),
              inDmg, outDmg);
    OutputDebugStringA(line);
}

// R40 A5: straight crit scaling, see g_critFix above.
extern "C" void CombatCritScale(void* frame) {
    char* f = static_cast<char*>(frame);
    const int cd = *reinterpret_cast<int*>(f - 0x34);
    const int dmg0 = *reinterpret_cast<int*>(f - 8);
    double* dmg = reinterpret_cast<double*>(f - 0x20);
    const int before = static_cast<int>(*dmg);
    if (cd > 100) {
        *dmg = *dmg * (static_cast<double>(cd) / 100.0);
    }
    if (g_probeEnabled != 0) {
        const long k = InterlockedIncrement(&g_critHitHits);
        if (k <= 160) {
            char line[200];
            // base8= is what the ORIGINAL sequence would have scaled. A value
            // far from in= is the proof that the old add under/over-shot.
            wsprintfA(line,
                      "[combat] CRITHIT j=%d/%d cd=%d base8=%d in=%d out=%d k=%d\r\n",
                      *reinterpret_cast<int*>(f + 0x24),
                      *reinterpret_cast<int*>(f + 0x20),
                      cd, dmg0, before, static_cast<int>(*dmg),
                      static_cast<int>(k));
            OutputDebugStringA(line);
        }
    }
}

extern "C" __declspec(naked) void CombatCritScaleCave(void) {
    __asm {
        // The replaced 6 bytes are `fmul qword ptr [0xaf14f0]`; the `fild`
        // just before it left (cd-100) on the x87 stack, so drop it first and
        // keep the FPU stack balanced for the C call.
        fstp st(0)
        pushad
        push ebp
        call CombatCritScale
        add  esp, 4
        popad
        mov  eax, 0x007901B8
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R51 A6: fixed "charge" multiplier for 4221001, to test the time=0 theory.
//
// Telemetry from the owner (a5only build), four rows of one Assassinate:
//   j=0/3 cd=250 in=32426 out=81066   -> CRITFRAME in=105386 base8=130
//   j=1/3 cd=250 in=34289 out=85724   -> CRITFRAME in=111441 base8=130
//   j=2/3 cd=250 in=37291 out=93229   -> CRITFRAME in=121198 base8=130
//   j=0/1 cd=250 in=34627 out=86569   -> CRITFRAME in=86569  base8=1
// Every row's A5 crit is exactly x2.50 (clean). The final blow loses the
// FOLLOW-UP x1.30: after the crit, 0x7901C1..0x7901DA does
//   mov eax,[ebx+0xec]; mov [ebp-8],eax; fild [ebp-8]; fmul [ebp-0x20];
//   fmul [0xaf14f0]  (x0.01)
// so [ebp-8]=130 => x1.30, but the final blow (a separate PDamage call,
// n=1) reads [ebx+0xec]=1 => x1.00. Per the owner, this build zeroed WZ
// `time`, so the native charge accumulator is dead; that field is now
// meaningless and reads 1 on the final blow.
//
// A6 hooks the 6-byte `mov eax,[ebx+0xec]` at 0x7901C1 (all four rows pass
// here) and, for 4221001 only, substitutes a fixed value (config
// `assassinCharge`, default 130 => x1.30). 0 = keep native behaviour.
// ---------------------------------------------------------------------------
int g_assassinCharge = 0;
volatile int g_assassinChargeRet = -1;

// R52 A7: owner telemetry disproved A6 (0x7901C1). charge=130 AND charge=200
// both left the finisher's CRITFRAME base8=1, and time=12 changed nothing.
// The FINAL writer of [ebp-8] for the finisher is 0x790306, inside the
// 4221001-only block entered at 0x79028F:
//   0x7902E9 call clock; sub start; /1000 => seconds
//   0x7902F9 cmp eax,WZtime; 0x790303 idiv 3; 0x790305 inc eax
//   0x790306 mov [ebp-8],eax ; fild [ebp-8]; fmul [ebp-0x20]; fstp
// With time=0 (this build) the native multiplier is 0/3+1 = 1 (x1.00).
// The first three rows take the fldz branch at 0x7902B1 and SKIP 0x790306,
// which is why they keep base8=130 -- so patching 0x790306 hits ONLY the
// finisher, exactly the row we need to fix.
//
// IMPORTANT: unlike 0x7901D4 (which has `fmul [0xAF14F0]` = x0.01), this
// block has NO x0.01: the integer is a DIRECT multiplier. Writing 130 here
// would mean x130, not x1.30. A7 therefore replaces the whole
// mov/fild/fmul/fstp (0x790306..0x790311, 12B) with a direct double multiply
// by g_assassinCharge/100, then resumes at 0x790312.
// R58: the applied percentage now lives in g_assassinChargePct, computed
// per attack so that assassinCharge=-1 can follow WZ `time`.
volatile int g_assassinChargeFinalNative = -1;

extern "C" int CombatAssassinChargeFinalLog(int native, int wzTime) {
    if (g_probeEnabled != 0) {
        static volatile long s_loggedFinal = 0;
        if (InterlockedIncrement(&s_loggedFinal) <= 8) {
            char line[176];
            wsprintfA(line, "[combat] A7/final-charge native=%d wzTime=%d forced=%d\r\n",
                      native, wzTime, g_assassinCharge);
            OutputDebugStringA(line);
        }
    }
    return 0;
}

// R58: percentage the A7 cave should apply (100 = x1.00).
//   assassinCharge > 0  -> that value verbatim (130 => x1.30, 500 => x5.00)
//   assassinCharge == -1-> AUTO: WZ `time` is in edi at the hook (0x7902d3
//                          mov edi,eax ... 0x790306), and the native formula
//                          just below is min(sec,time)/3+1, so full charge is
//                          time/3+1. Multiplying by (time/3+1) reproduces the
//                          "waited the whole bar" result without waiting.
//                          With this build's time=12 that is 5 => x5.00.
extern "C" int CombatChargePct(int wzTime) {
    if (g_assassinCharge < 0) {
        if (wzTime < 0) {
            wzTime = 0;
        }
        return (wzTime / 3 + 1) * 100;
    }
    return g_assassinCharge;
}

int g_assassinChargePct = 100;

extern "C" __declspec(naked) void CombatAssassinChargeFinalCave(void) {
    __asm {
        // R100: the shadow-partner copy row must NOT be charged a second time.
        //
        // The copy branch joins at 0x790283, writes the copied row into
        // [ebp-0x20] at 0x790286 and then falls into 0x79028F. For every skill
        // EXCEPT 4221001 that compare takes `jne 0x790312` and the copy row
        // never reaches the charge block. Assassinate is the only id that
        // matches, so its copy row walks straight into 0x790306 and gets
        // multiplied by the charge factor AGAIN -- while the value it copied
        // from the front half already carries that factor.
        //
        // Result: partner row = body row x prop/100 x charge. At charge 5 the
        // partner row lands at 2.5x the body row, i.e. "the clone hits harder
        // than me", and the whole attack lands in the millions.
        //
        // The native predicate is reused verbatim (same one IsDamageCopyRow
        // uses): shadow flag set, n >= 2, j >= n/2. Copy rows resume at
        // 0x790312 with the x87 stack already empty (0x790286 did the fstp),
        // so skipping is stack-neutral.
        ; eax on entry is the native factor (min(sec,WZtime)/3+1, from
        ; 0x790305) and the code below still needs it, so park it first.
        push eax
        mov  eax, dword ptr [ebp + 0x34]
        test eax, eax
        je   acf_charge
        mov  eax, dword ptr [ebp + 0x20]
        cmp  eax, 2
        jl   acf_charge
        shr  eax, 1
        cmp  dword ptr [ebp + 0x24], eax
        jge  acf_copy_row
    acf_charge:
        pop  eax
        mov  g_assassinChargeFinalNative, eax   ; native = min(sec,WZtime)/3+1
        pushad
        push edi                                ; edi = WZ time, set at 0x7902d3
        push eax
        call CombatAssassinChargeFinalLog       ; (native, wzTime)
        add  esp, 8
        push edi
        call CombatChargePct                    ; (wzTime) -> pct
        add  esp, 4
        mov  g_assassinChargePct, eax
        popad
        ; On entry the x87 stack is empty (the fldz path jumps past here).
        ; damage *= pct/100. 0xAF14F0 holds the 0.01 double.
        fild dword ptr [g_assassinChargePct]
        fmul qword ptr ds:[0x00AF14F0]
        fmul qword ptr [ebp - 0x20]
        fstp qword ptr [ebp - 0x20]
        ; R59: never write the raw percentage (500) into [ebp-8]: A12 reads
        ; `b8 < 100` to tell "this row missed 14100005", so 500 broke it and the
        ; finisher silently lost its 1.30.
        ; R61: but 0x790306 originally WAS `mov [ebp-8],eax` where eax is the
        ; charge factor min(sec,time)/3+1 (1..5). We replace that instruction,
        ; so we must re-emit it -- otherwise [ebp-8] freezes at 0 and CRITFRAME
        ; prints base8=0 for the finisher (seen on the 2026-11-17 log). The
        ; factor is pct/100, which is 5 for time=12 and still < 100, so A12 is
        ; unaffected and the slot keeps its native meaning.
        pushad
        mov  eax, g_assassinChargePct
        cdq
        mov  ecx, 100
        idiv ecx
        mov  dword ptr [ebp - 8], eax
        popad
        mov  edx, 0x00790312
        jmp  edx
    acf_copy_row:
        ; Partner row: keep the copied value exactly as 0x790286 stored it.
        ; No charge multiply, no [ebp-8] update (A12 never sees copy rows).
        pop  eax
        mov  edx, 0x00790312
        jmp  edx
    }
}

// ===========================================================================
// R65 A15 - 4221001 charge-block guard.
//
// Round six nailed the CODE5 trigger. The first row's damage block calls
// 0x416563(obj+0x1F8, [obj+0x200]) -- the obfuscated-int decoder documented in
// R20. Its second argument is an INTEGRITY CHECK value: after decoding it does
// `cmp eax,[ebp+0xc]` and, on mismatch, calls 0xa60bb7, which is a C++ throw
// (copies a 32-byte throw template from 0xB41250, then `call [0xAF0130]`).
// Nothing up the stack catches it, so the client goes down.
//
// The same call either passes or throws depending on [obj+0x200]:
//   q=12 = -2123955327 -> check passes -> four rows, x5 charge (base8=5)
//   q=12 = 0           -> check fails  -> throw -> CODE5, not even q=13
// [obj+0x200]==0 means the pair at obj+0x1F8 was never initialised in that
// session (bare, never-hidden state), so it cannot be a valid encoding either.
//
// A15 short-circuits the charge block when that value is missing: it applies
// the configured multiplier directly and resumes at 0x790312, past the native
// fild/fmul/fstp, so 0x416563 is never reached. With the value present the
// block runs unchanged and the native charge (up to x5) is preserved.
//
// Window: 0x790298 mov eax,[ebp+0x10] (3) + push [eax+0x200] (6) +
//         lea ebx,[eax+0x1f8] (6) = 15 bytes, resume 0x7902A7 (`push ebx`).
// ===========================================================================
int g_assassinGuard = 0;

extern "C" __declspec(naked) void CombatAssassinGuardCave(void) {
    __asm {
        mov  eax, dword ptr [ebp + 0x10]
        mov  ecx, dword ptr [eax + 0x200]
        test ecx, ecx
        je   guard_skip
        ; Check value present: re-emit the three replaced instructions.
        push ecx                           ; re-emit 0x79029B
        lea  ebx, [eax + 0x1f8]            ; re-emit 0x7902A1
        mov  eax, 0x007902A7               ; `push ebx`, then call 0x416563
        jmp  eax
    guard_skip:
        ; Missing check value: 0x416563 would throw. Apply the multiplier with
        ; the same arithmetic A7 uses, then jump past fild/fmul/fstp.
        ; 0 and -1 both mean "no usable WZ time here" -> x1.00.
        mov  eax, g_assassinCharge
        test eax, eax
        jg   guard_have_pct
        mov  eax, 100
    guard_have_pct:
        mov  g_assassinChargePct, eax
        fild dword ptr [g_assassinChargePct]
        fmul qword ptr ds:[0x00AF14F0]
        fmul qword ptr [ebp - 0x20]
        fstp qword ptr [ebp - 0x20]
        pushad
        mov  eax, g_assassinChargePct
        cdq
        mov  ecx, 100
        idiv ecx
        mov  dword ptr [ebp - 8], eax
        popad
        mov  eax, 0x00790312
        jmp  eax
    }
}

extern "C" int CombatAssassinChargeForced(void* frame, int native) {
    if (g_assassinCharge <= 0) {
        return -1;   // off: caller re-emits `mov eax,[ebx+0xec]`
    }
    const char* f = static_cast<const char*>(frame);
    if (*reinterpret_cast<const int*>(f - 0x28) != 0x00406849) {
        return -1;   // only 4221001
    }
    if (g_probeEnabled != 0) {
        static volatile long s_logged = 0;
        if (InterlockedIncrement(&s_logged) <= 8) {
            char line[160];
            wsprintfA(line, "[combat] A6/charge skill=4221001 native=%d forced=%d\r\n",
                      native, g_assassinCharge);
            OutputDebugStringA(line);
        }
    }
    return g_assassinCharge;
}

extern "C" __declspec(naked) void CombatAssassinChargeCave(void) {
    __asm {
        pushad
        mov  edx, dword ptr [ebx + 0xec]   ; the value the original insn would load
        push edx                           ; arg2: native
        push ebp                           ; arg1: frame
        call CombatAssassinChargeForced
        add  esp, 8
        mov  g_assassinChargeRet, eax
        popad
        mov  eax, g_assassinChargeRet
        cmp  eax, -1
        jne  use_forced
        mov  eax, dword ptr [ebx + 0xec]   ; re-emit the replaced 6 bytes
    use_forced:
        mov  edx, 0x007901C7               ; resume right after them
        jmp  edx
    }
}

// ===========================================================================
// R55 A8 - three-way sampler for the "first three rows" charge multiplier.
//
// R54 proved that the first three rows of 4221001 carry an extra `t/3+1`
// factor (1.690 at ~2s, 13.000 at 36s) that does NOT come from 0x790306 (the
// finisher path keeps base8=130 there). Static x87 walking already produced
// one wrong answer, so this round measures instead of guessing: three 5..9 byte
// caves print (base8, dmg, cd) at the three branch boundaries of PDamage:
//
//   P1 @ 0x7901DD  right after the crit block (A5 resume), x87 stack empty
//   P2 @ 0x79028F  entry of the 4221001-only block
//   P3 @ 0x790312  exit of that block (finisher resume, right after A7's patch)
//
// Reading the deltas between P1/P2/P3 localises which segment owns the factor.
// Nothing is written back: all three caves are pure observers.
// ===========================================================================
int g_chargeProbe = 0;              // [optional] assassinChargeProbe, default 0
volatile long g_chargeProbeHits = 0;
// P1 must swallow BOTH the 6-byte `cmp [ebp+0x34],0` and the 6-byte
// `je 0x79028F` that follows it -- a 6-byte cave would leave 0F 84 dangling and
// the resume would land inside the je's rel32. The cave rebuilds the branch.
unsigned int g_cprobeRet1 = 0x007901E7;   // past cmp+je, at `cmp [ebp-0x28],0x3EE1AB`
unsigned int g_cprobeJe1  = 0x0079028F;   // the original je target (assassin block)
unsigned int g_cprobeRet2 = 0x00790296;
unsigned int g_cprobeRet3 = 0x0079031B;

extern "C" void CombatChargeProbeLog(int tag, const void* frameEbp) {
    if (g_chargeProbe == 0 || frameEbp == 0) {
        return;
    }
    const long n = InterlockedIncrement(&g_chargeProbeHits);
    if (n > 300) {
        return;
    }
    const char* f = static_cast<const char*>(frameEbp);
    // Only 4221001 rows matter; other skills would flood the buffer.
    if (*reinterpret_cast<const int*>(f - 0x28) != 0x00406849) {
        return;
    }
    char line[192];
    wsprintfA(line,
              "[combat] CPROBE p=%d b8=%d dmg=%d cd=%d row=%d j=%d/%d n=%d\r\n",
              tag, *reinterpret_cast<const int*>(f - 8),
              static_cast<int>(*reinterpret_cast<const double*>(f - 0x20)),
              *reinterpret_cast<const int*>(f - 0x34),
              *reinterpret_cast<const int*>(f - 0x40),
              *reinterpret_cast<const int*>(f + 0x24),
              *reinterpret_cast<const int*>(f + 0x20),
              static_cast<int>(n));
    OutputDebugStringA(line);
}

extern "C" __declspec(naked) void CombatChargeProbeP1Cave(void) {
    __asm {
        pushad
        push ebp
        push 1
        call CombatChargeProbeLog
        add  esp, 8
        popad
        cmp  dword ptr [ebp + 0x34], 0     ; re-emit 0x7901DD (6 bytes)
        jne  p1_fall
        jmp  dword ptr [g_cprobeJe1]       ; re-emit 0x7901E1 `je 0x79028F`
    p1_fall:
        jmp  dword ptr [g_cprobeRet1]
    }
}

extern "C" __declspec(naked) void CombatChargeProbeP2Cave(void) {
    __asm {
        pushad
        push ebp
        push 2
        call CombatChargeProbeLog
        add  esp, 8
        popad
        cmp  dword ptr [ebp - 0x28], 0x00406849   ; re-emit 0x79028F (7 bytes)
        jmp  dword ptr [g_cprobeRet2]
    }
}

extern "C" __declspec(naked) void CombatChargeProbeP3Cave(void) {
    __asm {
        pushad
        push ebp
        push 3
        call CombatChargeProbeLog
        add  esp, 8
        popad
        mov  edi, dword ptr [ebp + 0x10]          ; re-emit 0x790312 (3 bytes)
        push dword ptr [edi + 0xA5C]              ; re-emit 0x790315 (6 bytes)
        jmp  dword ptr [g_cprobeRet3]
    }
}

// ===========================================================================
// R56 A11 / R57 A12 - the 130% block, and where it really lives.
//
// R56 read the fall-through block 0x790312..0x790375 as "the 130% block" and
// hooked 0x790376 to back-fill the finisher. The R56 bonus130/bonus500 builds
// disproved that placement with data:
//
//   CPROBE p=4 b8=1 ...   <- [ebp-8] is STILL 1 at 0x790376, on all four rows
//   DAMAGECAVE in=148362  <- yet the total already carries one x1.30 there
//   CRITFRAME base8=130   <- and [ebp-8] reads 130 a few instructions later
//
// So the 130 is written AFTER 0x790376, and A11 multiplying there gave rows
// 1..3 exactly 1.30 * 1.30 = 1.69 while the finisher got the intended 1.30 --
// a symmetric-looking log hiding a double-applied passive. Reading [ebp-8] at
// 0x790376 can never separate the rows.
//
// R57 (owner): the 130 is skill 14100005, "released from Dark Sight: +30%
// damage" (WZ damage=130). The passive is meant to cover the WHOLE Assassinate
// cast, so the finisher losing it is the game's own bug -- fill it, but once.
// The fill therefore moved to S1 (0x790586), which runs AFTER the passive has
// been applied: there [ebp-8] is 130 on rows 1..3 and 1 on the finisher, so
// `[ebp-8] < 100` cleanly identifies the row that is 1.30 short.
//
// A11 stays armed as a pure observer -- it is the timing witness that proves
// the passive lands after 0x790376.
// ===========================================================================
int g_assassinBonus = 0;                 // [optional] assassinBonus, 0 = off
volatile long g_bonusProbeHits = 0;
unsigned int g_bonusRet = 0x0079037C;    // past the 6-byte push, at `add edi,0x1d4`

// R57 A12: last value the 14100005 passive actually wrote, plus its timestamp.
// Filling with the OBSERVED value (instead of the configured one) keeps the
// fix correct if the passive is levelled or re-tuned in WZ.
volatile int g_assassinPassiveVal = 0;
volatile unsigned int g_assassinPassiveTick = 0;
volatile long g_assassinFixHits = 0;

extern "C" void CombatBonusFill(const void* frameEbp) {
    if (frameEbp == 0 || (g_chargeProbe == 0 && g_assassinBonus <= 0)) {
        return;
    }
    const char* f = static_cast<const char*>(frameEbp);
    if (*reinterpret_cast<const int*>(f - 0x28) != 0x00406849) {
        return;   // 4221001 only
    }
    const int b8 = *reinterpret_cast<const int*>(f - 8);
    double* dmg = reinterpret_cast<double*>(const_cast<char*>(f) - 0x20);
    const int before = static_cast<int>(*dmg);
    // R57: observer only. The multiply lives in CombatAssassinFinisherFix (S1)
    // because the passive has not been applied yet at this point.
    const long n = InterlockedIncrement(&g_bonusProbeHits);
    if (n > 300) {
        return;
    }
    char line[200];
    wsprintfA(line,
              "[combat] CPROBE p=4 b8=%d in=%d out=%d cd=%d row=%d j=%d/%d n=%d (obs)\r\n",
              b8, before, static_cast<int>(*dmg),
              *reinterpret_cast<const int*>(f - 0x34),
              *reinterpret_cast<const int*>(f - 0x40),
              *reinterpret_cast<const int*>(f + 0x24),
              *reinterpret_cast<const int*>(f + 0x20),
              static_cast<int>(n));
    OutputDebugStringA(line);
}

// ---------------------------------------------------------------------------
// R57 A12 - give the finisher the 14100005 (+30%, WZ damage=130) it is denied.
//
// Runs from S1 (0x790586), i.e. inside the same PDamage frame but AFTER the
// passive block has written [ebp-8]. Predicate:
//   - skill == 4221001
//   - n == 1                    (the finisher is its own single-row call)
//   - [ebp-8] < 100             (this row did NOT receive the passive)
//   - the passive was seen on this cast (rows 1..3 < 2.5 s ago)
// The last clause is what keeps the fix honest: a character without 14100005
// never shows [ebp-8] >= 100, so nothing is invented for them.
// ---------------------------------------------------------------------------
extern "C" void CombatAssassinFinisherFix(double* dmg, const void* frameEbp) {
    if (g_assassinBonus == 0 || dmg == 0 || frameEbp == 0) {
        return;
    }
    const char* f = static_cast<const char*>(frameEbp);
    if (FrameInt(f, -0x28) != 0x00406849) {
        return;   // 4221001 only
    }
    const int b8 = FrameInt(f, -8);
    const unsigned now = static_cast<unsigned>(GetTickCount());
    if (b8 >= 100) {
        g_assassinPassiveVal = b8;      // rows 1..3: remember the passive value
        g_assassinPassiveTick = now;
        return;
    }
    if (FrameInt(f, 0x24) != 0) {
        return;   // not row 0 of this call
    }
    // R100: the finisher is its own PDamage call (n=1, j=0). Shadow expansion
    // doubles that call to n=2 BEFORE PDamage runs, so the old `n == 1` test
    // silently switched this whole fix off as soon as shadowMelee was on --
    // which is exactly the state the fusion baseline ships in.
    // Rows 1..3 of a cast are one call with j=0..2; their j=0 row takes the
    // `b8 >= 100` branch above and returns before reaching this point, so
    // requiring row 0 plus n <= 2 still identifies the finisher unambiguously.
    const int rows = FrameInt(f, 0x20);
    if (rows > 2) {
        return;   // rows 1..3 of the cast, or their expanded copy rows
    }
    if (g_assassinPassiveTick == 0 || now - g_assassinPassiveTick > 2500u) {
        return;   // passive never fired on this cast => the character lacks it
    }
    // R59: -1 = pure auto. The multiplier is whatever rows 1..3 actually got
    // from WZ (`14100005`'s level/<n>/damage, 130 in this build) -- no literal
    // fallback and no second WZ lookup, because the first three rows are the
    // ground truth for this exact cast. Without an observed value there is
    // nothing to copy, so -1 stays silent instead of inventing a number.
    int pct = g_assassinPassiveVal;
    if (pct < 100) {
        if (g_assassinBonus < 0) {
            return;
        }
        pct = g_assassinBonus;          // N > 0: explicit fallback
    }
    const int before = static_cast<int>(*dmg);
    *dmg *= static_cast<double>(pct) / 100.0;
    // R102 (owner 11-19): with assassinBonus == -1 the finisher must eat the
    // 14100005 passive ONE EXTRA TIME. Reason: rows 1..3 each get the passive
    // from the native block, and R100/R101 made the finisher eat it once via
    // this S1 fill -- so all four rows carry the same x1.30 and the finisher
    // (lower raw base) reads as merely "flat" instead of a finisher. Giving
    // the -1 auto mode a second application restores a visible finisher spike
    // without hard-coding a number: it stays tied to the observed WZ value.
    // g_assassinBonus > 0 keeps the single, explicit multiplier (unchanged).
    if (g_assassinBonus < 0) {
        *dmg *= static_cast<double>(pct) / 100.0;
    }
    if (g_probeEnabled != 0) {
        const long k = InterlockedIncrement(&g_assassinFixHits);
        if (k <= 40) {
            char line[200];
            wsprintfA(line,
                      "[combat] ASSASSINFIX b8=%d in=%d out=%d extra=%d x2=%d seenAgo=%u n=%d k=%d\r\n",
                      b8, before, static_cast<int>(*dmg), pct,
                      g_assassinBonus < 0 ? 1 : 0,
                      now - g_assassinPassiveTick, FrameInt(f, 0x20),
                      static_cast<int>(k));
            OutputDebugStringA(line);
        }
    }
}

extern "C" __declspec(naked) void CombatBonusFillCave(void) {
    __asm {
        pushad
        push ebp
        call CombatBonusFill
        add  esp, 4
        popad
        push dword ptr [edi + 0x1DC]     ; re-emit 0x790376 (6 bytes)
        jmp  dword ptr [g_bonusRet]
    }
}

// ===========================================================================
// R58 A13 - observer for the "Assassinate needs Dark Sight" admission gate.
//
// The static sweep is exhausted (delivery note `交付-基址窗-取消暗杀隐身前置-静态
// 勘察卷-20261117`, §0/§8.2): all 19 references to 4221001 and both references
// to 4001003 are damage / effect / post-attack, ZERO admission checks. The R55
// Q1/Q2 anchors (0x950747 / 0x97DD39) are virtual-dispatch entries with no
// static caller, so they can never answer where the cast is refused.
//
// The only point in BeiDou.exe that reads BOTH a skill id and a buff value is
//   0x96004b  int __stdcall BuffQuery(int skillId)     ; ret 4, single exit
//     mov eax,0xadf4a8 ; call 0xa60b98   (SEH prolog)
//     ...
//     push [ebp+8] ; call 0x7616f6       ; buff value for that id
//     0x960086  or [ebp-4],-1            ; <-- hook lands HERE (8 bytes)
//     0x96008a  cmp [ebp-0x14],0
//     0x96008e  mov edi,eax              ; return value kept in eax
//     0x9600a2  mov fs:[0],ecx ; leave ; ret 4
//
// 0x960086..0x96008D is exactly two whole instructions (4+4), so the cave
// re-emits them and resumes at 0x96008E with the flags the cmp would set.
// Zero writes: this only prints [ebp+8], eax and the caller's return address,
// which together answer the one question the static side cannot:
//   "when Assassinate is refused, is this function even asked about 4221001,
//    and what does it answer?"
// If no SKILLBUF line with id=00406849 appears between the key press and the
// refusal, the gate is EARLIER than the data-driven buff query.
// ===========================================================================
int g_skillBufProbe = 0;                 // [optional] skillBufProbe, 0 = off
volatile long g_skillBufHits = 0;        // whitelisted ids (4221001/4001003/VANISH)
volatile long g_skillBufOther = 0;       // everything else, small budget
volatile long g_skillBufTotal = 0;       // every call, for "is the hook alive"
unsigned int g_skillBufRet = 0x0096008E; // 0x96008E (mov edi,eax)

extern "C" void CombatSkillBuffProbeLog(const void* frameEbp, int value,
                                        const unsigned int* stackTop) {
    if (g_skillBufProbe == 0 || frameEbp == 0) {
        return;
    }
    const char* f = static_cast<const char*>(frameEbp);
    const int id = *reinterpret_cast<const int*>(f + 8);   // __stdcall arg 1
    const unsigned caller = (stackTop != 0) ? *stackTop : 0u;
    const long total = InterlockedIncrement(&g_skillBufTotal);
    const bool hot = (id == 0x00406849)     // 4221001 Assassinate
                  || (id == 0x003D0CEB)     // 4001003 Dark Sight
                  || (id == 0x00D72625);    // NightWalker VANISH (known-good control)
    char line[200];
    if (hot) {
        const long n = InterlockedIncrement(&g_skillBufHits);
        if (n > 300) {
            return;
        }
        wsprintfA(line, "[combat] SKILLBUF id=%08X val=%d caller=%08X tot=%d n=%d\r\n",
                  static_cast<unsigned>(id), value, caller, static_cast<int>(total),
                  static_cast<int>(n));
        OutputDebugStringA(line);
        return;
    }
    // Non-whitelisted ids: keep a tiny budget so the hook's liveness is provable
    // without flooding a per-frame caller.
    if (total == 1 || InterlockedIncrement(&g_skillBufOther) <= 40) {
        wsprintfA(line, "[combat] SKILLBUF id=%08X val=%d caller=%08X tot=%d (other)\r\n",
                  static_cast<unsigned>(id), value, caller, static_cast<int>(total));
        OutputDebugStringA(line);
    }
}

extern "C" __declspec(naked) void CombatSkillBuffProbeCave(void) {
    __asm {
        pushad
        lea  eax, [esp + 32]             ; pointer to the caller's return-address slot
        push eax
        push dword ptr [esp + 4]         ; original eax (buff value), saved by pushad
        push ebp
        call CombatSkillBuffProbeLog
        add  esp, 12
        popad
        ; Re-emit 0x960086..0x96008D byte-exact. Written with _emit on purpose:
        ; `or dword ptr [ebp-4],-1` may assemble as the 7-byte imm32 form, which
        ; would desynchronise the resume point. Original bytes are
        ;   83 4D FC FF   or  dword ptr [ebp-4], -1
        ;   83 7D EC 00   cmp dword ptr [ebp-0x14], 0
        _emit 0x83
        _emit 0x4D
        _emit 0xFC
        _emit 0xFF
        _emit 0x83
        _emit 0x7D
        _emit 0xEC
        _emit 0x00
        jmp  dword ptr [g_skillBufRet]
    }
}

// ===========================================================================
// R55 A9 - pre-requisite observer for "Assassinate needs Dark Sight".
//
// The static sweep (delivery note `交付-基址窗-取消暗杀隐身前置-静态勘察卷`)
// proved that none of the 19 references to 0x406849 is an admission check, so
// the gate is data-driven inside the generic skill-use chain. These two caves
// answer the only question that matters before patching anything:
//
//   Q1 @ 0x950747  attack/action dispatch (arg [ebp+8] = action code 205..234)
//   Q2 @ 0x97DD39  skill send/animation   (arg [ebp+8] = request object)
//
// R59: Q1's argument is an action code, NOT a skill id (see the correction on
// CombatPreProbeLog below). Read Q1 as "did the attack dispatcher run at all,
// and with which action", and Q2 as "did a send happen". If the dispatcher
// gains entries while Dark Sight is OFF but PDamage stays silent, the refusal
// is inside the case body, between 0x950747 and the `call 0x78DF87`.
// ===========================================================================
int g_preProbe = 0;                 // [optional] assassinPreProbe, default 0
volatile long g_preProbeHits = 0;
volatile long g_preProbeSendHits = 0;
unsigned int g_preRet1 = 0x0095074D;  // R56 fix: prologue is 6B (55 8B EC 8B 45 08)
unsigned int g_preRet2 = 0x0097DD3F;  // R56 fix: same 6B prologue shape
// R59: PDamage (0x78DF87) has exactly three callers and each lives in its own
// routine. 0x950747 is only the first one; if the attack dispatcher never fires
// while Assassinate still prints CRITHIT lines, the damage is coming through
// one of the other two. Hook all three so one run settles it.
//   0x953760  55 8B EC 51 53        (5B, resume 0x953765)
//   0x95F065  55 8B EC 83 EC 10     (6B, resume 0x95F06B)
unsigned int g_preRet3 = 0x00953765;
unsigned int g_preRet4 = 0x0095F06B;

// R59 CORRECTION -- [ebp+8] is NOT a skill id.
// 0x950747 opens with
//     mov eax,[ebp+8] ; add eax,0xFFFFFF33 ; cmp eax,0x1D
//     ja 0x9508A5     ; jmp [eax*4+0x9508A9]
// i.e. a 30-entry jump table fed by 205..234 (0xCD..0xEA) = attack/action
// codes, one case per action, several of which end in `call 0x78DF87`
// (PDamage). R55/R56 filtered this argument against 0x406849, so *every* call
// matched "not Assassinate" and returned early -- the zero hits that were read
// as "dead function" were the filter's fault, not the code's. Print the raw
// action code plus its second argument instead and let the log show the shape.
extern "C" void CombatPreProbeLog(int tag, unsigned int action, unsigned int arg2) {
    if (g_preProbe == 0) {
        return;
    }
    const long n = InterlockedIncrement(&g_preProbeHits);
    if (n > 2400) {
        return;
    }
    char line[192];
    wsprintfA(line, "[combat] ATKDISP q=%d act=%d arg=%08X t=%u n=%d\r\n",
              tag, static_cast<int>(action), arg2,
              static_cast<unsigned>(GetTickCount()), static_cast<int>(n));
    OutputDebugStringA(line);
}

// Q2 gets its own logger: the first dword of the request object is *assumed* to
// be the skill id, which is unverified, so this one does NOT filter -- it prints
// the first 40 sends with both the pointer and the dword so the assumption can
// be checked from the log itself.
extern "C" void CombatPreProbeSend(int tag, unsigned int obj) {
    if (g_preProbe == 0) {
        return;
    }
    const long n = InterlockedIncrement(&g_preProbeSendHits);
    if (n > 40) {
        return;
    }
    unsigned int id = 0;
    if (obj != 0 && IsBadReadPtr(reinterpret_cast<const void*>(obj), 4) == 0) {
        id = *reinterpret_cast<const unsigned int*>(obj);
    }
    char line[176];
    wsprintfA(line, "[combat] PREPROBE q=%d obj=%08X id=%08X n=%d\r\n",
              tag, obj, id, static_cast<int>(n));
    OutputDebugStringA(line);
}

extern "C" __declspec(naked) void CombatPreProbeQ1Cave(void) {
    __asm {
        push ebp
        mov  ebp, esp
        mov  eax, dword ptr [ebp + 8]      ; action code 205..234 (re-emit prologue)
        pushad
        push dword ptr [ebp + 0xC]
        push dword ptr [ebp + 8]
        push 1
        call CombatPreProbeLog
        add  esp, 12
        popad
        jmp  dword ptr [g_preRet1]
    }
}

extern "C" __declspec(naked) void CombatPreProbeQ2Cave(void) {
    __asm {
        push ebp
        mov  ebp, esp
        mov  eax, dword ptr [ebp + 8]      ; request object (re-emit prologue)
        pushad
        push eax
        push 2
        call CombatPreProbeSend
        add  esp, 8
        popad
        mov  eax, dword ptr [ebp + 8]      ; restore the prologue's eax
        jmp  dword ptr [g_preRet2]
    }
}

extern "C" __declspec(naked) void CombatPreProbeQ3Cave(void) {
    __asm {
        push ebp
        mov  ebp, esp
        push ecx
        push ebx                           ; re-emit 0x953760 prologue (5 bytes)
        pushad
        push dword ptr [ebp + 0xC]
        push dword ptr [ebp + 8]
        push 3
        call CombatPreProbeLog
        add  esp, 12
        popad
        jmp  dword ptr [g_preRet3]
    }
}

extern "C" __declspec(naked) void CombatPreProbeQ4Cave(void) {
    __asm {
        push ebp
        mov  ebp, esp
        sub  esp, 0x10                     ; re-emit 0x95F065 prologue (6 bytes)
        pushad
        push dword ptr [ebp + 0xC]
        push dword ptr [ebp + 8]
        push 4
        call CombatPreProbeLog
        add  esp, 12
        popad
        jmp  dword ptr [g_preRet4]
    }
}

// ===========================================================================
// R63 A9e - the skill-use request chain (CUserLocal::TryDoingSkill).
//
// R62 left exactly one open question: with Dark Sight OFF not a single damage
// row is produced, and neither 0x950747 (action dispatch) nor 0x97DD39 (UI/COM)
// is the reason. With a real call graph (capstone, call-target function starts)
// the chain is:
//
//   0x966F7A   skill-use request. __thiscall, `ret 0xc`, returns bool.
//              arg1 = skill id. Its refusal exit is `0x9693F0: xor esi,esi`.
//     case 0x9690AE   (4221001, plus eax==0x28 / 0x20)
//       0x969465   cast routine, first line `call 0x95B85A`; != 0 -> abort
//         -> 0x950921  attack build -> PDamage 0x78DF87
//
// Three predicates inside 0x966F7A can refuse the request, and two more sit in
// the cast routine. The last rung reached in a Dark-Sight-OFF run is the rung
// immediately before the gate:
//
//   q=5   0x966F7A  request entered          (arg1 = skill id)
//   q=6   0x967046  passed 0x537C7F(skill)   ("disabled skill" set at +0x770)
//   q=7   0x967068  reached only when 0x4F0D45(this) != 0 -- i.e. the
//                   "in that state" predicate was TRUE (esi = skill id)
//   q=8   0x9690AE  the case body was entered
//   q=9   0x969483  passed 0x95B85A          (inside the cast routine)
//   q=10  0x950921  attack build reached
//
// 0x4F0D45 itself is `vtbl+8 -> obj`, then decode the WZ int pair at
// [obj+0x1d4]/[obj+0x1dc] and return (value != 0) -- the same +0x1d4/+0xa54
// node offsets that guard the 130% block, so it is a WZ-field predicate, not a
// literal skill-id compare.
// ===========================================================================
static volatile long s_pathHits[20] = {0};
unsigned int g_preRet5  = 0x00966F7F;   // 0x966F7A mov eax,0xADF88E     (5B)
unsigned int g_preRet6  = 0x0096704C;   // 0x967046 cmp [edi+0x3228],ebx (6B)
unsigned int g_preRet7  = 0x0096706E;   // 0x967068 cmp esi,0x406849      (6B)
unsigned int g_preRet8  = 0x009690B3;   // 0x9690AE push [ebp-0x14]      (5B)
unsigned int g_preRet9  = 0x00969489;   // 0x969483 mov eax,[esi+0x570]  (6B)
unsigned int g_preRetA  = 0x00950926;   // 0x950921 mov eax,0xADE6E5     (5B)
unsigned int g_preRetB  = 0x007902A1;   // 0x790298 mov eax,[ebp+0x10]  (3B) + 0x79029B push [eax+0x200] (6B)
unsigned int g_preRetC  = 0x007902B7;   // 0x7902AD test eax,eax + pop ecx x2 + jne 0x7902B7 (6B)
unsigned int g_preRetD  = 0x007902BD;   // 0x7902B7 push [ebp+0x3c] + mov ecx,[ebp+0x38] (6B)
unsigned int g_preRetE  = 0x007902C8;   // 0x7902C2 push [eax+0xf0]  (6B)

extern "C" void CombatPrePathLog(int tag, int value) {
    if (g_preProbe == 0 || tag < 0 || tag > 19) {
        return;
    }
    const long n = InterlockedIncrement(&s_pathHits[tag]);
    if (tag == 5) {
        // Every skill comes through here; keep a short window for all of them
        // so the hook can be proven alive, then only 4221001.
        if (value != 0x00406849 && n > 6) {
            return;
        }
        if (n > 600) {
            return;
        }
    } else if (n > 200) {
        return;
    }
    char line[160];
    wsprintfA(line, "[combat] APATH q=%d v=%d n=%d t=%u\r\n",
              tag, value, static_cast<int>(n),
              static_cast<unsigned>(GetTickCount()));
    OutputDebugStringA(line);
}

extern "C" __declspec(naked) void CombatPrePathQ5Cave(void) {
    __asm {
        pushad
        push dword ptr [esp + 36]          ; arg1 = skill id (old esp + 4)
        push 5
        call CombatPrePathLog
        add  esp, 8
        popad
        mov  eax, 0x00ADF88E               ; re-emit 0x966F7A
        jmp  dword ptr [g_preRet5]
    }
}

extern "C" __declspec(naked) void CombatPrePathQ6Cave(void) {
    __asm {
        pushad
        push 0
        push 6
        call CombatPrePathLog
        add  esp, 8
        popad
        cmp  dword ptr [edi + 0x3228], ebx ; re-emit 0x967046
        jmp  dword ptr [g_preRet6]
    }
}

extern "C" __declspec(naked) void CombatPrePathQ7Cave(void) {
    __asm {
        pushad
        push esi
        push 7
        call CombatPrePathLog
        add  esp, 8
        popad
        cmp  esi, 0x406849                 ; re-emit 0x967068 (6 bytes)
        jmp  dword ptr [g_preRet7]         ; flags survive, 0x96706E consumes them
    }
}

extern "C" __declspec(naked) void CombatPrePathQ8Cave(void) {
    __asm {
        pushad
        push 0
        push 8
        call CombatPrePathLog
        add  esp, 8
        popad
        push dword ptr [ebp - 0x14]        ; re-emit 0x9690AE
        mov  ecx, ebx
        jmp  dword ptr [g_preRet8]
    }
}

extern "C" __declspec(naked) void CombatPrePathQ9Cave(void) {
    __asm {
        pushad
        push 0
        push 9
        call CombatPrePathLog
        add  esp, 8
        popad
        mov  eax, dword ptr [esi + 0x570]  ; re-emit 0x969483
        jmp  dword ptr [g_preRet9]
    }
}

extern "C" __declspec(naked) void CombatPrePathQ10Cave(void) {
    __asm {
        pushad
        push 0
        push 10
        call CombatPrePathLog
        add  esp, 8
        popad
        mov  eax, 0x00ADE6E5               ; re-emit 0x950921
        jmp  dword ptr [g_preRetA]
    }
}

// ===========================================================================
// R64 Q11 - the first statement of the 4221001-only block at 0x790298.
//
// R64 telemetry: with A14 (Dark Sight gate) open, the first row reaches P2
// (0x79028F) but never P3 (0x790312). The `jne 0x790312` right after P2 was
// NOT taken, so execution entered the Assassinate-only block. The first row
// takes the `fldz` branch at 0x7902B1, which skips A7's 0x790306 entirely --
// which is exactly why turning A7 off changed nothing.
//
// So the fault is at the block's head:
//   0x790298  mov  eax,[ebp+0x10]      ; the CUser/player object
//   0x79029B  push [eax+0x200]         ; WZ node pair (+0x1F8 / +0x200)
//   0x7902A8  call 0x416563            ; WZ int decoder
//
// Q11 logs the raw pointer (q=11) and the +0x200 node (q=12), the latter only
// when the pointer looks like a real heap/static address. If [ebp+0x10] is 0
// or garbage in the bare (non-hidden) state, that is the whole story: A14
// opens the gate but the attack-build never initialised this object, so the
// WZ decode reads through a dangling pointer.
// ===========================================================================
extern "C" __declspec(naked) void CombatPrePathQ11Cave(void) {
    __asm {
        pushad
        push dword ptr [ebp + 0x10]        ; q=11: the object pointer itself
        push 11
        call CombatPrePathLog
        add  esp, 8
        mov  ecx, dword ptr [ebp + 0x10]   ; guard: only deref a plausible address
        xor  edx, edx
        cmp  ecx, 0x10000
        jb   q11_skip
        cmp  ecx, 0x7FFFFFF0
        ja   q11_skip
        mov  edx, dword ptr [ecx + 0x200]
    q11_skip:
        push edx                           ; q=12: the WZ node at +0x200
        push 12
        call CombatPrePathLog
        add  esp, 8
        popad
        mov  eax, dword ptr [ebp + 0x10]   ; re-emit 0x790298 (3B)
        push dword ptr [eax + 0x200]       ; re-emit 0x79029B (6B)
        jmp  dword ptr [g_preRetB]
    }
}

// ===========================================================================
// R65 Q13/Q14/Q16 - walk the rest of the 4221001-only block.
//
// R64 §7.6 (fifth round) proved the head is fine: q=11 = 0x00BF3D54 (a real
// heap object) and q=12 = 0 (its +0x200 key). 0x416563 turned out NOT to be a
// WZ decoder: it hashes [arg0] / [arg0+4] with the key at arg1 and compares
// the result to it, i.e. a hash-map lookup. A key of 0 can only make the
// lookup miss, which returns 0 and falls into `fldz` -> harmless. So the fault
// must be after the branch:
//
//   0x7902AD test eax,eax / pop ecx / pop ecx / jne 0x7902B7
//   0x7902B7 push [ebp+0x3c] / mov ecx,[ebp+0x38] / call 0x760f23
//   0x7902C2 push [eax+0xf0]      <-- faults if 0x760f23 returned nothing
//
// The first row DOES take the 0x7902B7 path (it produced real damage, which
// the fldz branch cannot), so 0x760f23's return value is the prime suspect.
// It is a SEH-wrapped object method (`mov eax,0xab4718; call 0xa60b98`) that
// early-outs to 0x7610B4 when [ecx+0x5c] is null.
//
// q=13 = 0x416563 return, q=14/q=15 = [ebp+0x38]/[ebp+0x3c],
// q=16 = 0x760f23 return, q=17 = that object's +0xf0.
// ===========================================================================
extern "C" __declspec(naked) void CombatPrePathQ13Cave(void) {
    __asm {
        pushad
        push eax                           ; q=13: 0x416563 return value
        push 13
        call CombatPrePathLog
        add  esp, 8
        popad
        add  esp, 8                        ; re-emit 0x7902AF/0x7902B0 (pop ecx x2)
        test eax, eax                      ; re-emit 0x7902AD
        je   q13_miss
        mov  eax, 0x007902B7               ; found -> 0x7902B7 (`jmp imm` is C2415)
        jmp  eax
    q13_miss:
        mov  eax, 0x007902B3               ; not found -> fldz at 0x7902B3
        jmp  eax
    }
}

extern "C" __declspec(naked) void CombatPrePathQ14Cave(void) {
    __asm {
        pushad
        push dword ptr [ebp + 0x3c]        ; q=14: second arg of 0x760f23
        push 14
        call CombatPrePathLog
        add  esp, 8
        push dword ptr [ebp + 0x38]        ; q=15: first arg (ecx)
        push 15
        call CombatPrePathLog
        add  esp, 8
        popad
        push dword ptr [ebp + 0x3c]        ; re-emit 0x7902B7 (3B)
        mov  ecx, dword ptr [ebp + 0x38]   ; re-emit 0x7902BA (3B)
        jmp  dword ptr [g_preRetD]
    }
}

extern "C" __declspec(naked) void CombatPrePathQ16Cave(void) {
    __asm {
        pushad
        push eax                           ; q=16: 0x760f23 return value
        push 16
        call CombatPrePathLog
        add  esp, 8
        mov  ecx, eax                      ; guard the deref for telemetry only
        xor  edx, edx
        cmp  ecx, 0x10000
        jb   q16_skip
        cmp  ecx, 0x7FFFFFF0
        ja   q16_skip
        mov  edx, dword ptr [ecx + 0xf0]
    q16_skip:
        push edx                           ; q=17: [ret+0xf0]
        push 17
        call CombatPrePathLog
        add  esp, 8
        popad
        push dword ptr [eax + 0xf0]        ; re-emit 0x7902C2 (6B), may still fault
        jmp  dword ptr [g_preRetE]
    }
}

// ===========================================================================
// R55 A10 - conditional bypass probe at 0x950C8C.
//
// 0x950C87 `cmp eax,0x406849` / 0x950C8C `je 0x950AE8` is the ONLY place in
// the whole exe that tests the Assassinate id and then jumps straight to the
// abort epilogue (0x950AE8: `or [ebp-4],-1; jmp 0x9513A5`). Because the compare
// immediately above already pinned eax to 0x406849, NOPing this one je is
// inherently skill-id-scoped: no other skill can reach it.
//
// It is a PROBE, not a conclusion: the branch may be "skip the special-action
// path" rather than "refuse to cast". Config-gated (default 0) so the same dll
// A/Bs both ways without a rebuild.
// ===========================================================================
int g_preBypass = 0;                // [optional] assassinPreBypass: 0 off, 1 A10, 2 A14
unsigned char g_preBypassOld[6] = {0};

// R63 A14 helper: flip a single conditional jump opcode (`jne` -> `jmp`) after
// verifying the original byte, so a mismatched client build can only ever
// produce "SKIPPED bytes-mismatch" instead of corrupting unrelated code.
static bool PatchFlipJcc(DWORD va, unsigned char from, unsigned char to, const char* tag) {
    unsigned char old = *reinterpret_cast<unsigned char*>(va);
    bool ok = false;
    if (old == from) {
        DWORD oldProtect = 0;
        if (VirtualProtect(reinterpret_cast<void*>(va), 1, PAGE_EXECUTE_READWRITE, &oldProtect)) {
            *reinterpret_cast<unsigned char*>(va) = to;
            VirtualProtect(reinterpret_cast<void*>(va), 1, oldProtect, &oldProtect);
            ok = true;
        }
    }
    char line[176];
    wsprintfA(line, "[combat] prepatch %s %s @%08X old=%02X want=%02X\r\n",
              tag,
              ok ? "armed" : (old == from ? "FAILED" : "SKIPPED bytes-mismatch"),
              va, old, from);
    OutputDebugStringA(line);
    return ok;
}

static bool PatchNop6(DWORD va, unsigned char* saved, const char* tag) {
    DWORD oldProtect = 0;
    bool ok = false;
    if (VirtualProtect(reinterpret_cast<void*>(va), 6, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        for (int i = 0; i < 6; ++i) {
            saved[i] = reinterpret_cast<unsigned char*>(va)[i];
            reinterpret_cast<unsigned char*>(va)[i] = 0x90;
        }
        VirtualProtect(reinterpret_cast<void*>(va), 6, oldProtect, &oldProtect);
        ok = true;
    }
    char line[176];
    wsprintfA(line, "[combat] prepatch %s %s @%08X old=%02X%02X%02X%02X%02X%02X\r\n",
              tag, ok ? "armed" : "FAILED", va,
              saved[0], saved[1], saved[2], saved[3], saved[4], saved[5]);
    OutputDebugStringA(line);
    return ok;
}

extern "C" void CombatApplyDamageModifiersS1(double* dmg, const void* frameEbp);
extern "C" void CombatApplyDamageModifiersS1(double* dmg, const void* frameEbp) {
    if (!IsDamageCopyRow(frameEbp)) {
        const int before = static_cast<int>(*dmg);
        CombatApplyDamageModifiersP2M(dmg);   // S1/PDamage: idef 2-b; shadow copy rows skip this entirely
        // R57 A12: the 14100005 passive has already landed by 0x790586, so this
        // is the first point where the finisher can be told apart from rows
        // 1..3. No-op for every other skill.
        CombatAssassinFinisherFix(dmg, frameEbp);
        LogCritFrame(frameEbp, before, static_cast<int>(*dmg));
        return;
    }
    // Leave the value untouched: it already carries finalPct and the native
    // crit result from its front-half source. Emit a dedicated line so the
    // fix is verifiable without a debugger.
    if (g_probeEnabled != 0) {
        const long n = InterlockedIncrement(&g_probePrinted);
        if (n <= g_probeBudget) {
            const char* f = static_cast<const char*>(frameEbp);
            char line[160];
            wsprintfA(line,
                      "[combat] SHADOWSKIP in=%d out=%d pct=%d j=%d n=%d shdw=%u\r\n",
                      static_cast<int>(*dmg), static_cast<int>(*dmg),
                      CombatHooks::g_combat[2], FrameInt(f, 0x24),
                      FrameInt(f, 0x20),
                      static_cast<unsigned>(CombatHooks::g_shadowActive));
            OutputDebugStringA(line);
        }
    }
}

// Cave body, written out once per site. NOT a macro on purpose: a macro uses
// backslash continuations, the preprocessor joins those into ONE line, and
// MSVC's inline assembler needs a newline between instructions. A joined line
// fails to assemble ("sub esp, 8 fstp qword...").
//
// Stack discipline: the staging slot is OUR OWN 8 bytes (never [ebp-0x20]),
// so no assumption about the game frame is made. pushad moves esp by 32, so
// the slot is at [esp+32] after it. Net FPU effect is neutral: fstp(-1) then
// fld(+1), and the displaced fcom neither pushes nor pops.
// R29: S1 additionally forwards the game's saved EBP. After pushad the 8
// saved dwords live at [esp+0..+28] and EBP is the one at [esp+8]. We push it
// as the 2nd cdecl argument, so the staging slot moves from [esp+32] to
// [esp+36] while computing the pointer, and the call needs add esp,8.
extern "C" __declspec(naked) void CombatDamageCaveSite1(void) {
    __asm {
        sub  esp, 8
        fstp qword ptr [esp]
        pushad
        push dword ptr [esp + 8]
        lea  eax, [esp + 36]
        push eax
        call CombatApplyDamageModifiersS1
        add  esp, 8
        popad
        fld  qword ptr [esp]
        add  esp, 8
        fcom qword ptr ds:[0x00AFE8A0]
        mov  eax, 0x0079058C
        jmp  eax
    }
}

extern "C" __declspec(naked) void CombatDamageCaveSite2(void) {
    __asm {
        sub  esp, 8
        fstp qword ptr [esp]
        pushad
        lea  eax, [esp + 32]
        push eax
        call CombatApplyDamageModifiersP2M   // S2/C1: idef 2-b for mage magic skills
        add  esp, 4
        popad
        fld  qword ptr [esp]
        add  esp, 8
        fcom qword ptr ds:[0x00AFE8A0]
        mov  eax, 0x00791F91
        jmp  eax
    }
}

extern "C" __declspec(naked) void CombatDamageCaveSite3(void) {
    __asm {
        sub  esp, 8
        fstp qword ptr [esp]
        pushad
        lea  eax, [esp + 32]
        push eax
        call CombatApplyDamageModifiers
        add  esp, 4
        popad
        fld  qword ptr [esp]
        add  esp, 8
        fcom qword ptr ds:[0x00AFE8A0]
        mov  eax, 0x00793445
        jmp  eax
    }
}

extern "C" __declspec(naked) void CombatDamageCaveSite4(void) {
    __asm {
        sub  esp, 8
        fstp qword ptr [esp]
        pushad
        lea  eax, [esp + 32]
        push eax
        call CombatApplyDamageModifiers
        add  esp, 4
        popad
        fld  qword ptr [esp]
        add  esp, 8
        fcom qword ptr ds:[0x00AFE8A0]
        mov  eax, 0x0079366E
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R23 / scheme B: NATIVE crit entry, PDamage 0x0078DF87 only.
//
// The client builds two TOTAL accumulators once per PDamage call:
//   [ebp-0x40] = total crit rate (percent)
//   [ebp-0x34] = total crit damage (percent, 200 means x2, 240 means x2.4)
// Sources (already additive, exactly what the owner described):
//   0x78E112 call 0x765095 -> passive skill 4100001 / 3000001 / weapon type
//            48, decodes +0xF4 (prop) and +0xD0 (damage)
//   0x78E18B / 0x78E1CA    -> buff slot A (sharp eyes x / y-100)
//   0x78E235 / 0x78E24F    -> buff slot B
//   0x78E333 / 0x78E364    -> buff slot C
// The per-line loop 0x78E3CF..0x790603 then rolls ONCE per line at 0x79018E:
//   roll  = (rand % 10000000) * 1.0000001e-5      (0x00AFE838, ~0..100)
//   crit  = roll < [ebp-0x40]                       (0x79018E jae -> skip)
//   extra = ([ebp-0x34] - 100) * 0.01 * baseDamage (0x790190..0x7901B5)
//   flag  = 1 in the per-line crit array            (0x7901A2)
//
// => Adding C2 critRate/critDmg to those two accumulators IS "one roll, both
// additive". No second roll, no expected-value term, no 4 damage tiers.
//
// Patch window 0x78E369: `cmp dword ptr [ebp-0x28], 0x3EE1B0` is exactly 7
// bytes (81 7D D8 B0 E1 3E 00), has no jump into the middle, and is reached
// once per call AFTER the last accumulator write (0x78E364) but BEFORE the
// per-line loop (0x78E3CF). Patching inside the loop would add the C2 values
// once per line and is wrong.
//
// 0x790125..0x79014C is a four-way gate: crit is skipped unless one of
// [ebp-0x80] / a decoded buff field / [ebp-0x44] / [ebp-0x6c] is nonzero.
// Classes with no native crit passive have all four zero, so mode 2 forces
// [ebp-0x80] > 0 to let the C2 crit actually reach the roll.
// ---------------------------------------------------------------------------
extern "C" void CombatNativeCritAdd(void* gameEbp);
extern "C" void CombatNativeCritAdd(void* gameEbp) {
    if (g_critMode != 2) {
        return;
    }
    char* f = static_cast<char*>(gameEbp);
    volatile int* rate = reinterpret_cast<volatile int*>(f - 0x40);
    volatile int* dmg = reinterpret_cast<volatile int*>(f - 0x34);
    volatile int* gate = reinterpret_cast<volatile int*>(f - 0x80);
    const int cr = CombatHooks::g_combat[0];
    const int cd = CombatHooks::g_combat[1];
    if (cr <= 0 && cd <= 0) {
        return;
    }

    const int rate0 = *rate;
    const int dmg0 = *dmg;
    if (cr > 0) {
        *rate += cr;
        if (*gate <= 0) {
            *gate = 1;
        }
    }
    if (cd > 0) {
        *dmg += cd;
    }

    // Dynamic confirmation without a debugger: shows the native accumulator
    // (e.g. 50/200) and the value after our addition (e.g. 65/240).
    if (g_probeEnabled != 0) {
        const long n = InterlockedIncrement(&g_nativeLogHits);
        if (n <= 20) {
            char line[192];
            wsprintfA(line,
                      "[combat] NATIVECRIT rate0=%d dmg0=%d rate=%d dmg=%d cr=%d cd=%d gate=%d\r\n",
                      rate0, dmg0, static_cast<int>(*rate), static_cast<int>(*dmg),
                      cr, cd, static_cast<int>(*gate));
            OutputDebugStringA(line);
        }
    }
}

extern "C" __declspec(naked) void CombatNativeCritCave(void) {
    __asm {
        pushad
        push ebp
        call CombatNativeCritAdd
        add  esp, 4
        popad
        cmp  dword ptr [ebp - 0x28], 0x003EE1B0
        mov  eax, 0x0078E370
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R31 / N2: C1 (0x791617) is a SEPARATE damage pipeline used by mage magic
// skills. damageCrit=2 only patched PDamage (N1), so the C2 crit values never
// reached C1 and mage magic skills could not crit at all (R30 2.1).
//
// C1 frame layout (dis86.py verified):
//   [ebp+0x0C]  total crit RATE  (0x7917A8/AD clamps to <=100, 0x791837 add)
//   [ebp-0x24]  total crit DMG   (final write 0x79184B)
//   NOTE: [ebp+0xC] is a reused PARAMETER slot, NOT PDamage's [ebp-0x40].
//
// Patch site 0x791859, 6 bytes:
//   8B 55 30   mov edx,[ebp+0x30]
//   8B 45 34   mov eax,[ebp+0x34]
//   resume 0x79185F (sub eax,edx)
// This sits AFTER the last accumulator write and BEFORE the per-row loop at
// 0x79186A (back-edge 0x791FAF -> 0x79186A), so it runs ONCE per C1 call.
//
// C1's gate is NOT PDamage's [ebp-0x80] flag. It is a DOUBLE test:
//   0x791D80 cmp [ebp+0xC],0  / jle skip
//   0x791D85 cmp [ebp-0x24],0 / jle skip
// Adding both C2 values makes both slots positive, so no gate forcing is
// needed (forcing would change native semantics). Scheme B stays strict:
// rate += cr, dmg += cd, then C1's own single roll at 0x791DB1 consumes it.
//
// C1 crit damage is NOT S1's "snapshot + (total-100)/100" formula. C1 uses
// 1 + (dmg - base)/100, base = 100 (dmg<=200) / 200 (else), at 0x791DC3..DFD.
// Do NOT predict C1 numbers with the S1 formula.
// ---------------------------------------------------------------------------
extern "C" void CombatNativeCritAddC1(void* gameEbp);
extern "C" void CombatNativeCritAddC1(void* gameEbp) {
    if (g_critMode != 2) {
        return;
    }
    const int cr = CombatHooks::g_combat[0];
    const int cd = CombatHooks::g_combat[1];
    if (cr <= 0 && cd <= 0) {
        return;
    }
    char* f = static_cast<char*>(gameEbp);
    volatile int* rate = reinterpret_cast<volatile int*>(f + 0x0C);
    volatile int* dmg  = reinterpret_cast<volatile int*>(f - 0x24);
    const int rate0 = *rate;
    const int dmg0  = *dmg;
    if (cr > 0) {
        *rate += cr;
    }
    if (cd > 0) {
        *dmg += cd;
    }
    if (g_probeEnabled != 0) {
        const long n = InterlockedIncrement(&g_c1LogHits);
        if (n <= 20) {
            char line[192];
            wsprintfA(line,
                      "[combat] NATIVECRITC1 rate0=%d dmg0=%d rate=%d dmg=%d cr=%d cd=%d\r\n",
                      rate0, dmg0, static_cast<int>(*rate), static_cast<int>(*dmg),
                      cr, cd);
            OutputDebugStringA(line);
        }
    }
}

extern "C" __declspec(naked) void CombatNativeCritC1Cave(void) {
    __asm {
        pushad
        push ebp
        call CombatNativeCritAddC1
        add  esp, 4
        popad
        mov  edx, dword ptr [ebp + 0x30]
        mov  eax, dword ptr [ebp + 0x34]
        push 0x0079185F
        ret
    }
}

// ---------------------------------------------------------------------------
// R33 A2: give 4221001 (Assassinate) rows that are NOT the 0x3C final blow the
// same WZ crit parameters the final blow already uses. PDamage decides at
// 0x78E0E6:  cmp [ebp+0x30],0x3C ; je 0x78E11F (WZ path)  else call 0x765095.
// We hook the `je` itself (6 bytes @ 0x78E0FF) and re-emit it after asking the
// helper. EFLAGS survive the helper call via pushfd/popfd, because the `je`
// consumes the ZF left by that cmp three instructions earlier (the x87 ops in
// between do not touch EFLAGS). x87 is empty at this point: fild @0x78E0E0 is
// balanced by fstp @0x78E0FC.
// ---------------------------------------------------------------------------
volatile long g_assassinLogHits = 0;
// The cave restores EAX with popad, so the helper's answer has to survive in
// memory instead of a register: 0 = leave the native ZF verdict alone,
// 1 = force the WZ branch (4221001 non-0x3C rows), 2 = force the NATIVE branch.
volatile int g_assassinWant = 0;

extern "C" int CombatAssassinWantWz(void* frame) {
    unsigned char* f = reinterpret_cast<unsigned char*>(frame);
    const int skill = *reinterpret_cast<int*>(f - 0x28);
    if (skill != 0x00406849) {
        g_assassinWant = 0;
        return 0;   // only 4221001
    }
    if (*reinterpret_cast<int*>(f + 0x30) == 0x3c) {
        g_assassinWant = 0;
        return 0;   // final blow already takes the WZ path natively
    }
    if (g_probeEnabled != 0) {
        const long n = InterlockedIncrement(&g_assassinLogHits);
        if (n <= 20) {
            OutputDebugStringA("[combat] ASSASSINWZ 4221001 row -> WZ crit params\r\n");
        }
    }
    g_assassinWant = 1;
    return 1;
}

extern "C" __declspec(naked) void CombatAssassinWzCave(void) {
    __asm {
        pushfd
        pushad
        push ebp
        call CombatAssassinWantWz
        add  esp, 4
        popad
        popfd
        // R37: the verdict is re-read from memory and the original `cmp
        // [ebp+0x30],0x3C` is re-evaluated here, so this path no longer
        // depends on the ZF that survived the helper call.
        mov  eax, g_assassinWant
        cmp  eax, 1
        je   force_wz
        cmp  eax, 2
        je   keep_weapon_path
        cmp  dword ptr [ebp + 0x30], 0x3c
        jne  keep_weapon_path
        mov  eax, 0x0078E11F
        jmp  eax
    keep_weapon_path:
        // 0x78E0FF..0x78E104 is what the 6-byte patch replaced: the `je`
        // itself PLUS `lea eax,[ebp-0x34]` and `push eax`. Those two have to
        // be re-emitted here; resuming at 0x78E101 would land inside our own
        // E9 rel32.
        lea  eax, [ebp - 0x34]
        push eax
        mov  eax, 0x0078E105
        jmp  eax
    force_wz:
        mov  eax, 0x0078E11F
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R38 AN1: give 4221001 the NATIVE crit base as well.
//
// A2 sends every Assassinate row down the WZ branch, and that branch OVERWRITES
// [ebp-0x40]/[ebp-0x34] with WZ prop/criticalDamage (lv30 = 90 / 250). Every
// other crit source sits AFTER the two branches merge, so a WZ-branch skill
// already eats all of them:
//   0x78E160 sharp-eyes stat block   (rate +15, dmg +140)
//   0x78E1CE stun mastery 5110000    (rate +prop, dmg +damage, only if stunned)
//   0x78E254 war-god 21110000        (rate +prop, dmg +damage)
//   0x78E369 N1's C2 add             (rate +cr, dmg +cd)
// The ONLY source it misses is the 0x765095 base, which is weapon typed:
//   45/46 bow/xbow -> 13000000, 47 claw -> 14100001, 48 knuckle -> 15110000,
//   anything else (dagger 30, sword 40 ...) -> both outputs stay 0.
// AN1 calls 0x765095 a second time into two temps and ADDs them, so Assassinate
// keeps its 90/250 AND eats every native source. For a dagger the call is a
// no-op (0/0), which is exactly why 420 needs 5110000 to have native crit at
// all -- the class itself has none.
// Patch window 0x78E160 = `push dword ptr [ebx+0x5e4]` (6 bytes), re-emitted
// here; resume 0x78E166. x87 is empty at 0x78E160 (0x78E0FC fstp), and
// 0x765095 is also called with an empty x87 stack by the game itself.
// ---------------------------------------------------------------------------
int g_assassinNative = 1;
volatile long g_assassinNativeHits = 0;

extern "C" void CombatAssassinAddNative(void* frame) {
    if (g_assassinNative == 0 || g_assassinOpen == 0) {
        return;
    }
    char* f = static_cast<char*>(frame);
    if (*reinterpret_cast<int*>(f - 0x28) != 0x00406849) {
        return;   // 4221001 only
    }
    typedef int (__cdecl *NativeCritFn)(void*, int, int, int*, int*);
    static NativeCritFn const nativeCrit = reinterpret_cast<NativeCritFn>(0x00765095);
    int rate = 0;
    int dmg = 0;
    nativeCrit(*reinterpret_cast<void**>(f + 0x08),
               *reinterpret_cast<int*>(f + 0x24),
               *reinterpret_cast<int*>(f + 0x2c),
               &rate, &dmg);
    if (rate > 0) {
        *reinterpret_cast<int*>(f - 0x40) += rate;
    }
    if (dmg > 0) {
        *reinterpret_cast<int*>(f - 0x34) += dmg;
    }
    // R40: log unconditionally. The old `rate > 0 || dmg > 0` guard meant a
    // short-sword (blade) user never saw a line at all, which read as "the
    // hook did not fire" -- 420's base really is 0/0 and that IS the answer.
    if (g_probeEnabled != 0) {
        const long n = InterlockedIncrement(&g_assassinNativeHits);
        if (n <= 24 || (n % 20) == 0) {
            char line[192];
            wsprintfA(line, "[combat] ASSASSINNATIVE add rate=%d dmg=%d tot=%d/%d j=%d n=%d\r\n",
                      rate, dmg,
                      *reinterpret_cast<int*>(f - 0x40),
                      *reinterpret_cast<int*>(f - 0x34),
                      *reinterpret_cast<int*>(f + 0x24),
                      static_cast<int>(n));
            OutputDebugStringA(line);
        }
    }
}

extern "C" __declspec(naked) void CombatAssassinNativeCave(void) {
    __asm {
        pushad
        push ebp
        call CombatAssassinAddNative
        add  esp, 4
        popad
        push dword ptr [ebx + 0x5e4]
        mov  eax, 0x0078E166
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R38 A4: 4111004 (money attack) has its OWN damage + crit branch inside
// PDamage and never reaches the shared accumulators.
//
// PDamage selects a per-skill damage branch at 0x78F860. 4111004 owns
// 0x78F897..0x78F9FA:
//   x    = decode(skill + 0xAC / +0xB4)                 ; WZ `x`, lv30 = 50
//   lo   = x * 0.5 (0xAF0D48), hi = x * 1.5 (0xAFE808)  ; u = rand in [lo,hi]
//   dmg  = ftol(x*u) * 10                               ; lea eax,[eax+eax*4];shl
//   roll = (rand % 1e7) * 1e-5                          ; 0xAFE838 -> 0..100
//   crit = decode(skill + 0xF4 / +0xFC) > roll          ; WZ `prop`, lv30 = 10
//   mult = (decode(skill + 0x13C / +0x144) + 100)*0.01  ; = 1.00 (node absent)
// It then jumps to 0x78FE9A, i.e. it never executes 0x7900EE. R37's A3 (imm32
// @0x7900FA plus A2's "force native") therefore could not have changed
// anything: 4111004 kept its fixed 10% roll and its x1.00 "crit" -- the WZ
// description's "+50%" only ever produced a yellow number.
// A4 hooks the branch itself:
//   4A @ 0x78F9BE (6B, `jbe 0x78FE9A`): with mesoAttack the verdict comes from
//      the shared accumulators -- [ebp-0x40] rate against the roll already in
//      [ebp-0x0C] -- instead of the skill's own prop.
//   4B @ 0x78F9D6 (6B, `add eax,0x64` + `mov [ebp-0x10],eax`): the multiplier
//      input becomes [ebp-0x34] (total crit damage, 240 with sharp eyes), so
//      the crit is a real x2.4 instead of x1.00.
// Both caves replay the original instructions when mesoAttack is 0.
// ---------------------------------------------------------------------------
volatile long g_mesoAtkLogHits = 0;
// Effective WZ-half multiplier for the current 4111004 row, computed by 4A and
// consumed by 4B (which runs a few instructions later for the very same row).
volatile int g_mesoAtkWzCd = 0;

typedef int (__cdecl *MesoDecodeFn)(void* buf, int len);

// The client keeps decrypted skill numbers as (buffer, length) pairs eight
// bytes apart: 0xAC/0xB4 = `x`, 0xF4/0xFC = `prop`, 0x13C/0x144 =
// `criticalDamage`. 0x416563 is the decoder used by the original code.
static int DecodeSkillInt(void* skill, int off) {
    char* s = static_cast<char*>(skill);
    return reinterpret_cast<MesoDecodeFn>(0x00416563)(
        s + off, *reinterpret_cast<int*>(s + off + 8));
}

extern "C" int CombatMesoAttackCrit(void* frame, void* skillPtr) {
    char* f = static_cast<char*>(frame);
    const int skill = *reinterpret_cast<int*>(f - 0x28);
    const double roll = *reinterpret_cast<double*>(f - 0x0c);
    const int prop = *reinterpret_cast<int*>(f - 0x10);
    if (g_mesoAttack != 0 && skill == 0x003EBA9C) {
        // R39: stack, do not replace. prop is the skill's own WZ rate (lv30 =
        // 10, i.e. the description's "10% chance"), [ebp-0x40] is the shared
        // total built at 0x78E0E6..0x78E369 (weapon-typed native base + sharp
        // eyes + stun mastery 5110000 + war god 21110000 + N1's C2 add).
        // Also resolve the WZ half of the multiplier here so 4B stays tiny and
        // the probe can report every input at once.
        int wzX = 0;
        int wzCd = 0;
        if (skillPtr != 0) {
            wzX = DecodeSkillInt(skillPtr, 0xAC);
            wzCd = DecodeSkillInt(skillPtr, 0x13C);
        }
        int eff = wzCd;
        if (eff <= 0) {
            eff = (g_mesoAtkCd < 0) ? wzX : g_mesoAtkCd;
        }
        g_mesoAtkWzCd = eff;
        const int shared = *reinterpret_cast<int*>(f - 0x40);
        const int rate = prop + (shared > 0 ? shared : 0);
        const int cd = *reinterpret_cast<int*>(f - 0x34);
        const int crit = (rate > 0 && roll < static_cast<double>(rate)) ? 1 : 0;
        if (g_probeEnabled != 0) {
            const long n = InterlockedIncrement(&g_mesoAtkLogHits);
            // R40: every crit row is printed (up to 40) so a red number can be
            // matched line by line; misses are sampled every 10th.
            if ((crit != 0 && n <= 40) || (n % 10) == 0) {
                char line[256];
                // x= is the WZ `x` (also the damage base), wzcd= is the decoded
                // `criticalDamage` (0 = node absent), eff= is what 4B will use.
                wsprintfA(line,
                          "[combat] MESOATK crit=%d prop=%d shared=%d rate=%d cd=%d x=%d wzcd=%d eff=%d roll=%d n=%d\r\n",
                          crit, prop, shared, rate, cd, wzX, wzCd, eff,
                          static_cast<int>(roll), static_cast<int>(n));
                OutputDebugStringA(line);
            }
        }
        return crit;
    }
    return (roll < static_cast<double>(prop)) ? 1 : 0;
}

extern "C" __declspec(naked) void CombatMesoAttackCritCave(void) {
    __asm {
        pushad
        push edi
        push ebp
        call CombatMesoAttackCrit
        add  esp, 8
        test eax, eax
        popad
        jnz  meso_crit
        mov  eax, 0x0078FE9A
        jmp  eax
    meso_crit:
        mov  eax, 0x0078F9C4
        jmp  eax
    }
}

extern "C" __declspec(naked) void CombatMesoAttackDmgCave(void) {
    __asm {
        cmp  dword ptr [g_mesoAttack], 0
        je   meso_legacy
        // R39: stack the two multipliers instead of swapping them.
        // eax = decode(skill + 0x13C) = WZ criticalDamage (0 when the node is
        // absent, which is the case for 4111004 today -> use the fallback).
        test eax, eax
        jg   meso_wz
        mov  eax, dword ptr [g_mesoAtkWzCd]
    meso_wz:
        // [ebp-0x34] is the shared total crit damage (100 = x1.0), already
        // containing sharp eyes / stun / war god / C2 / the weapon base.
        mov  ecx, [ebp - 0x34]
        test ecx, ecx
        jg   meso_sum
        mov  ecx, 100
    meso_sum:
        add  eax, ecx
        mov  [ebp - 0x10], eax
        mov  eax, 0x0078F9DC
        jmp  eax
    meso_legacy:
        add  eax, 0x64
        mov  [ebp - 0x10], eax
        mov  eax, 0x0078F9DC
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R33 S5: shadow-partner rows for non-ranged attacks. PDamage already owns the
// folding maths (0x7901DD): once [ebp+0x34] is set it rebuilds every row
// j >= n/2 from row j-n/2 at the shadow coefficient read out of WZ, and R29's S1
// cave keeps its hands off those rows (SHADOWSKIP). All that is missing for melee
// is that the caller never doubles n and never sets the flag, so this entry cave
// does exactly those two writes.
// The row buffer is the 15-int array at attack+0x18 (the crit-flag array sits at
// +0x3c = 60 bytes = 15 ints), so we refuse to grow past 15 rows.
// ---------------------------------------------------------------------------
volatile long g_shadowLogHits = 0;

extern "C" void CombatShadowExpand(void* frame) {
    if (g_shadowMelee == 0 || CombatHooks::g_shadowActive == 0) {
        return;
    }
    unsigned char* f = reinterpret_cast<unsigned char*>(frame);
    int* flag = reinterpret_cast<int*>(f + 0x34);
    int* rows = reinterpret_cast<int*>(f + 0x20);
    if (*flag != 0) {
        return;   // ranged path already folded its own rows
    }
    // R36 U1: when the caller is the melee pipeline A (0x950747) or B (0x953760)
    // its upper cave has already doubled the row count, so only the fold flag is
    // still missing. Doubling here as well would quadruple the rows.
    const unsigned int ret = reinterpret_cast<unsigned int*>(f)[1];
    if (g_shadowBcast != 0 && (ret == 0x00951E47u || ret == 0x00954CF5u)) {
        *flag = 1;
        return;
    }
    const int m = *rows;
    if (m < 1 || m > 7) {
        if (g_probeEnabled != 0) {
            const long n = InterlockedIncrement(&g_shadowLogHits);
            if (n <= 20) {
                char skip[128];
                wsprintfA(skip, "[combat] SHADOWEXP skip rows=%d (buffer=15)\r\n", m);
                OutputDebugStringA(skip);
            }
        }
        return;   // 2*m must stay inside the 15-int buffer
    }
    *rows = m * 2;
    *flag = 1;
    if (g_probeEnabled != 0) {
        const long n = InterlockedIncrement(&g_shadowLogHits);
        if (n <= 20) {
            char line[160];
            wsprintfA(line, "[combat] SHADOWEXP rows %d -> %d shdw=%d\r\n",
                      m, m * 2, static_cast<unsigned>(CombatHooks::g_shadowActive));
            OutputDebugStringA(line);
        }
    }
}

extern "C" __declspec(naked) void CombatShadowExpandCave(void) {
    __asm {
        pushad
        push ebp
        call CombatShadowExpand
        add  esp, 4
        popad
        sub  esp, 0x1a8
        mov  eax, 0x0078DF90
        jmp  eax
    }
}

// P1: PDamage mob-level cache. Hook 0x78DF90 (5B: 53 56 8B 75 08 =
// push ebx / push esi / mov esi,[ebp+8]), replay those three, return to
// 0x78DF95. S5 restores to 0x78DF90 so this cave runs on BOTH paths.
// EBP here is PDamage's own frame; [ebp+0x18]=mob, [mob+0]=level (CE 130/1).
// Empty casts leave the slot 0 so the P2M multiplier is a no-op.
extern "C" __declspec(naked) void CombatMobContextCavePDamage(void) {
    __asm {
        pushad
        mov  eax, [ebp+0x18]
        test eax, eax
        je   short mc_zero_p
        mov  edx, [eax]                    ; [mob+0] = level (A+0 = WZ level, R217 §2.1b)
        mov  dword ptr [g_curMobLevel], edx
        mov  dword ptr [g_mobCtxA], eax    ; R222 probe: raw A
        lea  edx, [eax-0x1a0]              ; R217 22:19: [ebp+0x18] = mob + 0x1A0
        mov  dword ptr [g_curMob], edx
        mov  dword ptr [g_curSkillId], 0   ; S1/PDamage is never a mist-bonus skill; clear C1 residue
        jmp  short mc_done_p
mc_zero_p:
        mov  dword ptr [g_curMobLevel], 0
        mov  dword ptr [g_mobCtxA], 0
        mov  dword ptr [g_curMob], 0
        mov  dword ptr [g_curSkillId], 0
mc_done_p:
        popad
        push ebx
        push esi
        mov  esi, [ebp+8]
        mov  eax, 0x0078DF95
        jmp  eax
    }
}

// P2: C1 mob-level cache. Hook 0x791620 (5B: 83 65 FC 00 53 =
// and [ebp-4],0 / push ebx), replay both, return to 0x791625.
// C1's OWN frame has [ebp+0x18]=mob (CE-confirmed); the skill id lives in
// the CALLER frame at 0x791617 and is deliberately NOT read here (mist path
// is not landed this batch). N2 cave at 0x791859 does not overlap.
extern "C" __declspec(naked) void CombatMobContextCaveC1(void) {
    __asm {
        pushad
        mov  eax, [ebp+0x18]
        test eax, eax
        je   short mc_zero_c
        mov  edx, [eax]                    ; [mob+0] = level (A+0 = WZ level, R217 §2.1b)
        mov  dword ptr [g_curMobLevel], edx
        mov  dword ptr [g_mobCtxA], eax    ; R222 probe: raw A
        lea  edx, [eax-0x1a0]              ; R217 22:19: [ebp+0x18] = mob + 0x1A0
        mov  dword ptr [g_curMob], edx
        jmp  short mc_done_c
mc_zero_c:
        mov  dword ptr [g_curMobLevel], 0
        mov  dword ptr [g_mobCtxA], 0
        mov  dword ptr [g_curMob], 0
mc_done_c:
        popad
        and  dword ptr [ebp-4], 0
        push ebx
        mov  eax, 0x00791625
        jmp  eax
    }
}

// P3: C1 skill-id cache. Hook 0x791617 (push ebp / mov ebp,esp / sub esp,0x94
// first bytes). At this entry the prologue has NOT run, so EBP is still the
// CALLER frame (0x9556ab). R228 12-11 CE proved [ebp+0x18]=0 (stale arg5) and
// the real skill id is the caller local [ebp-0x14]: 0x9568E1 reads it right
// after the call and compares against skill-id constants (0x2195ad etc).
// Old note "2121006 -> 0x205D2E @ [ebp+0x18]" was a DIFFERENT frame; void.
// Replay the full 7-byte prologue and jump to 0x791620 (P2 mob-level cave).
// NOTE: 0x791617 and 0x791620 hooks are 9 bytes apart and do not overlap.
extern "C" __declspec(naked) void CombatSkillIdCaveC1(void) {
    __asm {
        pushad
        mov  eax, [ebp-0x14]               ; caller 0x9556ab skillId local (R228)
        mov  dword ptr [g_curSkillId], eax
        popad
        push ebp                           ; replay 55
        mov  ebp, esp                      ; replay 8B EC
        sub  esp, 0x94                     ; replay 81 EC 94 00 00 00
        mov  eax, 0x00791620               ; hand off to P2 mob-level cave
        jmp  eax
    }
}

// MIST: mist-object cache. Hook 0x431B53 (5B: 8B 45 F0 39 58 =
// mov eax,[ebp-0x10] / cmp [eax+0x14],ebx first 2 bytes). Replay the full
// mov + cmp (5 bytes) and return to 0x431B59; the native jne/flags stay intact.
extern "C" __declspec(naked) void MistCacheCave(void) {
    __asm {
        pushad
        mov  eax, [ebp-0x10]               ; mist object
        push eax
        call MistCacheAdd
        add  esp, 4
        popad
        mov  eax, [ebp-0x10]               ; replay 8B 45 F0
        cmp  dword ptr [eax+0x14], ebx     ; replay 39 58 14
        mov  edx, 0x00431B59
        jmp  edx
    }
}

// ---------------------------------------------------------------------------
// R36 U1: melee shadow-partner BROADCAST (damage numbers) and apply.
// PDamage only fills the row array and returns (0x79060D `ret 0x50`); it never
// draws a number and never builds the attack packet. Both live one layer up and
// are driven by a single per-frame row count:
//   A 0x950747: count [ebp-0x58] -> PDamage arg7 0x951e27,
//               number loop 0x9527d4, apply 0x9527e7
//   B 0x953760: count [ebp-0x18] -> PDamage arg7 0x954cc8,
//               number loop 0x9550cf, apply 0x9550e6
// Doubling that one slot once per invocation makes compute, broadcast and apply
// agree. Both caves sit on the 6-byte `jle` that guards the target loop, so the
// doubling happens once per attack, not once per target.
// A always passes arg12 = 0 (esi is zeroed at 0x951cc0) so it needs no check;
// B passes its own flag from [ebp-0xd8] and must be skipped when already set.
// The packet then carries 2n rows, so the server side (ADH segment count and
// calcDmgMax) has to accept them -- see the joint plan doc.
// ---------------------------------------------------------------------------
volatile long g_shadowUpLogHits = 0;

static void ShadowExpandUpper(void* frame, int countOff, int flagOff, const char* tag) {
    if (g_shadowBcast == 0 || g_shadowMelee == 0 || CombatHooks::g_shadowActive == 0) {
        return;
    }
    unsigned char* f = reinterpret_cast<unsigned char*>(frame);
    if (flagOff != 0 && *reinterpret_cast<int*>(f + flagOff) != 0) {
        return;   // this path already folds its own rows
    }
    int* rows = reinterpret_cast<int*>(f + countOff);
    const int m = *rows;
    if (m < 1 || m > 7) {
        if (g_probeEnabled != 0) {
            const long n = InterlockedIncrement(&g_shadowUpLogHits);
            if (n <= 20) {
                char skip[128];
                wsprintfA(skip, "[combat] SHADOWUP %s skip rows=%d (buffer=15)\r\n", tag, m);
                OutputDebugStringA(skip);
            }
        }
        return;   // 2*m must stay inside the 15-int row buffer
    }
    *rows = m * 2;
    if (g_probeEnabled != 0) {
        const long n = InterlockedIncrement(&g_shadowUpLogHits);
        if (n <= 20) {
            char line[160];
            wsprintfA(line, "[combat] SHADOWUP %s rows %d -> %d shdw=%d\r\n",
                      tag, m, m * 2, static_cast<unsigned>(CombatHooks::g_shadowActive));
            OutputDebugStringA(line);
        }
    }
}

extern "C" void CombatShadowUpperA(void* frame) {
    ShadowExpandUpper(frame, -0x58, 0, "A");
}

extern "C" void CombatShadowUpperB(void* frame) {
    ShadowExpandUpper(frame, -0x18, -0xd8, "B");
}

extern "C" __declspec(naked) void CombatShadowUpperACave(void) {
    __asm {
        pushad
        push ebp
        call CombatShadowUpperA
        add  esp, 4
        popad
        cmp  dword ptr [ebp - 0x14], 0
        mov  eax, 0x00951CA2
        jle  upper_a_done
        mov  eax, 0x00951C12
    upper_a_done:
        jmp  eax
    }
}

extern "C" __declspec(naked) void CombatShadowUpperBCave(void) {
    __asm {
        pushad
        push ebp
        call CombatShadowUpperB
        add  esp, 4
        popad
        cmp  dword ptr [ebp + 0x1c], 0
        mov  eax, 0x00954D2E
        jle  upper_b_done
        mov  eax, 0x00954C69
    upper_b_done:
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R33 M1: Meso Explosion (4211006) runs on its own damage routine, not PDamage.
// 0x791FBC is that routine (single caller 0x96B97E). Its per-meso value is built
// at 0x79211D..0x792131 and converted with `call 0xa62018` (_ftol) at 0x792134;
// the native tail is `fstp st(0)` (0x792139) then `mov [esi],eax` (0x79213B).
// We hook the _ftol call (5 bytes) and scale ST0 by the C2 finalDamagePercent
// before the conversion. x87 bookkeeping is preserved exactly: _ftol pops the
// converted value, so the duplicate left by `fmul st(1)` is what the native
// `fstp st(0)` removes -- we resume at that fstp, not after it.
// ---------------------------------------------------------------------------
volatile long g_mesoLogHits = 0;
volatile long g_mesoCrits = 0;

// R33 M1c: Meso Explosion has no native crit roll at all (its routine never
// calls 0x765095 and its WZ node has no crit field), so the aggregated C2 crit
// has to be rolled here, once per meso, in native terms: total multiplier is
// critDmg/100 (critDmg is the total crit percent, see R32 4).
// R37: the cave also forwards the game frame, because the two numbers that
// explain every "damage swings wildly" report live there and nowhere else:
//   [ebp+0x18] = 50 * L (the per-meso base, L decoded from an obfuscated int)
//   [ebp+0x20] = pointer to this meso's value v
// The whole native formula (0x79211D..0x792131) is
//   dmg = 50*L * (0.5 + r/19999997.6) * f(v),  r in [0,10000000)
//   f(v) = (0.82v + 28) / 5300      for v <= 1000
//        = v / (v + 5250)           for v >  1000
// i.e. a flat 0.5..1.0 random times a meso-value curve that saturates at 1.0.
// Nothing here rolls a crit: 4211006 never calls 0x765095.
extern "C" void CombatMesoScale(double* value, const void* frame) {
    if (g_mesoFinal == 0) {
        return;
    }
    const int finalPct = CombatHooks::g_combat[2];
    const int critRate = CombatHooks::g_combat[0];
    const int critDmg = CombatHooks::g_combat[1];
    int crit = 0;
    if (critRate > 0 && critDmg > 100) {
        if (critRate >= 100 || static_cast<int>(NextRand() % 100u) < critRate) {
            crit = 1;
        }
    }
    if (finalPct > 0) {
        *value *= (1.0 + static_cast<double>(finalPct) / 100.0);
    }
    if (crit != 0) {
        *value *= (static_cast<double>(critDmg) / 100.0);
        InterlockedIncrement(&g_mesoCrits);
    }
    // R37: log even when nothing was applied. The old early return made an
    // unbuffed run print NOTHING, which reads exactly like "the hook is gone"
    // and hid the base/meso columns for the very test that needs them.
    if (g_probeEnabled != 0) {
        const long n = InterlockedIncrement(&g_mesoLogHits);
        // wsprintf has no float support: a %f specifier misaligns every later
        // argument, so the damage is printed as an int and never as a double.
        // R37: every 10th row (was 50) and the base/meso columns, so a gap in
        // the HIT sequence can no longer be mistaken for a lost hook.
        if (n <= 30 || (n % 10) == 0) {
            int base = -1;
            int meso = -1;
            const char* f = static_cast<const char*>(frame);
            if (f != 0) {
                __try {
                    base = FrameInt(f, 0x18);
                    const int* p = *reinterpret_cast<const int* const*>(f + 0x20);
                    if (p != 0) {
                        meso = *p;
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    base = -2;
                    meso = -2;
                }
            }
            char line[224];
            wsprintfA(line,
                      "[combat] MESOFINAL n=%d pct=%d crit=%d rate=%d cd=%d base=%d meso=%d dmg=%d crits=%d\r\n",
                      static_cast<int>(n), finalPct, crit, critRate, critDmg,
                      base, meso, static_cast<int>(*value),
                      static_cast<int>(g_mesoCrits));
            OutputDebugStringA(line);
        }
    }
}

extern "C" __declspec(naked) void CombatMesoFinalCave(void) {
    __asm {
        sub  esp, 8
        fstp qword ptr [esp]
        pushad
        push dword ptr [esp + 8]
        lea  eax, [esp + 36]
        push eax
        call CombatMesoScale
        add  esp, 8
        popad
        fld  qword ptr [esp]
        add  esp, 8
        mov  eax, 0x00A62018
        call eax
        push 0x00792139
        ret
    }
}

namespace CombatDamage {

// CPI 7B.3 / 7B.4 wiring. Called by dllmain right after the INI is read and
// before Install(), so no parameter had to be added to the long Install list.
void SetMistBoxCheck(int on) {
    g_mistBoxCheck = (on != 0) ? 1 : 0;
}

void SetBossLocalMode(int mode) {
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    g_bossLocalMode = mode;
}

void SetDebuffPctClient(int on) {
    g_debuffPctClient = (on != 0) ? 1 : 0;
}

static bool PatchSite(void* cave, DWORD va, const char* tag, int patchLen = 6) {
    Memory::CodeCave(cave, va, patchLen);
    // CodeCave swallows its own exceptions, so a failed VirtualProtect would
    // otherwise look like success. Read the first byte back: E9 means armed.
    const unsigned char first = *reinterpret_cast<const unsigned char*>(va);
    const bool ok = (first == 0xE9);
    char line[160];
    wsprintfA(line, "[combat] cave %s %s @%08X first=%02X probe=%d budget=%d all=%d mode=%d\r\n",
              tag, ok ? "armed" : "FAILED", va,
              static_cast<unsigned>(first), g_probeEnabled,
              static_cast<int>(g_probeBudget), g_probeAll, g_critMode);
    OutputDebugStringA(line);
    return ok;
}

// R33: rewrite one imm32 inside an existing instruction. Instruction length is
// unchanged, so no code cave is needed. The old value is verified first: if the
// base or the build differs we leave the byte alone and log FAILED.
static bool PatchImm32(DWORD va, unsigned int expect, unsigned int value, const char* tag) {
    DWORD oldProtect = 0;
    const unsigned int before = *reinterpret_cast<const unsigned int*>(va);
    bool ok = false;
    if (before == expect &&
        VirtualProtect(reinterpret_cast<void*>(va), sizeof(unsigned int), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        *reinterpret_cast<unsigned int*>(va) = value;
        VirtualProtect(reinterpret_cast<void*>(va), sizeof(unsigned int), oldProtect, &oldProtect);
        ok = (*reinterpret_cast<const unsigned int*>(va) == value);
    }
    char line[160];
    wsprintfA(line, "[combat] imm32 %s %s @%08X before=%08X after=%08X\r\n",
              tag, ok ? "armed" : "FAILED", va, before,
              static_cast<unsigned>(*reinterpret_cast<const unsigned int*>(va)));
    OutputDebugStringA(line);
    return ok;
}

bool Install(bool enableProbe, int probeBudget, int siteMask, int critMode, int shadowMelee,
             int mesoFinal, int shadowBcast, int mesoAttack, int assassinNative, int mesoAttackCd,
             int critFix, int assassinCharge, int assassinChargeProbe, int assassinPreProbe,
             int assassinPreBypass, int assassinBonus, int skillBufProbe,
             int assassinGuard) {
    g_probeEnabled = enableProbe ? 1 : 0;
    // Negative budget switches on "print every row" (raw damage distribution).
    g_probeAll = (probeBudget < 0) ? 1 : 0;
    g_probeBudget = (probeBudget < 0) ? -probeBudget : probeBudget;
    // R33: critMode 3 == mode 2 (native add) + Assassinate all-segment crit.
    g_assassinOpen = (critMode == 3) ? 1 : 0;
    g_shadowMelee = (shadowMelee == 1) ? 1 : 0;
    g_shadowBcast = (shadowBcast == 1) ? 1 : 0;
    g_mesoFinal = (mesoFinal == 1) ? 1 : 0;
    g_mesoAttack = (mesoAttack == 1) ? 1 : 0;
    // > 0 fixed, = 0 off, < 0 follow the skill's WZ `x` (R39).
    g_mesoAtkCd = mesoAttackCd;
    g_assassinNative = (assassinNative != 0) ? 1 : 0;
    g_critFix = (critFix != 0) ? 1 : 0;
    g_assassinCharge = assassinCharge;   // R51 A6: >0 = fixed [ebp-8] (e.g. 130 => x1.30); 0 = off
    g_assassinBonus = assassinBonus;     // R56 A11: >0 = fill the skipped 130% block (130 => x1.30)
    g_assassinGuard = assassinGuard;     // R65 A15: 1 = skip the charge block when [obj+0x200]==0
    g_skillBufProbe = (skillBufProbe == 1) ? 1 : 0;   // R58 A13: buff-query observer
    g_chargeProbe = (assassinChargeProbe == 1) ? 1 : 0;   // R55 A8 sampler
    g_preProbe = (assassinPreProbe == 1) ? 1 : 0;         // R55 A9 observer
    // 1 = R55 A10 (NOP 0x950C8C, dead branch); 2 = R63 A14 (0x96953E jne->jmp)
    g_preBypass = (assassinPreBypass >= 1 && assassinPreBypass <= 2) ? assassinPreBypass : 0;
    g_critMode = (critMode == 1) ? 1 : ((critMode == 2 || critMode == 3) ? 2 : 0);
    if (siteMask <= 0) {
        siteMask = 1;
    }
    // R34: print the effective switch set once, so a value like damageCrit=2
    // (which silently leaves A1/A2 unarmed) is visible in the very first frame
    // instead of being guessed from the missing armed lines.
    {
        char cfg[256];
        wsprintfA(cfg,
                  "[combat] config crit=%d(mode=%d assassin=%d asnNat=%d fix=%d charge=%d bonus=%d) sites=%d shadow=%d bcast=%d meso=%d mesoAtk=%d(cd=%d) probe=%d cp=%d pre=%d byp=%d\r\n",
                  critMode, g_critMode, g_assassinOpen, g_assassinNative, g_critFix,
                  g_assassinCharge, g_assassinBonus, siteMask,
                  g_shadowMelee, g_shadowBcast, g_mesoFinal, g_mesoAttack, g_mesoAtkCd,
                  g_probeEnabled, g_chargeProbe, g_preProbe, g_preBypass);
        OutputDebugStringA(cfg);
        char cpi[160];
        wsprintfA(cpi, "[combat] CPI mistBox=%d bossLocal=%d(bossIds=%d) mobCache=%s\r\n",
                  g_mistBoxCheck, g_bossLocalMode, kBossMobIdCount,
                  (g_mistBoxCheck || g_bossLocalMode > 0) ? "on" : "off");
        OutputDebugStringA(cpi);
        if (critMode == 2) {
            OutputDebugStringA("[combat] note: A1/A2 need damageCrit=3, mode 2 alone skips them\r\n");
        }
    }

    bool armed = false;
    __try {
        if (siteMask & 1) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatDamageCaveSite1), 0x00790586, "S1/PDamage") || armed;
        }
        if (siteMask & 2) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatDamageCaveSite2), 0x00791F8B, "S2/C1") || armed;
        }
        if (siteMask & 4) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatDamageCaveSite3), 0x0079343F, "S3/C3") || armed;
        }
        if (siteMask & 8) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatDamageCaveSite4), 0x00793668, "S4/C4") || armed;
        }
        // Mode 2 arms the native crit accumulator patch. This is independent
        // of the four output caves: mode 2 needs NO multiplier at the output,
        // only a changed native accumulator before PDamage's own roll.
        if (g_critMode == 2) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatNativeCritCave),
                              0x0078E369, "N1/native-crit", 7) || armed;
            // R31: mage magic skills travel through C1, not PDamage. N2 adds
            // the same C2 values to C1's own accumulators. Independent of
            // siteMask: this is an input-side patch, not an output cave.
            armed = PatchSite(reinterpret_cast<void*>(&CombatNativeCritC1Cave),
                              0x00791859, "N2/C1-native-crit", 6) || armed;
        }
        if (g_assassinOpen) {
            // 0x790100  81 7D D8 imm32  =>  cmp [ebp-0x28], 0x406849
            // imm32 sits at 0x790103, NOT 0x790106 (that is the `jne`).
            // Impossible id => every 4221001 row falls through to 0x790113.
            armed = PatchImm32(0x00790103, 0x00406849u, 0x7FFFFFFFu, "A1/assassinate-3hit") || armed;
            // A2 makes those rows take the WZ crit-param path, so the first
            // three segments get the same 90/250 the final blow uses.
            armed = PatchSite(reinterpret_cast<void*>(&CombatAssassinWzCave),
                              0x0078E0FF, "A2/assassinate-wz", 6) || armed;
            // R38 AN1: add the 0x765095 native base on top of the WZ 90/250.
            // For a dagger the base is 0, so 420 is unchanged; for a claw /
            // bow / knuckle build casting 4221001 the base is real.
            if (g_assassinNative) {
                armed = PatchSite(reinterpret_cast<void*>(&CombatAssassinNativeCave),
                                  0x0078E160, "AN1/assassin-native", 6) || armed;
            }
        }
#if FUSION_TIER >= 40
        if (g_critFix) {
            // R40 A5: 0x7901A9  DC 0D F0 14 AF 00  =>  fmul [0xaf14f0]
            // Replaces the snapshot-based add with `dmg *= cd/100` on the live
            // total. Also the CRITHIT probe: every successful crit passes here.
            armed = PatchSite(reinterpret_cast<void*>(&CombatCritScaleCave),
                              0x007901A9, "A5/crit-scale", 6) || armed;
        }
#endif
#if FUSION_CHARGE
        // R52 A7: A6 at 0x7901C1 was DISPROVED by owner telemetry (charge
        // 130/200 both => finisher base8=1). The real final writer for the
        // 4221001 finisher is 0x790306 (12B mov/fild/fmul/fstp block). Replace
        // it with a direct double multiply (g_assassinCharge/100). Only the
        // finisher reaches 0x790306; the first three rows take fldz at 0x7902B1.
        // Installed only when `assassinCharge` > 0; default 0 = untouched.
        if (g_assassinOpen && g_assassinCharge != 0) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatAssassinChargeFinalCave),
                              0x00790306, "A7/assassin-charge-final", 12) || armed;
        }
        // R65 A15: the block head throws when [obj+0x200] (the integrity check
        // value 0x416563 compares against) is 0. Skip the whole charge block in
        // that case instead of letting 0xA60BB7 throw. Independent of A7: when
        // the value IS present the native path runs exactly as before.
        if (g_assassinGuard != 0) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatAssassinGuardCave),
                              0x00790298, "A15/assassin-block-guard", 15) || armed;
        }
        // R56 A11: observe the WZ 130% block, optionally fill it for the
        // finisher row that skips it. Pure observer when assassinBonus == 0.
        if (g_assassinBonus != 0 || g_chargeProbe) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatBonusFillCave),
                              0x00790376, "A11/bonus-block", 6) || armed;
        }
#endif
        // R58 A13: buff-query observer for the Dark Sight admission question.
        // Verifies the 8 original bytes first -- a different BeiDou.exe build
        // makes 0x960086 meaningless, and an 8-byte blind overwrite would
        // corrupt whatever is there instead.
        if (g_skillBufProbe) {
            static const unsigned char kSkillBufExpect[8] = {
                0x83, 0x4D, 0xFC, 0xFF, 0x83, 0x7D, 0xEC, 0x00
            };
            const unsigned char* p = reinterpret_cast<const unsigned char*>(0x00960086);
            bool same = true;
            for (int i = 0; i < 8; ++i) {
                if (p[i] != kSkillBufExpect[i]) {
                    same = false;
                    break;
                }
            }
            if (same) {
                armed = PatchSite(reinterpret_cast<void*>(&CombatSkillBuffProbeCave),
                                  0x00960086, "A13/skill-buff-probe", 8) || armed;
            } else {
                OutputDebugStringA("[combat] cave A13/skill-buff-probe SKIPPED bytes-mismatch\r\n");
            }
        }
        // R55 A8: pure observers, no writes. Only armed when explicitly asked.
        if (g_chargeProbe) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatChargeProbeP1Cave),
                              0x007901DD, "A8/P1-after-crit", 10) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatChargeProbeP2Cave),
                              0x0079028F, "A8/P2-assassin-entry", 7) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatChargeProbeP3Cave),
                              0x00790312, "A8/P3-assassin-exit", 9) || armed;
        }
        // R55 A9: pre-requisite observers for "Assassinate needs Dark Sight".
        if (g_preProbe) {
            armed = PatchSite(reinterpret_cast<void*>(&CombatPreProbeQ1Cave),
                              0x00950747, "A9/Q1-action-dispatch", 6) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPreProbeQ2Cave),
                              0x0097DD39, "A9/Q2-skill-send", 6) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPreProbeQ3Cave),
                              0x00953760, "A9/Q3-pdamage-caller-b", 5) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPreProbeQ4Cave),
                              0x0095F065, "A9/Q4-pdamage-caller-c", 6) || armed;
            // R63 A9e: the skill-use request ladder (see the block comment).
            armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ5Cave),
                              0x00966F7A, "A9e/Q5-skill-request", 5) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ6Cave),
                              0x00967046, "A9e/Q6-skill-enabled", 6) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ7Cave),
                              0x00967068, "A9e/Q7-state-predicate", 6) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ8Cave),
                              0x009690AE, "A9e/Q8-case-body", 5) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ9Cave),
                              0x00969483, "A9e/Q9-cast-entered", 6) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ10Cave),
                              0x00950921, "A9e/Q10-attack-build", 5) || armed;
            // A15 owns 0x790298 when armed (15B window), so Q11 cannot share it.
            if (g_assassinGuard == 0) {
                armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ11Cave),
                                  0x00790298, "A9e/Q11-assassin-block-head", 9) || armed;
            }
            armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ13Cave),
                              0x007902AD, "A9e/Q13-hash-lookup-ret", 6) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ14Cave),
                              0x007902B7, "A9e/Q14-time-args", 6) || armed;
            armed = PatchSite(reinterpret_cast<void*>(&CombatPrePathQ16Cave),
                              0x007902C2, "A9e/Q16-time-obj-ret", 6) || armed;
        }
        // R55 A10: NOP the single skill-id-scoped `je 0x950AE8` for 4221001.
        if (g_preBypass == 1) {
            PatchNop6(0x00950C8C, g_preBypassOld, "A10/assassin-gate");
        }
        // R63 A14: the real Dark Sight gate for 4221001.
        //   0x969535  mov ecx,esi ; call 0x4F0D45 ; test eax,eax
        //   0x96953E  jne 0x96950C      <- in the hidden state: build the attack
        //   0x969540  jmp 0x96961C      <- not hidden: `xor eax,eax` => refuse
        // Flipping 0x75 to 0xEB makes the "hidden" path unconditional. The
        // branch is reachable only when [skillEntry] == 0x406849, so nothing
        // else in the client can be affected.
        if (g_preBypass >= 2) {
            PatchFlipJcc(0x0096953E, 0x75, 0xEB, "A14/assassin-darksight-jne");
        }
        // idef/mist context: cache [mob+0] at the two post-prologue entry
        // points. No config key: the P2M multiply is gated on idef>0 && lv>0,
        // so idef=0 (no C2 packet) is a strict byte-for-byte no-op.
        // Order matters: S5 restores to 0x78DF90 == P1's hook address; both
        // caves are installed so the shadow-melee path also caches the level.
        armed = PatchSite(reinterpret_cast<void*>(&CombatMobContextCavePDamage),
                          0x0078DF90, "P1/mob-level-PDamage", 5) || armed;
        armed = PatchSite(reinterpret_cast<void*>(&CombatMobContextCaveC1),
                          0x00791620, "P2/mob-level-C1", 5) || armed;
        // P3: C1 skill id (caller frame at 0x791617). Installed AFTER P2 so the
        // cave's replay lands on P2's already-patched detour at 0x791620.
        armed = PatchSite(reinterpret_cast<void*>(&CombatSkillIdCaveC1),
                          0x00791617, "P3/skill-id-C1", 5) || armed;
        // MIST: cache own poison-mist objects at the SPAWN_MIST fill tail.
        armed = PatchSite(reinterpret_cast<void*>(&MistCacheCave),
                          0x00431B53, "MIST/cache", 5) || armed;
        if (g_shadowMelee) {
            // S5 sits on PDamage's `sub esp,0x1a8` prologue and re-executes it.
            armed = PatchSite(reinterpret_cast<void*>(&CombatShadowExpandCave),
                              0x0078DF8A, "S5/shadow-melee", 6) || armed;
            if (g_shadowBcast) {
                // R36 U1: raise the upper-layer row count once per attack so the
                // damage-number loop and the apply/packet call follow the extra
                // rows. Both sites are the 6-byte `jle` guarding the target loop.
                armed = PatchSite(reinterpret_cast<void*>(&CombatShadowUpperACave),
                                  0x00951C0C, "U1/shadow-bcast-A", 6) || armed;
                armed = PatchSite(reinterpret_cast<void*>(&CombatShadowUpperBCave),
                                  0x00954C63, "U1/shadow-bcast-B", 6) || armed;
            }
        }
        if (g_mesoFinal) {
            // M1 = the `call _ftol` inside the Meso Explosion routine (5 bytes).
            armed = PatchSite(reinterpret_cast<void*>(&CombatMesoFinalCave),
                              0x00792134, "M1/meso-final", 5) || armed;
        }
        if (g_mesoAttack) {
            // R38 A4: hook 4111004's own branch, not the shared gate. R37's A3
            // (imm32 @0x7900FA + A2 "force native") was a dead end: the branch
            // at 0x78F897 computes its own damage and crit, then jumps to
            // 0x78FE9A without ever reaching 0x7900EE. The imm32 is therefore
            // NOT patched any more (keeping it would leave a latent
            // double-crit if a future build routes the skill through the
            // shared gate).
            // 4A: 0x78F9BE  0F 86 D6 04 00 00  =>  jbe 0x78FE9A
            armed = PatchSite(reinterpret_cast<void*>(&CombatMesoAttackCritCave),
                              0x0078F9BE, "A4/meso-attack-crit", 6) || armed;
            // 4B: 0x78F9D6  83 C0 64 89 45 F0  =>  add eax,0x64 / mov [ebp-0x10],eax
            armed = PatchSite(reinterpret_cast<void*>(&CombatMesoAttackDmgCave),
                              0x0078F9D6, "A4/meso-attack-mult", 6) || armed;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return armed;
}

} // namespace CombatDamage
