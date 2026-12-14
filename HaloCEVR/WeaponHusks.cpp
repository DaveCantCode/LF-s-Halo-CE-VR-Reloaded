#include "WeaponHusks.h"
#include "Game.h"
#include "Logger.h"
#include "Config/Config.h"
#include "Hooking/SigScanner.h"
#include "Helpers/Assets.h"
#include <sstream>
#include <cstring>

// ---------------------------------------------------------------------------------------------
// ObjectSpawner
//
// Byte patterns for Halo's object creation functions, as documented by the open source Chimera project.
// The patterns sit a few bytes into each function, hence the signature offsets.
// ---------------------------------------------------------------------------------------------

bool ObjectSpawner::Init()
{
	if (bTriedInit)
	{
		return IsReady();
	}
	bTriedInit = true;

	Offset query = { "CreateObjectQuery", 0, "53 8b 5c 24 0c 56 8b f0 33 c0", 6, 0 };
	Offset create = { "CreateObject", 0, "56 83 ce ff 85 c9 57", 24, 0 };

	if (SigScanner::UpdateOffset(query, false) < 0 || SigScanner::UpdateOffset(create, false) < 0)
	{
		Logger::log << "[Spawner] Couldn't find Halo's object creation functions, spawning disabled" << std::endl;
		return false;
	}

	queryFunction = static_cast<uintptr_t>(query.Address);
	createFunction = static_cast<uintptr_t>(create.Address);
	Logger::log << "[Spawner] Object creation functions found" << std::endl;
	return true;
}

HaloID ObjectSpawner::Spawn(HaloID tagID, const Vector3& position)
{
	HaloID result;
	result.index = 0xffff;
	result.id = 0xffff;

	if (!Init())
	{
		return result;
	}

	// Halo fills in a creation query for the tag, we set where it goes, then it creates the object from it
	alignas(4) uint8_t query[1024] = {};
	uint8_t* queryPtr = query;

	uint32_t tag;
	memcpy(&tag, &tagID, sizeof(tag));
	uint32_t parent = 0xFFFFFFFF;
	uintptr_t queryFn = queryFunction;
	uintptr_t createFn = createFunction;

	__asm
	{
		push parent
		push tag
		mov eax, queryPtr
		call queryFn
		add esp, 8
	}

	const uint32_t noPlayer = 0xFFFFFFFF;
	memcpy(query + 0x08, &noPlayer, sizeof(noPlayer));  // owning player
	memcpy(query + 0x18, &position, sizeof(Vector3));   // world position

	uint32_t objectType = 0; // created by the local machine (campaign)
	uint32_t created = 0xFFFFFFFF;

	__asm
	{
		push objectType
		push queryPtr
		call createFn
		add esp, 8
		mov created, eax
	}

	memcpy(&result, &created, sizeof(result));
	return result;
}

// ---------------------------------------------------------------------------------------------
// EngineWeapons
//
// Found by reading the user's halo.exe offline (see the comment in WeaponHusks.h). Known offsets are
// relative to the module base (0x400000) so the scanner can confirm them without a full scan.
// Each raw call is a tiny function holding nothing but the __asm and an SEH guard (no C++ objects,
// never inlined), returning -1 if Halo faulted.
// ---------------------------------------------------------------------------------------------

