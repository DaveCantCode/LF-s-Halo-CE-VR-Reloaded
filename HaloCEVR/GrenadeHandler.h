#pragma once
#include <chrono>
#include <cstdint>
#include "Maths/Vectors.h"
#include "Helpers/Objects.h"
#include "WeaponHusks.h"

class Config;
class BoolProperty;
class IntProperty;
class FloatProperty;
class Vector3Property;

// Physical grenades: grab a frag or plasma off your chest with your off hand, pull the off hand trigger to arm it,
// and throw it. Halo still spawns a real grenade (so bouncing, sticking and fuse times are all stock).
//
// Arming starts Halo's own throw, so Halo creates the grenade while it's still in your hand. Halo's release is then
// held back until you let go of the grip; at that moment the mod releases it and puts it at your palm with your hand's
// velocity (Pavlov style: where and how hard it goes is all your arm, not the crosshair or Halo's throw animation).
class GrenadeHandler
{
public:
	void RegisterConfig(Config& config);

	// Called from InputHandler every frame after the game controls are written. Returns true while a grenade
	// owns the off hand grip, so manual reloading / two handed aim / swap hands should ignore it.
	bool Update(bool bInVehicle, bool bGripPressed, bool bGripChanged, bool bArmPressed, bool bArmChanged);

	// From the ThrowGrenade hook (Halo's grenade release function). True = skip Halo's release this time: the armed
	// grenade is still in your hand.
	bool ShouldHoldRelease(HaloID& unitID, bool bNormalRelease);
	// Just before Halo releases a unit's grenade
	void BeforeGrenadeRelease(HaloID& unitID);
	// Just after Halo released a unit's grenade
	void OnGrenadeThrown(HaloID& unitID);

	bool IsHolding() const { return heldType >= 0; }
	bool IsThrowPending() const { return bThrowPending; }
	bool IsEnabled() const;

protected:
	enum GrenadeType { Frag = 0, Plasma = 1 };

	bool ReadGrenadeState(BaseDynamicObject* player, int& outIndex, int& outFrag, int& outPlasma) const;
	int ReadHaloThrowState(BaseDynamicObject* player) const;
	void SetGrenadeControls(int switchGrenades, int throwGrenade, int zoom) const;
	void Pulse(float duration, float frequency, float amplitude, float delay = 0.0f) const;
	void ApplyThrow(HaloID grenadeID);
	void ReleaseNow(HaloID playerID);
	void Reset();
	void ResetAll();

	int heldType = -1;       // -1 = empty hand
	bool bArmed = false;
	std::chrono::steady_clock::time_point armedAt;

	// Halo's side of the throw
	bool bRequested = false;     // we've pressed Halo's grenade button for the armed grenade
	bool bHaveHaloGrenade = false; // Halo has created it (still attached to the character's hand)
	HaloID haloGrenade = { 0xffff, 0xffff };
	HaloID releasingGrenade = { 0xffff, 0xffff }; // captured just before Halo's own release runs

	// You've let go: waiting for the grenade to be released and placed
	bool bThrowPending = false;
	int pendingType = -1;
	Vector3 pendingVelocity;      // world units per second (your hand, after the multiplier)
	Vector3 releasePosition;      // world position of your palm when you let go
	Vector3 releasePlayerVelocity; // your character's velocity when you let go (world units per tick)
	std::chrono::steady_clock::time_point pendingSince;

	std::chrono::steady_clock::time_point lastUpdateTime;
	std::chrono::steady_clock::time_point lastSwitchTime;
	int lastLoggedIndex = -100;
	bool bDirectReleaseFailed = false; // Halo faulted in a direct release: always let Halo release it itself
	bool bLetHaloRelease = false;      // this throw only

	EngineWeapons engine; // Halo's own object move + wall check, the same ones the gun throw uses

	// Recent hand velocities with timestamps, so the throw can use the fastest moment of the swing
	static const int VelocitySamples = 32;
	Vector3 velocityHistory[VelocitySamples];
	std::chrono::steady_clock::time_point velocityTimes[VelocitySamples];
	int velocityCursor = 0;
	Vector3 GetThrowVelocity(std::chrono::steady_clock::time_point now) const;

	BoolProperty* c_Enabled = nullptr;
	BoolProperty* c_PhysicalOnly = nullptr;
	BoolProperty* c_DebugDraw = nullptr;
	Vector3Property* c_FragSlot = nullptr;
	Vector3Property* c_PlasmaSlot = nullptr;
	FloatProperty* c_SlotRadius = nullptr;
	FloatProperty* c_ModelScale = nullptr;
	FloatProperty* c_ThrowStrength = nullptr;
	FloatProperty* c_MinThrowSpeed = nullptr;
	FloatProperty* c_MaxThrowSpeed = nullptr;
	IntProperty* c_IndexOffset = nullptr;
	IntProperty* c_CountOffset = nullptr;
};
