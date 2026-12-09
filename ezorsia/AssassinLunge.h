#pragma once
// ============================================================================
// RETIRED in R99. NOT INCLUDED BY dllmain.cpp AND MUST NOT BE RE-ENABLED.
//
// R98 post-mortem: this scheme crashed the client on landing within 18 writes.
//   1. the `edi` taken from 0x009CB9A2 is NOT the player object
//      (this+0x1E4 read as the constant 2, this+0x1E8 as 0x90B9),
//   2. every reported EIP resolved to `mov [reg+0x40],eax` inside number /
//      string formatting helpers, not a coordinate writer,
//   3. EXCEPTION_CONTINUE_EXECUTION was returned without setting RF, so the
//      trapped `mov` was replayed forever, and all 52 process threads were
//      given data breakpoints, so the render thread entered the VEH on every
//      write (black screen) and `OutputDebugStringA` ran inside an exception
//      context.
// The header is kept only as a record of the dead end. See
// `base-hooks/暗杀专项-全探索总览-20261118.md` §3.2 for the full list.
// ============================================================================
//
// R97 - stop guessing which code path "should" run. Ask the CPU instead.
//
// R96 result (live): A/B/C stayed at zero while D fired 60/60, so the multi-row
// damage builder at 0x00980C90 is simply NOT on the assassinate path. That also
// explains R95: the cave was fine, the target was dead. The R95/R96 line is
// closed.
//
// What we still know for certain (R82, measured by the server owner):
//   dash distance == |4221001/level/lt.x|, 1:1, and the client sends a move
//   packet whose endpoint is already the post-dash position (R75/R76/R85).
// So the local coordinate is rewritten somewhere BEFORE the packet is built.
// R68..R85 only ever looked at the packet and the enqueue queue, i.e. AFTER the
// write. Nobody has watched the write itself.
//
// This build does exactly that, with hardware write breakpoints:
//   * hook the packet builder 0x009CB9A2 (R72-proven site) to get `edi` = the
//     player object,
//   * on the first hit, load Dr0 = this+0x60 and Dr1 = this+0x1E4 as 4-byte
//     write breakpoints on EVERY thread of this process (debug registers are
//     per-thread, and we do not know which thread rewrites the position),
//   * a vectored exception handler reports the faulting EIP for the first 40
//     writes, then disarms on all threads.
//
// The EIP is the answer we have been missing: the store that actually writes the
// new position, one step *downstream* of whatever read lt.x. From there we walk
// upwards to the reader.
//
// Two watched fields because the object has two coordinate pairs:
//   this+0x60 / +0x78   - written by the packet builder at 0x9CBAB1/0x9CBB05
//                         (R72: [esi+0x40]/[esi+0x58] with esi = this+0x20)
//   this+0x1E4 / +0x1E8 - the "confirmed landing point" from R74
//
// Safety: the packet builder is replayed byte for byte; the handler only reads
// and clears Dr6; every breakpoint is removed after 40 faults, on all threads.
// No game memory is ever written.

#include <windows.h>
#include <tlhelp32.h>
#include "Memory.h"

