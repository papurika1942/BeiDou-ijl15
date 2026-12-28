#include "stdafx.h"
#include "BossHP.h"
#include "CombatHooks.h"   // Scheme S: clear the oid->isBoss table on field dispose

const DWORD dw_TSingleton_CUIMiniMap___ms_pInstance = 0x00BED788;
const DWORD dwCField__ShowMobHpTag = 0x005336CA;
const DWORD dwCField__Init = 0x00528DBC; // CField::CField
const DWORD dwCField__Dispose = 0x00529035; // CField::~CField
const DWORD dwCUIToolTip__SetToolTip_String = 0x008E6E7D;
const DWORD dwCUIToolTip__ClearToolTip = 0x008E6E23;
const DWORD dwCUIToolTip__DisposeToolTip = 0x008E6BA3; // CUIToolTip::~CUIToolTip
const DWORD dwCUIToolTip__CreateToolTip = 0x008E49B5; // CUIToolTip::CUIToolTip
const DWORD dwCUserLocal__Update = 0x0094A144;

// R141: the authoritative CUserLocal object, captured every frame from the
// Update this-pointer. The weather ground effects (puddle footsteps / splashes)
// need the live player position; the WAND_EXT global 0xBEBF98 was proven dead on
// this client (R134/R135 read garbage (0,1)), so this hook is the only reliable
// source. Defined here, consumed by Weather/weather.cpp via extern.
void* g_pLiveUserLocal = nullptr;

char BossHP::aBossHpUIToolTip[1304];
double BossHP::dBossHpPercentage = 0;
bool BossHP::Enabled = true;
int BossHP::PercentOffsetY = 37;
int BossHP::ShowHpValue = 0; // R39/R40 baseline: percentage only; TIER>=41 reads config
int BossHP::nBossHp = 0;
int BossHP::nBossHpMax = 0;

// R104: format an int with thousands separators (e.g. 1234567 -> "1,234,567").
// Boss HP can reach seven digits, so sToolTip[20] in the old code was too small
// once numbers are appended; the caller now uses a 64-byte buffer.
static void FormatHpWithCommas(char* out, size_t cap, int value) {
	char digits[16];
	_itoa_s(value, digits, 10);
	const size_t len = strlen(digits);
	size_t w = 0;
	for (size_t i = 0; i < len && w + 1 < cap; ++i) {
		if (i > 0 && (len - i) % 3 == 0) {
			out[w++] = ',';
			if (w + 1 >= cap) break;
		}
		out[w++] = digits[i];
	}
	out[w] = '\0';
}

void BossHP::Hook() { // main method
	HookInternal();
}

void BossHP::HookInternal() {
	HookUpdate();
	HookShowMobHPTag();
	BossHP::HookDisposeField();
	HookInitField();
}

void BossHP::HookUpdate() {
	typedef void(__fastcall* UserLocal__Update_type)(void* pThis, void* edx);
	static auto _UserLocal__Update = reinterpret_cast<UserLocal__Update_type>(dwCUserLocal__Update);

	UserLocal__Update_type Hook = [](void* pThis, void* edx) -> void
	{
		g_pLiveUserLocal = pThis;   // R141: weather reads this for the player's standing point
		_UserLocal__Update(pThis, edx);
		DrawBossHpNumberIfNeed();
	};

	Memory::SetHook(true, reinterpret_cast<void**>(&_UserLocal__Update), Hook);
}

void BossHP::HookShowMobHPTag() {
	typedef void(__fastcall* Field__ShowMobHPTag_type)(void* pThis, void* edx, unsigned int dwMobID, int nColor, int nBgColor, int nHP, int nMaxHP);
	static auto _Field__ShowMobHPTag = reinterpret_cast<Field__ShowMobHPTag_type>(dwCField__ShowMobHpTag);

	Field__ShowMobHPTag_type Hook = [](void* pThis, void* edx, unsigned int dwMobID, int nColor, int nBgColor, int nHP, int nMaxHP) -> void
	{
		_Field__ShowMobHPTag(pThis, edx, dwMobID, nColor, nBgColor, nHP, nMaxHP);
		DrawBossHpNumber(nHP, nMaxHP);
	};
	Memory::SetHook(true, reinterpret_cast<void**>(&_Field__ShowMobHPTag), Hook);
}

void BossHP::HookInitField() {
	typedef void(__fastcall* Field__Init_Type)(void* pThis, void* edx);
	static auto _Field__Init = reinterpret_cast<Field__Init_Type>(dwCField__Init);

	Field__Init_Type Hook = [](void* pThis, void* edx) -> void
	{
		if (dBossHpPercentage > 0) {
			BossHP::DisposeBossHpNumber();
		}
		BossHP::DisposeToolTip((int)&aBossHpUIToolTip);
		BossHP::CreateToolTip((int)&aBossHpUIToolTip);
		_Field__Init(pThis, edx);
	};
	Memory::SetHook(true, reinterpret_cast<void**>(&_Field__Init), Hook);
}