static __declspec(noinline) int RawAddWeapon(uintptr_t fn, uint32_t unit, uint32_t weapon, uint32_t mode)
{
	int result = 0;
	__try
	{
		__asm
		{
			push mode
			mov eax, weapon
			mov ecx, unit
			call fn
			add esp, 4
			movzx eax, al
			mov result, eax
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return result;
}

static __declspec(noinline) int RawDropWeapon(uintptr_t fn, uint32_t unit, uint32_t force)
{
	int result = 0;
	__try
	{
		__asm
		{
			push force
			push unit
			call fn
			add esp, 8
			movzx eax, al
			mov result, eax
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return result;
}

static __declspec(noinline) int RawSetDesired(uintptr_t fn, uint32_t unit, uint32_t slot)
{
	__try
	{
		__asm
		{
			push slot
			mov eax, unit
			call fn
			add esp, 4
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return 1;
}

static __declspec(noinline) int RawKeepOnNearSideOf(uintptr_t fn, uint32_t object, uint32_t ignore, const float* position)
{
	int result = 0;
	__try
	{
		__asm
		{
			push ignore
			push object
			mov ecx, position
			call fn
			add esp, 8
			movzx eax, al
			mov result, eax
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return result;
}

static __declspec(noinline) int RawCanTake(uintptr_t fn, uint32_t unit, uint32_t weapon)
{
	int result = 0;
	__try
	{
		__asm
		{
			mov eax, weapon
			mov ecx, unit
			call fn
			movzx eax, al
			mov result, eax
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return result;
}

static __declspec(noinline) int RawSetObjectPosition(uintptr_t fn, uint32_t object, const float* position)
{
	__try
	{
		__asm
		{
			mov esi, position
			mov edi, object
			call fn
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return 1;
}

static __declspec(noinline) int RawUnitEyePoint(uintptr_t fn, uint32_t unit, float* outPoint)
{
	__try
	{
		__asm
		{
			mov ecx, unit
			mov edi, outPoint
			call fn
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return 1;
}

static __declspec(noinline) int RawDetachItem(uintptr_t fn, uint32_t unit, uint32_t item)
{
	__try
	{
		__asm
		{
			push item
			push unit
			call fn
			add esp, 8
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return 1;
}

static __declspec(noinline) int RawActivate(uintptr_t fn, uint32_t object)
{
	__try
	{
		__asm
		{
			mov eax, object
			call fn
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return 1;
}

static __declspec(noinline) int RawReadInt16(uintptr_t address, int16_t* outValue)
{
	__try
	{
		*outValue = *reinterpret_cast<volatile int16_t*>(address);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return -1;
	}
	return 1;
}

static uint32_t RawID(const HaloID& id)
{
	uint32_t raw;
	memcpy(&raw, &id, sizeof(raw));
	return raw;
}

bool EngineWeapons::Init()
{
	if (bTriedInit)
	{
		return IsReady();
	}
	bTriedInit = true;

	Offset add = { "UnitAddWeapon", 0x16D400, "83 ec 08 53 55 56 57 6a 03 8b f8 8b f1 32 db e8 ?? ?? ?? ?? 6a 04 8b cf 89 44 24 1c e8 ?? ?? ?? ?? 83 c4 08 66 83 3d ?? ?? ?? ?? 01", 0, 0 };
	Offset drop = { "UnitDropCurrentWeapon", 0x16DEC0, "51 8b 0d ?? ?? ?? ?? 8b 51 34 53 55 8b 6c 24 10 8b c5 25 ff ff 00 00 56 8d 04 40 57 8b 7c 82 08 66 8b 87 f2 02 00 00 83 ce ff", 0, 0 };
	Offset desired = { "PlayerSetDesiredWeapon", 0x72100, "8b 0d ?? ?? ?? ?? 8b 51 34 25 ff ff 00 00 8d 04 40 8b 44 82 08 8b 80 18 02 00 00 83 f8 ff 74 ?? 8b 0d ?? ?? ?? ?? 8b 51 34 25 ff ff 00 00 c1 e0 09 66 8b 44 10 02 66 3d ff ff 74 ?? 8b 0d ?? ?? ?? ?? 66 8b 54 24 04 0f bf c0 c1 e0 06 66 89 54 08 30 c3", 0, 0 };
	Offset setPos = { "ObjectSetPosition", 0xF7B70, "83 ec 64 53 8b 1d ?? ?? ?? ?? 55 8b 6c 24 70 56 8b c5 25 ff ff 00 00 8d 34 40 8b 43 34 57 c1 e6 02 8b 7c 30 08 d9 47 5c", 0, 0 };
	Offset canTake = { "UnitCanTakeWeapon", 0x16DA80, "53 55 56 81 e1 ff ff 00 00 57 8b 3d ?? ?? ?? ?? 8b 57 34 25 ff ff 00 00 8d 0c 49 8b 4c 8a 08 8d 04 40 8b 54 82 08 b0 01", 0, 0 };

	if (SigScanner::UpdateOffset(add, false) >= 0) addWeapon = static_cast<uintptr_t>(add.Address);
	if (SigScanner::UpdateOffset(drop, false) >= 0) dropWeapon = static_cast<uintptr_t>(drop.Address);
	if (SigScanner::UpdateOffset(desired, false) >= 0) setDesired = static_cast<uintptr_t>(desired.Address);
	if (SigScanner::UpdateOffset(setPos, false) >= 0) setPosition = static_cast<uintptr_t>(setPos.Address);
	if (SigScanner::UpdateOffset(canTake, false) >= 0) canTakeWeapon = static_cast<uintptr_t>(canTake.Address);

	Offset objectPos = { "ObjectSetPosition", 0xF52C0, "83 ec 10 8b 0d ?? ?? ?? ?? 53 8b d6 33 c0 e8 ?? ?? ?? ?? 83 f8 ff 89 44 24 08 75 07 66 89 44 24 0c eb 1e 8b 0d ?? ?? ?? ?? 8b 91 e4 00 00 00", 0, 0 };
	Offset eyePoint = { "UnitGetEyePoint", 0x168F80, "a1 ?? ?? ?? ?? 8b 50 34 83 ec 6c 53 8b c1 25 ff ff 00 00 8d 04 40 55 8b 2d ?? ?? ?? ?? 56 8b 74 82 08 8b 06 25 ff ff 00 00 c1 e0 05 8b 5c 28 14 8b 86 1c 01 00 00 83 f8 ff", 0, 0 };
	if (SigScanner::UpdateOffset(objectPos, false) >= 0) setObjectPosition = static_cast<uintptr_t>(objectPos.Address);
	if (SigScanner::UpdateOffset(eyePoint, false) >= 0) unitEyePoint = static_cast<uintptr_t>(eyePoint.Address);
	Offset detach = { "UnitDetachItem", 0x16ED00, "83 ec 34 a1 ?? ?? ?? ?? 8b 48 34 8b 44 24 38 53 55 56 8b 74 24 48 25 ff ff 00 00 8b ee 81 e5 ff ff 00 00 8d 14 40 8b 44 91 08", 0, 0 };
	if (SigScanner::UpdateOffset(detach, false) >= 0) detachItem = static_cast<uintptr_t>(detach.Address);
	// Marks an object (parent -1) as active so Halo runs its per-tick update (for weapons: cooling, overheat).
	// Guns Halo puts away itself get this; unit_add_weapon doesn't do it.
	Offset activate = { "ObjectActivate", 0xF50F0, "8b 0d ?? ?? ?? ?? 8b 51 34 25 ff ff 00 00 8d 04 40 8a 4c 82 02 f6 c1 01 8d 04 82 8b 50 08 75 18 f7 42 10 00 00 10 00 75 0f", 0, 0 };
	if (SigScanner::UpdateOffset(activate, false) >= 0) activateObject = static_cast<uintptr_t>(activate.Address);
	// "movsx eax, word [game connection]" in the weapon code: 0 = local game, 1 = network client, 2 = host
	Offset connection = { "GameConnection", 0xC4520, "0f bf 05 ?? ?? ?? ?? 48 74 18 48 75 26 8b 45 00 f6 c4 20 74 09 80 3d", 0, 0 };
	if (SigScanner::UpdateOffset(connection, false) >= 0)
	{
		uint32_t address;
		memcpy(&address, reinterpret_cast<const void*>(static_cast<uintptr_t>(connection.Address) + 3), sizeof(address));
		gameConnection = address;
	}

	Logger::log << "[EngineWeapons] add=" << (addWeapon != 0) << " drop=" << (dropWeapon != 0) << " desired=" << (setDesired != 0)
		<< " wallCheck=" << (setPosition != 0) << " canTake=" << (canTakeWeapon != 0)
		<< " objectPosition=" << (setObjectPosition != 0) << " eyePoint=" << (unitEyePoint != 0) << " detach=" << (detachItem != 0)
		<< " activate=" << (activateObject != 0) << " connection=" << (gameConnection != 0)
		<< (IsReady() ? " - physical weapons available" : " - physical weapons DISABLED (functions not found)") << std::endl;
	if (IsReady() && !canTakeWeapon)
	{
		Logger::log << "[EngineWeapons] Duplicate check not found: PhysicalWeaponsAllowDuplicates = false can't be enforced" << std::endl;
	}
	return IsReady();
}

bool EngineWeapons::AddWeapon(HaloID unit, HaloID weapon, int16_t mode)
{
	if (bFaulted || !addWeapon) return false;
	const int r = RawAddWeapon(addWeapon, RawID(unit), RawID(weapon), static_cast<uint32_t>(static_cast<uint16_t>(mode)));
	if (r < 0)
	{
		bFaulted = true;
		Logger::log << "[EngineWeapons] Halo faulted in unit_add_weapon, physical weapons off for this session" << std::endl;
		return false;
	}
	return r != 0;
}

bool EngineWeapons::DropCurrentWeapon(HaloID unit, bool bForce)
{
	if (bFaulted || !dropWeapon) return false;
	const int r = RawDropWeapon(dropWeapon, RawID(unit), bForce ? 1u : 0u);
	if (r < 0)
	{
		bFaulted = true;
		Logger::log << "[EngineWeapons] Halo faulted in unit_drop_current_weapon, physical weapons off for this session" << std::endl;
		return false;
	}
	return r != 0;
}

bool EngineWeapons::SetDesiredWeapon(HaloID unit, int16_t slot)
{
	if (bFaulted || !setDesired) return false;
	if (RawSetDesired(setDesired, RawID(unit), static_cast<uint32_t>(static_cast<uint16_t>(slot))) < 0)
	{
		bFaulted = true;
		Logger::log << "[EngineWeapons] Halo faulted in player_set_desired_weapon, physical weapons off for this session" << std::endl;
		return false;
	}
	return true;
}

bool EngineWeapons::KeepOnNearSideOf(HaloID object, HaloID ignore, const Vector3& position)
{
	if (bFaulted || !setPosition) return false;
	float pos[3] = { position.x, position.y, position.z };
	const int r = RawKeepOnNearSideOf(setPosition, RawID(object), RawID(ignore), pos);
	if (r < 0)
	{
		bFaulted = true;
		Logger::log << "[EngineWeapons] Halo faulted in object_set_position, physical weapons off for this session" << std::endl;
		return false;
	}
	return r != 0;
}

bool EngineWeapons::SetObjectPosition(HaloID object, const Vector3& position)
{
	if (bFaulted || !setObjectPosition) return false;
	float pos[3] = { position.x, position.y, position.z };
	if (RawSetObjectPosition(setObjectPosition, RawID(object), pos) < 0)
	{
		bFaulted = true;
		Logger::log << "[EngineWeapons] Halo faulted in object_set_position, physical weapons off for this session" << std::endl;
		return false;
	}
	return true;
}

bool EngineWeapons::GetUnitEyePoint(HaloID unit, Vector3& out)
{
	if (bFaulted || !unitEyePoint) return false;
	float point[3] = {};
	if (RawUnitEyePoint(unitEyePoint, RawID(unit), point) < 0)
	{
		bFaulted = true;
		Logger::log << "[EngineWeapons] Halo faulted in unit_get_eye_point, physical weapons off for this session" << std::endl;
		return false;
	}
	out = Vector3(point[0], point[1], point[2]);
	return true;
}

bool EngineWeapons::DetachToWorld(HaloID unit, HaloID item)
{
	if (bFaulted || !detachItem) return false;
	if (RawDetachItem(detachItem, RawID(unit), RawID(item)) < 0)
	{
		bFaulted = true;
		Logger::log << "[EngineWeapons] Halo faulted in unit_detach_item, physical weapons off for this session" << std::endl;
		return false;
	}
	return true;
}

bool EngineWeapons::ActivateObject(HaloID object)
{
	if (bFaulted || !activateObject) return false;
	if (RawActivate(activateObject, RawID(object)) < 0)
	{
		bFaulted = true;
		Logger::log << "[EngineWeapons] Halo faulted in object_activate, physical weapons off for this session" << std::endl;
		return false;
	}
	return true;
}

bool EngineWeapons::IsLocalGame() const
{
	if (!gameConnection) return false;
	int16_t value = -1;
	return RawReadInt16(gameConnection, &value) > 0 && value == 0;
}

bool EngineWeapons::UnitHasWeaponWithTag(HaloID unit, HaloID weapon)
{
	if (bFaulted || !canTakeWeapon) return false;
	const int r = RawCanTake(canTakeWeapon, RawID(unit), RawID(weapon));
	if (r < 0)
	{
		bFaulted = true;
		Logger::log << "[EngineWeapons] Halo faulted in unit_can_take_weapon, physical weapons off for this session" << std::endl;
		return false;
	}
	return r == 0;
}

// ---------------------------------------------------------------------------------------------
// WeaponHusks
// ---------------------------------------------------------------------------------------------

static uint32_t Key(const HaloID& id)
{
	return (static_cast<uint32_t>(id.index) << 16) | id.id;
}

void WeaponHusks::RegisterConfig(Config& config)
{
	c_Enabled = config.RegisterBool("KeepEmptyWeapons", "When you take the ammo out of a weapon on the ground, leave the empty weapon there instead of letting it vanish", true);
	c_Weapons = config.RegisterString("KeepEmptyWeaponsTypes", "Which weapons are left behind empty: comma separated from pistol, needler, rifle, shotgun, sniper, rocket, flamethrower, fuelrod", "pistol,needler");
	c_PickupRadius = config.RegisterFloat("KeepEmptyWeaponsRadius", "A weapon that vanishes within this many metres of you counts as an ammo pickup", 1.5f);
}

void WeaponHusks::OnMapLoaded()
{
	tracked.clear();
	ourHusks.clear();
	ignored.clear();
	tagTypes.clear();
}

bool WeaponHusks::IsWatchedType(WeaponType type) const
{
	const char* name = nullptr;
	switch (type)
	{
	case WeaponType::Pistol: name = "pistol"; break;
	case WeaponType::Needler: name = "needler"; break;
	case WeaponType::AssaultRifle: name = "rifle"; break;
	case WeaponType::Shotgun: name = "shotgun"; break;
	case WeaponType::Sniper: name = "sniper"; break;
	case WeaponType::RocketLauncher: name = "rocket"; break;
	case WeaponType::Flamethrower: name = "flamethrower"; break;
	case WeaponType::FuelRod: name = "fuelrod"; break;
	default: return false; // plasma weapons run on battery, there's no ammo to take
	}

	std::stringstream ss(c_Weapons->Value());
	std::string item;
	while (std::getline(ss, item, ','))
	{
		item.erase(0, item.find_first_not_of(' '));
		item.erase(item.find_last_not_of(' ') + 1);
		if (item == name)
		{
			return true;
		}
	}
	return false;
}

BaseDynamicObject* WeaponHusks::GetObjectChecked(const HaloID& id)
{
	// Unlike Helpers::GetDynamicObject this also checks the salt, so a new object reusing the slot isn't mistaken for the old one
	ObjectTable& table = Helpers::GetObjectTable();
	if (id.index >= table.currentSize)
	{
		return nullptr;
	}
	ObjectDatum& datum = table.elements[id.index];
	if (datum.id != id.id)
	{
		return nullptr;
	}
	return datum.dynamicObject;
}

void WeaponHusks::Update()
{
	if (!c_Enabled || !c_Enabled->Value())
	{
		return;
	}

	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	if (!player)
	{
		return;
	}

	if (++budgetFrames > 300)
	{
		budgetFrames = 0;
		respawnBudget = 10;
	}

	// Scanning the whole object table every frame is wasteful; every third frame is plenty to catch a pickup
	if (--framesUntilScan > 0)
	{
		return;
	}
	framesUntilScan = 3;

	const float watchRadius = Game::instance.MetresToWorld(4.0f);
	const float pickupRadius = Game::instance.MetresToWorld(c_PickupRadius->Value());

	ObjectTable& table = Helpers::GetObjectTable();
	std::unordered_set<uint32_t> seen;

	for (uint16_t i = 0; i < table.currentSize; i++)
	{
		ObjectDatum& datum = table.elements[i];
		BaseDynamicObject* object = datum.dynamicObject;
		if (!object || datum.id == 0 || object->N0000027E != ObjectType::WEAPON)
		{
			continue;
		}

		// Only weapons lying loose in the world. Weapons in someone's inventory that aren't in their hands have no
		// parent either, so the flags have to be checked too.
		if (!IsLooseWeapon(object))
		{
			continue;
		}

		const Vector3 offset = object->position - player->position;
		const float distSqr = offset.lengthSqr();
		if (distSqr > watchRadius * watchRadius)
		{
			continue;
		}

		// Work out the weapon type once per tag
		const uint32_t tagKey = Key(object->tagID);
		auto typeIt = tagTypes.find(tagKey);
		if (typeIt == tagTypes.end())
		{
			Asset_Weapon* asset = Helpers::GetTypedAsset<Asset_Weapon>(object->tagID);
			if (!asset || !asset->WeaponAsset)
			{
				continue;
			}
			typeIt = tagTypes.emplace(tagKey, WeaponHandler::GetWeaponType(asset)).first;
		}
		if (!IsWatchedType(typeIt->second))
		{
			continue;
		}

		HaloID objectID;
		objectID.index = i;
		objectID.id = datum.id;
		const uint32_t key = Key(objectID);
		seen.insert(key);

		// A weapon dropped by hand only needs ignoring until it's seen lying in the world;
		// after that it's an ordinary weapon (taking its ammo later should leave the empty gun as usual)
		ignored.erase(key);

		Snapshot& snapshot = tracked[key];
		snapshot.objectID = objectID;
		snapshot.tagID = object->tagID;
		snapshot.position = object->position;
		snapshot.facing = object->facingDir;
		snapshot.up = object->upDirection;
		snapshot.distanceToPlayerSqr = distSqr;
		snapshot.missingFrames = 0;
	}

	// Anything we were watching that's gone?
	for (auto it = tracked.begin(); it != tracked.end();)
	{
		if (seen.count(it->first))
		{
			++it;
			continue;
		}

		const Snapshot snapshot = it->second;
		const uint32_t key = it->first;
		it = tracked.erase(it);

		if (GetObjectChecked(snapshot.objectID))
		{
			// Still exists: picked up as a weapon, walked out of range, etc.
			continue;
		}

		if (snapshot.distanceToPlayerSqr > pickupRadius * pickupRadius)
		{
			// Removed far from the player, e.g. Halo's cleanup - not an ammo pickup
			continue;
		}

		if (ignored.count(key))
		{
			// Dropped by hand and then removed by Halo (e.g. a drained plasma gun): that's not an ammo pickup
			ignored.erase(key);
			continue;
		}

		if (ourHusks.count(key))
		{
			// Halo removed an empty weapon we put back. Don't fight it (that'd just loop), but note it.
			Logger::log << "[Husks] Halo removed an empty weapon we restored" << std::endl;
			ourHusks.erase(key);
			continue;
		}

		RestoreHusk(snapshot);
	}
}

void WeaponHusks::IgnoreObject(const HaloID& id)
{
	if (ignored.size() > 64)
	{
		ignored.clear(); // only ever needed for a moment; never let it grow
	}
	ignored.insert(Key(id));
}

bool WeaponHusks::IsLooseWeapon(BaseDynamicObject* object)
{
	if (!object || object->N0000027E != ObjectType::WEAPON || object->parent.id != 0xffff)
	{
		return false;
	}

	// From halo.exe: weapons put in an inventory are hidden (+0x10 bit 0), disconnected from the map
	// (+0x10 bit 0x800 cleared) and flagged as carried (+0x1F4 bits 0/1). Dropping one reverses all three.
	const uint8_t* raw = reinterpret_cast<const uint8_t*>(object);
	uint32_t flags;
	uint32_t itemFlags;
	memcpy(&flags, raw + 0x10, sizeof(flags));
	memcpy(&itemFlags, raw + 0x1F4, sizeof(itemFlags));
	return (flags & 0x800) != 0 && (flags & 0x1) == 0 && (itemFlags & 0x3) == 0;
}

void WeaponHusks::RestoreHusk(const Snapshot& snapshot)
{
	if (respawnBudget <= 0)
	{
		return;
	}
	respawnBudget--;

	HaloID tagID = snapshot.tagID;
	const HaloID newID = spawner.Spawn(tagID, snapshot.position);
	BaseDynamicObject* object = GetObjectChecked(newID);
	if (!object)
	{
		Logger::log << "[Husks] Couldn't create an empty replacement weapon" << std::endl;
		return;
	}

	object->facingDir = snapshot.facing;
	object->upDirection = snapshot.up;
	object->velocity = Vector3(0.0f, 0.0f, 0.0f);

	WeaponDynamicObject* weapon = static_cast<WeaponDynamicObject*>(object);
	weapon->weaponData[0].ammo = 0;
	weapon->weaponData[0].reserveAmmo = 0;

	ourHusks.insert(Key(newID));
	Logger::log << "[Husks] Left an empty weapon behind at (" << snapshot.position.x << ", " << snapshot.position.y << ", " << snapshot.position.z << ")" << std::endl;
}
