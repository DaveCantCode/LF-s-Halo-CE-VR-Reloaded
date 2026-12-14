#pragma once
#include <unordered_map>
#include <unordered_set>
#include <cstdint>
#include "Maths/Vectors.h"
#include "Helpers/Objects.h"
#include "WeaponHandler.h"

class Config;
class BoolProperty;
class StringProperty;
class FloatProperty;

// Spawns objects using Halo's own object creation functions (located by signature).
// Halo's query function takes the tag and parent on the stack with the query buffer in EAX;
// the create function takes the query and an object "type" (0 = created locally) and returns the new ID.
class ObjectSpawner
{
public:
	// Finds the functions. Safe to call more than once; returns false if they couldn't be found.
	bool Init();
	bool IsReady() const { return queryFunction != 0 && createFunction != 0; }

	// Returns an ID with id == 0xffff on failure
	HaloID Spawn(HaloID tagID, const Vector3& position);

protected:
	bool bTriedInit = false;
	uintptr_t queryFunction = 0;
	uintptr_t createFunction = 0;
};

// Halo's own inventory functions, found by signature in halo.exe (checked offline against the user's exe:
// each pattern matches exactly once). All of them work on object IDs and don't check the salt, so callers
// must pass IDs they've just validated.
//   unit_add_weapon          0x56D400  EAX = weapon, ECX = unit, push int16 mode (1 = like a pickup), returns AL
//   unit_drop_current_weapon 0x56DEC0  push byte force, push unit (cdecl), returns AL
//   player_set_desired_weapon 0x472100 EAX = unit, push int16 slot
//   object wall check        0x4F7B70  ECX = &from, push ignore object, push object: casts from 'from' to the object; if
//                                      something's in between, moves the object to the hit point and reconnects it to the
//                                      map. Halo runs it from the character's centre after a drop. Doesn't move it otherwise.
//   unit_can_take_weapon     0x56DA80  EAX = weapon, ECX = unit; 0 if the unit already has a weapon with that tag
//   object_set_position      0x4F52C0  ESI = &position, EDI = object; finds the map location for the point, disconnects
//                                      the object, writes +0x5C, reconnects it (Halo's own way of moving an object)
//   unit_get_eye_point       0x568F80  ECX = unit, EDI = &out (3 floats); the point Halo casts its drop wall check from
//   unit_detach_item         0x56ED00  push item, push unit (cdecl); puts an inventory item into the world (handles
//                                      items that aren't in the character's hands; Halo then clears the slot itself)
class EngineWeapons
{
public:
	bool Init();
	bool IsReady() const { return addWeapon && dropWeapon && setPosition; }
	bool CanSetDesired() const { return setDesired != 0; }

	bool AddWeapon(HaloID unit, HaloID weapon, int16_t mode);
	bool DropCurrentWeapon(HaloID unit, bool bForce);
	bool SetDesiredWeapon(HaloID unit, int16_t slot);
	bool KeepOnNearSideOf(HaloID object, HaloID ignore, const Vector3& from);
	bool SetObjectPosition(HaloID object, const Vector3& position);
	bool GetUnitEyePoint(HaloID unit, Vector3& out);
	bool DetachToWorld(HaloID unit, HaloID item);
	bool ActivateObject(HaloID object); // so Halo updates it every tick (a picked-up gun that isn't readied)
	bool CanActivate() const { return activateObject != 0; }
	bool IsLocalGame() const; // not a network client (dual wield edits the inventory and fires by hand)
	bool UnitHasWeaponWithTag(HaloID unit, HaloID weapon); // true = already carries this kind of weapon

	// Set if an engine call ever faults; everything using these turns itself off for the session
	bool HasFaulted() const { return bFaulted; }

protected:
	bool bTriedInit = false;
	bool bFaulted = false;
	uintptr_t addWeapon = 0;
	uintptr_t dropWeapon = 0;
	uintptr_t setDesired = 0;
	uintptr_t setPosition = 0;
	uintptr_t canTakeWeapon = 0;
	uintptr_t setObjectPosition = 0;
	uintptr_t unitEyePoint = 0;
	uintptr_t detachItem = 0;
	uintptr_t activateObject = 0;
	uintptr_t gameConnection = 0; // address of the int16 connection type
};

// When you walk over a pistol/needler and take its ammo, Halo deletes the emptied weapon.
// This puts an empty one back in the same place so it can still be picked up (and reloaded by hand).
class WeaponHusks
{
public:
	void RegisterConfig(Config& config);
	void Update(); // once per frame from the input update
	void OnMapLoaded();

	// A weapon the player just dropped by hand: never treat it vanishing as an ammo pickup
	void IgnoreObject(const HaloID& id);

	// A weapon lying loose in the world (not in anyone's inventory, not hidden, connected to the map)
	static bool IsLooseWeapon(BaseDynamicObject* object);

	ObjectSpawner spawner;

protected:
	struct Snapshot
	{
		HaloID objectID;
		HaloID tagID;
		Vector3 position;
		Vector3 facing;
		Vector3 up;
		float distanceToPlayerSqr;
		int missingFrames = 0;
	};

	bool IsWatchedType(WeaponType type) const;
	static BaseDynamicObject* GetObjectChecked(const HaloID& id);
	void RestoreHusk(const Snapshot& snapshot);

	std::unordered_map<uint32_t, Snapshot> tracked;
	std::unordered_set<uint32_t> ourHusks;           // husks we spawned (don't respawn these if Halo removes them)
	std::unordered_set<uint32_t> ignored;            // weapons dropped by hand
	std::unordered_map<uint32_t, WeaponType> tagTypes;
	int framesUntilScan = 0;
	int respawnBudget = 10;                          // per few seconds, in case something loops
	int budgetFrames = 0;

	BoolProperty* c_Enabled = nullptr;
	StringProperty* c_Weapons = nullptr;
	FloatProperty* c_PickupRadius = nullptr;
};
