#pragma once
// R96 - why did R95's cave never fire?  Four-point probe on the local attack
// builder, all observation-only (pushad/pushfd, nothing is logically changed
// unless assassinNoLunge=1).
//
// R95 stole 7 bytes at 0x00981112 and the install reported armed, yet a live
// cast produced zero [lunge] rows and the dash stayed.  Two explanations:
//   (a) the cave is never reached  -> 0x00981112 is not on the live path
//   (b) the cave is reached but the log was muted by a config switch we cannot
//       see from here
// This build removes (b) entirely: every hook below logs unconditionally, the
// only limiter is a per-site counter.  If A fires but B does not, the function
// ran and never reached the per-row loop; if A does not fire either, the whole
// builder is off the path and the R95 target is dead.
//
// Sites (all inside BeiDou.exe, no ASLR, base 0x00400000):
//   A 0x00980CA5  5B  call 0x00987257      entry of the attack-record builder
//                                          (func 0x00980C90, `ret 0x1c`)
//   B 0x009810FE  5B  cmp eax,0x406849     per-row loop head, eax = skill id
//   C 0x00981112  7B  add eax,0xF0 / add edi,eax
//                                          the 4221001-only X accumulation
//   D 0x009CB9A2  6B  lea ecx,[edi+0x1AC]  move-packet builder (R72 site), so
//                                          we can see whether the cast even
//                                          reached the packet layer
//
// Skill ids decoded from the surrounding switch (plain decimal in the binary):
//   1221009 / 4211004 / 4211006 / 4221001 / 5101003 / 5121007 / 5201002 /
//   14111006 / 15111004 / 15111006
// i.e. this builder is the generic "multi-row skill" geometry path, which is
// why assassinate was expected to pass through it.
//
// Safety: every site is byte-verified before patching; a mismatch is reported
// and left untouched. Nothing outside these four instructions is modified.

#include <windows.h>
#include "Memory.h"

