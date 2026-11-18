#pragma once
// R95 - "assassinate last-hit lunge" candidate site (client side, exe 0x00981112).
//
// Context: R68..R85 proved the dash is NOT reconstructible from the move packet
// (R74 endpoint rewrite, R75/R76 latched origins, R80..R84 enqueue-point dump).
// R90..R94 proved the WZ property layer is invisible to the PCOM vtable probe
// (property objects are not created through PCOM), so "who reads lt.x" cannot be
// answered that way.
//
// So we went at it from the other end: the client's skill-id switch tables.
// Scanning BeiDou.exe for the immediate 0x00406849 (= 4221001, Assassinate)
// yields 12 real `cmp/mov reg, 406849h` instructions. One of them sits inside
// the per-damage-row geometry loop of the local attack builder:
//
//   0x009810D5  mov  edi, 0x118          ; 280
//   0x009810DA  cmp  [ebp+0x10], edi
//   0x009810DF  mov  edi, [ebp+0x10]     ; edi = min(280, arg3)
//   0x009810E9  add  edi, [ebp-0x20]     ; + base X
//   0x009810FB  mov  eax, [ebp-0x14]     ; <-- loop head, back edge 0x009811BB jl here
//   0x009810FE  cmp  eax, 0x406849       ; <-- 4221001-only branch
//   0x00981105  mov  eax, [ebp+0x14]     ; row index i
//   0x00981108  dec eax / neg eax / sbb eax,eax    ; i==1 ? 0 : -1
//   0x0098110D  and  eax, 0xFFFFFF60     ; -160
//   0x00981112  add  eax, 0xF0           ; +240  ->  i==1 ? 240 : 80
//   0x00981117  add  edi, eax            ; edi ACCUMULATES across rows
//   0x00981119  jmp  0x00981156
//
// `edi` is never reset inside the loop, and every other skill jumps straight to
// 0x00981156 without touching it. So for 4221001 only, every damage row pushes
// the attack origin further forward: +80, +240, +80 (net +80 / +320 / +400 for
// a 3-row cast). That is the only per-row horizontal displacement in the whole
// client, and the best remaining candidate for the visible last-hit dash.
//
// Test lever: steal the 7 bytes 0x00981112..0x00981118 (`05 F0 00 00 00` +
// `03 F8`), tail-jump back to 0x00981156. The cave logs (row, edi, delta) so a
// single cast proves whether this block actually runs, and can optionally skip
// the accumulation entirely (noLunge).
//
// Safety: bytes are verified before writing; a different client build is left
// untouched and the install is reported FAILED. Nothing else is patched.

#include <windows.h>
#include "Memory.h"

namespace AssassinLunge {

static const DWORD kStealAddr = 0x00981112;
static const int   kStealLen = 7;
static const DWORD kResumeAddr = 0x00981156;

static bool g_noLunge = false;
static bool g_probe = false;
static volatile LONG g_hits = 0;
static volatile LONG g_lines = 0;

void LogLunge(int delta, int ediBefore, unsigned int row);

// Entered by the E9 at 0x00981112. On entry eax = 0 or -160 (post `and`),
// edi = accumulated origin, [ebp+0x14] = damage row index.
static __declspec(naked) void LungeCave(void) {
    __asm {
        pushad
        push dword ptr [ebp + 0x14]      // row
        push edi                         // edi before
        push eax                         // delta (0 / -160)
        call LogLunge
        add  esp, 12
        popad

        cmp  byte ptr [g_noLunge], 0
        jne  skipAdd
        add  eax, 0F0h                   // +240 -> i==1 ? 240 : 80
        add  edi, eax                    // 0x00981117 is inside the stolen bytes
    skipAdd:
        mov  eax, 00981156h              // original `jmp 0x00981156` target
        jmp  eax
    }
}

void LogLunge(int delta, int ediBefore, unsigned int row) {
    if (!g_probe) return;
    const LONG n = InterlockedIncrement(&g_hits);
    if (n > 600) return;
    const LONG l = InterlockedIncrement(&g_lines);
    if (l > 600) return;
    char line[160];
    wsprintfA(line, "[lunge] row=%u edi=%d delta=%d noLunge=%d n=%d\r\n",
              row, ediBefore, delta, g_noLunge ? 1 : 0, static_cast<int>(n));
    OutputDebugStringA(line);
}

inline bool Install(bool probe, bool noLunge) {
    g_probe = probe;
    g_noLunge = noLunge;
    if (!probe && !noLunge) return false;

    static const unsigned char expect[kStealLen] = {
        0x05, 0xF0, 0x00, 0x00, 0x00,   // add eax, 0xF0
        0x03, 0xF8                      // add edi, eax
    };
    const unsigned char* p = reinterpret_cast<const unsigned char*>(kStealAddr);
    bool same = true;
    for (int i = 0; i < kStealLen; ++i) {
        if (p[i] != expect[i]) { same = false; break; }
    }

    char line[192];
    if (!same) {
        wsprintfA(line, "[lunge] FAILED byte mismatch @%08X got= %02X %02X %02X %02X %02X %02X %02X\r\n",
                  kStealAddr, p[0], p[1], p[2], p[3], p[4], p[5], p[6]);
        OutputDebugStringA(line);
        return false;
    }

    Memory::CodeCave(reinterpret_cast<void*>(&LungeCave), kStealAddr, kStealLen);
    const unsigned char first = *reinterpret_cast<const unsigned char*>(kStealAddr);
    wsprintfA(line, "[lunge] cave %s @%08X first=%02X noLunge=%d probe=%d (build " __DATE__ " " __TIME__ ")\r\n",
              first == 0xE9 ? "armed" : "FAILED", kStealAddr,
              static_cast<unsigned>(first), noLunge ? 1 : 0, probe ? 1 : 0);
    OutputDebugStringA(line);
    return first == 0xE9;
}

}  // namespace AssassinLunge
