// R138b diagnostic logger for the weather port. Compiled with PCH off.
// Mirrors the upstream debug.h.snippet LogMessage: append to <client>\client.log
// (FILE_SHARE_READ so it can be tailed live) and echo to DebugView.
#include "pch.h"
#include <windows.h>
#include <strsafe.h>
#include <cstdio>

namespace WeatherLog {
volatile int g_diag = 0;   // set from config weather.weatherDiag (1=verbose bundle logs)
}
extern "C" void WeatherLog_SetDiag(int v) { WeatherLog::g_diag = v; }

static void ResolveLogPath(char* out, size_t cb) {
    if (out[0]) return;
    GetModuleFileNameA(nullptr, out, (DWORD)cb);
    char* slash = strrchr(out, '\\');
    if (slash) {
        StringCbCopyA(slash + 1, cb - (size_t)(slash + 1 - out), "client.log");
    }
}

static void WriteLine(const char* text) {
    OutputDebugStringA(text);
    static char path[MAX_PATH] = {};
    ResolveLogPath(path, sizeof(path));
    if (!path[0]) return;
    HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, text, (DWORD)strlen(text), &written, nullptr);
    CloseHandle(h);
}

void LogMessage(const char* pszFormat, ...) {
    if (!WeatherLog::g_diag) return;   // bundled module logs gated by config
    char dest[1024];
    va_list args;
    va_start(args, pszFormat);
    StringCbVPrintfA(dest, sizeof(dest), pszFormat, args);
    va_end(args);
    WriteLine(dest);
}

void WeatherDiag(const char* pszFormat, ...) {
    // Always-on: this is the R138b wiring probe, not module chatter.
    char dest[1024];
    va_list args;
    va_start(args, pszFormat);
    StringCbVPrintfA(dest, sizeof(dest), pszFormat, args);
    va_end(args);
    WriteLine(dest);
}
