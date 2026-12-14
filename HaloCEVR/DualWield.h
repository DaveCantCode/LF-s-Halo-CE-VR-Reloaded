#pragma once
#include <chrono>
#include <cstdint>
#include "Maths/Vectors.h"
#include "Maths/Matrices.h"
#include "Helpers/Objects.h"
#include "WeaponHandler.h"
#include "HolsterHandler.h"
#include "ManualReload.h"
#include "OffhandViewModel.h"
#include "FireSounds.h"

class Config;
class BoolProperty;
class FloatProperty;
class Vector3Property;

// Dual wielding.
//
// Halo only ever has one weapon in its hands. The off-hand gun stays a normal inventory weapon (one of the 4 slots);
// we draw its model in your off hand and fire it through Halo's own FireWeapon, with the gun briefly marked as held
// by you and your character briefly moved to the off hand's muzzle (the same trick the mod already uses to make the
// main gun fire from your controller).
//
//   Gun hand holding a pistol / plasma pistol / plasma rifle / needler:
//     off hand grips a hip holster with one of those in it, or one lying in the world -> it's in your off hand
//   While dual wielding:
//     off-hand trigger fires it, off-hand B drops its magazine
//     off-hand grip at a holster -> holster it (swaps with the gun there, if that one can be dual wielded)
//     off-hand grip held ~0.5 s (tick), let go -> drop it (a flick throws it)
//     holster or drop the gun-hand gun -> the off-hand gun becomes your main gun (that hand becomes the gun hand),
//       so you can reload it with your free hand
//     no grip-pass hand swapping, no two handed aim, no grenades/magazines from the off hand
class DualWield
{
public:
	void RegisterConfig(Config& config);
	void OnMapLoaded();

	// Once per frame from the input update, after the holsters
	void Update(bool bInVehicle);

	bool IsEnabled() const;
	bool IsActive() const { return bActive; }
	// Dual wielding, and the gun hand's sniper rifle shouldn't show its crosshair (the caller checks it's a sniper rifle)
	bool HidesSniperCrosshair() const;
	// The off-hand gun's magazine is out and your empty gun hand should fetch one: a grip at the pouch is for that
	// (not the holster or a weapon on the floor the wrist happens to be near)
	bool WantsPouchGrab() const { return bActive && bReloadInfoValid && !reloadInfo.bMagInserted && reloadHand == ReloadHand::Empty; }
	bool IsOffWeapon(const HaloID& weapon) const;
	static bool IsDualWieldable(WeaponType type);
	// Can the gun hand keep this gun while the off hand holds a one hander
	bool MainGunAllows(WeaponType mainType) const;
	// One handed, and Halo takes its shots' aim from the character (so we can aim it with the off hand)
	static bool CanFireFromOffHand(const HaloID& weaponTag);
	static bool CanTake(const HaloID& weapon);

protected:
	void Start(const HaloID& weapon, const char* how);
	void End(const char* why);
	void Promote(const char* why);
	void PutAway(const char* why, bool bAllowDrop); // holster the off-hand gun anywhere it fits, or drop it
	// Off hand grabs a loose one handed gun to dual wield it
	void TakeFromFloor(BaseDynamicObject* player, const HaloID& playerID, const HolsterHandler::Inventory& inv, const HaloID& weaponID, std::chrono::steady_clock::time_point now);
	// Off hand grabs a gun as the main gun (gun hand empty, or a two handed gun involved): the other hand's gun is
	// holstered, and the grabbing hand becomes the gun hand
	void TakeAsMain(BaseDynamicObject* player, const HaloID& playerID, const HolsterHandler::Inventory& inv, const HaloID& target, int fromSlot, std::chrono::steady_clock::time_point now);
	bool CaptureGrip();
	bool GetOffFrame(bool bRenderPose, Matrix3& rotation, Vector3& originVR) const;
	bool GetAimVR(Vector3& muzzleVR, Vector3& barrel) const; // VR metres
	void UpdateFire(BaseDynamicObject* player, const HaloID& playerID, std::chrono::steady_clock::time_point now);
	bool FireOnce(BaseDynamicObject* player, const HaloID& playerID, int triggerIndex = 0);
	// Charging triggers (plasma pistol): fire on release, overcharged (trigger 1) if held for the charging time
	void UpdateCharge(BaseDynamicObject* player, const HaloID& playerID, std::chrono::steady_clock::time_point now,
		bool bTrigger, bool bPressed, float chargingTime);
	bool CanStartCharge() const;
	bool Drop(BaseDynamicObject* player, const HaloID& playerID, std::chrono::steady_clock::time_point now);
	void Draw() const;
	void DrawCrosshair() const;
	// The empty gun hand reloading the off-hand gun (pouch -> magwell -> slide), like the gun in Halo's hand
	void UpdateReload(std::chrono::steady_clock::time_point now);
	void ResetReload(bool bReturnHeldMag);
	void ReloadPulse(bool bReloadingHand, float duration, float frequency, float amplitude, float delay = 0.0f) const;
	void ResetGesture();
	void Pulse(float duration, float frequency, float amplitude, float delay = 0.0f) const;
	void Buzz() const;
	Vector3 GetThrowVelocity(std::chrono::steady_clock::time_point now) const;
	float MuzzleLength() const;