void BossHP::HookDisposeField() {
	typedef void(__fastcall* Field__Dispose_Type)(void* pThis, void* edx);
	static auto _Field__Dispose = reinterpret_cast<Field__Dispose_Type>(dwCField__Dispose);

	Field__Dispose_Type Hook = [](void* pThis, void* edx) -> void
	{
		DisposeBossHpNumber();
		CombatHooks::BossIdentity::Clear();   // Scheme S: stale oids after map change
		CombatHooks::MistCache::Clear();       // mist objects are field-scoped
		_Field__Dispose(pThis, edx);
	};
	Memory::SetHook(true, reinterpret_cast<void**>(&_Field__Dispose), Hook);
}

void BossHP::DrawBossHpNumberIfNeed() {
	if (dBossHpPercentage > 0) {
		char sToolTip[64];
		if (ShowHpValue && nBossHpMax > 0) {
			char cur[24], max[24];
			FormatHpWithCommas(cur, sizeof(cur), nBossHp);
			FormatHpWithCommas(max, sizeof(max), nBossHpMax);
			sprintf_s(sToolTip, "%s/%s (%.2f%%)", cur, max, dBossHpPercentage);
		}
		else {
			sprintf_s(sToolTip, "%.2f%%", dBossHpPercentage);
		}
		BossHP::SetToolTip_String((int)&aBossHpUIToolTip, GetMiniMapWidth(), PercentOffsetY, sToolTip);
	}
}

void BossHP::DrawBossHpNumber(int nHP, int nMaxHP) {
	nBossHp = nHP;
	nBossHpMax = nMaxHP;
	if (nHP > 0) {
		dBossHpPercentage = static_cast<double>(nHP) / nMaxHP * 100.0;
	}
	else {
		dBossHpPercentage = 0;
		BossHP::ClearToolTip((int)&aBossHpUIToolTip);
	}
}

void BossHP::DisposeBossHpNumber() {
	dBossHpPercentage = 0;
	nBossHp = 0;
	nBossHpMax = 0;
	BossHP::ClearToolTip((int)&aBossHpUIToolTip);
}

// it's ToolTip region

typedef void(__fastcall* UIToolTip__SetToolTip_String_Type)(int pThis, void* edx, int x, int y, const char* sToolTip);
static auto _UIToolTip__SetToolTip_String = reinterpret_cast<UIToolTip__SetToolTip_String_Type>(dwCUIToolTip__SetToolTip_String);

void BossHP::SetToolTip_String(int instance, int x, int y, const char* sToolTip) {
	_UIToolTip__SetToolTip_String(instance, 0, x, y, sToolTip);
}

typedef void(__fastcall* UIToolTip__ClearToolTip_Type)(int pThis, void* edx);
static auto _UIToolTip__ClearToolTip = reinterpret_cast<UIToolTip__ClearToolTip_Type>(dwCUIToolTip__ClearToolTip);

void BossHP::ClearToolTip(int instance) {
	_UIToolTip__ClearToolTip(instance, 0);
}

typedef void(__fastcall* UIToolTip__DisposeToolTip_Type)(int pThis, void* edx);
static auto _UIToolTip__DisposeToolTip = reinterpret_cast<UIToolTip__DisposeToolTip_Type>(dwCUIToolTip__DisposeToolTip);

void BossHP::DisposeToolTip(int instance)
{
	_UIToolTip__DisposeToolTip(instance, 0);
}

typedef void(__fastcall* UIToolTip__CreateToolTip_Type)(int pThis, void* edx);
static auto _UIToolTip__CreateToolTip = reinterpret_cast<UIToolTip__CreateToolTip_Type>(dwCUIToolTip__CreateToolTip);

void BossHP::CreateToolTip(int instance)
{
	_UIToolTip__CreateToolTip(instance, 0);
}

int ReadInt(const DWORD dwAddress) {
	int nResult = -1;
	DWORD dwOldProtect;
	VirtualProtect((void*)dwAddress, sizeof(int), PAGE_EXECUTE_READ, &dwOldProtect);
	nResult = *reinterpret_cast<unsigned int*>(dwAddress);
	VirtualProtect((void*)dwAddress, sizeof(int), dwOldProtect, &dwOldProtect);
	return nResult;
}

int BossHP::GetMiniMapWidth() {
	return ReadInt(ReadInt(dw_TSingleton_CUIMiniMap___ms_pInstance) + 0x24); // 
}