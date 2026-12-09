#pragma once

// R138 weather port: hook.h shim. Bridges kaentake's declarative hook macros
// onto ezorsia's Memory class (Microsoft Detours). Same semantics as kaentake
// src/hook.h.
#include "debug.h"
#include "../Memory.h"
#include <cstdint>
#include <cstring>
#include <type_traits>

#define ATTACH_HOOK(TARGET, DETOUR) \
    Memory::SetHook(true, reinterpret_cast<void**>(&TARGET), CastHook(&DETOUR))

#define MEMBER_AT(T, OFFSET, NAME) \
    __declspec(property(get = get_##NAME, put = set_##NAME)) T NAME; \
    __forceinline const T& get_##NAME() const { \
        return *reinterpret_cast<const T*>(reinterpret_cast<uintptr_t>(this) + OFFSET); \
    } \
    __forceinline T& get_##NAME() { \
        return *reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(this) + OFFSET); \
    } \
    __forceinline void set_##NAME(const T& value) { \
        *reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(this) + OFFSET) = const_cast<T&>(value); \
    } \
    __forceinline void set_##NAME(T& value) { \
        *reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(this) + OFFSET) = value; \
    }

#define MEMBER_ARRAY_AT(T, OFFSET, NAME, N) \
    __declspec(property(get = get_##NAME)) T(&NAME)[N]; \
    __forceinline T(&get_##NAME())[N] { \
        return *reinterpret_cast<T(*)[N]>(reinterpret_cast<uintptr_t>(this) + OFFSET); \
    }

#define MEMBER_HOOK(T, ADDRESS, NAME, ...) \
    inline static auto NAME = reinterpret_cast<T(__thiscall*)(void*, __VA_ARGS__)>(ADDRESS); \
    T NAME##_hook(__VA_ARGS__);

#define TO_UINTPTR(VALUE) ((uintptr_t)(VALUE))
#define TO_PVOID(VALUE)   ((void*)(VALUE))

template <typename T>
constexpr auto CastHook(T fn) -> void* {
    union { T fn; void* p; } u;
    u.fn = fn;
    return u.p;
}

inline bool AttachHook(void** ppTarget, void* pDetour) {
    return Memory::SetHook(true, ppTarget, pDetour);
}

inline void PatchMemory(void* pAddress, void* pValue, size_t uSize) {
    if (Memory::UseVirtuProtect) {
        DWORD oldProtect;
        VirtualProtect(pAddress, uSize, PAGE_EXECUTE_READWRITE, &oldProtect);
        memcpy(pAddress, pValue, uSize);
        DWORD temp;
        VirtualProtect(pAddress, uSize, oldProtect, &temp);
    } else {
        memcpy(pAddress, pValue, uSize);
    }
}

template <typename T> void Patch1(T pAddress, unsigned char uValue) {
    PatchMemory(TO_PVOID(pAddress), &uValue, sizeof(uValue));
}
template <typename T> void Patch4(T pAddress, unsigned int uValue) {
    PatchMemory(TO_PVOID(pAddress), &uValue, sizeof(uValue));
}
template <typename T> void PatchStr(T pAddress, const char* sValue) {
    PatchMemory(TO_PVOID(pAddress), const_cast<char*>(sValue), strlen(sValue));
}
template <typename T, typename U> void PatchNop(T pAddress, U pDestination) {
    size_t uSize = TO_UINTPTR(pDestination) - TO_UINTPTR(pAddress);
    void* pValue = malloc(uSize);
    memset(pValue, 0x90, uSize);
    PatchMemory(TO_PVOID(pAddress), pValue, uSize);
    free(pValue);
}
template <typename T, typename U> void PatchJmp(T pAddress, U pDestination) {
    Patch1(pAddress, 0xE9);
    Patch4(TO_UINTPTR(pAddress) + 1, TO_UINTPTR(pDestination) - TO_UINTPTR(pAddress) - 5);
}
template <typename T, typename U> void PatchCall(T pAddress, U pDestination, size_t uSize = 5) {
    if (uSize < 5) { OutputDebugStringA("[weather hook] PatchCall uSize<5\n"); return; }
    Patch1(pAddress, 0xE8);
    Patch4(TO_UINTPTR(pAddress) + 1, TO_UINTPTR(pDestination) - TO_UINTPTR(pAddress) - 5);
    if (uSize > 5) PatchNop(TO_UINTPTR(pAddress) + 5, TO_UINTPTR(pAddress) + uSize);
}
