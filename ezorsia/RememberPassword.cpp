#include "stdafx.h"
#include "Weather/hook.h"

// ---------------------------------------------------------------------------
// R188: v83 remember-password (from flarum 0262 kaentake).
//   CUITitle::OnCreate 0x0062054A -> on login screen create, read LastPassword from CConfig
//   CUITitle::SetRet   0x00620E3C -> on login attempt (nRet==1), save password box to CConfig
//
// MEMORY-POOL SAFETY: exe-side ZXString<char> is a single `char* m_pStr`; its buffer is
// allocated/freed by the exe's own ZAllocEx. This module never constructs/destroys a
// ZXString object -- it only passes a 4-byte raw slot to exe functions (GetText writes
// the pointer, SetText/SetOpt_String read it). Nothing is freed by this dll => no cross-pool free.
//
// CALLING CONVENTION: all targets are __thiscall (this in ecx, args on stack). Detours
// replaces the entry, so our hooks must also be __thiscall (ecx=this + stack args).
// ---------------------------------------------------------------------------

namespace RememberPassword {

constexpr unsigned int kTitleOnCreate = 0x0062054A;
constexpr unsigned int kTitleSetRet   = 0x00620E3C;
constexpr unsigned int kCtrlGetText   = 0x00471353; // ZXString<char>* __thiscall (CCtrlEdit*, ZXString<char>* out)
constexpr unsigned int kCtrlSetText   = 0x004CC512; // void __thiscall (CCtrlEdit*, const char* sText)
constexpr unsigned int kCfgGetOptStr  = 0x0049EE54; // ZXString<char>* __thiscall (CConfig*, out*, int type, const char* key, const char* def)
constexpr unsigned int kCfgSetOptStr  = 0x0049EF0D; // int __thiscall (CConfig*, int type, const char* key, const char* value)
constexpr unsigned int kCfgSingleton  = 0x00BEBF9C; // CConfig* (TSingleton instance)

// exe-side ZXString<char> object layout is a single char* (see ZXString.h: T* m_pStr).
// We never free the buffer -- the exe functions below own it.
struct RawZxString { void* pStr; };

using GetTextFn   = void*(__thiscall*)(void*, RawZxString*);
using SetTextFn   = void(__thiscall*)(void*, const char*);
using GetOptStrFn = void*(__thiscall*)(void*, RawZxString*, int, const char*, const char*);
using SetOptStrFn = int(__thiscall*)(void*, int, const char*, const char*);
using OnCreateFn  = void(__thiscall*)(void*, void*);
using SetRetFn    = void(__thiscall*)(void*, int);

static GetTextFn   s_getText   = reinterpret_cast<GetTextFn>(kCtrlGetText);
static SetTextFn   s_setText   = reinterpret_cast<SetTextFn>(kCtrlSetText);
static GetOptStrFn s_getOptStr = reinterpret_cast<GetOptStrFn>(kCfgGetOptStr);
static SetOptStrFn s_setOptStr = reinterpret_cast<SetOptStrFn>(kCfgSetOptStr);

static OnCreateFn s_onCreate = reinterpret_cast<OnCreateFn>(kTitleOnCreate);
static SetRetFn   s_setRet   = reinterpret_cast<SetRetFn>(kTitleSetRet);

static constexpr int kGlobalOpt = 0;
static constexpr char kLastPasswordKey[] = "LastPassword";

// CUITitle member offsets (0262): m_pId +0xCC, m_pPassword +0xD4
static void** PasswordField(void* title) {
    return reinterpret_cast<void**>(reinterpret_cast<unsigned char*>(title) + 0xD4);
}

static void __declspec(noinline) FillPasswordFromConfig(void* title) {
    void* cfg = *reinterpret_cast<void**>(kCfgSingleton);
    void* pwCtrl = *PasswordField(title);
    if (!cfg || !pwCtrl) return;
    RawZxString out = { nullptr };
    s_getOptStr(cfg, &out, kGlobalOpt, kLastPasswordKey, "");
    const char* text = static_cast<const char*>(out.pStr);
    if (text && text[0]) s_setText(pwCtrl, text);
}

static void __declspec(noinline) SavePasswordToConfig(void* title) {
    void* cfg = *reinterpret_cast<void**>(kCfgSingleton);
    void* pwCtrl = *PasswordField(title);
    if (!cfg || !pwCtrl) return;
    RawZxString out = { nullptr };
    s_getText(pwCtrl, &out);
    const char* text = static_cast<const char*>(out.pStr);
    if (text && text[0]) s_setOptStr(cfg, kGlobalOpt, kLastPasswordKey, text);
}

// Free functions cannot use __thiscall in MSVC; __fastcall(this, edx_dummy, stack args)
// produces the same ABI as a __thiscall member (ecx=this, first real arg on stack).
static void __fastcall OnCreate_Hook(void* pThis, void* /*edx*/, void* pData) {
    s_onCreate(pThis, pData); // original first, so UI controls exist
    __try { FillPasswordFromConfig(pThis); }
    __except (EXCEPTION_EXECUTE_HANDLER) { OutputDebugStringA("[rememberpw] OnCreate fault\r\n"); }
}

static void __fastcall SetRet_Hook(void* pThis, void* /*edx*/, int nRet) {
    // nRet==1 = login (button/enter); ==2 = cancel (ESC). Save on login only.
    if (nRet == 1) {
        __try { SavePasswordToConfig(pThis); }
        __except (EXCEPTION_EXECUTE_HANDLER) { OutputDebugStringA("[rememberpw] SetRet fault\r\n"); }
    }
    s_setRet(pThis, nRet);
}

} // namespace RememberPassword

extern "C" bool RememberPassword_Install(bool enable) {
    if (!enable) return false;
    Memory::SetHook(true,
        reinterpret_cast<void**>(&RememberPassword::s_onCreate),
        reinterpret_cast<void*>(RememberPassword::OnCreate_Hook));
    Memory::SetHook(true,
        reinterpret_cast<void**>(&RememberPassword::s_setRet),
        reinterpret_cast<void*>(RememberPassword::SetRet_Hook));
    OutputDebugStringA("[rememberpw] hooks armed (OnCreate/SetRet)\r\n");
    return true;
}