	BoolProperty* c_Enabled = nullptr;
	BoolProperty* c_AnyMainGun = nullptr;
	BoolProperty* c_SniperCrosshair = nullptr;
	FloatProperty* c_DropHoldTime = nullptr;
	Vector3Property* c_ModelOffset = nullptr;
	FloatProperty* c_MuzzleLength = nullptr;
	BoolProperty* c_Crosshair = nullptr;
	BoolProperty* c_FireSounds = nullptr;
	FloatProperty* c_FireVolume = nullptr;
	FireSounds fireSounds;

	// The off-hand gun's animated first person model
	OffhandViewModel viewModel;
	float spinUp = 0.0f; // trigger spin up, written to the gun before each shot (firing sound and flash scale with it)

	// Reloading the off-hand gun
	enum class ReloadHand { Empty, HoldingMag, PullingMag, Racking, Done };
	ReloadHand reloadHand = ReloadHand::Empty;
	int reloadGripLogs = 0;
	ManualReloadHandler::OffGunReload reloadInfo;
	bool bReloadInfoValid = false;
	int heldMagRounds = -1;       // -1 = fresh mag from the pouch
	bool bHeldMagLeftWell = false;
	Vector3 pullStart;
	float rackStart = 0.0f;
	float rackMaxPull = 0.0f;
	float rackPullShown = 0.0f;   // metres the slide is drawn pulled back
	bool bSpringing = false;
	std::chrono::steady_clock::time_point springStart;

	bool bActive = false;
	HaloID offWeapon = { 0xffff, 0xffff };
	HaloID offTag = { 0xffff, 0xffff };
	bool bFireFaulted = false;
	bool bLoggedFirstShot = false;

	// How the gun hand holds its gun (in that controller's space), mirrored onto the off hand
	Matrix3 gripRotation;
	Vector3 gripOffset;

	// Off-hand trigger
	bool bTriggerWasDown = false;
	std::chrono::steady_clock::time_point triggerDownTime;
	std::chrono::steady_clock::time_point nextShotTime; // semi-auto: earliest next shot; automatic: retry after a dry fire
	std::chrono::steady_clock::time_point lastFireUpdate;
	float tickAccum = 0.0f;   // automatic: Halo ticks (1/30 s) gone by, not counted yet
	int ticksSinceShot = 127; // automatic: Halo's ticks-since-last-shot count for the off-hand trigger
	bool bCharging = false;
	float charge = 0.0f; // 0-1 while charging (also shown on the plasma pistol's display)
	bool bChargedNotified = false;
	std::chrono::steady_clock::time_point chargeStart;
	std::chrono::steady_clock::time_point nextChargePulse;
	int shotsThisPull = 0;

	// Off-hand B
	bool bMenuBackWasDown = false;

	// Off-hand drop gesture
	bool bGripTracking = false;
	bool bDropArmed = false;
	std::chrono::steady_clock::time_point gripStart;

	// Off-hand velocity, for throwing
	static const int VelocitySamples = 32;
	Vector3 velocityHistory[VelocitySamples];
	std::chrono::steady_clock::time_point velocityTimes[VelocitySamples];
	int velocityCursor = 0;

	int framesUntilCandidateScan = 0;
	HaloID candidateID = { 0xffff, 0xffff };
};
