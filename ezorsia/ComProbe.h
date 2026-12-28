#pragma once
// R90 - PCOM / WZ COM-layer probe (read-only).
//
// Why: the client's WZ field names ("lt", "rb", "attackCount", ...) are all
// AES/obfuscated in BeiDou.exe, so static xref hunting is impossible (verified:
// mobCount / attackCount / damage / cooltime / action / keydown = 0 hits in both
// ANSI and UTF-16). The only place the plain text exists is at runtime, after
// PCOM.dll has decrypted it and handed it to the reader.
//
// The three exe-side wrappers 0x009FAF55 / 0x009FAFBA / 0x009FB01F all funnel
// into the global function pointer [0x00BF0CC0] ( = GetProcAddress(PCOM.dll,
// "PcCreateObject"), see the loader at 0x00796022 ). Their arg layout was read
// straight off the bytes:
//     push [ebp+0x10] ; push &out ; push name ; push [ebp+8] ; call [0xBF0CC0]
// so arg1 ([ebp+0xc]) is the ADDRESS OF the out variable, and *(void**)arg1 is
// the created COM object.
//
// This probe dumps, for each creation:
//   * the first argument in both ANSI and wide readings,
//   * the created object pointer,
//   * its full vtable (up to 64 slots, filtered against PCOM's .text range),
//   * the two legacy globals g_rm (0xBF14E8) / g_root (0xBF14E0).
//
// Nothing is written to the target besides the Detours that dllmain already
// installs. No exe / WZ / server change.

#include <windows.h>
#include <intrin.h>
#include <string.h>

