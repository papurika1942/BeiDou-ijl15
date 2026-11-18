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

// Dump up to 64 vtable slots, marking which ones actually land in PCOM's .text.
inline void DumpVtable(const char* tag, void* obj) {
    char line[192];
    if (!obj) {
        wsprintfA(line, "[com] %s obj=NULL\r\n", tag);
        Emit(line);
        return;
    }
    unsigned int base = PcomBase();
    unsigned int lo = base ? base + 0x1000u : 0u;
    unsigned int hi = lo ? lo + 0x11E4Au : 0u;

    unsigned int vt = 0;
    __try { vt = *reinterpret_cast<unsigned int*>(obj); }
    __except (EXCEPTION_EXECUTE_HANDLER) { vt = 0; }

    wsprintfA(line, "[com] %s this=%08X vt=%08X pcom=%08X text=[%08X,%08X)\r\n",
              tag, reinterpret_cast<unsigned int>(obj), vt, base, lo, hi);
    Emit(line);
    if (!vt || !lo) return;

    int miss = 0;
    for (int i = 0; i < 64 && miss < 3; ++i) {
        unsigned int fn = 0;
        __try { fn = reinterpret_cast<unsigned int*>(vt)[i]; }
        __except (EXCEPTION_EXECUTE_HANDLER) { fn = 0; }
        const bool ok = (fn >= lo && fn < hi);
        wsprintfA(line, "[com]   [%02d]=%08X %s\r\n", i, fn, ok ? "OK" : "--");
        Emit(line);
        if (!ok) ++miss;
    }
}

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
}

} // namespace ComProbe