namespace AssassinLunge {

static const DWORD kSendAddr = 0x009CB9A2;
static const int   kSendLen = 6;
static const DWORD kSendBack = 0x009CB9A8;

static volatile LONG g_sendHits = 0;
static volatile LONG g_drHits = 0;
static volatile LONG g_drSet = 0;
static volatile LONG g_disarmed = 0;
static DWORD g_watch0 = 0;
static DWORD g_watch1 = 0;

static void Emit(const char* s) { OutputDebugStringA(s); }

// Dr7 for two 4-byte write breakpoints:
//   L0=1 (b0), RW0=01 (b16), LEN0=11 (b18)
//   L1=1 (b2), RW1=01 (b20), LEN1=11 (b22)
static const DWORD kDr7TwoWrite4 = 0x00000001u | 0x00000004u | 0x00010000u |
                                   0x000C0000u | 0x00100000u | 0x00C00000u;

static LONG WINAPI DrVeh(PEXCEPTION_POINTERS p) {
    if (p->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;

    CONTEXT* c = p->ContextRecord;
    // Only claim faults caused by our own two slots; anything else stays with
    // the default handler so we never swallow a genuine single-step.
    if ((c->Dr6 & 0x5) == 0) return EXCEPTION_CONTINUE_SEARCH;

    const DWORD eip = (DWORD)(DWORD_PTR)p->ExceptionRecord->ExceptionAddress;
    const DWORD dr6 = c->Dr6;
    const LONG n = InterlockedIncrement(&g_drHits);
    if (n <= 40) {
        const char* which = (dr6 & 0x1) ? "+60" : ((dr6 & 0x4) ? "+1E4" : "?");
        char line[192];
        wsprintfA(line, "[dr] hit #%d eip=%08X dr6=%08X slot=%s\r\n", (int)n, eip, dr6, which);
        Emit(line);
    }
    c->Dr6 = 0;
    if (n == 40) {
        InterlockedExchange(&g_disarmed, 1);
        c->Dr0 = c->Dr1 = c->Dr2 = c->Dr3 = 0;
        c->Dr7 = 0;
        Emit("[dr] 40 faults, disarming current thread (others cleared on next send)\r\n");
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void ArmOne(HANDLE h) {
    CONTEXT c;
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!GetThreadContext(h, &c)) return;
    c.Dr0 = g_watch0;
    c.Dr1 = g_watch1;
    c.Dr7 = kDr7TwoWrite4;
    SetThreadContext(h, &c);
}

static void ClearOne(HANDLE h) {
    CONTEXT c;
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!GetThreadContext(h, &c)) return;
    c.Dr0 = c.Dr1 = c.Dr2 = c.Dr3 = 0;
    c.Dr7 = 0;
    c.Dr6 = 0;
    SetThreadContext(h, &c);
}

// Walks every thread of this process except the caller.
static int AllThreads(bool arm, int* seen) {
    int touched = 0, total = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te;
    te.dwSize = sizeof(te);
    const DWORD pid = GetCurrentProcessId();
    const DWORD me = GetCurrentThreadId();
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            if (te.th32ThreadID == me) continue;
            ++total;
            HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT |
                                      THREAD_SUSPEND_RESUME,
                                  FALSE, te.th32ThreadID);
            if (!h) continue;
            if (SuspendThread(h) != (DWORD)-1) {
                if (arm) ArmOne(h);
                else ClearOne(h);
                ResumeThread(h);
                ++touched;
            }
            CloseHandle(h);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    if (seen) *seen = total;
    return touched;
}

static void ArmDr(DWORD thisPtr) {
    if (InterlockedExchange(&g_drSet, 1) != 0) return;
    g_watch0 = thisPtr + 0x60;
    g_watch1 = thisPtr + 0x1E4;

    __try {
        CONTEXT c;
        c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (!GetThreadContext(GetCurrentThread(), &c)) {
            Emit("[dr] GetThreadContext(self) FAILED\r\n");
            return;
        }
        c.Dr0 = g_watch0;
        c.Dr1 = g_watch1;
        c.Dr7 = kDr7TwoWrite4;
        const BOOL ok = SetThreadContext(GetCurrentThread(), &c);

        int total = 0;
        const int touched = AllThreads(true, &total);

        char line[224];
        wsprintfA(line,
                  "[dr] armed self=%d others=%d/%d watch %08X(w4) %08X(w4) this=%08X tid=%u\r\n",
                  ok ? 1 : 0, touched, total, g_watch0, g_watch1, thisPtr,
                  (unsigned)GetCurrentThreadId());
        Emit(line);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Emit("[dr] arm raised an exception\r\n");
    }
}

void OnSend(DWORD thisPtr) {
    const LONG n = InterlockedIncrement(&g_sendHits);
    __try {
        if (n <= 8) {
            char line[224];
            wsprintfA(line,
                      "[dr] send n=%d this=%08X +60=%08X +78=%08X +1E4=%08X +1E8=%08X tid=%u\r\n",
                      (int)n, thisPtr,
                      *(volatile DWORD*)(thisPtr + 0x60),
                      *(volatile DWORD*)(thisPtr + 0x78),
                      *(volatile DWORD*)(thisPtr + 0x1E4),
                      *(volatile DWORD*)(thisPtr + 0x1E8),
                      (unsigned)GetCurrentThreadId());
            Emit(line);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }

    if (n <= 3 && IsBadReadPtr((const void*)(thisPtr + 0x1E4), 8) == FALSE) {
        ArmDr(thisPtr);
    }
    // Threads may appear after the first send; keep covering them until the
    // first fault arrives, and make sure a disarm reaches every thread too.
    if (g_disarmed && (n % 16) == 0) {
        AllThreads(false, NULL);
    } else if (n <= 6 && g_drSet) {
        AllThreads(true, NULL);
    }
}

// 0x009CB9A2  8D 8F AC 01 00 00 = lea ecx,[edi+0x1AC]   (edi = player object)
static __declspec(naked) void SendCave(void) {
    __asm {
        lea     ecx, [edi + 1ACh]
        pushad
        pushfd
        push    edi
        call    OnSend
        add     esp, 4
        popfd
        popad
        push    009CB9A8h
        ret
    }
}

static int HookOne(DWORD addr, int len, const unsigned char* expect, void* cave,
                   char* report) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(addr);
    for (int i = 0; i < len; ++i) {
        if (p[i] != expect[i]) {
            wsprintfA(report, "  site %08X MISMATCH\r\n", addr);
            Emit(report);
            return 0;
        }
    }
    Memory::CodeCave(cave, addr, len);
    const unsigned char first = *reinterpret_cast<const unsigned char*>(addr);
    wsprintfA(report, "  site %08X %s first=%02X\r\n", addr,
              first == 0xE9 ? "armed" : "FAILED", (unsigned)first);
    Emit(report);
    return first == 0xE9 ? 1 : 0;
}

inline void Install() {
    static const unsigned char eD[6] = { 0x8D, 0x8F, 0xAC, 0x01, 0x00, 0x00 };
    char buf[256];

    wsprintfA(buf, "[dr] R97 install (build " __DATE__ " " __TIME__ ")\r\n");
    Emit(buf);

    if (!AddVectoredExceptionHandler(1, &DrVeh)) {
        Emit("[dr] AddVectoredExceptionHandler FAILED\r\n");
        return;
    }
    Emit("[dr] VEH registered (first)\r\n");

    HookOne(kSendAddr, kSendLen, eD, (void*)&SendCave, buf);

    char self[MAX_PATH] = { 0 };
    GetModuleFileNameA(NULL, self, MAX_PATH);
    wsprintfA(buf, "[dr] R97 ready exe=%s\r\n", self);
    Emit(buf);
}

}  // namespace AssassinLunge
