#pragma once
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <chrono>
#include <cstdint>
#include "Maths/Vectors.h"
#include "Helpers/Objects.h"
#include "WeaponHandler.h"
#include "WeaponHusks.h"

class Config;
class BoolProperty;
class IntProperty;
class FloatProperty;
class Vector3Property;

// Body holsters and physical weapons.
//
// Holsters: two hip slots (one handed weapons) and two back slots (any weapon). Press the gun hand's grip at a slot
// to stow the gun you're holding there, draw the gun stowed there, or swap. With your hand empty the gun Halo still
// has equipped is hidden and can't fire ("empty hand").
//
// Physical weapons (needs Halo's inventory functions, found by signature):
//   - hold the gun hand grip ~0.5 s (tick), then let go -> the gun leaves your hand (a flick throws it). It's the real
//     weapon object, so it keeps its ammo and its manual reload state.
//   - empty hand + grip near a weapon lying in the world -> it goes into your hand.
//   - up to 4 weapons: Halo's 2 weapon limit only exists in its own pickup code.
class HolsterHandler
{
public:
	void RegisterConfig(Config& config);

	// Once per frame from the input update, after the game controls have been written
	void Update(bool bInVehicle);
	void OnMapLoaded();

	bool IsEnabled() const;
	bool IsUnarmed() const { return IsEnabled() && bUnarmed; }

	static bool IsOneHanded(WeaponType type);
	static bool FitsHip(WeaponType type);
	static bool FitsBack(WeaponType type);

	// Off hand palm is on the gun, ahead of the gun hand along the barrel (for two handed aim)
	bool IsOffhandOnForegrip() const;

	// ---- Dual wielding ----
	enum { SlotHipLeft = 0, SlotHipRight = 1, SlotBackLeft = 2, SlotBackRight = 3 };
	static bool IsHipSlot(int slot) { return slot == SlotHipLeft || slot == SlotHipRight; }
	static bool SlotAcceptsType(int slot, WeaponType type) { return SlotAccepts(slot, type); }
	// The holster a hand (VR space position) is in, or -1
	int SlotAt(const Vector3& handPosVR) const;
	// The gun stowed in a holster (not in either hand)
	bool GetStowedWeapon(int slot, HaloID& out);
	// Holster bookkeeping for a gun the off hand puts away / takes out
	void StowInSlot(const HaloID& weapon, int slot);
	void ReleaseSlot(const HaloID& weapon);
	bool IsSlotFree(int slot);
	// Make this inventory gun Halo's current weapon (the off-hand gun taking over the main hand)
	bool DrawToHand(const HaloID& weapon);
	WeaponType GetType(const HaloID& weapon) { return TypeOf(weapon); }

	EngineWeapons engine;

protected:
	friend class DualWield; // reuses the inventory, pickup search and engine call spacing
	enum Slot { HipLeft = 0, HipRight = 1, BackLeft = 2, BackRight = 3, NumSlots = 4, NoSlot = -1 };
	static const int InventorySize = 4;

	struct Inventory
	{
		HaloID weapons[InventorySize];
		uint32_t keys[InventorySize];
		bool bHas[InventorySize];
		int count = 0;
		int current = -1;      // index into weapons, -1 = nothing in hand as far as Halo's concerned
		int desired = -1;
		uint32_t currentKey = 0xffffffff;
	};

	bool ReadInventory(BaseDynamicObject* player, Inventory& out) const;
	WeaponType TypeOf(const HaloID& weaponID);
	int AssignSlot(uint32_t weaponKey, WeaponType type);
	static bool SlotAccepts(int slot, WeaponType type);
	void SetControls(bool bBlockFire, int switchWeapons, bool bBlockPickup) const;
	void Pulse(float duration, float frequency, float amplitude, float delay = 0.0f) const;
	void Buzz() const; // "can't do that"
	void BuzzFull() const; // three taps: "you're carrying all the weapons you can"
	int MaxWeapons() const;
	void StartDraw(const Inventory& inv, int index, HaloID playerID, std::chrono::steady_clock::time_point now);

