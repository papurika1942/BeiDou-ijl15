#pragma once

void HookSelectCharMacFix(bool enable);
void SetRushProbe(bool enable);
void SetRushNoRush(int enable);   // R74: 0=off, nonzero=cancel assassinate dash
void SetAssassinDashClamp(int mode);  // R111: 0=log only, nonzero=clamp type-3 lunge
