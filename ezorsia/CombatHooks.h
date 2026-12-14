#pragma once

// CombatHooks.h - client-side recv-packet dispatch for the combat revamp.
//
// Layout contract (must stay in sync with HpMpAlert.cpp):
//   CInPacket::Data points at the packet buffer, Data[4..5] is the
//   little-endian opcode, payload starts at Data[6]. PacketLen includes the
//   four header bytes and the two opcode bytes.
//
// Layout proof: CInPacket::GetType @0x42470C does
//     mov edx, [ecx+0x14]              ; Offset
//     mov eax, [ecx+0x08]              ; Data
//     movzx esi, word ptr [ecx+0x0C]   ; length  <-- 16 bit, not 32
//     sub esi, edx / add eax, edx
//     mov ax, word ptr [eax]           ; opcode
//     add edx, 2 / mov [ecx+0x14], edx ; Offset += 2
// so the length MUST be read as unsigned short. Reading it as a 32-bit value
// pulls the neighbouring +0x0E field into the high half and yields eight-digit
// lengths (R15 T1 observed len=3855876127). Never widen this field again.
//
// IMPORTANT: 0x004965F1 already has exactly one Memory::SetHook in
// HpMpAlert.cpp (HookHpMpAlertRecv). All new cases MUST be dispatched from
// that hook. Do not add a second SetHook on that address.

struct CInPacket {
    bool Loopback;              // +0x00
    int State;                  // +0x04
    void* Data;                 // +0x08  buffer base (opcode lives at +4)
    unsigned short PacketLen;   // +0x0C  total length, 16-bit, header included
    unsigned short RawSeq;      // +0x0E
    unsigned short Field10;     // +0x10
    unsigned short Field12;     // +0x12
    unsigned int Offset;        // +0x14  read cursor, starts at 4
    void* Unk;                  // +0x18
};

namespace CombatHooks {

// Globals are read by absolute address from codecaves (A2A3 section 2.4).
// Keep them in this translation unit and keep the order stable.
extern volatile unsigned char g_shadowActive;   // 1 while SHADOWPARTNER is on
extern volatile int g_combat[6];                // critRate, critDmg, finalDmg, bossDmg, ignoreDef, growthPercent
extern volatile unsigned long g_trace[6];       // diagnostic counters, see CombatHooks.cpp

// Per-hit context cached at post-prologue entry caves (CombatDamage.cpp).
// 0 = no mob / no valid skill, which disables the P2M multipliers.
extern volatile int g_curMobLevel;              // [mob+0], cached at 0x78DF90 / 0x791620
extern volatile int g_curSkillId;               // C1 caller frame, cached at 0x791617

// Orb count, parsed from the plain GIVE_BUFF(0x20) packet (see R14).
// g_comboOrbs is what the finisher formula must use: server-side
// numFinisherOrbs = comboBuff - 1 (CloseRangeDamageHandler:91).
extern volatile int g_comboBuff;                // raw BuffStat.COMBO value, 0..11
extern volatile int g_comboOrbs;                // max(0, g_comboBuff - 1)

// Called once per inbound packet from the existing ProcessPacket_Hook.
void DispatchRecvPacket(CInPacket* packet);

// Poison-mist cache: one row per SPAWN_MIST object owned by the local player.
// Written by the 0x431B53 cave (post-prologue mist fill), consumed by the P2M
// damage wrapper. Fields mirror the SPAWN_MIST packet / client mist object:
//   +0 objId, +4 type, +8 ownerId(cid), +0xC sourceSkillId, +0x10 level(byte),
//   +0x20..0x2F box(x1,y1,x2,y2). Bounded table, cleared on field dispose.
struct MistEntry {
    unsigned int objId, type, ownerId, sourceSkillId;
    unsigned char level;
    int x1, y1, x2, y2;
};
#define MAX_MIST 16
extern volatile MistEntry g_mists[MAX_MIST];
extern volatile int       g_mistCount;
namespace MistCache {
void Forget(unsigned int objId);   // REMOVE_MIST(0x112)
void Clear();
}

// Scheme S BOSS identity table: oid -> isBoss, learned from the reserved int
// at the tail of SPAWN_MONSTER(0xEC)/SPAWN_MONSTER_CONTROL(0xEE). The server
// writes life.isBoss() there (packet length unchanged, old clients ignore it).
// Cleared on KILL_MONSTER and on field dispose (used by BossHP).
namespace BossIdentity {
void Remember(unsigned int oid, unsigned int templateId, bool isBoss);
void Forget(unsigned int oid);
bool IsBoss(unsigned int oid);
void Clear();
}

// 12-14 B1: per-monster defense-buff pct table (oid -> pct in 1/10000 units,
// e.g. 1800 = 18%). Learned from APPLY_MONSTER_STATUS(0xF2) WDEF tail short
// when the server runs debuff_pct_client_applied=true; consumed by the P2M
// damage wrapper, which decodes the current mob's oid from g_curMob.
// Cleared when CANCEL_MONSTER_STATUS(0xF3) drops WDEF, on KILL_MONSTER(0xED),
// and at login-server boundaries. Bounded, no heap (runs in the packet hook).
namespace DebuffPct {
void Remember(unsigned int oid, unsigned int pct);   // pct = pct*10000
void Forget(unsigned int oid);
unsigned int Get(unsigned int oid);                 // 0 = no debuff
void Clear();
}

} // namespace CombatHooks