namespace ComProbe {

static bool  g_on = false;
static int   g_emitted = 0;

inline void SetOn(bool on) { g_on = on; }
inline bool IsOn() { return g_on; }

inline void Emit(const char* s) {
    if (s && *s) OutputDebugStringA(s);
}

// PcCreateObject export RVA inside PCOM.dll is 0x4CD1 (.text RVA 0x1000,
// virtual size 0x11E4A). Deriving the base from the export keeps the range
// correct even if PCOM.dll ever gets relocated.
inline unsigned int PcomBase() {
    HMODULE h = GetModuleHandleA("PCOM.dll");
    if (!h) return 0;
    const unsigned char* p =
        reinterpret_cast<const unsigned char*>(GetProcAddress(h, "PcCreateObject"));
    if (!p) return 0;
    return reinterpret_cast<unsigned int>(p) - 0x4CD1u;
}

// Print the first argument both ways so we can tell ANSI from wide at a glance.
inline void DumpName(const char* tag, const void* p) {
    char ansi[112];
    char wide[112];
    char line[384];
    int i = 0;
    ansi[0] = 0;
    wide[0] = 0;
    if (p && !IsBadReadPtr(p, 4)) {
        for (i = 0; i < 100; ++i) {
            char c = 0;
            __try { c = reinterpret_cast<const char*>(p)[i]; }
            __except (EXCEPTION_EXECUTE_HANDLER) { c = 0; break; }
            if (c == 0) break;
            ansi[i] = (c >= 0x20 && c < 0x7F) ? c : '.';
        }
        ansi[i] = 0;
        for (i = 0; i < 50; ++i) {
            unsigned short c = 0;
            __try { c = reinterpret_cast<const unsigned short*>(p)[i]; }
            __except (EXCEPTION_EXECUTE_HANDLER) { c = 0; break; }
            if (c == 0) break;
            wide[i] = (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '.';
        }
        wide[i] = 0;
    }
    wsprintfA(line, "[com] %s a0=%08X ansi=\"%s\" wide=\"%s\"\r\n",
              tag, reinterpret_cast<unsigned int>(p), ansi, wide);
    Emit(line);
}

// R90 fix: the first run proved the implementations are NOT in PCOM.dll -- the
// objects come from ResMan.dll (base 0x51000000) and NameSpace.dll (0x50800000),
// so a PCOM-only range check printed nothing but "--". Detect executable pages
// through VirtualQuery instead, which is base-independent.
inline bool IsExec(unsigned int a) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!a) return false;
    if (VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                           PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

// Dump the vtable head until the NULL terminator (ResMan ends at [13], the
// NameSpace/FileSystem tables at [47]) capped at 24 slots to stay readable.
inline void DumpVtable(const char* tag, void* obj) {
    char line[192];
    if (!obj) {
        wsprintfA(line, "[com] %s obj=NULL\r\n", tag);
        Emit(line);
        return;
    }
    unsigned int vt = 0;
    __try { vt = *reinterpret_cast<unsigned int*>(obj); }
    __except (EXCEPTION_EXECUTE_HANDLER) { vt = 0; }

    wsprintfA(line, "[com] %s this=%08X vt=%08X\r\n",
              tag, reinterpret_cast<unsigned int>(obj), vt);
    Emit(line);
    if (!vt) return;

    for (int i = 0; i < 24; ++i) {
        unsigned int fn = 0;
        __try { fn = reinterpret_cast<unsigned int*>(vt)[i]; }
        __except (EXCEPTION_EXECUTE_HANDLER) { fn = 0; }
        if (!fn) {
            wsprintfA(line, "[com]   [%02d]=00000000 (end)\r\n", i);
            Emit(line);
            break;
        }
        wsprintfA(line, "[com]   [%02d]=%08X %s\r\n", i, fn, IsExec(fn) ? "code" : "??");
        Emit(line);
        if (!IsExec(fn)) break;
    }
}

// R91 forward declaration: OnCreate installs the GetObject trace once the
// NameSpace object exists (definition further down).
inline void InstallGetObjectHook();
inline void InstallResManHook();

// R93 forward declaration: whole-vtable traffic map (definition further down).
inline void InstallSlotMapsFor(const char* tag, void* obj);
static void InstallPathLoggerFor(const char* tag, void* obj);

// Called from the three AutoTypes.h lambdas AFTER the original wrapper ran.
// pHolder is [ebp+0xc] i.e. the address of the out variable.
inline void OnCreate(const char* tag, const void* a0, const void* pHolder) {
    if (!g_on) return;
    if (g_emitted >= 24) return;   // bounded: WZ creation happens once per run
    ++g_emitted;

    char line[192];
    void* obj = 0;
    if (pHolder && !IsBadReadPtr(pHolder, 4)) {
        __try { obj = *reinterpret_cast<void* const*>(pHolder); }
        __except (EXCEPTION_EXECUTE_HANDLER) { obj = 0; }
    }
    wsprintfA(line, "[com] ---- CREATE #%d slot=%s holder=%08X ----\r\n",
              g_emitted, tag, reinterpret_cast<unsigned int>(pHolder));
    Emit(line);

    DumpName(tag, a0);
    DumpVtable(tag, obj);

    // Legacy globals the earlier analysis left behind (AutoTypes.h g_rm/g_root).
    wsprintfA(line, "[com] globals g_rm[BF14E8]=%08X g_root[BF14E0]=%08X\r\n",
              *reinterpret_cast<unsigned int*>(0x00BF14E8),
              *reinterpret_cast<unsigned int*>(0x00BF14E0));
    Emit(line);

    // R94: the R91/R92 target slots (ResMan[06] / NameSpace[10]) were proved
    // dead by the R93 traffic map, so their installers are no longer called.
    // Install the path logger on the slot that IS called (04) before wrapping,
    // so the counter stub chains into it.
    InstallPathLoggerFor(tag, obj);

    // R93: after the logger above is in place, wrap EVERY slot of this object's
    // vtable in a counter stub. The logger therefore becomes the counter's
    // tail-jump target, so nothing is lost.
    InstallSlotMapsFor(tag, obj);
}

// ============================================================================
// R91 - NameSpace::GetObject trace
//
// The R90 log pinned the runtime vtables, and both DLLs are NO-ASLR, so the
// tables could be decoded offline straight from the files:
//
//   NameSpace.dll vtable @ 0x50817150 (47 slots)
//     [00] QI  [01] AddRef  [02] Release
//     [03]..[09]  MI thunks:  sub dword ptr [esp+4],0x1c ; jmp real
//     [10] = 0x50801DE1  <-- GetObject
//
// 0x50801DE1 was disassembled byte by byte:
//   mov ax,[esi] ; cmp ax,0x2f('/') ; cmp ax,0x5c('\')   -> leading separator skip
//   cmp [ebp+0x10],0 ; mov eax,0x80004003 (E_POINTER)     -> out param required
//   0x50801F78: mov eax,[ebp-0x14] ; mov ecx,[ebp+0x10] ; mov [ecx],eax
//   0x50801FD1: ret 0xc
// i.e. HRESULT __stdcall (this, const wchar_t* path, void** out).
//
// WHY A VTABLE PATCH AND NOT A DETOURS HOOK: the entry begins with
//   mov eax,<scopetable> ; call __EH_prolog
// A Detours trampoline would replay that call with a different return address,
// corrupting the SEH scope chain. Patching only the vtable slot touches zero
// code bytes and cannot break the prolog.
//
// Everything below is read-only apart from the four-byte slot write.
// ============================================================================

typedef HRESULT(__stdcall* tNsGetObject)(void* self, const wchar_t* path, void** out);

static tNsGetObject  g_nsGoOrig = 0;
static volatile LONG g_nsGoInstalled = 0;
static volatile LONG g_nsGoTotal = 0;

static const int kSeenCap = 800;
static unsigned int g_seenKey[kSeenCap];
static int g_seenNext = 0;
static bool g_seenReady = false;
static CRITICAL_SECTION g_seenCs;

inline bool SeenOnce(unsigned int key) {
    bool fresh = true;
    if (!g_seenReady) return true;
    EnterCriticalSection(&g_seenCs);
    for (int i = 0; i < kSeenCap; ++i) {
        if (g_seenKey[i] == key) { fresh = false; break; }
    }
    if (fresh) {
        if (g_seenNext >= kSeenCap) g_seenNext = 0;
        g_seenKey[g_seenNext++] = key;
    }
    LeaveCriticalSection(&g_seenCs);
    return fresh;
}

// Wide -> printable ASCII. WZ paths are pure ASCII, so a byte-narrowing copy is
// enough and keeps the log readable in DebugView.
inline void WideToAscii(const wchar_t* w, char* out, int cap) {
    int i = 0;
    if (!w) { out[0] = 0; return; }
    for (; w[i] && i < cap - 1; ++i) {
        unsigned short c = static_cast<unsigned short>(w[i]);
        out[i] = (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '.';
    }
    out[i] = 0;
}

// R91 budgets. Kept separate on purpose: an ordinary budget shared with the
// boot-time String.wz / Map.wz scan would be exhausted long before the player
// enters a map, and the skill reads we actually want would never be logged.
static volatile LONG g_cEmitSkill = 0;   // path mentions Skill
static volatile LONG g_cEmitLt = 0;      // path reads an attack-box field
static volatile LONG g_cEmitOther = 0;   // other .img / level traffic

enum { kCapSkill = 800, kCapLt = 300, kCapOther = 400, kCapAny = 80 };

// R91b: when a run produces no matches we are blind -- we cannot tell "hook not
// installed" from "hook installed but the paths use other keywords". So the
// first kCapAny unmatched paths are dumped raw in BOTH encodings, plus a
// periodic summary line proving the hook is alive.
static volatile LONG g_cEmitAny = 0;

inline void AnsiRaw(const void* p, char* out, int cap) {
    int i = 0;
    const char* s = reinterpret_cast<const char*>(p);
    out[0] = 0;
    if (!s) return;
    for (; i < cap - 1; ++i) {
        char c = 0;
        __try { c = s[i]; }
        __except (EXCEPTION_EXECUTE_HANDLER) { break; }
        if (!c) break;
        out[i] = (c >= 0x20 && c < 0x7F) ? c : '.';
    }
    out[i] = 0;
}

// Classify a path. 0 = ignore, 1 = other, 2 = skill, 3 = attack-box field.
inline int Classify(const char* s) {
    if (strstr(s, "/lt") || strstr(s, "\\lt") || strstr(s, "/rb") || strstr(s, "\\rb")) return 3;
    if (strstr(s, "Skill") || strstr(s, "skill")) return 2;
    if (strstr(s, ".img") || strstr(s, "level")) return 1;
    return 0;
}

inline HRESULT __stdcall NsGetObjectHooked(void* self, const wchar_t* path, void** out) {
    const LONG n = InterlockedIncrement(&g_nsGoTotal);
    void* caller = _ReturnAddress();
    HRESULT hr = g_nsGoOrig ? g_nsGoOrig(self, path, out) : E_FAIL;
    if (!g_on) return hr;

    if ((n % 500) == 0) {
        char sum[220];
        wsprintfA(sum, "[com] GOBJSUM n=%d any=%d skill=%d lt=%d other=%d\r\n",
                  n, g_cEmitAny, g_cEmitSkill, g_cEmitLt, g_cEmitOther);
        Emit(sum);
    }
    if (!path) return hr;

    char ps[200];
    WideToAscii(path, ps, sizeof(ps));
    if (!ps[0]) return hr;

    const int cls = Classify(ps);

    // Unmatched traffic: keep the first kCapAny samples raw so a run still tells
    // us what the real paths look like. ansi vs wide side by side exposes an
    // encoding mismatch (a narrow path read as wide shows up as "S.k.i.l.l").
    if (cls == 0) {
        if (InterlockedIncrement(&g_cEmitAny) <= kCapAny) {
            char pa[200];
            char line[440];
            AnsiRaw(path, pa, sizeof(pa));
            wsprintfA(line, "[com] GOBJANY c=%08X wide=\"%s\" ansi=\"%s\"\r\n",
                      reinterpret_cast<unsigned int>(caller), ps, pa);
            Emit(line);
        }
        return hr;
    }

    unsigned int key = 2166136261u;
    for (int i = 0; ps[i] && i < 190; ++i) {
        key ^= static_cast<unsigned char>(ps[i]);
        key *= 16777619u;
    }
    key ^= reinterpret_cast<unsigned int>(caller);
    if (!SeenOnce(key)) return hr;

    volatile LONG* pCounter = &g_cEmitOther;
    LONG cap = kCapOther;
    if (cls == 3)      { pCounter = &g_cEmitLt;    cap = kCapLt; }
    else if (cls == 2) { pCounter = &g_cEmitSkill; cap = kCapSkill; }
    if (InterlockedIncrement(pCounter) > cap) return hr;

    void* obj = 0;
    __try { obj = out ? *out : 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { obj = 0; }
    unsigned int vt = 0;
    __try { if (obj) vt = *reinterpret_cast<unsigned int*>(obj); }
    __except (EXCEPTION_EXECUTE_HANDLER) { vt = 0; }

    char line[360];
    wsprintfA(line, "[com] GOBJ k=%d c=%08X hr=%08X path=\"%s\" out=%08X vt=%08X\r\n",
              cls, reinterpret_cast<unsigned int>(caller), static_cast<unsigned int>(hr),
              ps, reinterpret_cast<unsigned int>(obj), vt);
    Emit(line);
    return hr;
}

// ============================================================================
// R92 - IWzResMan::GetObject trace
//
// WHY: R91 patched IWzNameSpace::GetObject ([10] of the NameSpace table) and the
// owner's run produced ZERO skill lines during Assassinate. NameSpace::GetObject
// resolves a RELATIVE path inside one mounted namespace; the engine-level entry
// every caller uses with a full path ("Skill/422.img/4221001/level/30") is
// IWzResMan::GetObject on the singleton at [0xBF14E8] (dump: this=01154524,
// vt=51006140).
//
// ResMan.dll vtable @ 0x51006140 (13 slots, [13]=0):
//   [03] 0x5100353e  [04] 0x51003559  [05] 0x51003566
//   [06] 0x510035e8  <-- GetObject, ends `ret 0xc` (3 args)
//   [07] 0x51003740  <-- variant, path in [ebp+0xc], no out check
//   [08] 0x51003cb7  <-- `ret 0x1c` (7 args), type_info overload
//
// [06] disassembly:
//   510035E8  mov eax,<scopetable> ; call __EH_prolog      <-- no Detours here
//   510035F9  cmp dword ptr [ebp+0xc],0 ; je  -> 0x80004003
//   51003606  mov esi,[ebp+0x10]
//   5100373D  ret 0xc
// so: HRESULT __stdcall (this, const wchar_t* path, void** out).
//
// Also an __EH_prolog entry, so this is again a VTABLE SLOT patch, and the
// replacement is a naked tail-jump: pushad / log / popad / jmp [orig]. The stack
// and the return address are untouched, so the original `ret 0xc` unwinds
// exactly as before -- if [06] ever turns out to be a different method we get
// garbage in the log but no crash.
// ============================================================================

typedef HRESULT(__stdcall* tRmGetObject)(void* self, const wchar_t* path, void** out);

static void* g_rmGoOrig = 0;
static volatile LONG g_rmInstalled = 0;
static volatile LONG g_rmTotal = 0;
static volatile LONG g_rmEmitSkill = 0;
static volatile LONG g_rmEmitLt = 0;
static volatile LONG g_rmEmitOther = 0;
static volatile LONG g_rmEmitAny = 0;
static volatile LONG g_rmSummary = 0;

void RmGoLog(unsigned int caller, const void* path, void** out);

static __declspec(naked) void RmGetObjectHook(void) {
    __asm {
        pushad
        ; pushad put esp 0x20 lower, so the original frame starts at [esp+0x20]:
        ;   +0x20 = return address (real caller), +0x24 = this,
        ;   +0x28 = path (wchar_t*),             +0x2c = out (void**)
        mov  eax, dword ptr [esp + 0x20]
        mov  ecx, dword ptr [esp + 0x28]
        mov  edx, dword ptr [esp + 0x2c]
        push edx
        push ecx
        push eax
        call RmGoLog
        add  esp, 12
        popad
        jmp  dword ptr [g_rmGoOrig]
    }
}

// Called from the naked hook. Kept as a normal C function so __try/__except is
// available: path is an untrusted pointer and reading it may fault.
void RmGoLog(unsigned int caller, const void* path, void** out) {
    if (!g_on) return;
    const LONG n = InterlockedIncrement(&g_rmTotal);

    if ((n % 500) == 0) {
        char sum[240];
        wsprintfA(sum, "[com] RSUMMARY n=%d skill=%d lt=%d any=%d other=%d\r\n",
                  n, g_rmEmitSkill, g_rmEmitLt, g_rmEmitAny, g_rmEmitOther);
        Emit(sum);
    }

    char ps[224];
    ps[0] = 0;
    if (path) {
        __try { WideToAscii(reinterpret_cast<const wchar_t*>(path), ps, sizeof(ps)); }
        __except (EXCEPTION_EXECUTE_HANDLER) { ps[0] = 0; }
    }
    if (!ps[0]) return;

    const int cls = Classify(ps);
    if (cls == 0) {
        // First few unmatched paths raw, both encodings: proves the hook is live
        // and shows what the real path format looks like.
        if (InterlockedIncrement(&g_rmEmitAny) <= kCapAny) {
            char pa[224];
            char line[480];
            pa[0] = 0;
            __try { AnsiRaw(path, pa, sizeof(pa)); }
            __except (EXCEPTION_EXECUTE_HANDLER) { pa[0] = 0; }
            wsprintfA(line, "[com] RMGANY c=%08X wide=\"%s\" ansi=\"%s\"\r\n", caller, ps, pa);
            Emit(line);
        }
        return;
    }

    volatile LONG* pCounter = &g_rmEmitOther;
    LONG cap = kCapOther;
    if (cls == 3)      { pCounter = &g_rmEmitLt;    cap = kCapLt; }
    else if (cls == 2) { pCounter = &g_rmEmitSkill; cap = kCapSkill; }
    if (InterlockedIncrement(pCounter) > cap) return;

    void* obj = 0;
    unsigned int vt = 0;
    __try { obj = out ? *out : 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { obj = 0; }
    __try { if (obj) vt = *reinterpret_cast<unsigned int*>(obj); }
    __except (EXCEPTION_EXECUTE_HANDLER) { vt = 0; }

    char line[400];
    wsprintfA(line, "[com] RMG k=%d c=%08X path=\"%s\" out=%08X vt=%08X\r\n",
              cls, caller, ps, reinterpret_cast<unsigned int>(obj), vt);
    Emit(line);
}

inline void InstallResManHook() {
    if (!g_on) return;
    if (InterlockedCompareExchange(&g_rmInstalled, 1, 0) != 0) return;

    char line[240];
    HMODULE h = GetModuleHandleA("ResMan.dll");
    if (!h) { Emit("[com] RMG FAIL: ResMan.dll not loaded\r\n"); return; }

    const unsigned int base = reinterpret_cast<unsigned int>(h);
    const unsigned int vtAddr = base + 0x6140u;      // IWzResMan vtable
    const unsigned int slot = vtAddr + 0x18u;        // [06]
    unsigned int* pSlot = reinterpret_cast<unsigned int*>(slot);

    unsigned int orig = 0;
    __try { orig = *pSlot; }
    __except (EXCEPTION_EXECUTE_HANDLER) { orig = 0; }

    const unsigned int expect = base + 0x35E8u;      // GetObject
    if (orig != expect) {
        wsprintfA(line, "[com] RMG FAIL: slot=%08X orig=%08X expect=%08X\r\n", slot, orig, expect);
        Emit(line);
        return;
    }

    DWORD old = 0;
    if (!VirtualProtect(pSlot, 4, PAGE_READWRITE, &old)) {
        wsprintfA(line, "[com] RMG FAIL: VirtualProtect err=%u\r\n", GetLastError());
        Emit(line);
        return;
    }
    g_rmGoOrig = reinterpret_cast<void*>(orig);
    *pSlot = reinterpret_cast<unsigned int>(&RmGetObjectHook);
    DWORD tmp = 0;
    VirtualProtect(pSlot, 4, old, &tmp);

    wsprintfA(line, "[com] RMG installed vt=%08X slot=%08X orig=%08X now=%08X\r\n",
              vtAddr, slot, orig, reinterpret_cast<unsigned int>(&RmGetObjectHook));
    Emit(line);
}

inline void InstallGetObjectHook() {
    if (!g_on) return;
    if (InterlockedCompareExchange(&g_nsGoInstalled, 1, 0) != 0) return;

    if (!g_seenReady) {
        for (int i = 0; i < kSeenCap; ++i) g_seenKey[i] = 0;
        InitializeCriticalSection(&g_seenCs);
        g_seenReady = true;
    }

    char line[240];
    HMODULE h = GetModuleHandleA("NameSpace.dll");
    if (!h) { Emit("[com] GOBJ FAIL: NameSpace.dll not loaded\r\n"); return; }

    // ImageBase is 0x50800000 with DllCharacteristics=0; deriving from the real
    // module handle keeps the RVA valid even if the loader relocated it.
    unsigned int base = reinterpret_cast<unsigned int>(h);
    unsigned int vtAddr = base + 0x17150u;
    unsigned int slot = vtAddr + 0x28u;              // [10]
    unsigned int* pSlot = reinterpret_cast<unsigned int*>(slot);

    unsigned int orig = 0;
    __try { orig = *pSlot; }
    __except (EXCEPTION_EXECUTE_HANDLER) { orig = 0; }

    // Refuse to patch if the slot is not the function we disassembled: a wrong
    // target here would redirect every WZ lookup of the run.
    unsigned int expect = base + 0x1DE1u;
    if (orig != expect) {
        wsprintfA(line, "[com] GOBJ FAIL: slot=%08X orig=%08X expect=%08X (layout changed)\r\n",
                  slot, orig, expect);
        Emit(line);
        return;
    }

    DWORD old = 0;
    if (!VirtualProtect(pSlot, 4, PAGE_READWRITE, &old)) {
        wsprintfA(line, "[com] GOBJ FAIL: VirtualProtect err=%u\r\n", GetLastError());
        Emit(line);
        return;
    }
    g_nsGoOrig = reinterpret_cast<tNsGetObject>(orig);
    *pSlot = reinterpret_cast<unsigned int>(&NsGetObjectHooked);
    DWORD tmp = 0;
    VirtualProtect(pSlot, 4, old, &tmp);

    wsprintfA(line, "[com] GOBJ installed vt=%08X slot=%08X orig=%08X now=%08X\r\n",
              vtAddr, slot, orig, reinterpret_cast<unsigned int>(&NsGetObjectHooked));
    Emit(line);
}

// ============================================================================
// R93 - WHOLE-VTABLE TRAFFIC MAP
//
// WHY: R92 patched IWzResMan vtable[06] and the owner's run logged
//   `RMG installed vt=51006140 slot=51006158 orig=510035E8 now=799F8D40`
// -- i.e. the write definitely landed -- yet the whole session produced ZERO
// RMG / RSUMMARY lines, while Assassinate clearly ran (CRITFRAME base8=130 etc).
// So slot [06] is simply never called. R91's NameSpace[10] was equally silent.
//
// Guessing the next slot is a waste of the owner's machine time, so instead we
// replace EVERY code slot of the three vtables with a counter stub and let the
// client tell us which ones it actually uses, together with the caller address
// and the first-call arguments.
//
// Stub layout (generated into one RWX page, ~70 bytes per slot):
//   pushfd
//   pushad
//   lock inc dword ptr [cnt]
//   cmp  dword ptr [cnt], 1      ; first call only
//   jne  skip
//   mov  eax,[esp+0x24]          ; return address  (pushfd+pushed = 0x24 bytes)
//   mov  [capRet],eax
//   mov  eax,[esp+0x28] ; mov [capA0],eax      ; arg0 = this
//   mov  eax,[esp+0x2c] ; mov [capA1],eax      ; arg1 (usually the path)
//   mov  eax,[esp+0x30] ; mov [capA2],eax
//   mov  eax,[esp+0x34] ; mov [capA3],eax
//  skip:
//   popad
//   popfd
//   jmp  dword ptr [orig]        ; original method, stack and regs untouched
//
// Registers and flags are fully restored before the tail jump, so the callee
// (including the __EH_prolog entries and the MI thunks) behaves exactly as
// before. This is a read-only measurement apart from the four-byte slot writes.
// ============================================================================

// R94: kMaxMaps grew from 3 to 12 because the property objects discovered at
// runtime get their own maps (see ProbeOuts). Tag strings for those are built
// into g_mapTagBuf, so they stay alive for the whole session.
enum { kMaxMaps = 12, kMaxSlots = 32 };

static const char*    g_mapTag[kMaxMaps];
static char           g_mapTagBuf[kMaxMaps][28];
static unsigned int   g_mapVt[kMaxMaps];
static int            g_mapN[kMaxMaps];
static unsigned int   g_mapOrig[kMaxMaps][kMaxSlots];
static volatile LONG  g_mapCnt[kMaxMaps][kMaxSlots];
static unsigned int   g_mapRet[kMaxMaps][kMaxSlots];
static unsigned int   g_mapA[kMaxMaps][kMaxSlots][4];
static volatile LONG  g_mapShown[kMaxMaps][kMaxSlots];
static int            g_mapUsed = 0;
static volatile LONG  g_statsThread = 0;

static unsigned char* g_stubPage = 0;
static int            g_stubUsed = 0;

// Emit one counter stub and return its address. Hand-assembled because each
// slot needs its own counter / capture / tail-jump immediates.
static void* GenStub(int m, int s) {
    if (!g_stubPage) {
        g_stubPage = reinterpret_cast<unsigned char*>(
            VirtualAlloc(0, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!g_stubPage) return 0;
    }
    if (g_stubUsed > 0x10000 - 128) return 0;

    unsigned char* base = g_stubPage + g_stubUsed;
    unsigned char* q = base;
    const unsigned int cnt  = reinterpret_cast<unsigned int>(&g_mapCnt[m][s]);
    const unsigned int capR = reinterpret_cast<unsigned int>(&g_mapRet[m][s]);
    const unsigned int capA = reinterpret_cast<unsigned int>(&g_mapA[m][s][0]);
    const unsigned int orig = reinterpret_cast<unsigned int>(&g_mapOrig[m][s]);

    *q++ = 0x9C;                                        // pushfd
    *q++ = 0x60;                                        // pushad
    *q++ = 0xF0; *q++ = 0xFF; *q++ = 0x05;              // lock inc dword ptr [cnt]
        *reinterpret_cast<unsigned int*>(q) = cnt; q += 4;
    *q++ = 0x83; *q++ = 0x3D;                           // cmp dword ptr [cnt], 1
        *reinterpret_cast<unsigned int*>(q) = cnt; q += 4; *q++ = 0x01;
    *q++ = 0x75; unsigned char* jneDisp = q++;          // jne skip

    *q++ = 0x8B; *q++ = 0x44; *q++ = 0x24; *q++ = 0x24;  // mov eax,[esp+0x24]
    *q++ = 0xA3; *reinterpret_cast<unsigned int*>(q) = capR; q += 4;
    for (int k = 0; k < 4; ++k) {
        *q++ = 0x8B; *q++ = 0x44; *q++ = 0x24;
        *q++ = static_cast<unsigned char>(0x28 + k * 4);          // mov eax,[esp+argN]
        *q++ = 0xA3;
        *reinterpret_cast<unsigned int*>(q) = capA + k * 4; q += 4;
    }
    *jneDisp = static_cast<unsigned char>(q - (jneDisp + 1));     // patch short jne

    *q++ = 0x61;                                        // popad
    *q++ = 0x9D;                                        // popfd
    *q++ = 0xFF; *q++ = 0x25;                           // jmp dword ptr [orig]
        *reinterpret_cast<unsigned int*>(q) = orig; q += 4;

    const int len = static_cast<int>(q - base);
    g_stubUsed += len;
    FlushInstructionCache(GetCurrentProcess(), base, static_cast<SIZE_T>(len));
    return base;
}

// ============================================================================
// R94 - PATH LOGGER on the slot the R93 traffic map proved is the real one
//
// R93 result (owner's dbgview.log): ResMan[06] and NameSpace[10] -- the two
// slots R91/R92 guessed -- have n=0, while
//   NameSpace[04]  n=1376  a1=0108B900 -> wide "mob/0100100.img"
//   FileSystem[04] n=1843  a1=0108B906
// are the ones actually carrying WZ paths. Both entries are the SAME thunk
// 0x50805EFD (`sub [esp+4],0x1c ; jmp 0x5080289E` -> 0x508070B9, ret 0x1c).
//
// So instead of guessing again, put a tail-jump logger on slot 04 of both
// tables. It records caller + path for every call (deduped), which answers
// "does the client ever read Skill/422.img, and from where".
//
// Stub layout (~26 bytes, registers untouched, stack untouched):
//   pushad
//   mov eax,[esp+0x20]      ; return address
//   mov edx,[esp+0x28]      ; arg1 = path
//   push edx ; push eax
//   call PathLog            ; void __cdecl PathLog(unsigned caller, const void* p)
//   add esp,8
//   popad
//   jmp dword ptr [orig]
// ============================================================================

static void PathLog(unsigned int caller, const void* path);

static void*          g_plLogFn = 0;
static unsigned int   g_plOrig[8];
static unsigned int   g_plVt[8];
static int            g_plUsed = 0;

static void* GenPathStub(unsigned int orig) {
    if (!g_stubPage) {
        g_stubPage = reinterpret_cast<unsigned char*>(
            VirtualAlloc(0, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!g_stubPage) return 0;
    }
    if (g_plUsed >= 8) return 0;

    unsigned int* slot = &g_plOrig[g_plUsed++];
    *slot = orig;

    unsigned char* base = g_stubPage + g_stubUsed;
    unsigned char* q = base;

    *q++ = 0x60;                                        // pushad
    *q++ = 0x8B; *q++ = 0x44; *q++ = 0x24; *q++ = 0x20; // mov eax,[esp+0x20]
    *q++ = 0x8B; *q++ = 0x54; *q++ = 0x24; *q++ = 0x28; // mov edx,[esp+0x28]
    *q++ = 0x52;                                        // push edx
    *q++ = 0x50;                                        // push eax
    *q++ = 0xE8;                                        // call PathLog
        *reinterpret_cast<unsigned int*>(q) =
            reinterpret_cast<unsigned int>(&PathLog) - (reinterpret_cast<unsigned int>(q) + 4);
        q += 4;
    *q++ = 0x83; *q++ = 0xC4; *q++ = 0x08;              // add esp,8
    *q++ = 0x61;                                        // popad
    *q++ = 0xFF; *q++ = 0x25;                           // jmp dword ptr [slot]
        *reinterpret_cast<unsigned int*>(q) = reinterpret_cast<unsigned int>(slot); q += 4;

    const int len = static_cast<int>(q - base);
    g_stubUsed += len;
    FlushInstructionCache(GetCurrentProcess(), base, static_cast<SIZE_T>(len));
    return base;
}

// Path de-duplication. The boot scan calls slot 04 a few thousand times, so the
// first hit per (path, caller) pair is what matters.
enum { kPlSeen = 2048 };
static unsigned int g_plKey[kPlSeen];
static volatile LONG g_plEmit = 0;
static volatile LONG g_plSkill = 0;
static volatile LONG g_plTotal = 0;

static bool PlSeen(unsigned int key) {
    key |= 1u;                                    // 0 is the "empty" marker
    for (int i = 0; i < kPlSeen; ++i) {
        const unsigned int idx = (key + static_cast<unsigned int>(i) * 2654435761u) & (kPlSeen - 1);
        const unsigned int cur = g_plKey[idx];
        if (cur == key) return false;
        if (cur == 0) { g_plKey[idx] = key; return true; }
    }
    return false;
}

static void PathLog(unsigned int caller, const void* path) {
    InterlockedIncrement(&g_plTotal);
    if (!g_on || !path || reinterpret_cast<unsigned int>(path) < 0x10000u) return;

    char ps[200];
    ps[0] = 0;
    __try { WideToAscii(reinterpret_cast<const wchar_t*>(path), ps, sizeof(ps)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { ps[0] = 0; }
    if (!ps[0]) return;

    // Ignore the leading-garbage readings: a real WZ path is printable ASCII.
    int printable = 0;
    for (int i = 0; ps[i] && i < 120; ++i)
        if (ps[i] >= 0x20 && ps[i] < 0x7F) ++printable;
    if (printable < 4) return;

    unsigned int key = 2166136261u;
    for (int i = 0; ps[i] && i < 150; ++i) { key ^= static_cast<unsigned char>(ps[i]); key *= 16777619u; }
    key ^= caller;
    if (!PlSeen(key)) return;

    const bool skill = (strstr(ps, "Skill") != 0) || (strstr(ps, "skill") != 0);
    if (skill) {
        if (InterlockedIncrement(&g_plSkill) > 400) return;
    } else {
        if (InterlockedIncrement(&g_plEmit) > 1600) return;
    }

    char line[300];
    wsprintfA(line, "[com] %s c=%08X p=\"%s\"\r\n",
              skill ? "SKILLPATH" : "PATH", caller, ps);
    Emit(line);
}


static void DumpHotSlots();
static void InstallSlotMap(const char* tag, void* obj);
static void ProbeOuts();

// Slot 04 of both tables is where the live WZ paths showed up (R93). Redirect
// only that entry, then let InstallSlotMap wrap it so the counter stub chains
// into this logger instead of replacing it.
static void InstallPathLoggerFor(const char* tag, void* obj) {
    if (!g_on || !obj || !tag) return;
    if (strcmp(tag, "NameSpace") != 0 && strcmp(tag, "FileSystem") != 0) return;

    unsigned int vt = 0;
    __try { vt = *reinterpret_cast<unsigned int*>(obj); }
    __except (EXCEPTION_EXECUTE_HANDLER) { vt = 0; }
    if (!vt) return;

    enum { kSlot = 4 };
    unsigned int orig = 0;
    __try { orig = reinterpret_cast<unsigned int*>(vt)[kSlot]; }
    __except (EXCEPTION_EXECUTE_HANDLER) { orig = 0; }
    if (!orig || !IsExec(orig)) return;

    // The two FileSystem objects share one vtable; without this the second
    // install would chain a logger on top of the first and double every line.
    for (int i = 0; i < g_plUsed; ++i) if (g_plVt[i] == vt) return;

    void* stub = GenPathStub(orig);
    if (!stub) return;
    g_plLogFn = stub;
    g_plVt[g_plUsed - 1] = vt;

    DWORD old = 0;
    unsigned int* p = reinterpret_cast<unsigned int*>(vt) + kSlot;
    if (!VirtualProtect(p, 4, PAGE_READWRITE, &old)) return;
    *p = reinterpret_cast<unsigned int>(stub);
    DWORD tmp = 0;
    VirtualProtect(p, 4, old, &tmp);

    char line[200];
    wsprintfA(line, "[com] PATHLOG %s[04] orig=%08X now=%08X\r\n",
              tag, orig, reinterpret_cast<unsigned int>(stub));
    Emit(line);
}

static DWORD WINAPI StatsThreadProc(LPVOID) {
    int ticks = 0;
    for (;;) {
        Sleep(3000);
        ++ticks;
        if (!g_on) continue;
        ProbeOuts();          // R94: pick up property vtables as they appear
        DumpHotSlots();
        if ((ticks % 10) == 0) {
            // Heartbeat: proves the stubs are live even when nothing is hot yet.
            char tot[280];
            tot[0] = 0;
            for (int m = 0; m < g_mapUsed; ++m) {
                long sum = 0;
                for (int s = 0; s < g_mapN[m]; ++s) sum += g_mapCnt[m][s];
                char one[40];
                wsprintfA(one, "%s%s=%u", m ? " " : "",
                          g_mapTag[m] ? g_mapTag[m] : "-", static_cast<unsigned int>(sum));
                lstrcatA(tot, one);
            }
            char line[340];
            wsprintfA(line, "[com] VSUM %s (calls)\r\n", tot);
            Emit(line);
        }
    }
    return 0;
}

// ----------------------------------------------------------------------------
// R94 - property-object discovery
//
// Slot 04 hands the looked-up WZ object back through one of its arguments. The
// R93 run recorded those arguments, and the two that are NOT the path are
// static addresses in modules that have no ASLR:
//     00BF0B00   (exe .data,   NameSpace[04] a3)
//     00BF4003   (exe .data,   NameSpace[04] a2)
//     50814003   (NameSpace.dll, FileSystem[04] a2)
// Whatever they hold is a fixed address we can re-read from the stats thread at
// any time -- no post-call hook, no stack games. Each new object whose vtable
// looks real gets mapped by InstallSlotMap, and its VHIT line prints a1/a2,
// which is exactly where a property NAME such as "lt" would show up.
// ----------------------------------------------------------------------------

static const unsigned int kProbeAddr[] = { 0x00BF0B00u, 0x00BF4003u, 0x50814003u };

static unsigned int SafeRead(unsigned int a, bool* ok) {
    unsigned int v = 0;
    *ok = false;
    if (a < 0x10000u) return 0;
    __try { v = *reinterpret_cast<unsigned int*>(a); *ok = true; }   // x86: unaligned is fine
    __except (EXCEPTION_EXECUTE_HANDLER) { *ok = false; }
    return v;
}

// The nine vtables R89 found by scanning PCOM.dll's .rdata for runs of code
// pointers. Restricting auto-instrumentation to these is what makes it safe:
// writing a stub into an arbitrary "table of function pointers" would silently
// break the client, and a plain 6-executable-entries test cannot tell the two
// apart. A PCOM vtable, on the other hand, is by definition an interface table.
static const unsigned int kPcomVt[] = {
    0x50C130C0u, 0x50C13110u, 0x50C1328Cu, 0x50C133B4u, 0x50C13440u,
    0x50C13568u, 0x50C1467Cu, 0x50C146C0u, 0x50C147A8u
};
enum { kPcomVtCount = 9 };

static int PcomVtIndex(unsigned int vt) {
    for (int i = 0; i < kPcomVtCount; ++i) if (kPcomVt[i] == vt) return i;
    return -1;
}

static bool LooksLikePropertyObject(unsigned int obj) {
    if (obj < 0x10000u) return false;
    bool ok = false;
    const unsigned int vt = SafeRead(obj, &ok);
    if (!ok || !vt || PcomVtIndex(vt) < 0) return false;
    for (int i = 0; i < 6; ++i) {
        const unsigned int fn = SafeRead(vt + i * 4, &ok);
        if (!ok || !fn || !IsExec(fn)) return false;
    }
    return true;
}

static void TryMapCandidate(unsigned int v) {
    if (g_mapUsed >= kMaxMaps || v < 0x10000u) return;

    unsigned int obj = 0;
    if (LooksLikePropertyObject(v)) {
        obj = v;
    } else {
        bool ok = false;
        const unsigned int held = SafeRead(v, &ok);        // v may hold the pointer
        if (ok && held != v && LooksLikePropertyObject(held)) obj = held;
    }
    if (!obj) return;

    char* buf = g_mapTagBuf[g_mapUsed];
    char line[160];
    bool ok2 = false;
    const unsigned int vt = SafeRead(obj, &ok2);
    wsprintfA(line, "[com] OBJ %08X vt=%08X (PCOM vtable #%d)\r\n", obj, vt, PcomVtIndex(vt));
    Emit(line);
    wsprintfA(buf, "PCOM%d", PcomVtIndex(vt));
    InstallSlotMap(buf, reinterpret_cast<void*>(obj));
}

static void ProbeOuts() {
    if (g_mapUsed >= kMaxMaps) return;

    // 1) The fixed addresses the R93 log recorded as slot-04's non-path args.
    for (int i = 0; i < static_cast<int>(sizeof(kProbeAddr) / sizeof(kProbeAddr[0])); ++i) {
        bool ok = false;
        const unsigned int held = SafeRead(kProbeAddr[i], &ok);
        if (ok && held) TryMapCandidate(held);
        TryMapCandidate(kProbeAddr[i]);
    }

    // 2) Whatever the counter stubs captured for slot 04 -- this finds the
    //    property object even if the three hard-coded addresses miss.
    for (int m = 0; m < g_mapUsed; ++m) {
        if (g_mapN[m] <= 4) continue;
        for (int k = 2; k <= 3; ++k) TryMapCandidate(g_mapA[m][4][k]);
    }
}

// Print each slot the first time it becomes non-zero, with caller + arguments.
static void DumpHotSlots() {
    char line[420];
    for (int m = 0; m < g_mapUsed; ++m) {
        for (int s = 0; s < g_mapN[m]; ++s) {
            const LONG n = g_mapCnt[m][s];
            if (n <= 0 || g_mapShown[m][s]) continue;
            g_mapShown[m][s] = 1;

            const unsigned int c  = g_mapRet[m][s];
            const unsigned int a0 = g_mapA[m][s][0];
            const unsigned int a1 = g_mapA[m][s][1];
            const unsigned int a2 = g_mapA[m][s][2];
            const unsigned int a3 = g_mapA[m][s][3];

            wsprintfA(line, "[com] VHIT %s[%02d] n=%u c=%08X a0=%08X a1=%08X a2=%08X a3=%08X\r\n",
                      g_mapTag[m], s, static_cast<unsigned int>(n), c, a0, a1, a2, a3);
            Emit(line);

            // a1 is the path for every GetObject-shaped method; a2 is the out
            // pointer for those and the path for the 2-arg variants. Print both
            // readings so an encoding mistake is visible immediately.
            const unsigned int probe[2] = { a1, a2 };
            for (int k = 0; k < 2; ++k) {
                const unsigned int p = probe[k];
                if (p < 0x10000u) continue;
                char pw[200];
                char pa[200];
                pw[0] = 0;
                pa[0] = 0;
                __try { WideToAscii(reinterpret_cast<const wchar_t*>(p), pw, sizeof(pw)); }
                __except (EXCEPTION_EXECUTE_HANDLER) { pw[0] = 0; }
                __try { AnsiRaw(reinterpret_cast<const void*>(p), pa, sizeof(pa)); }
                __except (EXCEPTION_EXECUTE_HANDLER) { pa[0] = 0; }
                if (!pw[0] && !pa[0]) continue;
                wsprintfA(line, "[com] VSTR %s[%02d] a%d wide=\"%s\" ansi=\"%s\"\r\n",
                          g_mapTag[m], s, k + 1, pw, pa);
                Emit(line);
            }
        }
    }
}

// Wrap every code slot of the object's vtable.
static void InstallSlotMap(const char* tag, void* obj) {
    if (!obj || g_mapUsed >= kMaxMaps) return;

    unsigned int vt = 0;
    __try { vt = *reinterpret_cast<unsigned int*>(obj); }
    __except (EXCEPTION_EXECUTE_HANDLER) { vt = 0; }
    if (!vt) { Emit("[com] VT FAIL: null vtable\r\n"); return; }

    // Same table created twice (the two FileSystem objects) -> instrument once.
    for (int m = 0; m < g_mapUsed; ++m) {
        if (g_mapVt[m] == vt) return;
    }

    const int m = g_mapUsed;
    g_mapTag[m] = tag;
    g_mapVt[m] = vt;

    int n = 0;
    for (; n < kMaxSlots; ++n) {
        unsigned int fn = 0;
        __try { fn = reinterpret_cast<unsigned int*>(vt)[n]; }
        __except (EXCEPTION_EXECUTE_HANDLER) { fn = 0; }
        if (!fn || !IsExec(fn)) break;
        g_mapOrig[m][n] = fn;
        g_mapCnt[m][n] = 0;
    }
    g_mapN[m] = n;
    if (!n) { Emit("[com] VT FAIL: no code slots\r\n"); return; }

    DWORD old = 0;
    unsigned int* p = reinterpret_cast<unsigned int*>(vt);
    if (!VirtualProtect(p, static_cast<SIZE_T>(n) * 4, PAGE_READWRITE, &old)) {
        char line[160];
        wsprintfA(line, "[com] VT FAIL: VirtualProtect err=%u\r\n", GetLastError());
        Emit(line);
        return;
    }
    int armed = 0;
    for (int s = 0; s < n; ++s) {
        void* stub = GenStub(m, s);
        if (!stub) continue;
        p[s] = reinterpret_cast<unsigned int>(stub);
        ++armed;
    }
    DWORD tmp = 0;
    VirtualProtect(p, static_cast<SIZE_T>(n) * 4, old, &tmp);

    ++g_mapUsed;

    char line[200];
    wsprintfA(line, "[com] VT %s vt=%08X slots=%d armed=%d (counter stubs)\r\n",
              tag, vt, n, armed);
    Emit(line);
}

static void InstallSlotMapsFor(const char* tag, void* obj) {
    if (!g_on || !tag) return;
    InstallSlotMap(tag, obj);

    // One watcher thread, created from game code (never from DllMain) so it is
    // safe: it only reads counters and writes to OutputDebugString.
    if (InterlockedCompareExchange(&g_statsThread, 1, 0) == 0) {
        HANDLE h = CreateThread(0, 0, StatsThreadProc, 0, 0, 0);
        if (h) CloseHandle(h);
        else InterlockedExchange(&g_statsThread, 0);
    }
}

} // namespace ComProbe
