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

// ---------------------------------------------------------------------------
// R243 D-line: controlled BOSS action intent.
//
// Native controlled branch (0x668458) already computes an action code
// (rand % [template+0x220] + 6 at 0x6684A3..0x6684B0) and stores it as a
// fused triple via 0x4165B1 into CMob+0x3C0/+0x3C4 (checksum in +0x3C8,
// see 0x6684BD). It then throws the decision away by pushing a hardcoded -1
// at 0x6685A8 before calling the MOVE_LIFE builder 0x66B6FC. That is why the
// server sees raw=-1/12 for every controlled BOSS (R242). r243a read +0x3C8
// directly and got the checksum, not the value -> r243b decodes the triple.
//
// We replace exactly nine bytes at 0x6685A8 (6A FF / 8B CB / E8 4B310000)
// with a jump to the cave below. The cave keeps the eight original `push edi`
// arguments on the stack, substitutes the native decision only when the mob
// is a known BOSS and is still controlled (+0x528 != 0), and otherwise pushes
// -1 exactly as before. +0x528 is NEVER written; no soft-stun path is touched.
// ---------------------------------------------------------------------------
static int g_bossAttackIntentEnabled = 0;
// R243e diag: 0 = do not call 0x668AAD for BOSS hits whose triple is invalid
// (isolates the random-generator call from the crash); 1 = old r243d fallback.
static int g_bossAttackIntentGenFallback = 0;
static int g_bossAttackIntentDiag = 1;
// R243e diag: 1 = arm the 0x6EC9CE COutPacket ctor tap (r243d behaviour). Off by
// default; the r243d run crashed before any [BC-CTOR] line was printed.
static int g_bossAttackIntentBcTap = 0;
// R251 (D2): replay the native attack pickers (0x66E7AF then 0x66A517 type=3)
// inside the controlled hook at 0x6685A8. Only active when the master switch
// (bossAttackIntentUnderControl) is on; default 0 keeps r243g behaviour.
static int g_bossAttackIntentNativePick = 0;
// R252 experiment: non-zero = bypass the picker chain and emit this raw
// (client raw space, 12..29) when the pickers fail and no activity is in
// flight. 0 = off (default, keeps r243h behaviour). Only active when
// bossAttackIntentNativePick is also 1 (shares its 600 ms rate gate).
static int g_bossAttackIntentForceRaw = 0;
// R254 (12-20): +0x528 (+0x538) is a per-mob async resource handle created in
// 0xA587DE, NOT a "controlled" flag: 12-20 runs were controlled by the server
// (STUN/FREEZE + TEMP-D-CTRL active) yet +0x528==0 && +0x538==0, which is the
// other arm of 0x668397 that still lands on 0x6685A8, so Decide's st==0 early
// return and OnControlledTick's st!=0 gate both skipped the whole D path.
// 1 = let Decide/OnControlledTick run even when +0x528==0 (still restricted to
// IsBossMobId templates). Default 0 keeps r243j behaviour byte-for-byte.
static int g_bossAttackIntentAllowNoState = 0;
// R263 probe: when 1 (together with NativePick=1), the controlled hook tries
// all four 0x66A517 target modes (3 native first, then 2/1/0) before falling
// back, logs each ok/raw/a1/a2 plus the shared gate inputs, and feeds the
// first successful result into 0x66B6FC in the native 0x667BE5 shape.
// Default 0 keeps the r251/r252 behaviour byte-for-byte.
static int g_bossAttackIntentProbeModes = 0;
// R266 probe: temporarily zero CMob+0x234 (the single shared picker gate that
// r265a proved is 1 for the entire controlled window) while calling the native
// pickers, then restore the saved value immediately afterwards. Config-gated,
// default 0 = byte-for-byte r265a behaviour.
static int g_bossAttackIntentGate234 = 0;
// R271: calm pacing (picker 1400->2200 ms, busy-reset 450->1200 ms) and
// rejection of native picker hits whose arg3 is uninitialised stack garbage
// (negative / >0xFFFF) that plays an attack animation with no damage/effect.
static int g_bossAttackIntentCalm = 0;
static int g_bossAttackIntentRejectBadArg3 = 0;
// R273: unified 5s cadence across ALL attack/skill outputs (raw 12..29),
// tracked per mob so attack->skill no longer stacks at ~1.2s.
static int g_bossAttackIntentUnifiedCd = 0;
static unsigned int g_bossUnifiedLastMob = 0;
static unsigned int g_bossUnifiedLastTick = 0;
static int g_bossUnifiedCdSkip = 0;
// R293: unified-CD gate at the 0x66B6FC builder entry so raw 12..29 coming from
// the native 0x667B61 AI path (raw=13 every ~1s, bypassing Decide) also obeys
// the 5s cadence. Decide sets the allow pair right when it updates the last
// tick so its own emission passes through.
static unsigned int g_r293AllowMob = 0;
static unsigned int g_r293AllowTick = 0;
static int g_r293AllowRaw = -1;
static unsigned long g_r293LogTick = 0;
// R296: BOSS native/self-issued raw 12..29 requests (every-frame 0x667B61 AI
// retries, raw=14) are rewritten to 6 (wander/move value) unless they were
// just emitted by the unified-CD Decide path. In 0x66B6FC the raw 6..8 branch
// skips the +0x3C0 override write, the 0x664990 SetAnim and the 0x66D9C0
// attack/effect handler, so no attack animation / empty skill fx is replayed
// while the server-side 5s cadence is still driven by Decide. Unlike r293a's
// -1, 6 is a valid action value so the native state machine keeps running.
static int g_bossNativeAtkGate = 0;
static unsigned long g_r296LogTick = 0;
static unsigned int g_bossGate234Saved = 0;
static DWORD g_bossGate234Mob = 0;
static int g_bossGate234Cleared = 0;
// R267: extend the temporary +0x234 clear across the whole 0x66B6FC call
// (0x66D9C0 damage path runs inside it, after the picker-only restore).
static unsigned int g_bossCave234Saved = 0;
static DWORD g_bossCave234Mob = 0;
static int g_bossCave234Cleared = 0;
// R285: same idea for +0x240 (the FREEZE status counter). r284a log showed
// FREEZE sets [mob+0x240]=1 and keeps it: 66E7AF (skill pick), 66A517 (attack
// pick) and 66D9C0 (damage gate inside 66B6FC) all refuse while it is nonzero,
// so the frozen BOSS never picks or damages again. Clear it only around the
// picker calls and the 0x66B6FC call, then restore. Config-gated, default 0.
static int g_bossAttackIntentGate240 = 0;
static unsigned int g_bossGate240Saved = 0;
static DWORD g_bossGate240Mob = 0;
static int g_bossGate240Cleared = 0;
static unsigned int g_bossCave240Saved = 0;
static DWORD g_bossCave240Mob = 0;
static int g_bossCave240Cleared = 0;
static unsigned long g_bossGate240ClearCount = 0;
// R300: MobAttackIntentCave runs for EVERY mob that reaches 0x6685A8, so its
// arg overwrite and temporary +0x234/+0x240 clears must be BOSS-only.
static int g_bossCaveIsBoss = 0;
static int g_bossProbeWinMode = -1;
// R264 probe: throttled state dump (s130/a144/f250/...) + once-per-mob
// template attack-table dump so we can see what happens while stunned.
static unsigned long g_bossStateLogTick = 0;
static unsigned long g_bossProbeLogTick = 0;
static unsigned long g_bossStateLogMob = 0;
static unsigned int g_bossTblDumpMob = 0;
// Outputs of the native picker replay -> 0x66B6FC args 2..4 written into the
// eight zero slots the original caller already pushed at 0x6685A0..0x6685A7.
static int g_bossPickArg2 = 0;   // raw transform bit0 + 0x66D9C0 arg2
static int g_bossPickArg3 = 0;   // short written next to raw in the 0xBC packet
static int g_bossPickArg4 = 0;   // 1 = same call shape as the native 0x667BE5 site
static unsigned long g_bossPickLastTick = 0;
static unsigned long g_bossPickLastMob = 0;
// R253: busy-lock release. 0x66B6FC writes the emitted raw into the +0x3C0
// activity triple and the controlled branch skips 0x6685A8 while it decodes
// above -1, so a forced shot has to be released back to idle (-1).
static unsigned long g_bossForceArmedTick = 0;
static unsigned long g_bossForceArmedMob = 0;
static int g_bossLastOut = -1;
static unsigned long g_bossBusyResets = 0;
static unsigned long g_bossAttackIntentHits = 0;
// R281: foreign busy lock release. FREEZE (2201004) leaves the fused +0x3C0
// action triple stuck above -1 (native move 6..8 or the freeze hold), and
// OnControlledTick only resets the triple after OUR emit (g_bossForceArmedTick),
// so a frozen BOSS never reaches the pick branch again. After this many ms of
// the same decoded value on the same mob, write idle (-1) with the client's
// own writer 0x4165B1 and fall through to the normal pick/rate chain.
static int g_bossActionUnstickMs = 0;
static DWORD g_bossStuckMob = 0;
static int g_bossStuckDec = -2;
static unsigned long g_bossStuckSince = 0;
static unsigned long g_bossUnstickCount = 0;

// R243b (r243a runtime result): the planner pick is NOT the raw dword at
// +0x3C8. 0x6684B6 calls the fused-triple writer 0x4165B1(value, &mob[0x3C0])
// which stores (src, raw) at +0x3C0/+0x3C4 and returns the checksum that the
// caller stores at +0x3C8. Reading +0x3C8 directly gives garbage (r243a log:
// act=-709679745). The reader 0x416563 verifies the checksum and fail-fasts on
// mismatch, so decode the same formula inline and never call it.
static int DecodeFusedTriple(const unsigned char* p, unsigned int key) {
    const unsigned int src = *reinterpret_cast<const unsigned int*>(p);
    const unsigned int raw = *reinterpret_cast<const unsigned int*>(p + 4);
    const unsigned int x = src ^ 0xBAADF00Du;
    if ((((x >> 5) | (x << 27)) + raw) != key) return -1;
    return static_cast<int>(((raw << 5) | (raw >> 27)) ^ src);
}

// Decode a template id from an arbitrary CMobTemplate pointer (same triple as
// MobTemplateId above). r243a got id=0 because it only read CMob+0x188; the
// client itself prefers CMob+0x18C when CMob+0x2A4 != 0 (see 0x668481, 0x66B73C).
static unsigned int DecodeTplIdPtr(unsigned int tpl) {
    if (!tpl) return 0;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(tpl);
    const unsigned int src = *reinterpret_cast<const unsigned int*>(p + MOB_TPL_ID);
    const unsigned int raw = *reinterpret_cast<const unsigned int*>(p + MOB_TPL_ID + 4);
    const unsigned int chk = *reinterpret_cast<const unsigned int*>(p + MOB_TPL_ID + 8);
    const unsigned int x = src ^ 0xBAADF00Du;
    if ((((x >> 5) | (x << 27)) + raw) != chk) return 0;
    return ((raw << 5) | (raw >> 27)) ^ src;
}

