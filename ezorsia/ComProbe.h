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

    // R91/R92: install as soon as each object exists. ResMan is created first,
    // so its GetObject slot is redirected before any WZ traffic happens.
    if (strcmp(tag, "ResMan") == 0) InstallResManHook();
    if (strcmp(tag, "NameSpace") == 0) InstallGetObjectHook();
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

} // namespace ComProbe
