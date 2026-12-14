#include "AssaultRifleTweaks.h"
#include "Logger.h"
#include "Config/Config.h"
#include "Helpers/Menus.h"
#include "Helpers/Objects.h"
#include "Game.h"
#include <windows.h>
#include <cstring>
#include <algorithm>

static const uint32_t TagBase = 0x40440000;
static const uint32_t TagSpace = 0x1800000;
static const uint32_t FourCC_Tags = 0x74616773;         // 'tags'
static const uint32_t FourCC_Weapon = 0x77656170;       // 'weap'
static const uint32_t FourCC_DamageEffect = 0x6A707421; // 'jpt!'

// Pistol-like spread, in radians (0.2 and 2 degrees)
static const float NewSpread[2] = { 0.0034907f, 0.0349066f };

static bool InTagSpace(uint32_t address, uint32_t size)
{
	return address >= TagBase && size < TagSpace && address - TagBase <= TagSpace - size;
}

// Tag data is Halo's own memory: read and write it under an SEH guard
static __declspec(noinline) bool SafeRead(void* destination, uint32_t address, uint32_t size)
{
	__try
	{
		memcpy(destination, reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), size);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

static __declspec(noinline) bool SafeWrite(uint32_t address, const void* source, uint32_t size)
{
	__try
	{
		memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(address)), source, size);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

static uint32_t ReadU32(uint32_t address)
{
	uint32_t value = 0;
	if (!InTagSpace(address, 4) || !SafeRead(&value, address, 4))
	{
		return 0;
	}
	return value;
}

static bool NameEndsWith(uint32_t namePointer, const char* ending, char (&name)[257])
{
	memset(name, 0, sizeof(name));
	if (!InTagSpace(namePointer, 256) || !SafeRead(name, namePointer, 256))
	{
		return false;
	}
	const size_t length = strnlen(name, 256);
	const size_t endingLength = strlen(ending);
	return length >= endingLength && strcmp(name + length - endingLength, ending) == 0;
}

void AssaultRifleTweaks::RegisterConfig(Config& config)
{
	c_Enabled = config.RegisterBool("AssaultRifleTweaks", "Optional: makes the assault rifle as accurate as the pistol (spread 0.2 degrees growing to 2 while you hold the trigger, instead of 2 growing to 6.5) and multiplies its damage by AssaultRifleDamageMultiplier. Changes the weapon in memory each level, no game files are touched. Affects anyone using an assault rifle", true);
	c_DamageMultiplier = config.RegisterFloat("AssaultRifleDamageMultiplier", "Assault rifle damage multiplier while AssaultRifleTweaks is on (1.1 = 11 damage a bullet instead of 10)", 1.1f);
	c_OneHandedStock = config.RegisterBool("AssaultRifleOneHandedStockSpread", "With AssaultRifleTweaks on: holding the assault rifle in one hand (no two handed aim, no second gun) gives Halo's stock spread (2 degrees growing to 6.5); the tighter spread is for two handed aim only", true);
	c_DualWieldSpread = config.RegisterFloat("AssaultRifleDualWieldSpread", "While you dual wield with an assault rifle in your gun hand, its spread is the stock spread times this (stock is 2 degrees growing to 6.5; 1.25 = 2.5 growing to 8.1). Applies whether AssaultRifleTweaks is on or off, and only to your own shots", 1.25f);
}

void AssaultRifleTweaks::BeginPlayerShot(HaloID& weaponID, short triggerIndex)
{
	bShotPatched = false;
	if (!c_DualWieldSpread || triggerIndex < 0 || triggerIndex > 7)
	{
		return;
	}

	// Which spread this shot gets:
	//   dual wielding                         -> stock x AssaultRifleDualWieldSpread
	//   one handed (no two handed aim)        -> stock (only differs from what's there while the tweaks are on)
	//   two handed                            -> leave it (the tweaks' tight spread, or stock if they're off)
	const bool bDual = Game::instance.dualWield.IsActive();
	const bool bOneHanded = !bDual && !Game::instance.bUseTwoHandAim && bApplied && c_OneHandedStock && c_OneHandedStock->Value();
	if (!bDual && !bOneHanded)
	{
		return;
	}

	// Your gun-hand gun (off-hand shots don't come through the hook), and an assault rifle
	BaseDynamicObject* weapon = Helpers::GetDynamicObject(weaponID);
	HaloID playerID;
	if (!weapon || !Helpers::GetLocalPlayerID(playerID) || weapon->parent != playerID || Game::instance.dualWield.IsOffWeapon(weaponID))
	{
		return;
	}
	if (Game::instance.holsters.GetType(weaponID) != WeaponType::AssaultRifle)
	{
		return;
	}

	// Its trigger's spread (tag header at 0x40440000: tag array +0x00, tag count +0x0C, 'tags' +0x24; 32 byte entries,
	// data +0x14; triggers: count +0x4FC, address +0x500, 0x114 bytes each; spread at +0x7C/+0x80)
	uint32_t header[10] = {};
	if (!SafeRead(header, TagBase, sizeof(header)) || header[9] != FourCC_Tags)
	{
		return;
	}
	const uint32_t tagIndex = weapon->tagID.index;
	if (tagIndex >= header[3] || tagIndex > 65535)
	{
		return;
	}
	const uint32_t entry = header[0] + tagIndex * 32;
	if (ReadU32(entry) != FourCC_Weapon)
	{
		return;
	}
	const uint32_t data = ReadU32(entry + 0x14);
	if (!InTagSpace(data, 0x504))
	{
		return;
	}
	const uint32_t triggerCount = ReadU32(data + 0x4FC);
	const uint32_t triggers = ReadU32(data + 0x500);
	if (static_cast<uint32_t>(triggerIndex) >= triggerCount || triggerCount > 8 || !InTagSpace(triggers, triggerCount * 0x114))
	{
		return;
	}
	const uint32_t address = triggers + triggerIndex * 0x114 + 0x7C;
	float current[2] = {};
	if (!SafeRead(current, address, sizeof(current)))
	{
		return;
	}

	// The stock spread: what the tweaks saved if they've changed it, otherwise what's there
	float stock[2] = { current[0], current[1] };
	if (bApplied)
	{
		for (const Patch& patch : patches)
		{
			if (!patch.bDamage && patch.address == address)
			{
				stock[0] = patch.original[0];
				stock[1] = patch.original[1];
			}
		}
	}
	if (!(stock[0] >= 0.0f && stock[0] < 0.5f && stock[1] >= 0.0f && stock[1] < 0.5f))
	{
		return; // not a spread
	}

	const float multiplier = bDual ? (std::max)(0.1f, (std::min)(c_DualWieldSpread->Value(), 5.0f)) : 1.0f;
	const float wanted[2] = { (std::min)(stock[0] * multiplier, 0.6f), (std::min)(stock[1] * multiplier, 0.6f) };
	if (wanted[0] == current[0] && wanted[1] == current[1])
	{
		return; // already what it should be
	}
	if (SafeWrite(address, wanted, sizeof(wanted)))
	{
		bShotPatched = true;
		shotAddress = address;
		shotRestore[0] = current[0];
		shotRestore[1] = current[1];
		bool& bLogged = bDual ? bLoggedDualSpread : bLoggedOneHandedSpread;
		if (!bLogged)
		{
			bLogged = true;
			Logger::log << "[AssaultRifleTweaks] " << (bDual ? "Dual wielding" : "Held one handed") << ": your assault rifle's spread is "
				<< (wanted[0] * 57.29578f) << " to " << (wanted[1] * 57.29578f) << " degrees (stock x" << multiplier << ")" << std::endl;
		}
	}
}

void AssaultRifleTweaks::EndPlayerShot()
{
	if (bShotPatched)
	{
		SafeWrite(shotAddress, shotRestore, sizeof(shotRestore));
		bShotPatched = false;
	}
}

void AssaultRifleTweaks::Find(uint32_t tagArray, uint32_t tagCount)
{
	patches.clear();
	if (tagCount == 0 || tagCount > 65535 || !InTagSpace(tagArray, tagCount * 32))
	{
		return;
	}

	for (uint32_t i = 0; i < tagCount; i++)
	{
		const uint32_t entry = tagArray + i * 32;
		const uint32_t group = ReadU32(entry);
		if (group != FourCC_Weapon && group != FourCC_DamageEffect)
		{
			continue;
		}
		char name[257];
		const uint32_t data = ReadU32(entry + 0x14);

		if (group == FourCC_Weapon && NameEndsWith(ReadU32(entry + 0x10), "\\assault rifle\\assault rifle", name))
		{
			// Triggers: count +0x4FC, address +0x500, 0x114 bytes each; spread at +0x7C/+0x80
			if (!InTagSpace(data, 0x504))
			{
				continue;
			}
			const uint32_t triggerCount = ReadU32(data + 0x4FC);
			const uint32_t triggers = ReadU32(data + 0x500);
			if (triggerCount == 0 || triggerCount > 8 || !InTagSpace(triggers, triggerCount * 0x114))
			{
				continue;
			}
			for (uint32_t t = 0; t < triggerCount; t++)
			{
				Patch patch{};
				patch.address = triggers + t * 0x114 + 0x7C;
				patch.count = 2;
				patch.bDamage = false;
				if (!SafeRead(patch.original, patch.address, 2 * sizeof(float)))
				{
					continue;
				}
				const float a = patch.original[0], b = patch.original[1];
				if (!(a >= 0.0f && a < 0.5f && b >= 0.0f && b < 0.5f)) // 0 to about 30 degrees, or it isn't a spread
				{
					continue;
				}
				patches.push_back(patch);
				Logger::log << "[AssaultRifleTweaks] Found " << name << " trigger " << t << ": spread " << (a * 57.29578f) << " to " << (b * 57.29578f) << " degrees" << std::endl;
			}
		}
		else if (group == FourCC_DamageEffect && NameEndsWith(ReadU32(entry + 0x10), "\\assault rifle\\bullet", name))
		{
			// Damage: lower bound +0x1D0, upper bounds +0x1D4/+0x1D8
			Patch patch{};
			patch.address = data + 0x1D0;
			patch.count = 3;
			patch.bDamage = true;
			if (!InTagSpace(patch.address, 12) || !SafeRead(patch.original, patch.address, 3 * sizeof(float)))
			{
				continue;
			}
			bool bSane = true;
			for (int k = 0; k < 3; k++)
			{
				bSane &= patch.original[k] >= 0.0f && patch.original[k] < 1000.0f;
			}
			if (!bSane)
			{
				continue;
			}
			patches.push_back(patch);
			Logger::log << "[AssaultRifleTweaks] Found " << name << ": damage " << patch.original[0] << ", " << patch.original[1] << " to " << patch.original[2] << std::endl;
		}
	}
	if (patches.empty())
	{
		Logger::log << "[AssaultRifleTweaks] No assault rifle in this level" << std::endl;
	}
}

void AssaultRifleTweaks::Apply(bool bOn, float damageMultiplier)
{
	int written = 0;
	for (const Patch& patch : patches)
	{
		float values[3];
		for (int k = 0; k < patch.count; k++)
		{
			values[k] = !bOn ? patch.original[k] : patch.bDamage ? patch.original[k] * damageMultiplier : NewSpread[k];
		}
		if (SafeWrite(patch.address, values, patch.count * sizeof(float)))
		{
			written++;
		}
	}
	bApplied = bOn;
	appliedMultiplier = damageMultiplier;
	if (!patches.empty())
	{
		if (bOn)
		{
			Logger::log << "[AssaultRifleTweaks] On: spread 0.2 to 2 degrees, damage x" << damageMultiplier;
		}
		else
		{
			Logger::log << "[AssaultRifleTweaks] Off: assault rifle back to normal";
		}
		Logger::log << " (" << written << " of " << patches.size() << " values written)" << std::endl;
	}
}

void AssaultRifleTweaks::Update()
{
	if (!c_Enabled || !c_DamageMultiplier)
	{
		return;
	}

	// Tag memory is being replaced while a level loads: forget everything, look again afterwards
	if (Helpers::IsLoading() || Helpers::IsCampaignLoading())
	{
		bScanned = false;
		bApplied = false;
		patches.clear();
		return;
	}

	// Tag header at 0x40440000: tag array +0x00, scenario +0x04, CRC +0x08, tag count +0x0C, 'tags' +0x24
	uint32_t header[10] = {};
	if (!SafeRead(header, TagBase, sizeof(header)) || header[9] != FourCC_Tags)
	{
		return;
	}
	if (header[1] != mapKey[0] || header[2] != mapKey[1] || header[3] != mapKey[2])
	{
		// A different level is loaded: its tag data is fresh, nothing of ours in it
		mapKey[0] = header[1];
		mapKey[1] = header[2];
		mapKey[2] = header[3];
		bScanned = false;
		bApplied = false;
		patches.clear();
	}

	const bool bWant = c_Enabled->Value();
	const float multiplier = (std::max)(0.1f, (std::min)(c_DamageMultiplier->Value(), 5.0f));
	if (bWant == bApplied && (!bWant || multiplier == appliedMultiplier))
	{
		return;
	}

	if (!bScanned)
	{
		bScanned = true;
		Find(header[0], header[3]);
	}
	Apply(bWant, multiplier);
}