// R286: diagnostic-only guarded read so a bogus template/slot pointer never
// aborts Decide (returns marker 0xDEAD0000 instead of throwing).
static unsigned int SafeReadU32(unsigned int addr) {
    __try {
        if (addr < 0x10000u || addr >= 0xFFE00000u) return 0xDEAD0000u;
        return *reinterpret_cast<const unsigned int*>(addr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0xDEAD0000u;
    }
}

static int DecideBossAttackIntentRaw(DWORD mob) {
    g_bossPickArg2 = 0;
    g_bossPickArg3 = 0;
    g_bossPickArg4 = 0;
    g_bossProbeWinMode = -1;
    if (!g_bossAttackIntentEnabled || !mob) return -1;
    unsigned int st = 0, tplA = 0, tplB = 0, idA = 0, idB = 0, id = 0;
    int dec = -1, gen = -1, out = -1;
    int ok1 = 0, r1 = -1, a1 = 0, b1 = 0;
    int ok2 = 0, r2 = -1, a2 = 0, b2 = 0;
    int busy = 0, rate = 0, didClear234 = 0;
    g_bossLastOut = -1;
    // R251 diagnostics: read-only snapshots that decide why 0x66E7AF / 0x66A517
    // may refuse a controlled mob (flags +0x2A4/25C/234/240/2B0/38C/334/524/144).
    unsigned int f2a4 = 0, f25c = 0, f234 = 0, f240 = 0, f2b0 = 0, f38c = 0;
    unsigned int f144 = 0, f148 = 0, f334 = 0, f524 = 0, f118 = 0, f110 = 0;
    unsigned int f450 = 0, f454 = 0, f458 = 0, t220 = 0, t218 = 0, f4a4 = 0;
    unsigned int f174 = 0, f18c = 0, f538 = 0;
    int s130 = -1;
    const unsigned long now = static_cast<unsigned long>(GetTickCount());
    __try {
        st = *reinterpret_cast<const unsigned int*>(mob + 0x528);
        // R254: st (+0x528) is not the control flag; with AllowNoState=0 keep
        // the r243j behaviour, with 1 keep going for BOSS templates only.
        if (st == 0 && !g_bossAttackIntentAllowNoState) return -1;
        dec = DecodeFusedTriple(reinterpret_cast<const unsigned char*>(mob + 0x3C0),
                                *reinterpret_cast<const unsigned int*>(mob + 0x3C8));
        tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        idA = DecodeTplIdPtr(tplA);
        idB = DecodeTplIdPtr(tplB);
        id = IsBossMobId(idA) ? idA : (IsBossMobId(idB) ? idB : 0u);
        f2a4 = *reinterpret_cast<const unsigned int*>(mob + 0x2A4);
        f25c = *reinterpret_cast<const unsigned int*>(mob + 0x25C);
        f234 = *reinterpret_cast<const unsigned int*>(mob + 0x234);
        f240 = *reinterpret_cast<const unsigned int*>(mob + 0x240);
        f2b0 = *reinterpret_cast<const unsigned int*>(mob + 0x2B0);
        f38c = *reinterpret_cast<const unsigned int*>(mob + 0x38C);
        f144 = *reinterpret_cast<const unsigned int*>(mob + 0x144);
        f148 = *reinterpret_cast<const unsigned int*>(mob + 0x148);
        f334 = *reinterpret_cast<const unsigned int*>(mob + 0x334);
        f524 = *reinterpret_cast<const unsigned int*>(mob + 0x524);
        f118 = *reinterpret_cast<const unsigned int*>(mob + 0x118);
        if (f118 != 0u) f110 = *reinterpret_cast<const unsigned int*>(f118 - 0xC + 0x110);
        f450 = *reinterpret_cast<const unsigned int*>(mob + 0x450);
        f454 = *reinterpret_cast<const unsigned int*>(mob + 0x454);
        f458 = *reinterpret_cast<const unsigned int*>(mob + 0x458);
        f4a4 = *reinterpret_cast<const unsigned int*>(mob + 0x4A4);
        f174 = *reinterpret_cast<const unsigned int*>(mob + 0x174);
        f18c = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        f538 = *reinterpret_cast<const unsigned int*>(mob + 0x538);
        s130 = DecodeFusedTriple(reinterpret_cast<const unsigned char*>(mob + 0x130),
                                 *reinterpret_cast<const unsigned int*>(mob + 0x138));
        if (tplA != 0u) {
            t220 = *reinterpret_cast<const unsigned int*>(tplA + 0x220);
            t218 = *reinterpret_cast<const unsigned int*>(tplA + 0x218);
        }
        if (id != 0u) {
            if (g_bossAttackIntentNativePick) {
                // R251: only synthesize when no activity is currently running
                // (+0x3C0 decodes to -1) and at most once per 600 ms per mob.
                // 0x66B6FC itself writes our raw into +0x3C0, so the state
                // machine's own "busy" marker paces repeated attacks.
                // R281: release a foreign busy lock (FREEZE pin / native move)
                // for BOSS after bossActionUnstickMs of the same decoded value.
                if (dec >= 0 && g_bossActionUnstickMs > 0) {
                    if (g_bossStuckMob != mob || g_bossStuckDec != dec) {
                        g_bossStuckMob = mob;
                        g_bossStuckDec = dec;
                        g_bossStuckSince = now;
                    } else if (static_cast<unsigned long>(now - g_bossStuckSince) >=
                               static_cast<unsigned long>(g_bossActionUnstickMs)) {
                        typedef int (__fastcall *FusedSetUnstickFn)(int value, void* dst);
                        const int chk = reinterpret_cast<FusedSetUnstickFn>(0x4165B1)(
                            -1, reinterpret_cast<void*>(mob + 0x3C0));
                        *reinterpret_cast<unsigned int*>(mob + 0x3C8) =
                            static_cast<unsigned int>(chk);
                        const unsigned long uc = ++g_bossUnstickCount;
                        char ul[96];
                        wsprintfA(ul, "[R284] unstick mob=%08X was=%d n=%lu\r\n",
                                  mob, dec, uc);
                        OutputDebugStringA(ul);
                        g_bossStuckMob = 0;
                        g_bossStuckDec = -2;
                        g_bossStuckSince = 0;
                        dec = -1;
                    }
                }
                if (dec >= 0) {
                    busy = 1;
                } else if (g_bossPickLastMob == mob && (now - g_bossPickLastTick) < (g_bossAttackIntentCalm ? 2200u : 1400u)) {
                    rate = 1;
                } else {
                    g_bossPickLastMob = mob;
                    g_bossPickLastTick = now;
                    int pOk[4] = {0, 0, 0, 0};
                    int pR[4] = {-1, -1, -1, -1};
                    int pA[4] = {0, 0, 0, 0};
                    int pB[4] = {0, 0, 0, 0};
                    // R266 probe: +0x234 is the ONLY non-zero gate of the six
                    // checked by 66E7AF (and also gates 66A517/66D9C0). Clear it
                    // only around the picker calls below, then restore so the
                    // client's control state is not permanently modified.
                    g_bossGate234Cleared = 0;
                    didClear234 = 0;
                    if (g_bossAttackIntentGate234 && f234 != 0u) {
                        g_bossGate234Saved = f234;
                        g_bossGate234Mob = mob;
                        *reinterpret_cast<unsigned int*>(mob + 0x234) = 0u;
                        g_bossGate234Cleared = 1;
                        didClear234 = 1;
                    }
                    g_bossGate240Cleared = 0;
                    if (g_bossAttackIntentGate240 && f240 != 0u) {
                        g_bossGate240Saved = f240;
                        g_bossGate240Mob = mob;
                        *reinterpret_cast<unsigned int*>(mob + 0x240) = 0u;
                        g_bossGate240Cleared = 1;
                        const unsigned long gc = ++g_bossGate240ClearCount;
                        if (gc <= 12 || (gc % 64) == 0) {
                            char gl[96];
                            wsprintfA(gl, "[R287] gate240 cleared mob=%08X was=%X n=%lu\r\n",
                                      mob, f240, gc);
                            OutputDebugStringA(gl);
                        }
                    }
                    // Native 0x667BA7 order: 0x66E7AF(mob,&raw,&a1,&a2) first.
                    // It reads [mob+0x188] unconditionally -> only call when tplA.
                    if (tplA != 0u) {
                        typedef int (__thiscall *Pick3Fn)(void*, int*, int*, int*);
                        ok1 = reinterpret_cast<Pick3Fn>(0x66E7AF)(
                            reinterpret_cast<void*>(mob), &r1, &a1, &b1);
                        if (ok1 && r1 >= 12 && r1 <= 29 &&
                            (!g_bossAttackIntentRejectBadArg3 || (b1 >= 0 && b1 <= 0xFFFF))) {
                            out = r1;
                            g_bossPickArg2 = a1;
                            g_bossPickArg3 = b1;
                            g_bossPickArg4 = 1;
                            g_bossProbeWinMode = 10;
                        }
                    }
                    // Fallback exactly like 0x667BDC: 0x66A517(mob, 3, &raw, &a1, &a2).
                    if (out < 0) {
                        r2 = -1; a2 = 0; b2 = 0;
                        typedef int (__thiscall *Pick5Fn)(void*, int, int*, int*, int*);
                        ok2 = reinterpret_cast<Pick5Fn>(0x66A517)(
                            reinterpret_cast<void*>(mob), 3, &r2, &a2, &b2);
                        pOk[3] = ok2; pR[3] = r2; pA[3] = a2; pB[3] = b2;
                        if (ok2 && r2 >= 12 && r2 <= 29 &&
                            (!g_bossAttackIntentRejectBadArg3 || (b2 >= 0 && b2 <= 0xFFFF))) {
                            out = r2;
                            g_bossPickArg2 = a2;
                            g_bossPickArg3 = b2;
                            g_bossPickArg4 = 1;
                            g_bossProbeWinMode = 3;
                        }
                    }
                    // R263 probe: try the other three native target modes
                    // (2 = focused player, 1 = mob-vicinity lookup, 0 = global
                    // list) and feed the first real hit into 0x66B6FC.
                    if (g_bossAttackIntentProbeModes && out < 0) {
                        typedef int (__thiscall *Pick5Fn2)(void*, int, int*, int*, int*);
                        static const int kModes[3] = {2, 1, 0};
                        for (int mi = 0; mi < 3 && out < 0; ++mi) {
                            const int md = kModes[mi];
                            int rr = -1, aa = 0, bb = 0;
                            const int okm = reinterpret_cast<Pick5Fn2>(0x66A517)(
                                reinterpret_cast<void*>(mob), md, &rr, &aa, &bb);
                            pOk[md] = okm; pR[md] = rr; pA[md] = aa; pB[md] = bb;
                            if (okm && rr >= 12 && rr <= 29 &&
                                (!g_bossAttackIntentRejectBadArg3 || (bb >= 0 && bb <= 0xFFFF))) {
                                out = rr;
                                g_bossPickArg2 = aa;
                                g_bossPickArg3 = bb;
                                g_bossPickArg4 = 1;
                                g_bossProbeWinMode = md;
                            }
                        }
                    }
                    // R266: restore the +0x234 gate right after all picker calls.
                    if (g_bossGate234Cleared && g_bossGate234Mob == mob) {
                        *reinterpret_cast<unsigned int*>(mob + 0x234) = g_bossGate234Saved;
                        g_bossGate234Mob = 0;
                        g_bossGate234Cleared = 0;
                    }
                    if (g_bossGate240Cleared && g_bossGate240Mob == mob) {
                        *reinterpret_cast<unsigned int*>(mob + 0x240) = g_bossGate240Saved;
                        g_bossGate240Mob = 0;
                        g_bossGate240Cleared = 0;
                    }
                    if (g_bossAttackIntentProbeModes) {
                        unsigned int f11c = *reinterpret_cast<const unsigned int*>(mob + 0x11C);
                        const unsigned int obj11c = f11c ? (f11c - 0xCu) : 0u;
                        const unsigned int f250 = obj11c
                            ? *reinterpret_cast<const unsigned int*>(obj11c + 0x250) : 0u;
                        unsigned int focus68 = 0;
                        const unsigned int ui = *reinterpret_cast<const unsigned int*>(0xBEBFA4);
                        if (ui) focus68 = *reinterpret_cast<const unsigned int*>(ui + 0x68);
                        const unsigned int tplSel =
                            (f2a4 != 0u && f18c != 0u) ? f18c : tplA;
                        const int f218s = tplSel
                            ? *reinterpret_cast<const int*>(tplSel + 0x218) : -1;
                        typedef int (__thiscall *Pred1Fn)(void*);
                        const int p569 = reinterpret_cast<Pred1Fn>(0x667569)(
                            reinterpret_cast<void*>(mob));
                        typedef int (__cdecl *Cnt2Fn)(void*, unsigned int);
                        const int c450 = reinterpret_cast<Cnt2Fn>(0x508A95)(
                            reinterpret_cast<void*>(mob + 0x450), f458);
                        char pl[300];
                        wsprintfA(pl,
                            "[D-PROBE] mob=%08X out=%d win=%d m3=%d/%d/%d/%d m2=%d/%d/%d/%d m1=%d/%d/%d/%d m0=%d/%d/%d/%d\r\n",
                            mob, out, g_bossProbeWinMode,
                            pOk[3], pR[3], pA[3], pB[3],
                            pOk[2], pR[2], pA[2], pB[2],
                            pOk[1], pR[1], pA[1], pB[1],
                            pOk[0], pR[0], pA[0], pB[0]);
                        char pg[300];
                        wsprintfA(pg,
                            "[D-PROBE] gate f218=%d p569=%d c450=%d f458=%X f11c=%X f250=%X obj=%08X focus=%08X\r\n",
                            f218s, p569, c450, f458, f11c, f250, obj11c, focus68);
                        // R264: throttle the two probe lines (once per 600ms, or
                        // immediately on a win) since 8 mobs/tick flooded the log.
                        if (out >= 0 || now - g_bossProbeLogTick >= 600u) {
                            OutputDebugStringA(pl);
                            OutputDebugStringA(pg);
                            g_bossProbeLogTick = now;
                        }
                        // R264: state snapshot. Log when a plausible skill id is
                        // in +0x144, when a picker succeeds, when s130==4, or at
                        // least once per 1.5s so the stunned window is visible
                        // (old D-FLD only printed the first 12 calls globally).
                        const bool stInteresting =
                            (f144 != 0u && f144 < 0x10000u) || out >= 0 || s130 == 4;
                        if (stInteresting || now - g_bossStateLogTick >= 1500u) {
                            // R265: a144n = live +0x144 after picker (66E7AF
                            // clears it on success) + the six 66E7AF entry
                            // gates (2a4/25c/234/240/2b0/38c) so we can see
                            // which one refuses skills under control.
                            const unsigned int a144n =
                                *reinterpret_cast<const unsigned int*>(mob + 0x144);
                            char ps[640];
                            wsprintfA(ps,
                                "[D-ST] mob=%08X id=%X out=%d win=%d s130=%d a144=%X a148=%X a144n=%X f250=%X f110=%X f450=%X f458=%X t218=%d t220=%d p569=%d c450=%d focus=%X g2a4=%X g25c=%X g234=%X g240=%X g2b0=%X g38c=%X c234=%d dec=%d ok1=%d r1=%d a1=%X b1=%X ok2=%d busy=%d rate=%d\r\n",
                                mob, id, out, g_bossProbeWinMode, s130, f144, f148, a144n, f250,
                                f110, f450, f458, f218s, t220, p569, c450, focus68,
                                f2a4, f25c, f234, f240, f2b0, f38c, didClear234,
                                dec, ok1, r1, static_cast<unsigned int>(a1),
                                static_cast<unsigned int>(b1), ok2, busy, rate);
                            OutputDebugStringA(ps);
                            g_bossStateLogTick = now;
                        }
                        // R286: r285a log showed D-DMG read the wrong base.
                        // 0x66D9C0 passes ecx = [mob+0x188] (template A) to
                        // 0x529E7B and looks up [tpl+0x218] count / slot
                        // [tpl+idx*8+0x238] (slot is built lazily on first
                        // use, so fetch it through 0x529E7B itself).
                        if (out >= 12 && out <= 20) {
                            const int idx = out - 0xC;
                            const unsigned int tcnt = tplA ? SafeReadU32(tplA + 0x218) : 0u;
                            const unsigned int rawslot = (tplA && idx >= 0)
                                ? SafeReadU32(tplA + static_cast<unsigned int>(idx) * 8u + 0x238)
                                : 0u;
                            unsigned int slot = rawslot;
                            if (tplA != 0u && idx >= 0 &&
                                static_cast<unsigned int>(idx) < tcnt) {
                                typedef unsigned int (__fastcall *GetAtkSlotFn)(void*, int, int);
                                __try {
                                    slot = reinterpret_cast<GetAtkSlotFn>(0x529E7B)(
                                        reinterpret_cast<void*>(tplA), 0, idx);
                                } __except (EXCEPTION_EXECUTE_HANDLER) {
                                    slot = 0xDEAD0001u;
                                }
                            }
                            const unsigned int q74 = slot ? SafeReadU32(slot + 0x74) : 0u;
                            const unsigned int q0C = slot ? SafeReadU32(slot + 0xC) : 0u;
                            const unsigned int q88 = slot ? SafeReadU32(slot + 0x88) : 0u;
                            const unsigned int qA0 = slot ? SafeReadU32(slot + 0xA0) : 0u;
                            const unsigned int q28 = slot ? SafeReadU32(slot + 0x28) : 0u;
                            const unsigned int q2C = slot ? SafeReadU32(slot + 0x2C) : 0u;
                            const unsigned int q74a = q74 ? SafeReadU32(q74) : 0u;
                            const unsigned int q74c = q74a ? SafeReadU32(q74a - 4) : 0u;
                            char dm[320];
                            wsprintfA(dm,
                                "[D-DMG] mob=%08X out=%d idx=%d tpl=%X tcnt=%X rawslot=%X slot=%X q0C=%X q74=%X q74a=%X q74c=%X q88=%X qA0=%X q28=%X q2C=%X f18c=%X f234=%X f240=%X f2b0=%X f25c=%X\r\n",
                                mob, out, idx, tplA, tcnt, rawslot, slot,
                                q0C, q74, q74a, q74c, q88, qA0, q28, q2C,
                                f18c, f234, f240, f2b0, f25c);
                            OutputDebugStringA(dm);
                        }
                        // R264/R265: dump [tplA+0x27C] attack table once per mob
                        // (each entry 0x1C bytes, count at [ptr-4]); shows which
                        // skill ids 66E7AF can match and its raw formula.
                        // R265: always log the header (even when ptr looks
                        // invalid) so a missing [D-TBL] is never ambiguous.
                        if (tplA != 0u && g_bossTblDumpMob != mob) {
                            g_bossTblDumpMob = mob;
                            const unsigned int tp = *reinterpret_cast<const unsigned int*>(tplA + 0x27C);
                            char tb[512];
                            if (tp >= 0x10000u && tp < 0x80000000u) {
                                const int cnt = *reinterpret_cast<const int*>(tp - 4);
                                int o2 = wsprintfA(tb,
                                    "[D-TBL] mob=%08X tpl=%X ptr=%X cnt=%d",
                                    mob, tplA, tp, cnt);
                                const int lim = (cnt > 8) ? 8 : (cnt > 0 ? cnt : 0);
                                for (int k = 0; k < lim && o2 > 0 && o2 < 400; ++k) {
                                    const unsigned char* e =
                                        reinterpret_cast<const unsigned char*>(tp + k * 0x1C);
                                    const int eid = *reinterpret_cast<const int*>(e + 0xC);
                                    const int eact = *reinterpret_cast<const int*>(e + 0x14);
                                    o2 += wsprintfA(tb + o2, " [%d]=%d/%d", k, eid, eact);
                                }
                                if (o2 > 0 && o2 < 500) wsprintfA(tb + o2, "\r\n");
                                OutputDebugStringA(tb);
                            } else {
                                wsprintfA(tb, "[D-TBL] mob=%08X tpl=%X ptr=%X invalid\r\n",
                                          mob, tplA, tp);
                                OutputDebugStringA(tb);
                            }
                        }
                    }
                }
            }
            if (out < 0 && g_bossAttackIntentNativePick &&
                g_bossAttackIntentForceRaw >= 12 && g_bossAttackIntentForceRaw <= 29 &&
                dec < 0) {
                // R252: the native 0x667B61 block proved 0x66B6FC(raw 12..20)
                // is accepted for a controlled boss (r243h: ret=00667C02,
                // st=B442B19E, raw=14) and the server only needs raw 12..29.
                // Emit the configured raw with the native 0x667BE5 arg shape
                // (arg2=0, arg3=0, arg4=1) instead of the picker outputs.
                out = g_bossAttackIntentForceRaw;
                g_bossPickArg2 = 0;
                g_bossPickArg3 = 0;
                g_bossPickArg4 = 1;
                g_bossForceArmedTick = now;
                g_bossForceArmedMob = mob;
            } else if (out < 0 && !busy && dec >= 12 && dec <= 29) {
                out = dec;                            // planner's own pick
            } else if (out < 0 && tplA != 0u && g_bossAttackIntentGenFallback) {
                // R250: 0x668AAD = 6 + rand()%[tpl+0x220] is the MOVEMENT/action
                // generator (6..8 go to 0x66B6FC's move branch). All r243d/f
                // samples returned 6; it is not an attack source. Kept only as a
                // diagnostic fallback; gate now in client raw space.
                typedef int (__thiscall *ActGenFn)(void*);
                gen = reinterpret_cast<ActGenFn>(0x668AAD)(reinterpret_cast<void*>(mob));
                if (gen >= 12 && gen <= 29) out = gen;
            }
            // R263: any emitted raw (picker or forced) arms the busy-lock
            // release so 0x66B6FC's +0x3C0 write does not block the next shot.
            if (out >= 0) {
                g_bossForceArmedTick = now;
                g_bossForceArmedMob = mob;
            }
            // R273: unified 5s cadence for any emitted attack/skill (raw 12..29),
            // regardless of whether it came from the native picker or +0x144.
            // Mirrors the server-side dCtrlLastActionMs gate.
            g_bossUnifiedCdSkip = 0;
            if (g_bossAttackIntentUnifiedCd && out >= 12 && out <= 29) {
                if (g_bossUnifiedLastMob == mob &&
                    static_cast<unsigned long>(now - g_bossUnifiedLastTick) < 5000ul) {
                    g_bossUnifiedCdSkip = 1;
                    out = -1;
                } else {
                    g_bossUnifiedLastMob = mob;
                    g_bossUnifiedLastTick = now;
                    g_r293AllowMob = mob;
                    g_r293AllowRaw = out;
                    g_r293AllowTick = now;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (g_bossGate234Cleared && g_bossGate234Mob == mob) {
            __try {
                *reinterpret_cast<unsigned int*>(mob + 0x234) = g_bossGate234Saved;
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            g_bossGate234Mob = 0;
            g_bossGate234Cleared = 0;
        }
        if (g_bossGate240Cleared && g_bossGate240Mob == mob) {
            __try {
                *reinterpret_cast<unsigned int*>(mob + 0x240) = g_bossGate240Saved;
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            g_bossGate240Mob = 0;
            g_bossGate240Cleared = 0;
        }
        g_bossPickArg2 = 0;
        g_bossPickArg3 = 0;
        g_bossPickArg4 = 0;
        return -1;
    }
    g_bossLastOut = out;
    const unsigned long n = ++g_bossAttackIntentHits;
    if (n <= 24 || (n % 64) == 0) {
        char line[320];
        wsprintfA(line,
                  "[D-RAW] mob=%08X st=%X a538=%X id=%X tplA=%X tplB=%X dec=%d gen=%d out=%d ok1=%d r1=%d a1=%d b1=%d ok2=%d r2=%d a2=%d b2=%d busy=%d rate=%d cd=%d n=%lu\r\n",
                  mob, st, f538, id, tplA, tplB, dec, gen, out, ok1, r1, a1, b1, ok2, r2, a2, b2,
                  busy, rate, g_bossUnifiedCdSkip, n);
        OutputDebugStringA(line);
    }
    if (n <= 12) {
        char fl[420];
        wsprintfA(fl,
                  "[D-FLD] mob=%08X a2a4=%X a25c=%X a234=%X a240=%X a2b0=%X a38c=%X a144=%X a148=%X a334=%X a524=%X a118=%X a110=%X a450=%X a454=%X a458=%X a4a4=%X t220=%d t218=%d s130=%d a174=%X a18c=%X a538=%X\r\n",
                  mob, f2a4, f25c, f234, f240, f2b0, f38c, f144, f148, f334,
                  f524, f118, f110, f450, f454, f458, f4a4,
                  static_cast<int>(t220), static_cast<int>(t218), s130, f174, f18c, f538);
        OutputDebugStringA(fl);
    }
    if (g_bossAttackIntentDiag) {
        char mark[48];
        wsprintfA(mark, "[E] decide-ret out=%d cd=%d\r\n", out, g_bossUnifiedCdSkip);
        OutputDebugStringA(mark);
    }
    return out;
}

static void LogPreCall(int raw, int a1, int a2, int flag) {
    if (!g_bossAttackIntentDiag) return;
    char line[96];
    wsprintfA(line, "[E] pre-66B6FC raw=%d a1=%d a2=%d f=%d\r\n", raw, a1, a2, flag);
    OutputDebugStringA(line);
}

static void LogPostCall(int out) {
    if (!g_bossAttackIntentDiag) return;
    char line[80];
    wsprintfA(line, "[E] post-66B6FC out=%d\r\n", out);
    OutputDebugStringA(line);
}

// R300: 0x6685A8 is shared by normal mobs; only BOSS templates may receive
// the picker args or the temporary +0x234/+0x240 gate clears. Non-BOSS mobs
// must keep their native raw=-1/zero-arg call so FREEZE/STUN still stops them.
static int __cdecl BossCaveIsBoss(DWORD mob) {
    if (!mob) return 0;
    __try {
        const unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        const unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        return (IsBossMobId(tplA ? DecodeTplIdPtr(tplA) : 0u) ||
                IsBossMobId(tplB ? DecodeTplIdPtr(tplB) : 0u)) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

extern "C" __declspec(naked) void MobAttackIntentCave(void) {
    __asm {
        ; R249 fix (r243e repro log ended at "[E] pre-66B6FC raw=-1", no
        ; "[E] ml-enter"): r243c-r243e pushed 3 regs (ecx/edx/arg) but popped
        ; 4. After call+add esp,4 only [esp]=saved edx, [esp+4]=saved ecx,
        ; [esp+8]=saved eax exist, so `mov [esp+0Ch],eax` wrote OUT straight
        ; over the caller's return address (the 6685B1 slot), the 4 pops ate
        ; it, esp ended +4 too high, and ebx got the old edx -> `mov ecx,ebx`
        ; called 0x66B6FC with this=old edx (often 0) and it crashed before
        ; MoveLifeEntryCave could print. Save exactly what cdecl clobbers,
        ; pop in reverse; Decide's eax is never touched until pushad.
        push ecx                       ; caller ECX (callee-clobbered by cdecl)
        push edx                       ; caller EDX
        push ebx                       ; cdecl arg = mob
        call DecideBossAttackIntentRaw
        add  esp, 4
        pop  edx                       ; restores exact entry esp; return
        pop  ecx                       ; address and ebx are never touched
        ; eax = chosen raw; replaces the original "push -1".
        ; R300: everything below is BOSS-only; normal mobs must go straight to
        ; the native raw=-1 / zero-arg 0x66B6FC call with their gates intact.
        pushad
        push ebx
        call BossCaveIsBoss
        add  esp, 4
        mov  dword ptr g_bossCaveIsBoss, eax
        popad
        cmp  dword ptr g_bossCaveIsBoss, 0
        je   short r300_native_call
        ; R251: at this point esp points at the 8 zero arg slots the original
        ; caller pushed at 0x6685A0..0x6685A7: [esp]=arg2 .. [esp+1Ch]=arg9.
        ; Overwrite arg2..arg4 with the native picker outputs (all zero when
        ; no pick succeeded -> byte-for-byte native behaviour).
        pushad
        push dword ptr g_bossPickArg4
        push dword ptr g_bossPickArg3
        push dword ptr g_bossPickArg2
        push eax
        call LogPreCall
        add  esp, 16
        popad
        mov  ecx, dword ptr g_bossPickArg2
        mov  dword ptr [esp], ecx      ; arg2 = raw bit0 / 66D9C0 arg2
        mov  ecx, dword ptr g_bossPickArg3
        mov  dword ptr [esp+4], ecx    ; arg3 = short written in packet
        mov  ecx, dword ptr g_bossPickArg4
        mov  dword ptr [esp+8], ecx    ; arg4 = 1 (native 667BE5 call shape)
        ; R267: gate234 must stay clear during 0x66B6FC too, because the
        ; 0x66D9C0 damage/effect path (called at 0x66B84E for raw 12..20)
        ; checks [mob+0x234] again AFTER the picker-only restore.
        cmp  dword ptr g_bossAttackIntentGate234, 0
        je   short r267_skip_cave_gate
        mov  ecx, dword ptr [ebx+0234h]
        mov  dword ptr g_bossCave234Saved, ecx
        mov  dword ptr g_bossCave234Mob, ebx
        mov  dword ptr [ebx+0234h], 0
        mov  dword ptr g_bossCave234Cleared, 1
r267_skip_cave_gate:
        ; R285: +0x240 (FREEZE counter) must also be clear during 0x66B6FC,
        ; because 0x66D9C0's damage gate checks it at 0x66D9EF.
        cmp  dword ptr g_bossAttackIntentGate240, 0
        je   short r285_skip_cave_gate240
        mov  ecx, dword ptr [ebx+0240h]
        mov  dword ptr g_bossCave240Saved, ecx
        mov  dword ptr g_bossCave240Mob, ebx
        mov  dword ptr [ebx+0240h], 0
        mov  dword ptr g_bossCave240Cleared, 1
r285_skip_cave_gate240:
r300_native_call:
        push eax                       ; arg1 = raw
        mov  ecx, ebx                  ; this = CMob
        mov  eax, 066B6FCh
        call eax                       ; MOVE_LIFE builder (ret 0x24 pops 9 args)
        cmp  dword ptr g_bossCave234Cleared, 0
        je   short r267_skip_cave_restore
        mov  ecx, dword ptr g_bossCave234Mob
        mov  edx, dword ptr g_bossCave234Saved
        mov  dword ptr [ecx+0234h], edx
        mov  dword ptr g_bossCave234Cleared, 0
r267_skip_cave_restore:
        cmp  dword ptr g_bossCave240Cleared, 0
        je   short r285_skip_cave_restore240
        mov  ecx, dword ptr g_bossCave240Mob
        mov  edx, dword ptr g_bossCave240Saved
        mov  dword ptr [ecx+0240h], edx
        mov  dword ptr g_bossCave240Cleared, 0
r285_skip_cave_restore240:
        pushad
        push dword ptr g_bossLastOut
        call LogPostCall
        add  esp, 4
        popad
        mov  eax, 06685B1h
        jmp  eax                       ; resume after the overwritten 9 bytes
    }
}

// R253: r243i could fire at most once per controlled mob: 0x66B6FC writes the
// emitted raw into the fused +0x3C0 activity triple and the controlled branch
// (0x66850A jle / 0x668522 je 0x6685B1) skips 0x6685A8 while it decodes above
// -1, and nothing in the controlled loop clears it. This hook sits on the
// 0x6685B1 join point (reached every tick) and ~450 ms after a forced emit
// writes the idle triple (-1) back with the client's own writer 0x4165B1,
// so the idle branch can reach 0x6685A8 again (Decide keeps a 600 ms gate).
static void OnControlledTick(DWORD mob) {
    if (!g_bossAttackIntentEnabled || !g_bossAttackIntentNativePick) return;
    if (!g_bossAttackIntentProbeModes &&
        (g_bossAttackIntentForceRaw < 12 || g_bossAttackIntentForceRaw > 29)) return;
    if (!mob || mob != g_bossForceArmedMob || g_bossForceArmedTick == 0) return;
    const unsigned long now = static_cast<unsigned long>(GetTickCount());
    if (static_cast<unsigned long>(now - g_bossForceArmedTick) < (g_bossAttackIntentCalm ? 1200ul : 450ul)) return;
    int was = 0;
    __try {
        if (*reinterpret_cast<const unsigned int*>(mob + 0x528) == 0u &&
            !g_bossAttackIntentAllowNoState) return;
        was = DecodeFusedTriple(reinterpret_cast<const unsigned char*>(mob + 0x3C0),
                                *reinterpret_cast<const unsigned int*>(mob + 0x3C8));
        if (was == -1) { g_bossForceArmedTick = 0; return; }   // already idle
        typedef int (__fastcall *FusedSetFn)(int value, void* dst);
        const int chk = reinterpret_cast<FusedSetFn>(0x4165B1)(
            -1, reinterpret_cast<void*>(mob + 0x3C0));
        *reinterpret_cast<unsigned int*>(mob + 0x3C8) = static_cast<unsigned int>(chk);
        g_bossForceArmedTick = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    const unsigned long n = ++g_bossBusyResets;
    if (n <= 20 || (n % 8) == 0) {
        char line[96];
        wsprintfA(line, "[E] busy-reset mob=%08X was=%d n=%lu\r\n", mob, was, n);
        OutputDebugStringA(line);
    }
}

extern "C" __declspec(naked) void MobTickCave(void) {
    __asm {
        pushad
        push ebx                       ; cdecl arg = mob
        call OnControlledTick
        add  esp, 4
        popad
        push edi                       ; replay 0x6685B1: push edi
        mov  ecx, ebx                  ; replay 0x6685B2: mov ecx,ebx
        mov  edx, 066F710h             ; replay 0x6685B4: call 66F710 (its first byte is inside the patch)
        call edx
        mov  eax, 06685B9h
        jmp  eax                       ; resume after the call
    }
}

// R245c diagnostic tap: every MOVE_LIFE send goes through the single builder
// 0x66B6FC (all five call sites: 667BFD / 667E2F / 668053 / 6685AC / 668DAF).
// R297: 0x66B6FC's tail branch (0x66B7D9..0x66B81F) writes +0x3C0=raw and calls
// 0x664990 SetAnim every time the native 0x667B61 AI re-issues raw 12..20; with
// +0x3C0==-1 (r292 cleared it) that write restarts the attack animation from
// frame 0 on every call and 0x66D9C0 re-fires its fx => "empty skill fx loop".
// Instead of rewriting raw (r296 -> 6 made the state machine loop the hit pose
// and the server saw a flood), this skips only that block for BOSS requests
// that did not come from the unified-CD Decide path: jump to 0x66B8D4 (the
// normal raw 12..20 merge point) so no +0x3C0 write, no SetAnim, no 0x66D9C0,
// while raw, packet build and the state machine stay intact.
static int __cdecl BossNativeAnimSkipCheck(DWORD mob, int raw) {
    if (!g_bossNativeAtkGate || !mob) return 0;
    if (raw < 12 || raw > 20) return 0;
    int isBoss = 0;
    __try {
        const unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        const unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        isBoss = (IsBossMobId(tplA ? DecodeTplIdPtr(tplA) : 0u) ||
                  IsBossMobId(tplB ? DecodeTplIdPtr(tplB) : 0u)) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    if (!isBoss) return 0;
    const unsigned long now = GetTickCount();
    if (g_r293AllowMob == mob && g_r293AllowRaw == raw &&
        static_cast<unsigned long>(now - g_r293AllowTick) <= 500ul) {
        g_r293AllowTick = 0;
        return 0; // Decide-emitted action: play normally
    }
    const unsigned long gap = (g_bossUnifiedLastMob == mob)
        ? static_cast<unsigned long>(now - g_bossUnifiedLastTick) : 99999ul;
    if (now - g_r296LogTick >= 500ul) {
        g_r296LogTick = now;
        char line[160];
        wsprintfA(line, "[R297] animskip mob=%08X raw=%d gap=%lu\r\n", mob, raw, gap);
        OutputDebugStringA(line);
    }
    return 1;
}

// Hook 0x66B7DC, 6 bytes (8D 93 C0 03 00 00 = lea edx,[ebx+0x3c0]).
// Skip: jump straight to 0x66B8D4 (raw 12..20 merge point).
__declspec(naked) static void AnimSkipCave(void) {
    __asm {
        pushad
        push dword ptr [ebp+8]
        push ebx
        call BossNativeAnimSkipCheck
        add esp, 8
        test eax, eax
        popad
        jne short as_skip
        lea edx, [ebx+0x3c0]
        push 0x66B7E2
        ret
    as_skip:
        push 0x66B8D4
        ret
    }
}

static unsigned long g_moveLifeLogHits = 0;

static void LogMoveLife(DWORD mob, DWORD ret, int raw) {
    if (!g_bossAttackIntentEnabled || !mob) return;
    if (g_bossAttackIntentDiag) {
        char m0[64];
        wsprintfA(m0, "[E] ml-enter mob=%08X raw=%d\r\n", mob, raw);
        OutputDebugStringA(m0);
    }
    unsigned int st = 0, id = 0;
    __try {
        st = *reinterpret_cast<const unsigned int*>(mob + 0x528);
        id = DecodeTplIdPtr(*reinterpret_cast<const unsigned int*>(mob + 0x188));
        if (id == 0u)
            id = DecodeTplIdPtr(*reinterpret_cast<const unsigned int*>(mob + 0x18C));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if (st == 0 && (raw < 12 || raw > 59) && !IsBossMobId(id)) return; // keep boss hits visible
    const unsigned long n = ++g_moveLifeLogHits;
    if (n <= 300 || (n & 63) == 0) {
        char line[160];
        wsprintfA(line, "[ML] ret=%08X mob=%08X id=%u st=%X raw=%d n=%lu\r\n",
                  ret, mob, id, st, raw, n);
        OutputDebugStringA(line);
    }
    if (g_bossAttackIntentDiag) OutputDebugStringA("[E] ml-leave\r\n");
}

extern "C" __declspec(naked) void MoveLifeEntryCave(void) {
    __asm {
        pushad
        mov edx, [esp+0x20]            ; return address = caller site
        mov eax, [esp+0x24]            ; arg1 = raw activity
        push eax
        push edx
        push ecx                       ; this = CMob
        call LogMoveLife
        add esp, 12
        popad
        mov eax, 0AA1A64h              ; original first instruction
        mov edx, 0A60B98h              ; original EH prolog call (edx is volatile here)
        call edx
        mov eax, 066B706h
        jmp eax                        ; resume right after the 5 patched bytes
    }
}

// ---------------------------------------------------------------------------
// R299: empty-skill-FX gate at 0x66D9C0 entry (__thiscall, ret 0xC).
// Under control the native 0x667B61 AI re-issues raw 12..14 every frame; each
// call reaches 0x66B84E inside 0x66B6FC and then 0x66D9C0, which spawns the
// attack / skill fx (entries in the mob fx list + 0x9894f3/0x989ba1) even
// though the server never asked for an attack. The server-driven Decide path
// emits through the same 0x66B6FC builder and leaves the allow triple
// (g_r293AllowMob/Raw/Tick) behind, so:
//   - allow triple matches (mob, raw) within 500 ms -> play once, consume it.
//   - caller is 0x66B853 (return address right after 0x66B84E) and no allow
//     triple -> native empty cast -> skip with ret 0xC.
//   - other callers (0x663FCE / 0x66C052 status-driven paths) keep playing,
//     only exact same-(mob,raw) repeats inside bossFxDedupeMs are dropped.
// Only fx/attack settlement is skipped: +0x3C0/+0x3B4 writes, 0x664990 SetAnim
// and the MOVE_LIFE packet built by 0x66B6FC are untouched.
static int g_bossFxDedupe = 0;
static int g_bossFxDedupeMs = 400;
static unsigned int g_fxAllowMob = 0;
static int g_fxAllowRaw = -1;
static unsigned long g_fxAllowTick = 0;
static unsigned int g_fxOtherMob = 0;
static int g_fxOtherRaw = -1;
static unsigned long g_fxOtherTick = 0;
static unsigned long g_fxSkipCount = 0;
static unsigned long g_fxAllowCount = 0;
static unsigned long g_fxLogTick = 0;

static int __cdecl BossFxGateShouldSkip(DWORD mob, int raw, DWORD ret) {
    if (!g_bossFxDedupe || !g_bossAttackIntentEnabled || !mob) return 0;
    if (raw < 12 || raw > 20) return 0;
    int isBoss = 0;
    __try {
        const unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        const unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        isBoss = (IsBossMobId(tplA ? DecodeTplIdPtr(tplA) : 0u) ||
                  IsBossMobId(tplB ? DecodeTplIdPtr(tplB) : 0u)) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    if (!isBoss) return 0;
    const unsigned long now = GetTickCount();
    if (g_r293AllowMob == mob && g_r293AllowRaw == raw &&
        static_cast<unsigned long>(now - g_r293AllowTick) <= 500ul) {
        g_r293AllowTick = 0;
        ++g_fxAllowCount;
        if (g_bossAttackIntentDiag) {
            char al[128];
            wsprintfA(al, "[R299] fx allow decide mob=%08X raw=%d ra=%08X n=%lu\r\n",
                      mob, raw, ret, g_fxAllowCount);
            OutputDebugStringA(al);
        }
        return 0;
    }
    if (ret == 0x66B853u) {
        ++g_fxSkipCount;
        if (now - g_fxLogTick >= 400ul) {
            g_fxLogTick = now;
            char sl[160];
            wsprintfA(sl, "[R299] fx skip mob=%08X raw=%d ra=%08X n=%lu allow=%lu\r\n",
                      mob, raw, ret, g_fxSkipCount, g_fxAllowCount);
            OutputDebugStringA(sl);
        }
        return 1;
    }
    if (g_fxOtherMob == mob && g_fxOtherRaw == raw &&
        static_cast<unsigned long>(now - g_fxOtherTick) <
            static_cast<unsigned long>(g_bossFxDedupeMs)) {
        return 1;
    }
    g_fxOtherMob = mob;
    g_fxOtherRaw = raw;
    g_fxOtherTick = now;
    return 0;
}

// 0x66D9C0 entry: B8 E0 1C AA 00 (mov eax, 0xaa1ce0) + call 0xa60b98 at +5.
__declspec(naked) static void BossFxGateCave(void) {
    __asm {
        pushad
        mov eax, dword ptr [esp+0x24]   ; arg1 = raw/action (12..20)
        mov edx, dword ptr [esp+0x20]   ; return address = caller site
        push edx
        push eax
        push ecx                        ; this = CMob
        call BossFxGateShouldSkip
        add esp, 12
        test eax, eax
        popad
        jne short fxskip
        mov eax, 0AA1CE0h
        push 066D9C5h
        ret
    fxskip:
        ret 0Ch
    }
}

// ---------------------------------------------------------------------------
// R299: brief tint loss guard on the status-color function 0x66E9F7.
// The color target lives in [ebp-0x10] (default 0xffffff); 0x66F2BD compares
// it with the current color (ebx) and applies it via the mob+0x4c0 interface.
// When the status list at [mob+0xbc] is transiently rebuilt (freeze applied)
// the target computes white for a few frames. Keep the last real BOSS tint
// for bossFreezeTintHoldMs instead, then let it clear normally.
static int g_bossFreezeTintHold = 0;
static int g_bossFreezeTintHoldMs = 600;
static unsigned int g_tintMob = 0;
static unsigned int g_tintColor = 0xffffff;
static unsigned long g_tintTick = 0;
static unsigned long g_tintLogTick = 0;

static int __cdecl TintHoldCheck(DWORD mob, int target) {
    if (!g_bossFreezeTintHold || !mob) return target;
    int isBoss = 0;
    __try {
        const unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        const unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        isBoss = (IsBossMobId(tplA ? DecodeTplIdPtr(tplA) : 0u) ||
                  IsBossMobId(tplB ? DecodeTplIdPtr(tplB) : 0u)) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return target;
    }
    if (!isBoss) return target;
    const unsigned long now = GetTickCount();
    const unsigned int tgt = static_cast<unsigned int>(target) & 0xffffffu;
    if (tgt != 0xffffffu) {
        if (g_tintMob != mob || g_tintColor != tgt) {
            if (g_bossAttackIntentDiag && now - g_tintLogTick >= 200ul) {
                g_tintLogTick = now;
                char tl[128];
                wsprintfA(tl, "[R299] tint set mob=%08X c=%06X\r\n", mob, tgt);
                OutputDebugStringA(tl);
            }
        }
        g_tintMob = mob;
        g_tintColor = tgt;
        g_tintTick = now;
        return target;
    }
    if (g_tintMob == mob && g_tintColor != 0xffffffu) {
        const unsigned long age = now - g_tintTick;
        if (age <= static_cast<unsigned long>(g_bossFreezeTintHoldMs)) {
            if (now - g_tintLogTick >= 300ul) {
                g_tintLogTick = now;
                char hl[144];
                wsprintfA(hl, "[R299] tint hold mob=%08X c=%06X age=%lu\r\n",
                          mob, g_tintColor, age);
                OutputDebugStringA(hl);
            }
            return static_cast<int>(g_tintColor);
        }
        if (g_bossAttackIntentDiag && now - g_tintLogTick >= 200ul) {
            g_tintLogTick = now;
            char cl[128];
            wsprintfA(cl, "[R299] tint clear mob=%08X c=%06X age=%lu\r\n",
                      mob, g_tintColor, age);
            OutputDebugStringA(cl);
        }
        g_tintColor = 0xffffffu;
    }
    return target;
}

// 0x66F2BD: 3B 5D F0 (cmp ebx,[ebp-0x10]) + 0F 84 F2 00 00 00 (je 0x66F3B8).
__declspec(naked) static void TintHoldCave(void) {
    __asm {
        pushad
        mov edx, dword ptr [ebp-0x10]   ; current computed target color
        mov ecx, dword ptr [ebp-0x1c]   ; mob saved at 0x66EA14
        push edx
        push ecx
        call TintHoldCheck
        add esp, 8
        mov dword ptr [ebp-0x10], eax
        popad
        cmp ebx, dword ptr [ebp-0x10]
        je short tintsame
        mov eax, 066F2C6h
        jmp eax
    tintsame:
        mov eax, 066F3B8h
        jmp eax
    }
}

// ---------------------------------------------------------------------------
// R301: native-AI-under-soft-control. Read-side bypass of the +0x234/+0x240
// control gates at the three native pick/damage sites for BOSS templates only.
// Nothing in CMob is written: STUN/FREEZE status bits, tint, animations and
// server-side stun mastery stay intact, while 0x66A517 / 0x66E7AF / 0x66D9C0
// see the gates as clear for BOSS -> native template cadence and damage.
// Non-BOSS mobs replay the exact original cmp/jne sequence.
static int g_bossNativeAiUnderControl = 0;

__declspec(naked) static void BossGateA517Cave(void) {
    __asm {
        pushad
        push ebx
        call BossCaveIsBoss
        add  esp, 4
        mov  dword ptr g_bossCaveIsBoss, eax
        popad
        cmp  dword ptr g_bossCaveIsBoss, 0
        jne  short g_a517_pass
        cmp  dword ptr [ebx+0x234], esi
        jne  short g_a517_fail
        cmp  dword ptr [ebx+0x240], esi
        jne  short g_a517_fail
    g_a517_pass:
        mov  eax, 066A598h
        jmp  eax
    g_a517_fail:
        mov  eax, 066AEACh
        jmp  eax
    }
}

__declspec(naked) static void BossGateD9C0Cave(void) {
    __asm {
        pushad
        push ebx
        call BossCaveIsBoss
        add  esp, 4
        mov  dword ptr g_bossCaveIsBoss, eax
        popad
        cmp  dword ptr g_bossCaveIsBoss, 0
        jne  short g_d9c0_pass
        cmp  dword ptr [ebx+0x234], edi
        jne  short g_d9c0_fail
        cmp  dword ptr [ebx+0x240], edi
        jne  short g_d9c0_fail
    g_d9c0_pass:
        mov  eax, 066DA13h
        jmp  eax
    g_d9c0_fail:
        mov  eax, 066E135h
        jmp  eax
    }
}

__declspec(naked) static void BossGateE7AFCave(void) {
    __asm {
        pushad
        push esi
        call BossCaveIsBoss
        add  esp, 4
        mov  dword ptr g_bossCaveIsBoss, eax
        popad
        cmp  dword ptr g_bossCaveIsBoss, 0
        jne  short g_e7af_pass
        cmp  dword ptr [esi+0x234], edx
        jne  short g_e7af_fail
        cmp  dword ptr [esi+0x240], edx
        jne  short g_e7af_fail
    g_e7af_pass:
        mov  eax, 066E7F0h
        jmp  eax
    g_e7af_fail:
        mov  eax, 066E90Ch
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R303: BOSS-only MOVE_LIFE movement diagnostic. Native tick 0x667D30 decides
// whether to send MOVE_LIFE (0xBF) from [ebp-0x4c] = movement data length.
// Log a read-only snapshot once per second per BOSS so the exact blocker of
// "controlled BOSS does not chase" can be identified on-machine. Replays the
// original cmp/jle and jumps back into the original flow.
// R306: split the probe into two sites with independent throttles.
// site 0 = @0x667CF2 (1s gate, always reached for a BOSS even when it produces
//           zero movement fragments -> proves the cave is armed and exposes the
//           chase AI gates);
// site 1 = @0x667D30 (post 0x642710, only reached when movement data exists).
// R303's absence in the r305a logs was caused by 0x667D2A skipping 0x667D30
// whenever 0x642710 returned 0, i.e. exactly the no-chase symptom.
static unsigned long g_r303ProbeMob[2] = { 0, 0 };
static unsigned long g_r303ProbeTick[2] = { 0, 0 };
static unsigned long g_r303ProbeCount[2] = { 0, 0 };

static void __cdecl R306MoveProbe(DWORD mob, int moveLen, DWORD ebp, int site) {
    if (site < 0 || site > 1) return;
    const unsigned long now = GetTickCount();
    if (mob == g_r303ProbeMob[site] && now - g_r303ProbeTick[site] < 1000) return;
    g_r303ProbeMob[site] = mob;
    g_r303ProbeTick[site] = now;
    ++g_r303ProbeCount[site];
    const char* tag = site ? "mv" : "tick";
    char line[512];
    __try {
        const DWORD* stage = reinterpret_cast<const DWORD*>(0xbebfa4);
        const DWORD ctl = stage[0x68 / 4];
        const DWORD ctlTick = stage[0x6c / 4];
        const DWORD mgr = *reinterpret_cast<const DWORD*>(0xbeded4);
        const DWORD s130 = *reinterpret_cast<const DWORD*>(mob + 0x130);
        const DWORD a234 = *reinterpret_cast<const DWORD*>(mob + 0x234);
        const DWORD a240 = *reinterpret_cast<const DWORD*>(mob + 0x240);
        const DWORD st528 = *reinterpret_cast<const DWORD*>(mob + 0x528);
        const unsigned int t52c = *reinterpret_cast<const unsigned char*>(mob + 0x52c);
        const DWORD c3c0 = *reinterpret_cast<const DWORD*>(mob + 0x3c0);
        const DWORD tpl = *reinterpret_cast<const DWORD*>(mob + 0x188);
        // R305: read-only extension of the R303 snapshot (no behavior change).
        // ebp is the native 0x6675A8 frame; dx/dy are 0x642710 outputs, and
        // arr108/cnt108 are the movement fragment queue it consumes.
        const DWORD* fr = reinterpret_cast<const DWORD*>(ebp);
        const int dx = static_cast<int>(fr[-0x58 / 4]);
        const int dy = static_cast<int>(fr[-0x54 / 4]);
        const DWORD since = now - *reinterpret_cast<const DWORD*>(mob + 0x468);
        const DWORD arr108 = mgr ? *reinterpret_cast<const DWORD*>(mgr + 0x108) : 0u;
        const DWORD cnt108 = arr108 ? (*reinterpret_cast<const DWORD*>(arr108 - 4) - 1u) : 0u;
        const DWORD obj = *reinterpret_cast<const DWORD*>(mob + 0x11c);
        const DWORD ai = obj ? (obj - 0xc) : 0u;
        const DWORD a18 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x18) : 0u;
        const DWORD a250 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x250) : 0u;
        const DWORD a38c = *reinterpret_cast<const DWORD*>(mob + 0x38c);
        const DWORD a1a0 = *reinterpret_cast<const DWORD*>(mob + 0x1a0);
        const DWORD a25c = *reinterpret_cast<const DWORD*>(mob + 0x25c);
        const DWORD a2b0 = *reinterpret_cast<const DWORD*>(mob + 0x2b0);
        // R307: chase pre-gate at 0x6679DA calls 0x508a95(mob+0x450, mob+0x458);
        // nonzero result skips the whole chase block, so log both + 0x16C timer.
        const DWORD a450 = *reinterpret_cast<const DWORD*>(mob + 0x450);
        const DWORD a458 = *reinterpret_cast<const DWORD*>(mob + 0x458);
        const DWORD a16c = *reinterpret_cast<const DWORD*>(mob + 0x16c);
        wsprintfA(line, "[R306] %s n=%lu mob=%08X tpl=%08X len=%ld dx=%ld dy=%ld since=%lu s130=%08X a234=%08X a240=%08X st528=%08X t52c=%02X c3c0=%08X ctl=%08X age=%lu mgr=%08X arr=%08X cnt=%lu ai=%08X a18=%lu a250=%lu a38c=%lu a1a0=%08X a25c=%lu a2b0=%lu a450=%08X a458=%08X a16c=%lu\r\n",
                  tag, g_r303ProbeCount[site], mob, tpl, moveLen, dx, dy, since,
                  s130, a234, a240, st528, t52c, c3c0, ctl,
                  static_cast<unsigned long>(now - ctlTick), mgr,
                  arr108, cnt108, ai, a18, a250, a38c, a1a0, a25c, a2b0,
                  a450, a458, a16c);
        OutputDebugStringA(line);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        OutputDebugStringA("[R306] mv probe EXCEPTION\r\n");
    }
}

// R306: @0x667CF2 = `cmp eax, 0x3e8` (5 bytes), the 1s gate in the same
// 0x6675A8 frame. Replay cmp after popad so EFLAGS are exact for the original
// `jl 0x667e40` at 0x667CFD; resume at 0x667CF7.
__declspec(naked) static void BossTickProbeCave(void) {
    __asm {
        pushad
        push ebx
        call BossCaveIsBoss
        add  esp, 4
        test eax, eax
        je   short r306_skip
        push 0
        push ebp
        push dword ptr [ebp-0x4c]
        push ebx
        call R306MoveProbe
        add  esp, 16
    r306_skip:
        popad
        cmp  eax, 03E8h
        mov  eax, 0667CF7h
        jmp  eax
    }
}

__declspec(naked) static void BossMoveProbeCave(void) {
    __asm {
        pushad
        push ebx
        call BossCaveIsBoss
        add  esp, 4
        test eax, eax
        je   short r303_skip
        push 1
        push ebp
        push dword ptr [ebp-0x4c]
        push ebx
        call R306MoveProbe
        add  esp, 16
    r303_skip:
        popad
        cmp  dword ptr [ebp-0x4c], edi
        jle  short r303_to_e40
        mov  eax, 0667D39h
        jmp  eax
    r303_to_e40:
        mov  eax, 0667E40h
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R309: deep chase-path probes. R308 proved 0x6679DA/0x6679F1/0x667A04 and
// the a250 gate at 0x66E380 are all hit every tick even under stun/freeze, and
// a250 is already non-zero during normal free movement, so that early-out is
// not the blocker. R309 instruments the remaining decision points inside
// 0x66E32D..0x66E62C and the 0x66B562 move gate (0x663922 -> [ai+0x18]):
//   4 0x66E38D  chase body entry (after a250 gate)
//   5 0x66E3DC  focus check 0x670c54(mob) (mob == [stage+0x68]?)
//   6 0x66E401  target lookup 0x678ecc -> target ptr
//   7 0x66E41C  0x66A517(type=1) result
//   8 0x66E555  0x66A517(type=2) result
//   9 0x66E5B9  0x66A517(type=0) result
//  10 0x66E62C  call 0x66B562(mob,1,target,0) args
//  11 0x66B565  0x663922(mob) move-enable result (= [ai+0x18])
// Also fixes the R308 v1 logging bug (post-pushad EAX is at [esp], not [esp+0x1C]).
// R308's BOSS-only bypass of the 0x66E380 a250 early-out is kept.
static DWORD g_r309IsBoss = 0;
static DWORD g_r309TmpMob = 0;
static unsigned long g_r309Mob[12] = { 0 };
static unsigned long g_r309Tick[12] = { 0 };
static unsigned long g_r309Cnt[12] = { 0 };
static const char* const g_r309Tag[12] = {
    "g450", "tpl", "chase", "g250", "E38D", "E3DC",
    "E401", "E41C", "E555", "E5B9", "E62C", "B565"
};

static void __cdecl R309Log(int site, DWORD mob, DWORD v1, DWORD v2, DWORD v3) {
    if (site < 0 || site >= 12 || !mob) return;
    if (!BossCaveIsBoss(mob)) return;
    const unsigned long now = GetTickCount();
    if (mob == g_r309Mob[site] && now - g_r309Tick[site] < 1000) return;
    g_r309Mob[site] = mob;
    g_r309Tick[site] = now;
    ++g_r309Cnt[site];
    char line[384];
    __try {
        const DWORD obj = *reinterpret_cast<const DWORD*>(mob + 0x11c);
        const DWORD ai = obj ? (obj - 0xc) : 0u;
        const DWORD a18 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x18) : 0u;
        const DWORD a250 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x250) : 0u;
        const DWORD a254 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x254) : 0u;
        const DWORD a258 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x258) : 0u;
        const DWORD a234 = *reinterpret_cast<const DWORD*>(mob + 0x234);
        const DWORD a240 = *reinterpret_cast<const DWORD*>(mob + 0x240);
        const DWORD a528 = *reinterpret_cast<const DWORD*>(mob + 0x528);
        const DWORD a38c = *reinterpret_cast<const DWORD*>(mob + 0x38c);
        const DWORD stage = *reinterpret_cast<const DWORD*>(0xbebfa4);
        const DWORD focus = stage ? *reinterpret_cast<const DWORD*>(stage + 0x68) : 0u;
        const DWORD fld98 = *reinterpret_cast<const DWORD*>(0xbebf98);
        wsprintfA(line,
            "[R309] %s n=%lu mob=%08X v1=%08X v2=%08X v3=%08X ai=%08X a18=%lu a250=%08X a254=%08X a258=%lu a234=%lu a240=%lu a528=%08X a38c=%lu focus=%08X fld98=%08X\r\n",
            g_r309Tag[site], g_r309Cnt[site], mob, v1, v2, v3, ai, a18, a250, a254, a258,
            a234, a240, a528, a38c, focus, fld98);
        OutputDebugStringA(line);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        OutputDebugStringA("[R309] probe EXCEPTION\r\n");
    }
}

// Replaces `call 0x508a95` at 0x6679DA (5 bytes). Args for 0x508a95 are
// already on the stack; EAX result is forwarded to 0x6679DF.
__declspec(naked) static void BossGate450Cave(void) {
    __asm {
        mov  eax, 0508A95h
        call eax
        pushad
        mov  edx, dword ptr [esp]
        push 0
        push 0
        push edx
        push ebx
        push 0
        call R309Log
        add  esp, 20
        popad
        push 06679DFh
        ret
    }
}

// Replaces `call 0x667569` at 0x6679F1 (5 bytes); ecx = mob on entry.
__declspec(naked) static void BossGate569Cave(void) {
    __asm {
        mov  eax, 0667569h
        call eax
        pushad
        mov  edx, dword ptr [esp]
        push 0
        push 0
        push edx
        push ebx
        push 1
        call R309Log
        add  esp, 20
        popad
        push 06679F6h
        ret
    }
}

// Replaces `call 0x66E32D` at 0x667A04 (5 bytes); ecx = mob on entry.
__declspec(naked) static void BossChaseEnterCave(void) {
    __asm {
        pushad
        push 0
        push 0
        push 0
        push ebx
        push 2
        call R309Log
        add  esp, 20
        popad
        mov  eax, 066E32Dh
        call eax
        push 0667A09h
        ret
    }
}

// Replaces `cmp [eax+0x250],0` at 0x66E380 (7 bytes). Non-BOSS replays the
// original cmp then jumps to the original `jne 0x66E631` at 0x66E387; BOSS
// falls through to 0x66E38D (same as if [ai+0x250] were 0).
__declspec(naked) static void BossChase250Cave(void) {
    __asm {
        pushad
        push ebx
        call BossCaveIsBoss
        add  esp, 4
        mov  dword ptr g_r309IsBoss, eax
        popad
        cmp  dword ptr g_r309IsBoss, 0
        je   short r309_250_nonboss
        pushad
        mov  edx, dword ptr [esp]
        push 0
        push 0
        push edx
        push ebx
        push 3
        call R309Log
        add  esp, 20
        popad
        mov  eax, 066E38Dh
        jmp  eax
    r309_250_nonboss:
        cmp  dword ptr [eax+0x250], 0
        mov  eax, 066E387h
        jmp  eax
    }
}

// Replaces `mov esi,[0xbebf98]` at 0x66E38D (6 bytes); chase body entry.
__declspec(naked) static void BossChaseEntryCave(void) {
    __asm {
        mov  esi, dword ptr [0xbebf98]
        pushad
        push 0
        push 0
        push 0
        push ebx
        push 4
        call R309Log
        add  esp, 20
        popad
        push 066E393h
        ret
    }
}

// Replaces `call 0x670c54` at 0x66E3DC (5 bytes); result = (mob==[stage+0x68]).
__declspec(naked) static void BossFocusCheckCave(void) {
    __asm {
        mov  eax, 0670C54h
        call eax
        pushad
        mov  edx, dword ptr [esp]
        push 0
        push 0
        push edx
        push ebx
        push 5
        call R309Log
        add  esp, 20
        popad
        push 066E3E1h
        ret
    }
}

// Replaces `call 0x678ecc` at 0x66E401 (5 bytes); target lookup result in EAX.
__declspec(naked) static void BossFindTargetCave(void) {
    __asm {
        mov  eax, 0678ECCh
        call eax
        pushad
        mov  edx, dword ptr [esp]
        push 0
        push 0
        push edx
        push ebx
        push 6
        call R309Log
        add  esp, 20
        popad
        push 066E406h
        ret
    }
}

// Replaces `call 0x66a517` at 0x66E41C (5 bytes); chase branch, type=1.
__declspec(naked) static void BossPick1Cave(void) {
    __asm {
        mov  dword ptr g_r309TmpMob, ecx
        mov  eax, 066A517h
        call eax
        pushad
        mov  edx, dword ptr [esp]
        push 0
        push 0
        push edx
        push dword ptr g_r309TmpMob
        push 7
        call R309Log
        add  esp, 20
        popad
        push 066E421h
        ret
    }
}

// Replaces `call 0x66a517` at 0x66E555 (5 bytes); focus branch, type=2.
__declspec(naked) static void BossPick2Cave(void) {
    __asm {
        mov  dword ptr g_r309TmpMob, ecx
        mov  eax, 066A517h
        call eax
        pushad
        mov  edx, dword ptr [esp]
        push 0
        push 0
        push edx
        push dword ptr g_r309TmpMob
        push 8
        call R309Log
        add  esp, 20
        popad
        push 066E55Ah
        ret
    }
}

// Replaces `call 0x66a517` at 0x66E5B9 (5 bytes); focus branch, type=0.
__declspec(naked) static void BossPick0Cave(void) {
    __asm {
        mov  dword ptr g_r309TmpMob, ecx
        mov  eax, 066A517h
        call eax
        pushad
        mov  edx, dword ptr [esp]
        push 0
        push 0
        push edx
        push dword ptr g_r309TmpMob
        push 9
        call R309Log
        add  esp, 20
        popad
        push 066E5BEh
        ret
    }
}

// Replaces `call 0x66B562` at 0x66E62C (5 bytes); logs (mob, target, opt, 0).
__declspec(naked) static void BossMoveExecCave(void) {
    __asm {
        mov  eax, ecx
        push dword ptr [esp+8]
        push dword ptr [esp+8]
        push dword ptr [esp+8]
        push eax
        push 10
        call R309Log
        add  esp, 20
        mov  eax, 066B562h
        call eax
        mov  eax, 066E631h
        jmp  eax
    }
}

// Replaces `call 0x663922` at 0x66B565 (5 bytes); move-enable result in EAX.
__declspec(naked) static void BossMoveGateCave(void) {
    __asm {
        mov  eax, 0663922h
        call eax
        pushad
        mov  edx, dword ptr [esp+1Ch]
        mov  ecx, dword ptr [esp+24h]
        push 0
        push ecx
        push edx
        push esi
        push 11
        call R309Log
        add  esp, 20
        popad
        push 066B56Ah
        ret
    }
}

// ---------------------------------------------------------------------------
// R310: controlled-BOSS walk-path probes. R309 showed 0x66E32D returns at the
// focus gate (0x66E35A, focus == 0) in both free and controlled segments, so
// the chase chain 0x66E38D..0x66E62C is never reached and is not the walk
// source. The only native 0xBC MOVE_LIFE builder from the AI tick is the
// arg1 < 0 path of 0x66B6FC (0x66BB8E -> 0x66BC67), reached via the wander
// branch 0x668458 -> 0x6684FC (esi gate) -> 0x6685AC. R310 taps that chain.
//   0 0x66845D  call 0x66e9f7   wander branch taken (EAX result in v1)
//   1 0x6684FC  esi gate value before 0x6644f3 (-1 means "may wander/move")
//   2 0x6685AC  call 0x66b6fc with arg1 = -1 (move request)
//   3 0x66BB90  0x66B6FC arg1<0 branch entered (v1=arg1, v2=[ebp-0x10])
//   4 0x66BC67  push 0xBC (MOVE_LIFE packet being built)
static unsigned long g_r310Mob[5] = { 0 };
static unsigned long g_r310Tick[5] = { 0 };
static unsigned long g_r310Cnt[5] = { 0 };
static const char* const g_r310Tag[5] = {
    "W458", "W4FC", "W5AC", "WBB8E", "WBC"
};

static void __cdecl R310Log(int site, DWORD mob, DWORD v1, DWORD v2, DWORD v3) {
    if (site < 0 || site >= 5 || !mob) return;
    if (!BossCaveIsBoss(mob)) return;
    const unsigned long now = GetTickCount();
    if (mob == g_r310Mob[site] && now - g_r310Tick[site] < 500) return;
    g_r310Mob[site] = mob;
    g_r310Tick[site] = now;
    ++g_r310Cnt[site];
    char line[384];
    __try {
        const DWORD obj = *reinterpret_cast<const DWORD*>(mob + 0x11c);
        const DWORD ai = obj ? (obj - 0xc) : 0u;
        const DWORD a18 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x18) : 0u;
        const DWORD a250 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x250) : 0u;
        const DWORD a254 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x254) : 0u;
        const DWORD a234 = *reinterpret_cast<const DWORD*>(mob + 0x234);
        const DWORD a240 = *reinterpret_cast<const DWORD*>(mob + 0x240);
        const DWORD a528 = *reinterpret_cast<const DWORD*>(mob + 0x528);
        const DWORD a334 = *reinterpret_cast<const DWORD*>(mob + 0x334);
        const DWORD a524 = *reinterpret_cast<const DWORD*>(mob + 0x524);
        const DWORD a538 = *reinterpret_cast<const DWORD*>(mob + 0x538);
        const DWORD a2a4 = *reinterpret_cast<const DWORD*>(mob + 0x2a4);
        const DWORD obj118 = *reinterpret_cast<const DWORD*>(mob + 0x118);
        const DWORD a110 = obj118 ? *reinterpret_cast<const DWORD*>(obj118 - 0xc + 0x110) : 0u;
        wsprintfA(line,
            "[R310] %s n=%lu mob=%08X v1=%08X v2=%08X v3=%08X ai=%08X a18=%lu a250=%08X a254=%08X a234=%lu a240=%lu a528=%08X a334=%lu a524=%lu a538=%08X a2a4=%lu a110=%08X\r\n",
            g_r310Tag[site], g_r310Cnt[site], mob, v1, v2, v3, ai,
            a18, a250, a254, a234, a240, a528, a334, a524, a538, a2a4, a110);
        OutputDebugStringA(line);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        OutputDebugStringA("[R310] probe EXCEPTION\r\n");
    }
}

// @0x66845D replaces `call 0x66e9f7` (5 bytes); thiscall + 1 stack arg.
__declspec(naked) static void BossWalk458Cave(void) {
    __asm {
        pushad
        push 0
        push 0
        push 0
        push ebx
        push 0
        call R310Log
        add  esp, 20
        popad
        push 0668462h
        mov  eax, 066E9F7h
        jmp  eax
    }
}

// @0x6684FC replaces `call 0x6644f3` (5 bytes); esi already holds the gate
// value (-1 => wander allowed) right before the call.
__declspec(naked) static void BossWalk4FCCave(void) {
    __asm {
        pushad
        mov  edx, dword ptr [esp+4]
        push 0
        push 0
        push edx
        push ebx
        push 1
        call R310Log
        add  esp, 20
        popad
        push 0668501h
        mov  eax, 06644F3h
        jmp  eax
    }
}

// @0x6685AC replaces `call 0x66b6fc` (5 bytes); arg1 = -1 already pushed.
__declspec(naked) static void BossWalk5ACCave(void) {
    __asm {
        pushad
        push 0
        push 0
        push 0FFFFFFFFh
        push ebx
        push 2
        call R310Log
        add  esp, 20
        popad
        push 06685B1h
        mov  eax, 066B6FCh
        jmp  eax
    }
}

// @0x66BB90 replaces `call 0x66379d` (5 bytes) inside 0x66B6FC arg1<0 branch.
__declspec(naked) static void BossWalkBBCave(void) {
    __asm {
        pushad
        mov  edx, dword ptr [ebp-010h]
        mov  eax, dword ptr [ebp+8]
        push edx
        push 0
        push eax
        push ebx
        push 3
        call R310Log
        add  esp, 20
        popad
        push 066BB95h
        mov  eax, 066379Dh
        jmp  eax
    }
}

// @0x66BC67 replaces `push 0xbc` (5 bytes) right before packet ctor.
__declspec(naked) static void BossWalkBCCave(void) {
    __asm {
        pushad
        push 0
        push 0
        push 0BCh
        push ebx
        push 4
        call R310Log
        add  esp, 20
        popad
        push 0BCh
        mov  eax, 066BC6Ch
        jmp  eax
    }
}

// ---------------------------------------------------------------------------
// R311: AI movement-state control gates. R310 showed the BOSS walk request
// still fires under STUN/FREEZE (W458/W4FC/W5AC/WBB8E/WBC + server raw=-1),
// yet the boss does not move: the AI's own per-frame state machine
// (vtable+0x38 -> 0x9BC8B2, vtable+0x28 -> 0x9BCA2A, and 0x9BE403 called from
// 0x66B6FC) re-checks mob+0x234/+0x240 and aborts path following. R311 extends
// R301's read-side bypass to those 4 blocks (8 cmp sites): BOSS sees
// +0x234/+0x240 as 0 (same policy as R301); non-BOSS replays the exact original
// cmp and jumps back to the original jne. Nothing in CMob is written.
static unsigned long g_r311Tick[8] = { 0 };
static unsigned long g_r311Cnt[8] = { 0 };

static int __cdecl R311Bypass(int id, DWORD mob) {
    if (!g_bossNativeAiUnderControl || !mob) return 0;
    if (!BossCaveIsBoss(mob)) return 0;
    const unsigned long now = GetTickCount();
    if (id >= 0 && id < 8 && now - g_r311Tick[id] >= 1000ul) {
        g_r311Tick[id] = now;
        ++g_r311Cnt[id];
        char line[256];
        __try {
            const DWORD obj = *reinterpret_cast<const DWORD*>(mob + 0x11c);
            const DWORD ai = obj ? (obj - 0xc) : 0u;
            const DWORD s248 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x248) : 0u;
            const DWORD s480 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x480) : 0u;
            const DWORD s4ac = ai ? *reinterpret_cast<const DWORD*>(ai + 0x4ac) : 0u;
            const DWORD s4b0 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x4b0) : 0u;
            const DWORD s4b4 = ai ? *reinterpret_cast<const DWORD*>(ai + 0x4b4) : 0u;
            wsprintfA(line,
                "[R311] byp id=%d n=%lu mob=%08X a234=%lu a240=%lu a2b0=%lu ai=%08X s248=%lu s480=%lu s4ac=%lu s4b0=%lu s4b4=%lu\r\n",
                id, g_r311Cnt[id], mob,
                *reinterpret_cast<const DWORD*>(mob + 0x234),
                *reinterpret_cast<const DWORD*>(mob + 0x240),
                *reinterpret_cast<const DWORD*>(mob + 0x2b0),
                ai, s248, s480, s4ac, s4b0, s4b4);
            OutputDebugStringA(line);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            OutputDebugStringA("[R311] probe EXCEPTION\r\n");
        }
    }
    return 1;
}

// @0x9BC8E5 cmp dword ptr [eax+0x234], edi (6 bytes)
__declspec(naked) static void BossAiGate0Cave(void) {
    __asm {
        pushad
        push eax
        push 0
        call R311Bypass
        add  esp, 8
        test eax, eax
        popad
        jne  short r311_allow0
        cmp  dword ptr [eax+0x234], edi
        push 09BC8EBh
        ret
    r311_allow0:
        push 09BC8F1h
        ret
    }
}

// @0x9BC8F1 cmp dword ptr [eax+0x240], edi (6 bytes)
__declspec(naked) static void BossAiGate1Cave(void) {
    __asm {
        pushad
        push eax
        push 1
        call R311Bypass
        add  esp, 8
        test eax, eax
        popad
        jne  short r311_allow1
        cmp  dword ptr [eax+0x240], edi
        push 09BC8F7h
        ret
    r311_allow1:
        push 09BC8FDh
        ret
    }
}

// @0x9BCA58 cmp dword ptr [eax+0x234], edi (6 bytes)
__declspec(naked) static void BossAiGate2Cave(void) {
    __asm {
        pushad
        push eax
        push 2
        call R311Bypass
        add  esp, 8
        test eax, eax
        popad
        jne  short r311_allow2
        cmp  dword ptr [eax+0x234], edi
        push 09BCA5Eh
        ret
    r311_allow2:
        push 09BCA60h
        ret
    }
}

// @0x9BCA60 cmp dword ptr [eax+0x240], edi (6 bytes)
__declspec(naked) static void BossAiGate3Cave(void) {
    __asm {
        pushad
        push eax
        push 3
        call R311Bypass
        add  esp, 8
        test eax, eax
        popad
        jne  short r311_allow3
        cmp  dword ptr [eax+0x240], edi
        push 09BCA66h
        ret
    r311_allow3:
        push 09BCA68h
        ret
    }
}

// @0x9BE457 cmp dword ptr [eax+0x234], ebx (6 bytes)
__declspec(naked) static void BossAiGate4Cave(void) {
    __asm {
        pushad
        push eax
        push 4
        call R311Bypass
        add  esp, 8
        test eax, eax
        popad
        jne  short r311_allow4
        cmp  dword ptr [eax+0x234], ebx
        push 09BE45Dh
        ret
    r311_allow4:
        push 09BE45Fh
        ret
    }
}

// @0x9BE45F cmp dword ptr [eax+0x240], ebx (6 bytes)
__declspec(naked) static void BossAiGate5Cave(void) {
    __asm {
        pushad
        push eax
        push 5
        call R311Bypass
        add  esp, 8
        test eax, eax
        popad
        jne  short r311_allow5
        cmp  dword ptr [eax+0x240], ebx
        push 09BE465h
        ret
    r311_allow5:
        push 09BE467h
        ret
    }
}

// @0x9BE4E9 cmp dword ptr [eax+0x234], ebx (6 bytes)
__declspec(naked) static void BossAiGate6Cave(void) {
    __asm {
        pushad
        push eax
        push 6
        call R311Bypass
        add  esp, 8
        test eax, eax
        popad
        jne  short r311_allow6
        cmp  dword ptr [eax+0x234], ebx
        push 09BE4EFh
        ret
    r311_allow6:
        push 09BE4F5h
        ret
    }
}

// @0x9BE4F5 cmp dword ptr [eax+0x240], ebx (6 bytes)
__declspec(naked) static void BossAiGate7Cave(void) {
    __asm {
        pushad
        push eax
        push 7
        call R311Bypass
        add  esp, 8
        test eax, eax
        popad
        jne  short r311_allow7
        cmp  dword ptr [eax+0x240], ebx
        push 09BE4FBh
        ret
    r311_allow7:
        push 09BE501h
        ret
    }
}

// R247 diagnostic tap: COutPacket ctor 0x6EC9CE takes the opcode as arg1.
// Every MOVE_LIFE (0xBC) packet must pass here. Logging the caller's return
// address tells whether all 0xBC traffic comes from 0x66B6FC or whether a
// second builder exists (R246: 8130100 raw=12/-1 never hit 0x66B6FC but the
// server kept receiving them).
static unsigned long g_bcCtorHits = 0;

static void LogBcCtor(DWORD ret, DWORD ctorThis) {
    const unsigned long n = ++g_bcCtorHits;
    if (n <= 200) {
        char line[144];
        wsprintfA(line, "[BC-CTOR] ret=%08X this=%08X n=%lu\r\n", ret, ctorThis, n);
        OutputDebugStringA(line);
    }
}

extern "C" __declspec(naked) void BcCtorCave(void) {
    __asm {
        pushad
        mov  eax, [esp+24h]            ; ctor arg1 = opcode
        cmp  eax, 0BCh
        jne  skip
        mov  edx, [esp+20h]            ; caller return address
        push ecx                       ; cdecl arg2 = ctor this
        push edx                       ; cdecl arg1 = return address
        call LogBcCtor
        add  esp, 8
    skip:
        popad
        mov  eax, 0AABB1Fh             ; original first instruction
        mov  edx, 0A60B98h
        call edx
        mov  eax, 06EC9D8h
        jmp  eax                       ; resume right after the 5 patched bytes
    }
}

extern int g_fireDotTint;  // R277: defined in dllmain.cpp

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

// R243e diag switches: genFallback=1 allows the 0x668AAD fallback call for a
// BOSS whose stored decision is invalid; bcTap=1 arms the 0x6EC9CE tap.
void SetBossAttackIntentOpts(int genFallback, int bcTap, int nativePick, int forceRaw, int allowNoState, int probeModes, int gate234, int calm, int rejectBadArg3, int gate240) {
    g_bossAttackIntentGenFallback = (genFallback != 0) ? 1 : 0;
    g_bossAttackIntentBcTap = (bcTap != 0) ? 1 : 0;
    g_bossAttackIntentNativePick = (nativePick != 0) ? 1 : 0;
    g_bossAttackIntentForceRaw = forceRaw;
    g_bossAttackIntentAllowNoState = (allowNoState != 0) ? 1 : 0;
    g_bossAttackIntentProbeModes = (probeModes != 0) ? 1 : 0;
    g_bossAttackIntentGate234 = (gate234 != 0) ? 1 : 0;
    g_bossAttackIntentCalm = (calm != 0) ? 1 : 0;
    g_bossAttackIntentRejectBadArg3 = (rejectBadArg3 != 0) ? 1 : 0;
    g_bossAttackIntentGate240 = (gate240 != 0) ? 1 : 0;
}

bool InstallMobAttackIntent(int on) {
    g_bossAttackIntentEnabled = (on != 0) ? 1 : 0;
    char line[192];
    wsprintfA(line, "[D-RAW] install on=%d site=6685A8 gen=%d bctap=%d pick=%d fr=%d nost=%d pmodes=%d g234=%d calm=%d bad3=%d g240=%d\r\n",
              g_bossAttackIntentEnabled, g_bossAttackIntentGenFallback,
              g_bossAttackIntentBcTap, g_bossAttackIntentNativePick,
              g_bossAttackIntentForceRaw, g_bossAttackIntentAllowNoState,
              g_bossAttackIntentProbeModes, g_bossAttackIntentGate234,
              g_bossAttackIntentCalm, g_bossAttackIntentRejectBadArg3,
              g_bossAttackIntentGate240);
    OutputDebugStringA(line);
    if (!g_bossAttackIntentEnabled) return true;      // strict native baseline

    // Refuse to arm on a different exe/build instead of corrupting code.
    static const unsigned char expect[9] = {
        0x6A, 0xFF, 0x8B, 0xCB, 0xE8, 0x4B, 0x31, 0x00, 0x00
    };
    const unsigned char* p = reinterpret_cast<const unsigned char*>(0x6685A8);
    for (int i = 0; i < 9; ++i) {
        if (p[i] != expect[i]) {
            wsprintfA(line, "[D-RAW] MISMATCH @6685A8 i=%d got=%02X\r\n",
                      i, static_cast<unsigned>(p[i]));
            OutputDebugStringA(line);
            g_bossAttackIntentEnabled = 0;
            return false;
        }
    }
    Memory::CodeCave(reinterpret_cast<void*>(&MobAttackIntentCave), 0x6685A8, 9);
    const unsigned char first = *reinterpret_cast<const unsigned char*>(0x6685A8);
    const bool ok = (first == 0xE9);
    wsprintfA(line, "[D-RAW] cave %s @6685A8 first=%02X\r\n",
              ok ? "armed" : "FAILED", static_cast<unsigned>(first));
    OutputDebugStringA(line);

    // r243c: also tap the MOVE_LIFE builder entry (same switch).
    static const unsigned char expectMl[5] = { 0xB8, 0x64, 0x1A, 0xAA, 0x00 };
    const unsigned char* q = reinterpret_cast<const unsigned char*>(0x66B6FC);
    bool mlok = true;
    for (int i = 0; i < 5; ++i) {
        if (q[i] != expectMl[i]) { mlok = false; break; }
    }
    if (mlok) {
        Memory::CodeCave(reinterpret_cast<void*>(&MoveLifeEntryCave), 0x66B6FC, 5);
        mlok = (*reinterpret_cast<const unsigned char*>(0x66B6FC) == 0xE9);
    }
    wsprintfA(line, "[D-RAW] movelife tap %s @66B6FC\r\n", mlok ? "armed" : "FAILED");
    OutputDebugStringA(line);

    // R253: tick hook on the 0x6685B1 join point of the controlled branch.
    static const unsigned char expectJoin[5] = { 0x57, 0x8B, 0xCB, 0xE8, 0x57 };
    const unsigned char* j = reinterpret_cast<const unsigned char*>(0x6685B1);
    bool jok = true;
    for (int i = 0; i < 5; ++i) {
        if (j[i] != expectJoin[i]) { jok = false; break; }
    }
    if (jok) {
        Memory::CodeCave(reinterpret_cast<void*>(&MobTickCave), 0x6685B1, 5);
        jok = (*reinterpret_cast<const unsigned char*>(0x6685B1) == 0xE9);
    }
    wsprintfA(line, "[D-RAW] mobtick tap %s @6685B1\r\n", jok ? "armed" : "FAILED");
    OutputDebugStringA(line);

    // r243d: tap the packet ctor for opcode 0xBC to catch alternate builders.
    // r243e: OFF by default (bossAttackIntentBcTap=0) - the r243d session died
    // before any [BC-CTOR] line, so re-arm it only on demand.
    if (g_bossAttackIntentBcTap) {
        static const unsigned char expectCtor[5] = { 0xB8, 0x1F, 0xBB, 0xAA, 0x00 };
        const unsigned char* r = reinterpret_cast<const unsigned char*>(0x6EC9CE);
        bool ctok = true;
        for (int i = 0; i < 5; ++i) {
            if (r[i] != expectCtor[i]) { ctok = false; break; }
        }
        if (ctok) {
            Memory::CodeCave(reinterpret_cast<void*>(&BcCtorCave), 0x6EC9CE, 5);
            ctok = (*reinterpret_cast<const unsigned char*>(0x6EC9CE) == 0xE9);
        }
        wsprintfA(line, "[D-RAW] bc ctor tap %s @6EC9CE\r\n", ctok ? "armed" : "FAILED");
        OutputDebugStringA(line);
    } else {
        OutputDebugStringA("[D-RAW] bc ctor tap off @6EC9CE\r\n");
    }

    if (!ok) g_bossAttackIntentEnabled = 0;
    return ok;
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

// ---------------------------------------------------------------------------
// R273 extra switches: unified cadence is handled inside MobAttackIntentCave;
// these two caves handle FREEZE animation suppression and phoenix weakness.
static int g_bossFreezeAnimFix = 0;
// R275: -1 = probe only; >=0 = skip the type-0xA hit record for BOSS when
// the observed subtype byte [ebp+0x18] equals this value (FREEZE observes 0).
static int g_bossFreezeAnimType = -1;
static unsigned int g_bossFreezeAnimLogTick = 0;
// R287: r286a proved gate240 releases BOSS skill/attack sends, but the frozen
// pose and the missing hit/skill animations remain.  0x671B71/0x672111 FREEZE
// key (0xbef8f0) and the per-frame 0x66E62C both call 0x66B562, which checks
// 0x663922 ([([mob+0x11C]-0xC)+0x18]) and when nonzero calls 0x9BBD88(obj,0,0,0)
// (clears the motion target every frame) plus 0x6642B0 (rebuilds the [mob+0x508]
// freeze effect object).  When this is 1, BOSS returns 0 from the 0x663922
// probe so 0x66B562 does nothing for it (status bits/tint untouched).
static int g_bossFreezeVisualSkip = 0;
static unsigned int g_bossFreezeFxLogTick = 0;
// R287 second half: 0x6642B0 rebuilds the [mob+0x508] freeze effect object and
// is also called directly from the 0xbefa50 key branches (0x671CD5 / 0x672235)
// and 0x66FB1E / 0x66D819 / 0x6628BC, bypassing 0x66B562.  Skip the whole
// function for BOSS when this is 1 (no prolog -> plain ret; no stack args).
static int g_bossFreezeEffectSkip = 0;
static unsigned int g_bossFreezeFx2LogTick = 0;
// R290: 1 = while status update runs for BOSS, clear the freeze counters
// (+0x240) and the freeze-visual flag (+0x528/+0x52c) so the native status
// queue (0x668397 gate) and all +0x240 gates see an unfrozen BOSS.
static int g_bossFreezePoseClear = 0;
// R291: 1 = skip the status-apply "pose lock" block for BOSS (0x67205F inside
// 0x671B71: writeFused(mob+0x3C0, 0x24) + 0x664990 SetAnim when +0x388==0 &&
// +0x38C==0). With +0x3C0 stuck at 0x24 (or any value > -1), 0x6644F3/0x664CE0
// keep using the override action and 0x6644F3 skips 0x664990 forever => the
// mob keeps the frozen pose. Skipping leaves +0x3C0 untouched so the normal
// animation selection runs again. Probe logs `[R291] setanim` / `statanim`.
static int g_bossStatusAnimGate = 0;
static unsigned long g_r291StatAnimLogTick = 0;
static unsigned long g_r291SetAnimLogTick = 0;
// R292: 1 = skip the local wander action generator for BOSS (0x6684B0 inside
// 0x668458): every tick it writes fused +0x3C0 = 6 + tick%[tpl+0x220] (=6 for
// BOSS, tpl+0x220==1) and calls 0x664990 SetAnim, resetting the move animation
// to frame 0 every tick (=> frozen idle pose) and keeping +0x3C0 busy so the
// 450ms busy-reset fires constantly. When skipping, clear a stale 6..8
// override to -1 with the native writer and call SetAnim once so 0x6644F3
// falls back to +0x3B4 (stand, d3b4=3) and plays its normal animation.
static int g_bossIdleAnimFix = 0;
static unsigned long g_r292IdleAnimLogTick = 0;
static int g_phoenixWeakFix = 0;
static unsigned int g_phoenixSlotFire = 0x14;  // 2121003 -> poison (default)
static unsigned int g_phoenixSlotIce = 0x10;   // 2221003 -> lightning (default)
// R274: sticky phoenix weakness. Native 0x78C7E8 (memset 0x20 at [mob+0x1A4])
// runs on every non-phoenix status packet (poison tick refresh, stun, freeze),
// wiping the 6 element slots and killing phoenix weakness mid-debuff. Remember
// the active phoenix slot/expiry and restore it after that memset.
static int g_phoenixStickyFix = 0;
static unsigned long g_phoenixStickyMs = 500ul;
// R278: fire phoenix (2121003 -> BURNED folded to POISON on the wire) shares the
// single POISON status slot on the client with poison-mist DOT refreshes, so the
// 0x66F193 tick stops seeing 2121003 while mist is up (its status entry is
// replaced). Keep the fire weakness for the real debuff lifetime instead
// (server debuffTime for 2121003 = 10s). Ice (FREEZE 2221003) keeps tick liveness.
static unsigned long g_phoenixFireMs = 10000ul;
// R277: phoenix weakness now follows the tint's real lifetime. 0x66F193 is
// evaluated from the mob's DOT/status display pass every frame with the
// selected status skillId, so a live phoenix entry is refreshed here each
// frame; when the tint stops showing it, the restore is dropped and the slot
// is put back to its template value within the grace window (not 30s).
struct PhoenixLiveEntry {
    unsigned int base;
    unsigned int slot;
    unsigned long lastSeen;
    int active;
    int timed;              // R278: 1 = expireAt-based (fire phoenix)
    unsigned long expireAt; // R278: absolute GetTickCount() deadline for timed entries
};
static PhoenixLiveEntry g_phoenixLive[8];
static unsigned long g_phoenixLogTick = 0;
static unsigned long g_phoenixClearLogTick = 0;
static unsigned long g_phoenixTickLogTick = 0;
static unsigned long g_phoenixStaleLogTick = 0;

// R276: the 0x66F193 hook in dllmain (FireDotTint) also lived at this site;
// r276a overwrote it and killed the orange tint for Flame Arrow / Meteor.
// We own the site now, so replay the same 14-ID orange redirect here under the
// same config key (fireDotTint=1).
static int IsFireDotTintId(int sid) {
    switch (sid) {
    case 1211003: case 1211004: case 2101004: case 2111002:
    case 2121007: case 2221005: case 3111003: case 3121006:
    case 12001004: case 12101002: case 12101006:
    case 12111003: case 12111004: case 12111006:
        return 1;
    default:
        return 0;
    }
}

static unsigned long PwLivenessGrace() {
    unsigned long ms = g_phoenixStickyMs;
    if (ms < 100ul) ms = 100ul;
    if (ms > 1000ul) ms = 1000ul;
    return ms;
}

static PhoenixLiveEntry* PwFindLive(unsigned int base) {
    for (int i = 0; i < 8; ++i) {
        if (base != 0 && g_phoenixLive[i].base == base) return &g_phoenixLive[i];
    }
    return 0;
}

static PhoenixLiveEntry* PwFindOrCreateLive(unsigned int base) {
    PhoenixLiveEntry* e = PwFindLive(base);
    if (e) return e;
    int oldest = 0;
    for (int i = 0; i < 8; ++i) {
        if (g_phoenixLive[i].base == 0) { oldest = i; break; }
        if (g_phoenixLive[i].lastSeen < g_phoenixLive[oldest].lastSeen) oldest = i;
    }
    e = &g_phoenixLive[oldest];
    e->base = base;
    e->slot = 0;
    e->lastSeen = 0;
    e->active = 0;
    e->timed = 0;
    e->expireAt = 0;
    return e;
}

static unsigned int PwTemplateSlotValue(unsigned int base, unsigned int slot) {
    unsigned int val = 0;
    __try {
        unsigned int mob = base - 0x1A0;
        unsigned int tpl = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        if (*reinterpret_cast<const unsigned int*>(mob + 0x2A4) != 0 &&
            *reinterpret_cast<const unsigned int*>(mob + 0x18C) != 0) {
            tpl = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        }
        if (tpl != 0 && slot >= 8u && slot <= 0x1Cu) {
            val = *reinterpret_cast<const unsigned int*>(tpl + 0x114 + slot);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        val = 0;
    }
    return val;
}

static void PwExpireStale(unsigned int base) {
    const unsigned long now = GetTickCount();
    const unsigned long grace = PwLivenessGrace();
    for (int i = 0; i < 8; ++i) {
        PhoenixLiveEntry& e = g_phoenixLive[i];
        if (!e.active || e.base != base) continue;
        if (e.timed) {
            if (now < e.expireAt) continue;
        } else {
            if ((now - e.lastSeen) <= grace) continue;
        }
        unsigned int val = PwTemplateSlotValue(e.base, e.slot);
        __try {
            *reinterpret_cast<unsigned int*>(e.base + e.slot) = val;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        if (g_bossAttackIntentDiag && now - g_phoenixStaleLogTick >= 1000ul) {
            g_phoenixStaleLogTick = now;
            char line[160];
            wsprintfA(line, "[PHOENIX] stale base=%08X slot=%u restore=%u age=%lu timed=%d\r\n",
                      e.base, e.slot, val, static_cast<unsigned long>(now - e.lastSeen), e.timed);
            OutputDebugStringA(line);
        }
        e.active = 0;
        e.timed = 0;
        e.expireAt = 0;
    }
}

void SetBossExtraOpts(int unifiedCd, int freezeAnimFix, int freezeAnimType,
                      int phoenixWeakFix, int phoenixSlotFire, int phoenixSlotIce,
                      int phoenixStickyFix, int phoenixStickyMs, int phoenixFireMs,
                      int actionUnstickMs, int freezeVisualSkip,
                      int freezeEffectSkip, int freezePoseClear,
                      int statusAnimGate, int idleAnimFix, int nativeAtkGate,
                      int fxDedupe, int fxDedupeMs,
                      int freezeTintHold, int freezeTintHoldMs,
                      int nativeAiUnderControl) {
    g_bossNativeAiUnderControl = (nativeAiUnderControl != 0) ? 1 : 0;
    g_bossFxDedupe = (fxDedupe != 0) ? 1 : 0;
    g_bossFxDedupeMs = (fxDedupeMs > 0) ? fxDedupeMs : 400;
    g_bossFreezeTintHold = (freezeTintHold != 0) ? 1 : 0;
    g_bossFreezeTintHoldMs = (freezeTintHoldMs > 0) ? freezeTintHoldMs : 600;
    g_bossActionUnstickMs = (actionUnstickMs > 0) ? actionUnstickMs : 0;
    g_bossFreezeVisualSkip = (freezeVisualSkip != 0) ? 1 : 0;
    g_bossFreezeEffectSkip = freezeEffectSkip;
    g_bossFreezePoseClear = (freezePoseClear != 0) ? 1 : 0;
    g_bossStatusAnimGate = (statusAnimGate != 0) ? 1 : 0;
    g_bossIdleAnimFix = (idleAnimFix != 0) ? 1 : 0;
    g_bossNativeAtkGate = (nativeAtkGate != 0) ? 1 : 0;
    g_bossAttackIntentUnifiedCd = (unifiedCd != 0) ? 1 : 0;
    g_bossFreezeAnimFix = (freezeAnimFix != 0) ? 1 : 0;
    g_bossFreezeAnimType = freezeAnimType;
    g_phoenixWeakFix = (phoenixWeakFix != 0) ? 1 : 0;
    g_phoenixStickyFix = (phoenixStickyFix != 0) ? 1 : 0;
    g_phoenixStickyMs = (phoenixStickyMs > 0) ? static_cast<unsigned long>(phoenixStickyMs) : 500ul;
    g_phoenixFireMs = (phoenixFireMs >= 1000) ? static_cast<unsigned long>(phoenixFireMs) : 10000ul;
    // Valid slots in the 6-slot element table at [mob+0x1A0]+0x08..0x1C.
    g_phoenixSlotFire = (phoenixSlotFire == 0x08 || phoenixSlotFire == 0x0C ||
                         phoenixSlotFire == 0x10 || phoenixSlotFire == 0x14 ||
                         phoenixSlotFire == 0x18 || phoenixSlotFire == 0x1C)
                        ? static_cast<unsigned int>(phoenixSlotFire) : 0x14u;
    g_phoenixSlotIce = (phoenixSlotIce == 0x08 || phoenixSlotIce == 0x0C ||
                        phoenixSlotIce == 0x10 || phoenixSlotIce == 0x14 ||
                        phoenixSlotIce == 0x18 || phoenixSlotIce == 0x1C)
                       ? static_cast<unsigned int>(phoenixSlotIce) : 0x10u;
}

// R276: the real boss template can live in either CMob+0x188 or +0x18C. The
// r273-r275 version only fell back to +0x18C when +0x188 decoded to 0; when
// +0x188 pointed at another valid template (non-boss id) it returned false and
// the FREEZE skip never fired. Mirror DecideBossAttackIntentRaw: test both.
// R276: the real boss template can live in either CMob+0x188 or +0x18C; the
// old FaIsBoss tested +0x18C only when +0x188 decoded to 0. FaShouldSkip below
// mirrors DecideBossAttackIntentRaw (test both) and logs both template ids.

// R276: single probe + decision entry. Logs every branch (boss/noboss/skip)
// so "no [F-ANIM] at all" vs "boss=0" vs "type mismatch" is distinguishable.
static int __cdecl FaShouldSkip(DWORD mob, int type, int site) {
    const unsigned long now = GetTickCount();
    unsigned int tplA = 0, tplB = 0, idA = 0, idB = 0;
    unsigned int f528 = 0, f52c = 0, a4c4 = 0;
    int isBoss = 0;
    __try {
        tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        idA = tplA ? DecodeTplIdPtr(tplA) : 0u;
        idB = tplB ? DecodeTplIdPtr(tplB) : 0u;
        isBoss = (IsBossMobId(idA) || IsBossMobId(idB)) ? 1 : 0;
        f528 = *reinterpret_cast<const unsigned int*>(mob + 0x528);
        f52c = *reinterpret_cast<const unsigned char*>(mob + 0x52C);
        a4c4 = *reinterpret_cast<const unsigned int*>(mob + 0x4C4);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        isBoss = 0;
    }
    if (!g_bossFreezeAnimFix) return 0;
    const int skip = (isBoss && g_bossFreezeAnimType >= 0 &&
                      type == g_bossFreezeAnimType) ? 1 : 0;
    if (now - g_bossFreezeAnimLogTick >= 500ul) {
        g_bossFreezeAnimLogTick = now;
        char line[300];
        wsprintfA(line, "[F-ANIM] %s mob=%08X type=%d want=%d site=%d f528=%u f52c=%u a4c4=%u tplA=%08X tplB=%08X idA=%u idB=%u\r\n",
                  skip ? "skip" : (isBoss ? "boss" : "noboss"),
                  mob, type, static_cast<int>(g_bossFreezeAnimType), site,
                  f528, f52c, a4c4, tplA, tplB, idA, idB);
        OutputDebugStringA(line);
    }
    return skip;
}

// 0x6720E3: mov ecx,[ebx+0x11C]; push [ebp+0x18]; ... call 0x68AD7F (type 0xA).
// STUN enters the earlier 0x6720C3 branch (writes +0x528/+0x52c and jumps
// 0x672100, skipping 0x68AD7F) and plays attack animations; FREEZE reaches
// 0x6720E3 and gets its attack animation replaced by the type-0xA hit record.
// With bossFreezeAnimType set to the observed FREEZE type byte, skip that record
// for BOSS only, leaving +0x528/+0x52c and the status packet untouched.
__declspec(naked) static void FreezeAnimCave(void) {
    __asm {
        push eax
        push ecx
        push edx
        movzx eax, byte ptr [ebp+0x18]
        push 1
        push eax
        push ebx
        call FaShouldSkip
        add esp, 12
        test eax, eax
        pop edx
        pop ecx
        pop eax
        jne short fa_skip
        mov ecx, dword ptr [ebx+0x11C]
        mov eax, 0x6720E9
        jmp eax
    fa_skip:
        mov eax, 0x672100
        jmp eax
    }
}

// R280: two more writers of the type-0xA FREEZE pose record (0x68AD7F):
//  - 0x672287 inside 0x672111 (after 0x78C803 sees FREEZE in the status copy)
//  - 0x66D70B inside 0x66D6D4 (flushes deferred FREEZE +0x528/+0x52c)
// Neither was gated by FreezeAnimCave (only 0x6720FB was), so a BOSS could
// still receive the freeze pose record from these paths.
// 0x672287 hook: 5 bytes of `call 0x68AD7F`. Stack at entry: [esp]=type byte
// pushed at 0x672275; esi=mob (callee-saved in 0x672111); ecx already = queue.
__declspec(naked) static void FreezeRec287Cave(void) {
    __asm {
        push eax
        push ecx
        push edx
        movzx eax, byte ptr [esp+0x0C]
        push 2
        push eax
        push esi
        call FaShouldSkip
        add esp, 12
        test eax, eax
        pop edx
        pop ecx
        pop eax
        je short f287_native
        add esp, 4
        mov eax, 0x67228C
        jmp eax
    f287_native:
        push 0x67228C
        push 0x68AD7F
        ret
    }
}

// 0x66D70B hook: 5 bytes of `call 0x68AD7F` inside 0x66D6D4. Stack at entry:
// [esp]=type byte pushed at 0x66D6FB; esi=mob; ebp=0; next instr 0x66D710.
__declspec(naked) static void FreezeRec6D70Cave(void) {
    __asm {
        push eax
        push ecx
        push edx
        movzx eax, byte ptr [esp+0x0C]
        push 3
        push eax
        push esi
        call FaShouldSkip
        add esp, 12
        test eax, eax
        pop edx
        pop ecx
        pop eax
        je short f6d_native
        add esp, 4
        mov eax, 0x66D710
        jmp eax
    f6d_native:
        push 0x66D710
        push 0x68AD7F
        ret
    }
}

// ---------------------------------------------------------------------------
// R279 probes: locate the remaining FREEZE pose path on BOSS.  The 0x6720E3
// skip removes the type-0xA record but 2201004 (COLD_BEAM) still freezes while
// 2221003 (ICE_DEMON) does not.  Log every remaining 0x68AD7F call site and
// every status-effect-object hook (6642B0 / 66B562 / 672111 / 671B71).
static unsigned long g_fpLogTick[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };

static void __cdecl FpLogRec(unsigned int retAddr) {
    if (!g_bossAttackIntentDiag) return;
    const unsigned long now = GetTickCount();
    if (now - g_fpLogTick[0] < 300ul) return;
    g_fpLogTick[0] = now;
    char line[120];
    wsprintfA(line, "[F-REC] ret=%08X\r\n", retAddr);
    OutputDebugStringA(line);
}

static void __cdecl FpLogObj(int site, unsigned int mob) {
    if (!g_bossAttackIntentDiag) return;
    if (site < 0 || site >= 8) site = 0;
    const unsigned long now = GetTickCount();
    if (now - g_fpLogTick[site] < 300ul) return;
    g_fpLogTick[site] = now;
    unsigned int idA = 0, idB = 0;
    __try {
        unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        idA = tplA ? DecodeTplIdPtr(tplA) : 0u;
        idB = tplB ? DecodeTplIdPtr(tplB) : 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        idA = idB = 0;
    }
    char line[160];
    wsprintfA(line, "[F-OBJ] site=%d mob=%08X idA=%u idB=%u\r\n", site, mob, idA, idB);
    OutputDebugStringA(line);
}

// Hook 0x68AD83 (call 0x68B5A0 inside 0x68AD7F), 5 bytes.  Stack at entry:
// [esp]=saved esi (from 0x68AD7F push esi), [esp+4]=return address of caller.
__declspec(naked) static void FrRecCave(void) {
    __asm {
        pushad
        mov eax, dword ptr [esp+0x24]
        push eax
        call FpLogRec
        add esp, 4
        popad
        push 0x68AD88
        push 0x68B5A0
        ret
    }
}

// Hook 0x6642BA (6 bytes: push ecx; push ebx; push esi; push edi; mov esi,ecx).
__declspec(naked) static void FrObj6642Cave(void) {
    __asm {
        pushad
        mov eax, ecx
        push eax
        push 1
        call FpLogObj
        add esp, 8
        popad
        push ecx
        push ebx
        push esi
        push edi
        mov esi, ecx
        push 0x6642C0
        ret
    }
}

// R287: 1 = skip 0x66B562's freeze work (0x9BBD88 + 0x6642B0) for BOSS.
static int __cdecl BossFreezeFxSkip(DWORD mob) {
    if (!g_bossFreezeVisualSkip && !g_bossFreezePoseClear) return 0;
    if (!mob) return 0;
    int isBoss = 0;
    unsigned int was240 = 0, was528 = 0, was52c = 0;
    __try {
        const unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        const unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        isBoss = (IsBossMobId(tplA ? DecodeTplIdPtr(tplA) : 0u) ||
                  IsBossMobId(tplB ? DecodeTplIdPtr(tplB) : 0u)) ? 1 : 0;
        if (isBoss && g_bossFreezePoseClear) {
            was240 = *reinterpret_cast<const unsigned int*>(mob + 0x240);
            was528 = *reinterpret_cast<const unsigned int*>(mob + 0x528);
            was52c = *reinterpret_cast<const unsigned int*>(mob + 0x52c);
            if (was240 || was528 || was52c) {
                *reinterpret_cast<unsigned int*>(mob + 0x240) = 0;
                *reinterpret_cast<unsigned int*>(mob + 0x528) = 0;
                *reinterpret_cast<unsigned int*>(mob + 0x52c) = 0;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        isBoss = 0;
    }
    if (!isBoss) return 0;
    if (g_bossFreezePoseClear && (was240 || was528 || was52c)) {
        const unsigned long now = GetTickCount();
        if (now - g_bossFreezeFxLogTick >= 500ul) {
            g_bossFreezeFxLogTick = now;
            char fl[128];
            wsprintfA(fl, "[R290] poseclear mob=%08X w240=%u w528=%u w52c=%u\r\n",
                      mob, was240, was528, was52c);
            OutputDebugStringA(fl);
        }
    }
    if (!g_bossFreezeVisualSkip) return 0;
    const unsigned long now = GetTickCount();
    if (now - g_bossFreezeFxLogTick >= 500ul) {
        g_bossFreezeFxLogTick = now;
        char fl[96];
        wsprintfA(fl, "[R289] fxskip mob=%08X\r\n", mob);
        OutputDebugStringA(fl);
    }
    return 1;
}

// R291 probe: who calls 0x664990 (SetAnim) and with which action overrides?
// ecx = mob, [esp] = caller return address (hooked at function entry).
static void __cdecl LogSetAnim(DWORD mob, DWORD ra) {
    if (!g_bossAttackIntentDiag || !mob) return;
    int isBoss = 0;
    int d3b4 = -1, d3c0 = -1;
    unsigned int f388 = 0, f38c = 0, f240 = 0, f528 = 0, f3b4 = 0, f3c0 = 0, f3bc = 0, f3c8 = 0;
    __try {
        const unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        const unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        isBoss = (IsBossMobId(tplA ? DecodeTplIdPtr(tplA) : 0u) ||
                  IsBossMobId(tplB ? DecodeTplIdPtr(tplB) : 0u)) ? 1 : 0;
        if (isBoss) {
            f3b4 = *reinterpret_cast<const unsigned int*>(mob + 0x3B4);
            f3bc = *reinterpret_cast<const unsigned int*>(mob + 0x3BC);
            f3c0 = *reinterpret_cast<const unsigned int*>(mob + 0x3C0);
            f3c8 = *reinterpret_cast<const unsigned int*>(mob + 0x3C8);
            d3b4 = DecodeFusedTriple(reinterpret_cast<const unsigned char*>(mob + 0x3B4), f3bc);
            d3c0 = DecodeFusedTriple(reinterpret_cast<const unsigned char*>(mob + 0x3C0), f3c8);
            f388 = *reinterpret_cast<const unsigned int*>(mob + 0x388);
            f38c = *reinterpret_cast<const unsigned int*>(mob + 0x38C);
            f240 = *reinterpret_cast<const unsigned int*>(mob + 0x240);
            f528 = *reinterpret_cast<const unsigned int*>(mob + 0x528);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        isBoss = 0;
    }
    if (!isBoss) return;
    const unsigned long now = GetTickCount();
    if (now - g_r291SetAnimLogTick < 250ul) return;
    g_r291SetAnimLogTick = now;
    char line[256];
    wsprintfA(line, "[R291] setanim mob=%08X ra=%08X d3b4=%d d3c0=%d f388=%X f38c=%X f3b4=%X f3c0=%X f3bc=%X f240=%u f528=%u\r\n",
              mob, ra, d3b4, d3c0, f388, f38c, f3b4, f3c0, f3bc, f240, f528);
    OutputDebugStringA(line);
}

// R291 probe entry for 0x664990 (bytes: B8 C0 14 AA 00 = mov eax, 0xaa14c0).
__declspec(naked) static void SetAnimCave(void) {
    __asm {
        pushad
        mov eax, dword ptr [esp+0x20]
        push eax
        push ecx
        call LogSetAnim
        add esp, 8
        popad
        mov eax, 0xAA14C0
        push 0x664995
        ret
    }
}

// R291: 0x67205F in 0x671B71: `push 0x24; lea edx,[ebx+0x3c0]; pop ecx; call
// 0x4165b1(value=0x24); mov [ebx+0x3c8],eax; call 0x664990`.
static int __cdecl StatAnimShouldSkip(DWORD mob) {
    if (!g_bossStatusAnimGate || !mob) return 0;
    int isBoss = 0;
    __try {
        const unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        const unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        isBoss = (IsBossMobId(tplA ? DecodeTplIdPtr(tplA) : 0u) ||
                  IsBossMobId(tplB ? DecodeTplIdPtr(tplB) : 0u)) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        isBoss = 0;
    }
    if (!isBoss) return 0;
    const unsigned long now = GetTickCount();
    if (now - g_r291StatAnimLogTick >= 250ul) {
        g_r291StatAnimLogTick = now;
        char line[128];
        wsprintfA(line, "[R291] statanim skip mob=%08X\r\n", mob);
        OutputDebugStringA(line);
    }
    return 1;
}

// Hook 0x67205F, 8 bytes (6A 24 8D 93 C0 03 00 00). Resume at 0x672067 (pop ecx).
__declspec(naked) static void StatAnimCave(void) {
    __asm {
        pushad
        push ebx
        call StatAnimShouldSkip
        add esp, 4
        test eax, eax
        popad
        jne short sa_skip
        push 0x24
        lea edx, [ebx+0x3c0]
        push 0x672067
        ret
    sa_skip:
        push 0x67207A
        ret
    }
}

// R292: called from the 0x6684B0 cave right before the fused idle/wander action
// is written. pending = ecx = 6 + tick%[tpl+0x220]. Return 1 to skip the
// write + SetAnim for BOSS.
static int __cdecl BossIdleAnimShouldSkip(DWORD mob, int pending) {
    if (!g_bossIdleAnimFix || !mob) return 0;
    int isBoss = 0;
    int was = -1;
    int cleared = 0;
    __try {
        const unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        const unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        isBoss = (IsBossMobId(tplA ? DecodeTplIdPtr(tplA) : 0u) ||
                  IsBossMobId(tplB ? DecodeTplIdPtr(tplB) : 0u)) ? 1 : 0;
        if (!isBoss) return 0;
        was = DecodeFusedTriple(reinterpret_cast<const unsigned char*>(mob + 0x3C0),
                                *reinterpret_cast<const unsigned int*>(mob + 0x3C8));
        if (was >= 6 && was <= 8) {
            typedef int (__fastcall *FusedSetFn)(int value, void* dst);
            const int chk = reinterpret_cast<FusedSetFn>(0x4165B1)(
                -1, reinterpret_cast<void*>(mob + 0x3C0));
            *reinterpret_cast<unsigned int*>(mob + 0x3C8) = static_cast<unsigned int>(chk);
            cleared = 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    if (cleared) {
        __try {
            typedef void (__fastcall *SetAnimFn)(void*);
            reinterpret_cast<SetAnimFn>(0x664990)(reinterpret_cast<void*>(mob));
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    const unsigned long now = GetTickCount();
    if (cleared || now - g_r292IdleAnimLogTick >= 500ul) {
        g_r292IdleAnimLogTick = now;
        char line[160];
        wsprintfA(line, "[R292] idlegen skip mob=%08X was=%d pend=%d clr=%d\r\n",
                  mob, was, pending, cleared);
        OutputDebugStringA(line);
    }
    return 1;
}

// Hook 0x6684B0, 6 bytes (8D 93 C0 03 00 00 = lea edx,[ebx+0x3c0]).
// Not skipping: replay `lea edx,[ebx+0x3c0]` and resume at 0x6684B6.
__declspec(naked) static void IdleAnimCave(void) {
    __asm {
        pushad
        push ecx
        push ebx
        call BossIdleAnimShouldSkip
        add esp, 8
        test eax, eax
        popad
        jne short ia_skip
        lea edx, [ebx+0x3c0]
        push 0x6684B6
        ret
    ia_skip:
        push 0x6684C8
        ret
    }
}

// Hook 0x66B565 (call 0x663922 inside 0x66B562), 5 bytes.
__declspec(naked) static void FrObj562Cave(void) {
    __asm {
        pushad
        ; R289: FpLogObj clobbers ecx; mob is the saved ecx at [esp+0x18]
        mov eax, dword ptr [esp+0x18]
        push eax
        push 2
        call FpLogObj
        add esp, 8
        mov eax, dword ptr [esp+0x18]
        push eax
        call BossFreezeFxSkip
        add esp, 4
        test eax, eax
        jne short f562_skip
        popad
        push 0x66B56A
        push 0x663922
        ret
    f562_skip:
        popad
        xor eax, eax
        push 0x66B56A
        ret
    }
}

// R288: the r287a full-entry skip also skipped 0x6628BC (mob construction,
// builds the [mob+0x508] effect object) and crashed the client right at spawn.
// Skip only the freeze-visual call sites and only when the effect object
// already exists:
//   0x66B595 (inside 0x66B562 freeze branch), 0x66FB23 (flag 0xbefa50),
//   0x671CDA / 0x67223A (status key branches).  Always let 0x6628C1 (spawn),
//   0x66D81E (state reset) run.
static int __cdecl BossFreezeFx2Skip(DWORD mob, DWORD ra) {
    if (!g_bossFreezeEffectSkip || !mob) return 0;
    const int allow = (ra == 0x66FB23u || ra == 0x66B595u ||
                       ra == 0x671CDAu || ra == 0x67223Au);
    if (!allow) return 0;
    int isBoss = 0;
    int hasObj = 0;
    __try {
        const unsigned int tplA = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        const unsigned int tplB = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        isBoss = (IsBossMobId(tplA ? DecodeTplIdPtr(tplA) : 0u) ||
                  IsBossMobId(tplB ? DecodeTplIdPtr(tplB) : 0u)) ? 1 : 0;
        // R289: 0x500d1a stores the new object into [ecx+4] = [mob+0x50c],
        // +0x508 is the smart-pointer header.  Check +0x50c.
        hasObj = (*reinterpret_cast<const unsigned int*>(mob + 0x50c) != 0) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        isBoss = 0;
    }
    if (!isBoss || !hasObj) return 0;
    const unsigned long now = GetTickCount();
    if (now - g_bossFreezeFx2LogTick >= 500ul) {
        g_bossFreezeFx2LogTick = now;
        char fl[128];
        wsprintfA(fl, "[R289] fx2skip mob=%08X ra=%08X f50c=%d\r\n", mob, ra, hasObj);
        OutputDebugStringA(fl);
    }
    return 1;
}

// Hook 0x6642B0 entry (5 bytes: mov eax, 0xAA1436).  Runs before the SEH
// prolog; skip path never enters the function so a plain ret is balanced.
__declspec(naked) static void FreezeFx2Cave(void) {
    __asm {
        mov eax, [esp]
        pushad
        push eax
        push ecx
        call BossFreezeFx2Skip
        add esp, 8
        test eax, eax
        jne short fx2_skip
        popad
        mov eax, 0xAA1436
        push 0x6642B5
        ret
    fx2_skip:
        popad
        ret
    }
}

// Hook 0x672111 entry (6 bytes: push ebp; mov ebp,esp; sub esp,0x10).
__declspec(naked) static void FrObj111Cave(void) {
    __asm {
        push ebp
        mov ebp, esp
        sub esp, 0x10
        pushad
        mov eax, ecx
        push eax
        push 4
        call FpLogObj
        add esp, 8
        popad
        push 0x672117
        ret
    }
}

// Hook 0x6683F7 (call 0x671B71 at 0x6683F7), 5 bytes.
__declspec(naked) static void FrObj1B71ACave(void) {
    __asm {
        pushad
        mov eax, ecx
        push eax
        push 5
        call FpLogObj
        add esp, 8
        popad
        push 0x6683FC
        push 0x671B71
        ret
    }
}

// Hook 0x66C3CB (call 0x671B71 at 0x66C3CB), 5 bytes.
__declspec(naked) static void FrObj1B71BCave(void) {
    __asm {
        pushad
        mov eax, ecx
        push eax
        push 6
        call FpLogObj
        add esp, 8
        popad
        push 0x66C3D0
        push 0x671B71
        ret
    }
}

// 0x78C7AB: [ecx]=mob+0x1A0, [esp+4]=skillId, ret 4, eax=0 on return.
// Native: 2121003 -> [ecx+8]=3, 2221003 -> [ecx+0xC]=3, [ecx+0x10..0x1C]=0;
// any other skillId returns immediately WITHOUT touching the 6 slots.
// R274: gate the clear on the two phoenix IDs (r273a cleared unconditionally
// on the 0x66FAE9 call site => wiped innate immunities such as 8510100 F1L1),
// remap WEAK(3) to configurable slots, and record sticky state so a poison
// tick refresh cannot erase the debuff through 0x78C7E8's memset.
static void __cdecl PwDumpSlots(unsigned int* out, unsigned int base) {
    for (int i = 0; i < 6; ++i) {
        out[i] = *reinterpret_cast<const unsigned int*>(base + 8 + i * 4);
    }
}

static void __cdecl PwApply(unsigned int base, int sid, unsigned int retAddr) {
    unsigned int before[6], after[6];
    PwDumpSlots(before, base);
    unsigned int slot = 0;
    if (sid == 0x205D2B) {          // 2121003 fire phoenix
        slot = g_phoenixSlotFire;
    } else if (sid == 0x21E3CB) {   // 2221003 ice phoenix
        slot = g_phoenixSlotIce;
    } else {
        // R278: 0x66FAE9 calls 0x78C7AB unconditionally with [mob+0x250]=0 for
        // every 8520000 status packet; that noise masked nothing now that ice is
        // handled at 0x66F193. Log only real non-zero foreign ids.
        if (sid != 0 && g_bossAttackIntentDiag && GetTickCount() - g_phoenixLogTick >= 1000ul) {
            g_phoenixLogTick = GetTickCount();
            char line[260];
            wsprintfA(line, "[PHOENIX] apply-skip ret=%08X sid=%d base=%08X b=%u,%u,%u,%u,%u,%u\r\n",
                      retAddr, sid, base, before[0], before[1], before[2], before[3], before[4], before[5]);
            OutputDebugStringA(line);
        }
        return;
    }
    __try {
        // R275: native 0x78C7AB zeroes all 6 slots on phoenix application, which
        // wipes innate immunities (8510100 elemAttr='F1L1' lightning=1). Rebuild
        // the 8-dword element table from the mob template first (0x78C7E8 copies
        // 0x20 bytes from [mob+0x188 or 0x18C]+0x118 into [mob+0x1A4]=[base+4]),
        // then override only the target element with WEAK(3).
        unsigned int mob = base - 0x1A0;
        unsigned int tpl = *reinterpret_cast<const unsigned int*>(mob + 0x188);
        if (*reinterpret_cast<const unsigned int*>(mob + 0x2A4) != 0 &&
            *reinterpret_cast<const unsigned int*>(mob + 0x18C) != 0) {
            tpl = *reinterpret_cast<const unsigned int*>(mob + 0x18C);
        }
        tpl += 0x118;
        typedef void (__cdecl *Memcpy32Fn)(void*, const void*, unsigned int);
        Memcpy32Fn fn = reinterpret_cast<Memcpy32Fn>(0xA60C00);
        fn(reinterpret_cast<void*>(base + 4), reinterpret_cast<const void*>(tpl), 0x20);
        *reinterpret_cast<unsigned int*>(base + slot) = 3;
        PwDumpSlots(after, base);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if (g_phoenixStickyFix) {
        const unsigned long now = GetTickCount();
        PhoenixLiveEntry* e = PwFindOrCreateLive(base);
        e->slot = slot;
        e->lastSeen = now;
        e->active = 1;
        if (sid == 0x205D2B) {          // fire phoenix: fixed real debuff lifetime
            e->timed = 1;
            e->expireAt = now + g_phoenixFireMs;
        } else {                        // ice phoenix: tick liveness (tint-based)
            e->timed = 0;
            e->expireAt = 0;
        }
    }
    // Unconditional: apply-skip spam from 0x66FAE9 must never mask 2221003.
    if (g_bossAttackIntentDiag) {
        char line[340];
        wsprintfA(line, "[PHOENIX] apply ret=%08X sid=%d base=%08X slot=%u sticky=%d ms=%lu b=%u,%u,%u,%u,%u,%u a=%u,%u,%u,%u,%u,%u\r\n",
                  retAddr, sid, base, slot, g_phoenixStickyFix, g_phoenixStickyMs,
                  before[0], before[1], before[2], before[3], before[4], before[5],
                  after[0], after[1], after[2], after[3], after[4], after[5]);
        OutputDebugStringA(line);
    }
}

__declspec(naked) static void PhoenixWeakCave(void) {
    __asm {
        push eax
        push ecx
        push edx
        mov eax, dword ptr [esp+16]
        mov edx, dword ptr [esp+12]
        push edx
        push eax
        push ecx
        call PwApply
        add esp, 0xC
        pop edx
        pop ecx
        pop eax
        mov edx, 0x78C7E5
        jmp edx
    }
}

// 0x66F193 (inside the mob update tick): eax=[ebp-0x3c] is the active status
// source skillId, [ebp-0x1c] is the CMob. The tint switch there already tests
// 2121003 (orange) and 2221003 (blue), which is why the blue freeze tint shows
// even though 2221003 never reaches 0x78C7AB through 0x671C12 (FREEZE takes the
// other status branch). R276: while that tick sees a phoenix skillId, enforce
// the configured weakness slot (fire->poison, ice->lightning) on the mob's
// element table at mob+0x1A0. The tick stops seeing the skillId when the status
// ends, and the expiry path restores the table from the template.
static int __cdecl PhoenixTickWeak(unsigned int mob, int sid) {
    unsigned int slot = 0;
    if (sid == 0x205D2B) {          // 2121003 fire phoenix
        slot = g_phoenixSlotFire;
    } else if (sid == 0x21E3CB) {   // 2221003 ice phoenix
        slot = g_phoenixSlotIce;
    }
    if (mob != 0) {
        unsigned int base = mob + 0x1A0;
        // Expire any phoenix weakness whose tint is no longer being shown.
        PwExpireStale(base);
        if (slot != 0) {
            __try {
                const unsigned long now = GetTickCount();
                if (sid == 0x205D2B) {
                    // R278: fire lifetime is armed only by PwApply (real 10s debuff).
                    // The tick may stop seeing 2121003 while poison-mist DOT holds
                    // the shared POISON status slot, so it must never re-arm/expire
                    // here; while the timed entry is alive just keep slot=3.
                    PhoenixLiveEntry* e = PwFindLive(base);
                    if (e != 0 && e->active && e->timed && e->slot == slot) {
                        e->lastSeen = now;
                        unsigned int* p = reinterpret_cast<unsigned int*>(base + slot);
                        if (*p != 3u) *p = 3u;
                    }
                } else {
                    PhoenixLiveEntry* e = PwFindOrCreateLive(base);
                    e->slot = slot;
                    e->lastSeen = now;
                    e->active = 1;
                    e->timed = 0;
                    e->expireAt = 0;
                    unsigned int* p = reinterpret_cast<unsigned int*>(base + slot);
                    if (*p != 3u) {
                        *p = 3u;
                        if (g_bossAttackIntentDiag && now - g_phoenixTickLogTick >= 1000ul) {
                            g_phoenixTickLogTick = now;
                            char line[200];
                            wsprintfA(line, "[PHOENIX] tick sid=%d base=%08X slot=%u val=3 grace=%lu\r\n",
                                      sid, base, slot, PwLivenessGrace());
                            OutputDebugStringA(line);
                        }
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }
    // R276 regression fix: the old FireDotTint cave at 0x66F193 is shadowed by
    // this one; replay its orange redirect for the 14 fire DOT IDs here.
    if (g_fireDotTint && IsFireDotTintId(sid)) return 1;
    return 0;
}

// 0x66F193: 8B 45 C4 (mov eax,[ebp-0x3c]) + B9 BE BC 21 00 (mov ecx,0x21bcbe).
// eax return of PhoenixTickWeak != 0 -> orange exit 0x66F27A (fire DOT tint).
__declspec(naked) static void PhoenixTickCave(void) {
    __asm {
        push eax
        push ecx
        push edx
        mov eax, dword ptr [ebp-0x1c]
        mov edx, dword ptr [ebp-0x3c]
        push edx
        push eax
        call PhoenixTickWeak
        add esp, 8
        test eax, eax
        pop edx
        pop ecx
        pop eax
        jne short pt_orange
        mov eax, dword ptr [ebp-0x3c]
        mov ecx, 0x21bcbe
        push 0x66F19B
        ret
    pt_orange:
        mov eax, dword ptr [ebp-0x3c]
        mov ecx, 0x21bcbe
        push 0x66F27A
        ret
    }
}

// 0x78C7E8: memcpy 0x20 bytes from the template into [ecx+4] = [mob+0x1A4], ret 4.
// Two callers: 0x671C0D (non-phoenix status applied) and 0x672182 (status
// expired). Only the first should restore the sticky phoenix weakness.
static void __cdecl PwAfterClear(unsigned int base, unsigned int retAddr) {
    unsigned int slots[6];
    PwDumpSlots(slots, base);
    const unsigned long now = GetTickCount();
    const unsigned long grace = PwLivenessGrace();
    int restored = 0;
    int alive = 0;
    unsigned int slot = 0;
    // Drop any phoenix weakness whose tint is gone (also restores the slot).
    PwExpireStale(base);
    PhoenixLiveEntry* e = PwFindLive(base);
    if (e != 0) {
        slot = e->slot;
        if (e->timed) {
            alive = (e->active && now < e->expireAt) ? 1 : 0;
        } else {
            alive = (e->active && (now - e->lastSeen) <= grace) ? 1 : 0;
        }
    }
    // R278: 0x672182 is the tail after 0x67217D's template restore in the status
    // removal path (0x672111). Poison-mist DOT removals also land here, so while
    // the phoenix weakness is still alive restore the slot there too (the fire
    // 10s deadline / ice tick liveness decides when it truly ends).
    if (g_phoenixStickyFix && (retAddr == 0x671C0D || retAddr == 0x672182) &&
        alive && slot != 0) {
        __try {
            *reinterpret_cast<unsigned int*>(base + slot) = 3u;
            restored = 1;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            restored = 0;
        }
    }
    if (g_bossAttackIntentDiag && now - g_phoenixClearLogTick >= 1000ul) {
        g_phoenixClearLogTick = now;
        char line[300];
        wsprintfA(line, "[PHOENIX] clear ret=%08X base=%08X rst=%d alive=%d slot=%u a=%u,%u,%u,%u,%u,%u\r\n",
                  retAddr, base, restored, alive, slot,
                  slots[0], slots[1], slots[2], slots[3], slots[4], slots[5]);
        OutputDebugStringA(line);
    }
}

// R276 fix: r274a/r275a called PwAfterClear with [ebp] (saved EBP) and
// [ebp-8] (garbage), so retAddr was always a stack address and the memcpy
// source was [ebp+4] (the caller's return-address code bytes!) instead of the
// stack argument at [ebp+8]. That both corrupted the element table and made
// every clear log print ret=0019xxxx rst=0. Use the real arg + return address
// and keep the original `this` (ecx) for PwAfterClear via ebx-4.
__declspec(naked) static void PhoenixClearCave(void) {
    __asm {
        push ebp
        mov ebp, esp
        push ebx
        push ecx
        push edx
        push eax
        mov ebx, ecx
        add ebx, 4
        push 0x20
        push dword ptr [ebp+8]
        push ebx
        mov eax, 0xA60C00
        call eax
        add esp, 0xC
        push dword ptr [ebp+4]
        lea eax, [ebx-4]
        push eax
        call PwAfterClear
        add esp, 8
        pop eax
        pop edx
        pop ecx
        pop ebx
        pop ebp
        ret 4
    }
}

void InstallBossExtraCaves() {
    char line[256];
    wsprintfA(line, "[R292] extra ucd=%d fafix=%d fatype=%d pwfix=%d slotF=%X slotI=%X sticky=%d ms=%lu fireMs=%lu tfix=2 fdt=%d unstick=%d g240=%d fxskip=%d fx2skip=%d pose=%d stag=%d iag=%d\r\n",
              g_bossAttackIntentUnifiedCd, g_bossFreezeAnimFix,
              g_bossFreezeAnimType, g_phoenixWeakFix,
              g_phoenixSlotFire, g_phoenixSlotIce,
              g_phoenixStickyFix, g_phoenixStickyMs, g_phoenixFireMs, g_fireDotTint,
              g_bossActionUnstickMs, g_bossAttackIntentGate240, g_bossFreezeVisualSkip,
              g_bossFreezeEffectSkip, g_bossFreezePoseClear, g_bossStatusAnimGate,
              g_bossIdleAnimFix);
    OutputDebugStringA(line);
    wsprintfA(line, "[R298] nativeAnimGate=%d (r297 cave removed)\r\n", g_bossNativeAtkGate);
    OutputDebugStringA(line);
    wsprintfA(line, "[R299] fxdedupe=%d ms=%d tintHold=%d tintMs=%d\r\n",
              g_bossFxDedupe, g_bossFxDedupeMs,
              g_bossFreezeTintHold, g_bossFreezeTintHoldMs);
    OutputDebugStringA(line);
    wsprintfA(line, "[R301] nativeAiUnderControl=%d\r\n", g_bossNativeAiUnderControl);
    OutputDebugStringA(line);
    __try {
        // R291: status-apply pose lock (0x67205F in 0x671B71) + SetAnim probe.
        if (g_bossStatusAnimGate || g_bossAttackIntentDiag) {
            static const unsigned char wStA[8] = { 0x6A, 0x24, 0x8D, 0x93, 0xC0, 0x03, 0x00, 0x00 };
            const unsigned char* qa = reinterpret_cast<const unsigned char*>(0x67205F);
            bool oka = true;
            for (int k = 0; k < 8; ++k) if (qa[k] != wStA[k]) oka = false;
            if (oka) {
                Memory::CodeCave(reinterpret_cast<void*>(&StatAnimCave), 0x67205F, 8);
                wsprintfA(line, "[R291] cave @67205F armed gate=%d\r\n", g_bossStatusAnimGate);
            } else {
                wsprintfA(line, "[R291] cave @67205F MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(qa[0]), static_cast<unsigned>(qa[1]),
                          static_cast<unsigned>(qa[2]));
            }
            OutputDebugStringA(line);
            static const unsigned char wSa[5] = { 0xB8, 0xC0, 0x14, 0xAA, 0x00 };
            const unsigned char* qs = reinterpret_cast<const unsigned char*>(0x664990);
            bool oks = true;
            for (int k = 0; k < 5; ++k) if (qs[k] != wSa[k]) oks = false;
            if (oks) {
                Memory::CodeCave(reinterpret_cast<void*>(&SetAnimCave), 0x664990, 5);
                wsprintfA(line, "[R291] probe @664990 armed\r\n");
            } else {
                wsprintfA(line, "[R291] probe @664990 MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(qs[0]), static_cast<unsigned>(qs[1]),
                          static_cast<unsigned>(qs[2]));
            }
            OutputDebugStringA(line);
        }
        // R292: local wander action generator skip for BOSS (0x6684B0).
        if (g_bossIdleAnimFix) {
            static const unsigned char wIdle[6] = { 0x8D, 0x93, 0xC0, 0x03, 0x00, 0x00 };
            const unsigned char* qi = reinterpret_cast<const unsigned char*>(0x6684B0);
            bool oki = true;
            for (int k = 0; k < 6; ++k) if (qi[k] != wIdle[k]) oki = false;
            if (oki) {
                Memory::CodeCave(reinterpret_cast<void*>(&IdleAnimCave), 0x6684B0, 6);
                wsprintfA(line, "[R292] cave @6684B0 armed iag=%d\r\n", g_bossIdleAnimFix);
            } else {
                wsprintfA(line, "[R292] cave @6684B0 MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(qi[0]), static_cast<unsigned>(qi[1]),
                          static_cast<unsigned>(qi[2]));
            }
            OutputDebugStringA(line);
        }
        if (g_bossFreezeAnimFix) {
            static const unsigned char expectFa[6] = { 0x8B, 0x8B, 0x1C, 0x01, 0x00, 0x00 };
            const unsigned char* p = reinterpret_cast<const unsigned char*>(0x6720E3);
            bool match = true;
            for (int i = 0; i < 6; ++i) if (p[i] != expectFa[i]) match = false;
            if (match) {
                Memory::CodeCave(reinterpret_cast<void*>(&FreezeAnimCave), 0x6720E3, 6);
                wsprintfA(line, "[R275] cave @6720E3 armed first=%02X\r\n",
                          static_cast<unsigned>(*p));
            } else {
                wsprintfA(line, "[R275] cave @6720E3 MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(p[0]), static_cast<unsigned>(p[1]),
                          static_cast<unsigned>(p[2]));
            }
            OutputDebugStringA(line);
            // R279 probes (diagnostic only)
            struct FrProbeSpec { DWORD va; const char* name; const unsigned char* want; int len; void* fn; };
            static const unsigned char wRec[5]   = { 0xE8, 0x18, 0x08, 0x00, 0x00 };
            static const unsigned char w6642[6]  = { 0x51, 0x53, 0x56, 0x57, 0x8B, 0xF1 };
            static const unsigned char w562[5]   = { 0xE8, 0xB8, 0x83, 0xFF, 0xFF };
            static const unsigned char w111[6]   = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10 };
            static const unsigned char w1b71a[5] = { 0xE8, 0x75, 0x97, 0x00, 0x00 };
            static const unsigned char w1b71b[5] = { 0xE8, 0xA1, 0x57, 0x00, 0x00 };
            const FrProbeSpec specs[6] = {
                { 0x68AD83, "68AD83", wRec,   5, reinterpret_cast<void*>(&FrRecCave) },
                { 0x6642BA, "6642BA", w6642,  6, reinterpret_cast<void*>(&FrObj6642Cave) },
                { 0x66B565, "66B565", w562,   5, reinterpret_cast<void*>(&FrObj562Cave) },
                { 0x672111, "672111", w111,   6, reinterpret_cast<void*>(&FrObj111Cave) },
                { 0x6683F7, "6683F7", w1b71a, 5, reinterpret_cast<void*>(&FrObj1B71ACave) },
                { 0x66C3CB, "66C3CB", w1b71b, 5, reinterpret_cast<void*>(&FrObj1B71BCave) },
            };
            for (int i = 0; i < 6; ++i) {
                const unsigned char* q = reinterpret_cast<const unsigned char*>(specs[i].va);
                bool ok = true;
                for (int k = 0; k < specs[i].len; ++k) if (q[k] != specs[i].want[k]) ok = false;
                if (ok) {
                    Memory::CodeCave(specs[i].fn, specs[i].va, specs[i].len);
                    wsprintfA(line, "[R279] probe @%s armed\r\n", specs[i].name);
                } else {
                    wsprintfA(line, "[R279] probe @%s MISMATCH got=%02X %02X %02X\r\n",
                              specs[i].name, static_cast<unsigned>(q[0]),
                              static_cast<unsigned>(q[1]), static_cast<unsigned>(q[2]));
                }
                OutputDebugStringA(line);
            }
            // R280: gate the other two type-0xA FREEZE record writers for BOSS.
            static const unsigned char w287[5]  = { 0xE8, 0xF3, 0x8A, 0x01, 0x00 };
            static const unsigned char w6D70[5] = { 0xE8, 0x6F, 0xD6, 0x01, 0x00 };
            const FrProbeSpec gateSpecs[2] = {
                { 0x672287, "672287", w287,  5, reinterpret_cast<void*>(&FreezeRec287Cave) },
                { 0x66D70B, "66D70B", w6D70, 5, reinterpret_cast<void*>(&FreezeRec6D70Cave) },
            };
            for (int i = 0; i < 2; ++i) {
                const unsigned char* q = reinterpret_cast<const unsigned char*>(gateSpecs[i].va);
                bool ok = true;
                for (int k = 0; k < gateSpecs[i].len; ++k) if (q[k] != gateSpecs[i].want[k]) ok = false;
                if (ok) {
                    Memory::CodeCave(gateSpecs[i].fn, gateSpecs[i].va, gateSpecs[i].len);
                    wsprintfA(line, "[R280] cave @%s armed\r\n", gateSpecs[i].name);
                } else {
                    wsprintfA(line, "[R280] cave @%s MISMATCH got=%02X %02X %02X\r\n",
                              gateSpecs[i].name, static_cast<unsigned>(q[0]),
                              static_cast<unsigned>(q[1]), static_cast<unsigned>(q[2]));
                }
                OutputDebugStringA(line);
            }
            // R287: 0x6642B0 freeze effect rebuild skip (entry, 5 bytes).
            static const unsigned char w42[5] = { 0xB8, 0x36, 0x14, 0xAA, 0x00 };
            const unsigned char* q42 = reinterpret_cast<const unsigned char*>(0x6642B0);
            bool ok42 = true;
            for (int k = 0; k < 5; ++k) if (q42[k] != w42[k]) ok42 = false;
            if (ok42) {
                Memory::CodeCave(reinterpret_cast<void*>(&FreezeFx2Cave), 0x6642B0, 5);
                wsprintfA(line, "[R289] cave @6642B0 armed\r\n");
            } else {
                wsprintfA(line, "[R289] cave @6642B0 MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(q42[0]), static_cast<unsigned>(q42[1]),
                          static_cast<unsigned>(q42[2]));
            }
            OutputDebugStringA(line);
        }
        if (g_phoenixWeakFix) {
            static const unsigned char expectPw[8] = {
                0x81, 0x7C, 0x24, 0x04, 0x2B, 0x5D, 0x20, 0x00
            };
            const unsigned char* p = reinterpret_cast<const unsigned char*>(0x78C7AB);
            bool match = true;
            for (int i = 0; i < 8; ++i) if (p[i] != expectPw[i]) match = false;
            if (match) {
                Memory::CodeCave(reinterpret_cast<void*>(&PhoenixWeakCave), 0x78C7AB, 8);
                wsprintfA(line, "[R275] cave @78C7AB armed first=%02X\r\n",
                          static_cast<unsigned>(*p));
            } else {
                wsprintfA(line, "[R275] cave @78C7AB MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(p[0]), static_cast<unsigned>(p[1]),
                          static_cast<unsigned>(p[2]));
            }
            OutputDebugStringA(line);
            static const unsigned char expectPc[6] = { 0x6A, 0x20, 0xFF, 0x74, 0x24, 0x08 };
            const unsigned char* q = reinterpret_cast<const unsigned char*>(0x78C7E8);
            bool pmatch = true;
            for (int i = 0; i < 6; ++i) if (q[i] != expectPc[i]) pmatch = false;
            if (pmatch) {
                Memory::CodeCave(reinterpret_cast<void*>(&PhoenixClearCave), 0x78C7E8, 21);
                wsprintfA(line, "[R275] cave @78C7E8 armed first=%02X\r\n",
                          static_cast<unsigned>(*q));
            } else {
                wsprintfA(line, "[R275] cave @78C7E8 MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(q[0]), static_cast<unsigned>(q[1]),
                          static_cast<unsigned>(q[2]));
            }
            OutputDebugStringA(line);
            static const unsigned char expectTk[8] = {
                0x8B, 0x45, 0xC4, 0xB9, 0xBE, 0xBC, 0x21, 0x00
            };
            const unsigned char* r = reinterpret_cast<const unsigned char*>(0x66F193);
            bool tmatch = true;
            for (int i = 0; i < 8; ++i) if (r[i] != expectTk[i]) tmatch = false;
            if (tmatch) {
                Memory::CodeCave(reinterpret_cast<void*>(&PhoenixTickCave), 0x66F193, 8);
                wsprintfA(line, "[R278] cave @66F193 armed first=%02X\r\n",
                          static_cast<unsigned>(*r));
            } else {
                wsprintfA(line, "[R278] cave @66F193 MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(r[0]), static_cast<unsigned>(r[1]),
                          static_cast<unsigned>(r[2]));
            }
            OutputDebugStringA(line);
        }
        // R299: empty skill fx gate @0x66D9C0 (entry 5 bytes B8 E0 1C AA 00).
        if (g_bossFxDedupe) {
            static const unsigned char wFx[5] = { 0xB8, 0xE0, 0x1C, 0xAA, 0x00 };
            const unsigned char* q = reinterpret_cast<const unsigned char*>(0x66D9C0);
            bool ok = true;
            for (int k = 0; k < 5; ++k) if (q[k] != wFx[k]) ok = false;
            if (ok) {
                Memory::CodeCave(reinterpret_cast<void*>(&BossFxGateCave), 0x66D9C0, 5);
                wsprintfA(line, "[R299] cave @66D9C0 armed first=%02X\r\n",
                          static_cast<unsigned>(*q));
            } else {
                wsprintfA(line, "[R299] cave @66D9C0 MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(q[0]), static_cast<unsigned>(q[1]),
                          static_cast<unsigned>(q[2]));
            }
            OutputDebugStringA(line);
        }
        // R299: freeze tint hold @0x66F2BD (9 bytes: cmp ebx,[ebp-0x10]; je).
        if (g_bossFreezeTintHold) {
            static const unsigned char wTh[9] = {
                0x3B, 0x5D, 0xF0, 0x0F, 0x84, 0xF2, 0x00, 0x00, 0x00
            };
            const unsigned char* q = reinterpret_cast<const unsigned char*>(0x66F2BD);
            bool ok = true;
            for (int k = 0; k < 9; ++k) if (q[k] != wTh[k]) ok = false;
            if (ok) {
                Memory::CodeCave(reinterpret_cast<void*>(&TintHoldCave), 0x66F2BD, 9);
                wsprintfA(line, "[R299] cave @66F2BD armed first=%02X\r\n",
                          static_cast<unsigned>(*q));
            } else {
                wsprintfA(line, "[R299] cave @66F2BD MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(q[0]), static_cast<unsigned>(q[1]),
                          static_cast<unsigned>(q[2]));
            }
            OutputDebugStringA(line);
        }
        // R301: BOSS native AI read-side gate bypass (3 sites, 18 bytes each).
        if (g_bossNativeAiUnderControl) {
            struct AiGateSpec {
                DWORD va; const char* name; void* fn;
                const unsigned char* want;
            };
            static const unsigned char wA517[18] = {
                0x39,0xB3,0x34,0x02,0x00,0x00,0x0F,0x85,0x20,0x09,0x00,0x00,
                0x39,0xB3,0x40,0x02,0x00,0x00
            };
            static const unsigned char wD9C0[18] = {
                0x39,0xBB,0x34,0x02,0x00,0x00,0x0F,0x85,0x46,0x07,0x00,0x00,
                0x39,0xBB,0x40,0x02,0x00,0x00
            };
            static const unsigned char wE7AF[18] = {
                0x39,0x96,0x34,0x02,0x00,0x00,0x0F,0x85,0x28,0x01,0x00,0x00,
                0x39,0x96,0x40,0x02,0x00,0x00
            };
            const AiGateSpec specs[3] = {
                { 0x66A580, "66A580", reinterpret_cast<void*>(&BossGateA517Cave), wA517 },
                { 0x66D9E3, "66D9E3", reinterpret_cast<void*>(&BossGateD9C0Cave), wD9C0 },
                { 0x66E7D8, "66E7D8", reinterpret_cast<void*>(&BossGateE7AFCave), wE7AF },
            };
            for (int i = 0; i < 3; ++i) {
                const unsigned char* q = reinterpret_cast<const unsigned char*>(specs[i].va);
                bool ok = true;
                for (int k = 0; k < 18; ++k) if (q[k] != specs[i].want[k]) ok = false;
                if (ok) {
                    Memory::CodeCave(specs[i].fn, specs[i].va, 18);
                    wsprintfA(line, "[R301] cave @%s armed first=%02X\r\n",
                              specs[i].name, static_cast<unsigned>(*q));
                } else {
                    wsprintfA(line, "[R301] cave @%s MISMATCH got=%02X %02X %02X\r\n",
                              specs[i].name, static_cast<unsigned>(q[0]),
                              static_cast<unsigned>(q[1]), static_cast<unsigned>(q[2]));
                }
                OutputDebugStringA(line);
            }
            // R311: BOSS read-side bypass of the AI movement-state control
            // gates (8 cmp sites in 0x9BC8B2 / 0x9BCA2A / 0x9BE403).
            {
                struct R311Spec {
                    DWORD va; const char* name; void* fn;
                };
                const R311Spec g311[8] = {
                    { 0x9BC8E5, "9BC8E5", reinterpret_cast<void*>(&BossAiGate0Cave) },
                    { 0x9BC8F1, "9BC8F1", reinterpret_cast<void*>(&BossAiGate1Cave) },
                    { 0x9BCA58, "9BCA58", reinterpret_cast<void*>(&BossAiGate2Cave) },
                    { 0x9BCA60, "9BCA60", reinterpret_cast<void*>(&BossAiGate3Cave) },
                    { 0x9BE457, "9BE457", reinterpret_cast<void*>(&BossAiGate4Cave) },
                    { 0x9BE45F, "9BE45F", reinterpret_cast<void*>(&BossAiGate5Cave) },
                    { 0x9BE4E9, "9BE4E9", reinterpret_cast<void*>(&BossAiGate6Cave) },
                    { 0x9BE4F5, "9BE4F5", reinterpret_cast<void*>(&BossAiGate7Cave) },
                };
                for (int i = 0; i < 8; ++i) {
                    const unsigned char* q = reinterpret_cast<const unsigned char*>(g311[i].va);
                    bool ok = (q[0] == 0x39) &&
                              (q[1] == 0xB8 || q[1] == 0x98) &&
                              (q[2] == 0x34 || q[2] == 0x40) &&
                              q[3] == 0x02 && q[4] == 0x00 && q[5] == 0x00;
                    if (ok) {
                        Memory::CodeCave(g311[i].fn, g311[i].va, 6);
                        wsprintfA(line, "[R311] gate @%s armed first=%02X\r\n",
                                  g311[i].name, static_cast<unsigned>(*q));
                    } else {
                        wsprintfA(line, "[R311] gate @%s MISMATCH got=%02X %02X %02X\r\n",
                                  g311[i].name, static_cast<unsigned>(q[0]),
                                  static_cast<unsigned>(q[1]), static_cast<unsigned>(q[2]));
                    }
                    OutputDebugStringA(line);
                }
            }
            // R306: BOSS-only 1s tick probe @0x667CF2 (5 bytes: cmp eax,0x3E8).
            // Always reached for a BOSS in the 0x6675A8 frame, even when no
            // movement fragments exist (the r305a blind spot).
            static const unsigned char wCF2[5] = {
                0x3D,0xE8,0x03,0x00,0x00
            };
            const unsigned char* qc = reinterpret_cast<const unsigned char*>(0x667CF2);
            bool okc = true;
            for (int k = 0; k < 5; ++k) if (qc[k] != wCF2[k]) okc = false;
            if (okc) {
                Memory::CodeCave(reinterpret_cast<void*>(&BossTickProbeCave), 0x667CF2, 5);
                wsprintfA(line, "[R306] cave @667CF2 armed first=%02X\r\n",
                          static_cast<unsigned>(*qc));
            } else {
                wsprintfA(line, "[R306] cave @667CF2 MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(qc[0]), static_cast<unsigned>(qc[1]),
                          static_cast<unsigned>(qc[2]));
            }
            OutputDebugStringA(line);
            // R303: BOSS-only MOVE_LIFE length probe @0x667D30 (9 bytes).
            static const unsigned char wD30[9] = {
                0x39,0x7D,0xB4,0x0F,0x8E,0x07,0x01,0x00,0x00
            };
            const unsigned char* qd = reinterpret_cast<const unsigned char*>(0x667D30);
            bool okd = true;
            for (int k = 0; k < 9; ++k) if (qd[k] != wD30[k]) okd = false;
            if (okd) {
                Memory::CodeCave(reinterpret_cast<void*>(&BossMoveProbeCave), 0x667D30, 9);
                wsprintfA(line, "[R303] cave @667D30 armed first=%02X\r\n",
                          static_cast<unsigned>(*qd));
            } else {
                wsprintfA(line, "[R303] cave @667D30 MISMATCH got=%02X %02X %02X\r\n",
                          static_cast<unsigned>(qd[0]), static_cast<unsigned>(qd[1]),
                          static_cast<unsigned>(qd[2]));
            }
            OutputDebugStringA(line);
            // R309: deep chase-path probes + BOSS-only a250 gate bypass.
            struct R309Spec {
                DWORD va; int len; void* fn; const char* name;
                const unsigned char* want;
            };
            static const unsigned char w450[5]  = { 0xE8,0xB6,0x10,0xEA,0xFF };
            static const unsigned char w569[5]  = { 0xE8,0x73,0xFB,0xFF,0xFF };
            static const unsigned char wE32D[5] = { 0xE8,0x24,0x69,0x00,0x00 };
            static const unsigned char wE380[7] = { 0x83,0xB8,0x50,0x02,0x00,0x00,0x00 };
            static const unsigned char wE38D[6] = { 0x8B,0x35,0x98,0xBF,0xBE,0x00 };
            static const unsigned char wE3DC[5] = { 0xE8,0x73,0x28,0x00,0x00 };
            static const unsigned char wE401[5] = { 0xE8,0xC6,0xAA,0x00,0x00 };
            static const unsigned char wE41C[5] = { 0xE8,0xF6,0xC0,0xFF,0xFF };
            static const unsigned char wE555[5] = { 0xE8,0xBD,0xBF,0xFF,0xFF };
            static const unsigned char wE5B9[5] = { 0xE8,0x59,0xBF,0xFF,0xFF };
            static const unsigned char wE62C[5] = { 0xE8,0x31,0xCF,0xFF,0xFF };
            static const unsigned char wB565[5] = { 0xE8,0xB8,0x83,0xFF,0xFF };
            const R309Spec r309specs[12] = {
                { 0x6679DA, 5, reinterpret_cast<void*>(&BossGate450Cave), "6679DA", w450 },
                { 0x6679F1, 5, reinterpret_cast<void*>(&BossGate569Cave), "6679F1", w569 },
                { 0x667A04, 5, reinterpret_cast<void*>(&BossChaseEnterCave), "667A04", wE32D },
                { 0x66E380, 7, reinterpret_cast<void*>(&BossChase250Cave), "66E380", wE380 },
                { 0x66E38D, 6, reinterpret_cast<void*>(&BossChaseEntryCave), "66E38D", wE38D },
                { 0x66E3DC, 5, reinterpret_cast<void*>(&BossFocusCheckCave), "66E3DC", wE3DC },
                { 0x66E401, 5, reinterpret_cast<void*>(&BossFindTargetCave), "66E401", wE401 },
                { 0x66E41C, 5, reinterpret_cast<void*>(&BossPick1Cave), "66E41C", wE41C },
                { 0x66E555, 5, reinterpret_cast<void*>(&BossPick2Cave), "66E555", wE555 },
                { 0x66E5B9, 5, reinterpret_cast<void*>(&BossPick0Cave), "66E5B9", wE5B9 },
                { 0x66E62C, 5, reinterpret_cast<void*>(&BossMoveExecCave), "66E62C", wE62C },
                { 0x66B565, 5, reinterpret_cast<void*>(&BossMoveGateCave), "66B565", wB565 },
            };
            for (int i = 0; i < 12; ++i) {
                const unsigned char* q = reinterpret_cast<const unsigned char*>(r309specs[i].va);
                bool ok = true;
                for (int k = 0; k < r309specs[i].len; ++k) if (q[k] != r309specs[i].want[k]) ok = false;
                if (ok) {
                    Memory::CodeCave(r309specs[i].fn, r309specs[i].va, r309specs[i].len);
                    wsprintfA(line, "[R309] cave @%s armed first=%02X\r\n",
                              r309specs[i].name, static_cast<unsigned>(*q));
                } else {
                    wsprintfA(line, "[R309] cave @%s MISMATCH got=%02X %02X %02X\r\n",
                              r309specs[i].name, static_cast<unsigned>(q[0]),
                              static_cast<unsigned>(q[1]), static_cast<unsigned>(q[2]));
                }
                OutputDebugStringA(line);
            }
            // R310: BOSS walk-path probes (idle/wander -> 0x66B6FC(arg1=-1) -> 0xBC).
            {
                struct R310Spec {
                    DWORD va; void* fn; const char* name;
                    const unsigned char* want;
                };
                static const unsigned char wR458[5]  = { 0xE8,0x95,0x65,0x00,0x00 };
                static const unsigned char wR4FC[5]  = { 0xE8,0xF2,0xBF,0xFF,0xFF };
                static const unsigned char wR5AC[5]  = { 0xE8,0x4B,0x31,0x00,0x00 };
                static const unsigned char wRBB[5]   = { 0xE8,0x08,0x7C,0xFF,0xFF };
                static const unsigned char wRBC[5]   = { 0x68,0xBC,0x00,0x00,0x00 };
                const R310Spec r310specs[5] = {
                    { 0x66845D, reinterpret_cast<void*>(&BossWalk458Cave), "66845D", wR458 },
                    { 0x6684FC, reinterpret_cast<void*>(&BossWalk4FCCave), "6684FC", wR4FC },
                    { 0x6685AC, reinterpret_cast<void*>(&BossWalk5ACCave), "6685AC", wR5AC },
                    { 0x66BB90, reinterpret_cast<void*>(&BossWalkBBCave), "66BB90", wRBB },
                    { 0x66BC67, reinterpret_cast<void*>(&BossWalkBCCave), "66BC67", wRBC },
                };
                for (int i = 0; i < 5; ++i) {
                    const unsigned char* q = reinterpret_cast<const unsigned char*>(r310specs[i].va);
                    bool ok = true;
                    for (int k = 0; k < 5; ++k) if (q[k] != r310specs[i].want[k]) ok = false;
                    if (ok) {
                        Memory::CodeCave(r310specs[i].fn, r310specs[i].va, 5);
                        wsprintfA(line, "[R310] cave @%s armed first=%02X\r\n",
                                  r310specs[i].name, static_cast<unsigned>(*q));
                    } else {
                        wsprintfA(line, "[R310] cave @%s MISMATCH got=%02X %02X %02X\r\n",
                                  r310specs[i].name, static_cast<unsigned>(q[0]),
                                  static_cast<unsigned>(q[1]), static_cast<unsigned>(q[2]));
                    }
                    OutputDebugStringA(line);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        OutputDebugStringA("[R273] cave install EXCEPTION\r\n");
    }
}

} // namespace CombatDamage