namespace AssassinLunge {

static const DWORD kEnterAddr = 0x00980CA5;
static const int   kEnterLen = 5;
static const DWORD kEnterBack = 0x00980CAA;

static const DWORD kLoopAddr = 0x009810FE;
static const int   kLoopLen = 5;
static const DWORD kLoopBack = 0x00981103;

static const DWORD kRowAddr = 0x00981112;
static const int   kRowLen = 7;
static const DWORD kRowBack = 0x00981156;

static const DWORD kSendAddr = 0x009CB9A2;
static const int   kSendLen = 6;
static const DWORD kSendBack = 0x009CB9A8;

static volatile LONG g_noLunge = 0;
static volatile LONG g_cEnter = 0;
static volatile LONG g_cLoop = 0;
static volatile LONG g_cRow = 0;
static volatile LONG g_cSend = 0;

static void Emit(const char* s) { OutputDebugStringA(s); }

// Read through a function call, never through an absolute address written into
// inline asm: this DLL carries ASLR (DllCharacteristics 0x0140) and MSVC does
// not emit a relocation for an imm32 inside __asm, so `cmp [0x1005289C],0`
// would read garbage whenever the DLL is not loaded at its preferred base.
int IsNoLunge() { return g_noLunge ? 1 : 0; }

void LogEnter(int rows, unsigned int first) {
    const LONG n = InterlockedIncrement(&g_cEnter);
    if (n > 60) return;
    char line[160];
    wsprintfA(line, "[lunge] A enter rows=%d first=%08X n=%d\r\n", rows, first, (int)n);
    Emit(line);
}

void LogLoop(unsigned int row, unsigned int id) {
    const LONG n = InterlockedIncrement(&g_cLoop);
    if (n > 240) return;
    char line[160];
    wsprintfA(line, "[lunge] B loop row=%u id=%08X%s n=%d\r\n",
              row, id, (id == 0x406849u ? " <<4221001" : ""), (int)n);
    Emit(line);
}

void LogRow(unsigned int row, int edi, int delta) {
    const LONG n = InterlockedIncrement(&g_cRow);
    if (n > 240) return;
    char line[160];
    wsprintfA(line, "[lunge] C row=%u edi=%d delta=%d noLunge=%d n=%d\r\n",
              row, edi, delta, (int)g_noLunge, (int)n);
    Emit(line);
}

void LogSend() {
    const LONG n = InterlockedIncrement(&g_cSend);
    if (n > 60) return;
    char line[128];
    wsprintfA(line, "[lunge] D send n=%d\r\n", (int)n);
    Emit(line);
}

// ---- A: builder entry -------------------------------------------------------
static __declspec(naked) void EnterCave(void) {
    __asm {
        mov     eax, 00987257h
        call    eax                   // replay `call 0x00987257` (eax = its result)
        pushad
        pushfd
        mov     ecx, dword ptr [ebp + 8]      // row count
        mov     edx, dword ptr [ebp + 0Ch]    // source object
        mov     edx, dword ptr [edx]          // first dword = skill id (raw)
        push    edx
        push    ecx
        call    LogEnter
        add     esp, 8
        popfd
        popad
        push    00980CAAh
        ret
    }
}

// ---- B: per-row loop head ---------------------------------------------------
static __declspec(naked) void LoopCave(void) {
    __asm {
        pushad
        pushfd
        mov     ecx, dword ptr [ebp + 14h]    // damage row index
        push    ecx
        push    eax                           // skill id loaded at 0x009810FB
        call    LogLoop
        add     esp, 8
        popfd
        popad
        cmp     eax, 406849h                  // replay the stolen cmp
        push    00981103h
        ret
    }
}

// ---- C: the 4221001-only X accumulation -------------------------------------
static __declspec(naked) void RowCave(void) {
    __asm {
        pushad
        pushfd
        mov     ecx, dword ptr [ebp + 14h]
        push    ecx
        push    edi
        push    eax
        call    LogRow
        add     esp, 12
        popfd
        popad

        push    eax                     // save delta across the call
        call    IsNoLunge               // eax = 0/1, no absolute address in asm
        test    eax, eax
        pop     eax                     // restores eax, does not touch flags
        jne     skipAdd
        add     eax, 0F0h               // +240 -> i==1 ? 240 : 80
        add     edi, eax
    skipAdd:
        push    00981156h
        ret
    }
}

// ---- D: move-packet builder -------------------------------------------------
static __declspec(naked) void SendCave(void) {
    __asm {
        lea     ecx, [edi + 1ACh]             // replay
        pushad
        pushfd
        call    LogSend
        popfd
        popad
        push    009CB9A8h
        ret
    }
}

// Verifies `len` bytes at `addr`, then E9-hooks it. Returns 1 on success.
static int HookOne(DWORD addr, int len, const unsigned char* expect, void* cave,
                   char* report, int cap) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(addr);
    for (int i = 0; i < len; ++i) {
        if (p[i] != expect[i]) {
            wsprintfA(report, "  site %08X MISMATCH got=", addr);
            int off = lstrlenA(report);
            for (int k = 0; k < len && off < cap - 4; ++k) {
                char hx[4];
                wsprintfA(hx, "%02X ", p[k]);
                report[off++] = hx[0];
                report[off++] = hx[1];
                report[off++] = ' ';
            }
            report[off] = 0;
            lstrcatA(report, "\r\n");
            return 0;
        }
    }
    Memory::CodeCave(cave, addr, len);
    const unsigned char first = *reinterpret_cast<const unsigned char*>(addr);
    wsprintfA(report, "  site %08X %s first=%02X\r\n", addr,
              first == 0xE9 ? "armed" : "FAILED", (unsigned)first);
    return first == 0xE9 ? 1 : 0;
}

inline void Install(int noLunge) {
    g_noLunge = noLunge ? 1 : 0;

    static const unsigned char eA[5] = { 0xE8, 0xAD, 0x65, 0x00, 0x00 };
    static const unsigned char eB[5] = { 0x3D, 0x49, 0x68, 0x40, 0x00 };
    static const unsigned char eC[7] = { 0x05, 0xF0, 0x00, 0x00, 0x00, 0x03, 0xF8 };
    static const unsigned char eD[6] = { 0x8D, 0x8F, 0xAC, 0x01, 0x00, 0x00 };

    int n = 0;
    char buf[256];
    wsprintfA(buf, "[lunge] R96 install (build " __DATE__ " " __TIME__ ") noLunge=%d\r\n",
              (int)g_noLunge);
    Emit(buf);

    n += HookOne(kEnterAddr, kEnterLen, eA, (void*)&EnterCave, buf, 240); Emit(buf);
    n += HookOne(kLoopAddr, kLoopLen, eB, (void*)&LoopCave, buf, 240); Emit(buf);
    n += HookOne(kRowAddr, kRowLen, eC, (void*)&RowCave, buf, 240); Emit(buf);
    n += HookOne(kSendAddr, kSendLen, eD, (void*)&SendCave, buf, 240); Emit(buf);

    char self[MAX_PATH] = { 0 };
    GetModuleFileNameA(NULL, self, MAX_PATH);
    wsprintfA(buf, "[lunge] R96 done %d/4 armed exe=%s\r\n", n, self);
    Emit(buf);
}

}  // namespace AssassinLunge
