#pragma once

void HookSelectCharMacFix(bool enable);
void SetRushProbe(bool enable);
void SetRushNoRush(int enable);   // R74: 0=off, nonzero=cancel assassinate dash
void SetAssassinDashClamp(int mode);  // R111: 0=log only, nonzero=clamp type-3 lunge
void SetAssassinDashMax(int px);      // R123: how many px of lunge to keep, 0=stay put (max 150)
void SetAssassinDashApply(int on);    // R133: 0=read-only probe (default), 1=write the clamped target
void SetAssassinBGateProbe(int on);   // R138c: 0=off (default), 1=log AddItem type-3 predecessor at 0x68AB85
// R152 route-B: rewrite the AddItem type-3/+150 lunge to its type-8 origin.
// mode 0=off (probe still governed by SetAssassinBGateProbe), 2=no-lunge rewrite.
// minDist/maxDist = |dx| window (default 100/220); requireWindow 1=gate on window,
// 0=gate on prev.type==8 only (immune to WZ lt.x changes).
void SetAssassinDashMode(int mode, int minDist, int maxDist, int requireWindow);
// R154: vertical gate for a lunge (default 200, capped 400). The historical
// |dy|<=2..4 only matched flat ground and let cross-platform lunges teleport.
void SetAssassinLungeMaxDy(int px);
// R166 (final): 4221001 always lands on the spot.  Rewrites the landing pair at
// the exit of the search (0x950DB4) so the dash state (+0x2b18/2b20/2b24), the
// CVecCtrl write (0x9B5E7F), the deferred apply (0x94E5E5) and the packet cmd=3
// all agree: no teleport, no flash-back, no terrain gate, no phantom touch hit.
// on=0 is a kill switch for A/B: it uninstalls nothing, it just makes the cave
// pass the original result through.
void SetAssassinFinisherInPlace(int on);

// R167 diag (read only): dash/assassinate movement tracing.  posProbe watches the
// CVecCtrl setter 0x9B5E7F for jumps >40px, dashProbe logs every 0x950747 tick for
// 4221001/1121006/21100002/5101002, atkProbe dumps the raw 0x2C attack packet.
// All three default to 0 -- with them off the dll is byte-identical in behaviour
// to the R166 shipping build.
void SetAssassinDashDiag(int posProbe, int dashProbe, int atkProbe);

// R168 diag (read only): the landing point a translation dash chooses (0x958096)
// and the attack-data record a 0x2C packet is built from (0x9529F4).  Both caves
// only read; with the key at 0 the dll behaves exactly like R167's j4 build.
void SetAssassinSceneProbe(int enable);
