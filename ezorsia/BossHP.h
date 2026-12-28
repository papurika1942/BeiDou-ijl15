#pragma once

class BossHP
{
public:
	// R41 baseline merge: [bosshp] switches. Enabled=false skips every hook.
	static bool Enabled;
	static int PercentOffsetY; // y offset of the "%" tooltip (was hard-coded 37)
	static int ShowHpValue;    // R104: 0=percentage only (R39/R40 default), 1=+absolute HP
	static void Hook();
private:
	static char aBossHpUIToolTip[1304];
	static double dBossHpPercentage;
	static int nBossHp;        // R104: last sampled absolute HP
	static int nBossHpMax;     // R104: last sampled max HP
	//
	static void HookInternal();
	static void HookUpdate();
	static void HookShowMobHPTag();
	static void HookDisposeField();
	static void HookInitField();
	//
	static void SetToolTip_String(int instance, int x, int y, const char* sToolTip);
	static void ClearToolTip(int instance);
	static void DisposeToolTip(int instance);
	static void CreateToolTip(int instance);
	//
	static void DrawBossHpNumberIfNeed();
	static void DrawBossHpNumber(int nHP, int nMaxHP);
	static void DisposeBossHpNumber();
	//
	static int GetMiniMapWidth();

};