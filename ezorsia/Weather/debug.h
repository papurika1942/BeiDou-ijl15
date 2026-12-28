#pragma once

// R138 weather port diagnostics shim.
// R138b (diagnostic build): route the weather bundle's existing log macros to a
// real file logger (WeatherLog.cpp -> <client dir>\client.log + DebugView). The
// first link-verification build silenced them, which made an install failure
// indistinguishable from a working-but-invisible render. With these enabled the
// bundle's own 48 call sites (lamps/weather/accum/puddle/sfx/...) report exactly
// where the pipeline stops. LogMessage is gated by weather.weatherDiag so the
// shipped config can turn it off without a rebuild.
void LogMessage(const char* sFormat, ...);

#define LOG_ONCE(FORMAT, ...)                       \
    do {                                            \
        static bool bLogged__ = false;              \
        if (!bLogged__) {                           \
            bLogged__ = true;                       \
            LogMessage(FORMAT, __VA_ARGS__);        \
        }                                           \
    } while (0)

constexpr int kLogKeyCap = 64;
#define LOG_ONCE_PER_ID(KEY, FORMAT, ...)                                       \
    do {                                                                        \
        static int  aKeys__[kLogKeyCap] = {};                                   \
        static int  nKeys__ = 0;                                                \
        static bool bCapped__ = false;                                          \
        const int   nKey__ = (KEY);                                             \
        bool bSeen__ = false;                                                   \
        for (int i__ = 0; i__ < nKeys__; ++i__) {                               \
            if (aKeys__[i__] == nKey__) { bSeen__ = true; break; }              \
        }                                                                       \
        if (!bSeen__) {                                                         \
            if (nKeys__ < kLogKeyCap) {                                         \
                aKeys__[nKeys__++] = nKey__;                                    \
                LogMessage(FORMAT, __VA_ARGS__);                                \
            } else if (!bCapped__) {                                            \
                bCapped__ = true;                                               \
                LogMessage("    (%d distinct ids logged at this site; "         \
                           "further ones suppressed)", kLogKeyCap);             \
            }                                                                   \
        }                                                                       \
    } while (0)

#define DEBUG_MESSAGE(...) LogMessage(__VA_ARGS__)

// Unconditional diagnostic entry point for the R138b wiring probe. Not gated by
// weatherDiag; always written. Pinpoints which of Install / packet recv /
// LoadMap / Update tick actually fire on the target client.
void WeatherDiag(const char* sFormat, ...);