	// Physical weapons
	bool IsPhysicalEnabled() const;
	bool CanCallEngine(std::chrono::steady_clock::time_point now) const;
	BaseDynamicObject* FindPickupCandidate(const Vector3& handWorld, HaloID& outID) const;
	void TryPickup(BaseDynamicObject* player, HaloID playerID, const Inventory& inv, const Vector3& handWorld, std::chrono::steady_clock::time_point now);
	// Into the inventory and readied by Halo (the gun hand's normal pickup). False (with a buzz) if refused.
	bool PickUpWeapon(BaseDynamicObject* player, HaloID playerID, const Inventory& inv, const HaloID& weaponID, std::chrono::steady_clock::time_point now);
	// A holster for this gun: its own, else a free one that fits (alsoFreeSlot counts as free). NoSlot if none.
	int FreeSlotFor(uint32_t weaponKey, WeaponType type, int alsoFreeSlot);
	void TryDrop(BaseDynamicObject* player, HaloID playerID, const Inventory& inv, std::chrono::steady_clock::time_point now);
	Vector3 GetThrowVelocity(std::chrono::steady_clock::time_point now) const;
	bool IsInteractingWithWeapon() const;
	static BaseDynamicObject* GetObjectChecked(const HaloID& id);
	void ResetGesture();

	std::unordered_map<uint32_t, int> slotOf;   // weapon object key -> slot
	std::unordered_map<uint32_t, WeaponType> tagTypes;
	std::unordered_set<uint32_t> loggedNoSlot;

	bool bUnarmed = false;
	uint32_t drawTarget = 0xffffffff;          // weapon we're switching to, waiting for Halo
	int drawSlot = -1;
	bool bDirectDraw = false;                  // drawn with player_set_desired_weapon (no button pulses)
	std::chrono::steady_clock::time_point drawRequested;
	std::chrono::steady_clock::time_point lastSwitchPulse;
	uint32_t lastCurrentKey = 0xffffffff;

	// Drop gesture
	bool bGripTracking = false;   // gun grip went down away from a holster while holding a gun
	bool bDropArmed = false;
	bool bDropCancelled = false;  // off hand grabbed on during the hold: stays cancelled until the gun grip is released
	bool bLastLeftHanded = false;
	std::chrono::steady_clock::time_point gripStart;
	bool bDropPending = false;    // drop released while the previous engine call was too recent
	std::chrono::steady_clock::time_point dropPendingSince;

	// After a drop Halo readies the next gun by itself; that one stays hidden (your hand is empty)
	bool bDropTransition = false;
	uint32_t droppedKey = 0xffffffff;
	std::vector<uint32_t> keysAtDrop;
	std::chrono::steady_clock::time_point dropTime;

	std::chrono::steady_clock::time_point lastEngineCall;
	int framesUntilCandidateScan = 0;
	HaloID candidateID = { 0xffff, 0xffff };

	// Recent gun hand velocities (world units per second), for throwing
	static const int VelocitySamples = 32;
	Vector3 velocityHistory[VelocitySamples];
	std::chrono::steady_clock::time_point velocityTimes[VelocitySamples];
	int velocityCursor = 0;

	BoolProperty* c_Enabled = nullptr;
	BoolProperty* c_DebugDraw = nullptr;
	Vector3Property* c_Slots[NumSlots] = {};
	FloatProperty* c_SlotRadius = nullptr;
	BoolProperty* c_ShowBack = nullptr;
	IntProperty* c_InventoryOffset = nullptr;
	IntProperty* c_CurrentIndexOffset = nullptr;

	BoolProperty* c_Physical = nullptr;
	FloatProperty* c_DropHoldTime = nullptr;
	FloatProperty* c_PickupRadius = nullptr;
	FloatProperty* c_FloorReach = nullptr;
	BoolProperty* c_ForegripOnly = nullptr;
	FloatProperty* c_ForegripRadius = nullptr;
	FloatProperty* c_ThrowMultiplier = nullptr;
	IntProperty* c_MaxWeapons = nullptr;
	BoolProperty* c_AllowDuplicates = nullptr;
};
