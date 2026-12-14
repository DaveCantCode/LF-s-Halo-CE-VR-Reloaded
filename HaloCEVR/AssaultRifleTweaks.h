#pragma once
#include <cstdint>
#include <vector>

class Config;
class BoolProperty;
class FloatProperty;

// Optional, ON by default ("AssaultRifleTweaks" setting; it's how the mod was tuned and played).
//
// How you hold it changes your own rifle's spread:
//   two handed aim                   -> the tweaks' tight spread (stock if the tweaks are off)
//   one hand, nothing in the other   -> Halo's STOCK spread, 2 growing to 6.5 degrees (AssaultRifleOneHandedStockSpread)
//   dual wielding                    -> STOCK x AssaultRifleDualWieldSpread (default 1.25: 2.5 growing to 8.1 degrees),
//                                       whether or not the tweaks are on
// The spread is written into the trigger just for the duration of Halo's FireWeapon for your gun-hand rifle and put
// straight back, so nobody else's rifle is affected.
//
// Stock assault rifle (bloodgulch): 15 rounds a second, 60 round magazine, 10 damage a bullet (pistol 25),
// spread 2 degrees growing to 6.5 while the trigger is held.
// With the tweaks on:
//   - accuracy like the pistol: spread 0.2 growing to 2 degrees (trigger +0x7C / +0x80, radians; Halo blends the two
//     by how long the trigger is held - checked in halo.exe at 0x4C51FE)
//   - damage x AssaultRifleDamageMultiplier (1.1 = 11 a bullet): the bullet's damage effect
//     ("...\assault rifle\bullet", jpt! +0x1D0 lower bound, +0x1D4/+0x1D8 upper bounds; 10/10/10 on bloodgulch)
// These are changed in memory once a level has loaded, so no game files are touched; switching the setting off
// puts the original numbers back. They're the weapon's own numbers, so anyone firing an assault rifle gets them
// (marines in the campaign, and later on the Flood).
class AssaultRifleTweaks
{
public:
	void RegisterConfig(Config& config);
	// Once per frame
	void Update();
	// Around Halo's FireWeapon (from the hook): the dual wield spread for your gun-hand assault rifle
	void BeginPlayerShot(struct HaloID& weaponID, short triggerIndex);
	void EndPlayerShot();

protected:
	struct Patch
	{
		uint32_t address;
		int count;          // floats
		float original[3];
		bool bDamage;       // scaled by the damage multiplier; otherwise set to the pistol-like spread
	};

	void Find(uint32_t tagArray, uint32_t tagCount);
	void Apply(bool bOn, float damageMultiplier);

	BoolProperty* c_Enabled = nullptr;
	FloatProperty* c_DamageMultiplier = nullptr;
	FloatProperty* c_DualWieldSpread = nullptr;
	BoolProperty* c_OneHandedStock = nullptr;
	bool bLoggedOneHandedSpread = false;
	bool bShotPatched = false;
	uint32_t shotAddress = 0;
	float shotRestore[2] = {};
	bool bLoggedDualSpread = false;
	uint32_t mapKey[3] = {};
	bool bScanned = false;
	bool bApplied = false;
	float appliedMultiplier = 1.0f;
	std::vector<Patch> patches;
};
