#include "DualWield.h"
#include "Game.h"
#include "Logger.h"
#include "Config/Config.h"
#include "Helpers/Controls.h"
#include "Helpers/Camera.h"
#include "Helpers/Menus.h"
#include "Helpers/Cutscene.h"
#include "Hooking/Hooks.h"
#include <cstring>
#include <algorithm>

// ---------------------------------------------------------------------------------------------
// Dual wielding - see DualWield.h for the controls.
//
// The off-hand gun is an ordinary inventory weapon that Halo never readies. Firing it: for one call to Halo's own
// FireWeapon (skipping our hook, which would move the character to the gun hand) the gun is marked as held by you
// (+0x11C parent) and your character is moved to the off hand's muzzle and aimed down its barrel, exactly like the
// mod already does for the main gun. Everything is put back straight after.
// ---------------------------------------------------------------------------------------------

static uint32_t Key(const HaloID& id)
{
	return (static_cast<uint32_t>(id.index) << 16) | id.id;
}

static const HaloID NoID = { 0xffff, 0xffff };
static const float TicksPerSecond = 30.0f;

// Halo weapon object fields (checked against halo.exe: these are the gates Halo's own trigger code, 0x4C3280, applies
// before it calls FireWeapon - FireWeapon itself doesn't check them)
static const int ObjectFlags = 0x10;        // bit 0 = hidden (inventory gun not in hand)
static const int WeaponOverheated = 0x22C;  // bit 0
static const int WeaponBatteryUsed = 0x240; // float, 0 = full, 1 = drained (only for battery weapons)
static const int WeaponSpinUp = 0x270;      // float, trigger 0's rate fraction (Halo: + trigger +0xF8 per tick held, - +0xFC released)
static const uint32_t TagBattery = 0x800;   // weapon tag +0x308
static const uint32_t TriggerPartialAmmo = 0x4;
static const uint32_t TriggerNoRepeat = 0x8;
static const uint32_t TriggerAimsFromWeapon = 0x20 | 0x800; // origin/direction from the gun's own markers: can't be faked

void DualWield::RegisterConfig(Config& config)
{
	c_Enabled = config.RegisterBool("DualWield", "While your gun hand holds a pistol, plasma pistol, plasma rifle or needler, grab another one with your off hand (from a hip holster or the ground) to dual wield it. Off-hand trigger fires, off-hand B drops its magazine. Needs Holsters and PhysicalWeapons", true);
	c_AnyMainGun = config.RegisterBool("DualWieldWithAnyGun", "Dual wield whatever your gun hand holds (assault rifle, shotgun, sniper...), not just the one handed guns. The off-hand gun is still one of the four one handers. While dual wielding there's no two handed aim, scope or shotgun pump, and the assault rifle spreads more (AssaultRifleDualWieldSpread)", true);
	c_SniperCrosshair = config.RegisterBool("DualWieldSniperCrosshair", "Show the sniper rifle's crosshair while you dual wield with it in your gun hand (false = no crosshair: it's held in one hand, aim it by eye)", false);
	c_DropHoldTime = config.RegisterFloat("DualWieldDropHoldTime", "Seconds you hold the off hand grip before letting go drops the off-hand gun", 0.5f);
	c_ModelOffset = config.RegisterVector3("DualWieldModelOffset", "Moves the off-hand gun model in your hand (forward, left, up) in metres. Only used if the animated first person gun can't be shown", Vector3(0.0f, 0.0f, 0.0f));
	c_Crosshair = config.RegisterBool("DualWieldCrosshair", "Show a green crosshair for the off-hand gun", true);
	c_FireSounds = config.RegisterBool("DualWieldFireSounds", "Play the off-hand gun's firing sound (read from MAPS\\sounds.map) when it shoots", true);
	c_FireVolume = config.RegisterFloat("DualWieldFireVolume", "Volume of the off-hand gun's firing sound, 0 to 1", 0.8f);
	c_MuzzleLength = config.RegisterFloat("DualWieldMuzzleLength", "Distance in metres from the off-hand grip to where its shots come out (0 = use the gun model's length). Only used if the animated first person gun can't be shown", 0.0f);
}

void DualWield::OnMapLoaded()
{
	bActive = false;
	offWeapon = NoID;
	offTag = NoID;
	bFireFaulted = false;
	bLoggedFirstShot = false;
	candidateID = NoID;
	viewModel.Clear();
	fireSounds.OnMapLoaded();
	ResetGesture();
}

bool DualWield::IsEnabled() const
{
	// Local games only: on a network client Halo makes no projectiles and the inventory edits would desync
	return c_Enabled && c_Enabled->Value() && Game::instance.holsters.IsPhysicalEnabled() && Game::instance.holsters.engine.IsLocalGame();
}

bool DualWield::CanFireFromOffHand(const HaloID& weaponTag)
{
	WeaponVisuals::TriggerInfo trigger;
	return WeaponVisuals::GetTriggerInfo(weaponTag, 0, trigger) && (trigger.flags & TriggerAimsFromWeapon) == 0;
}

bool DualWield::IsOffWeapon(const HaloID& weapon) const
{
	return bActive && weapon.index == offWeapon.index && weapon.id == offWeapon.id;
}

bool DualWield::IsDualWieldable(WeaponType type)
{
	return HolsterHandler::IsOneHanded(type);
}

bool DualWield::HidesSniperCrosshair() const
{
	return bActive && !(c_SniperCrosshair && c_SniperCrosshair->Value());
}

bool DualWield::MainGunAllows(WeaponType mainType) const
{
	// One handed guns always; anything else Halo calls a gun when DualWieldWithAnyGun is on (not the flag or the ball)
	return IsDualWieldable(mainType) || (mainType != WeaponType::Unknown && c_AnyMainGun && c_AnyMainGun->Value());
}

bool DualWield::CanTake(const HaloID& weapon)
{
	BaseDynamicObject* object = HolsterHandler::GetObjectChecked(weapon);
	return object && IsDualWieldable(Game::instance.holsters.TypeOf(weapon)) && CanFireFromOffHand(object->tagID);
}

void DualWield::ResetGesture()
{
	bGripTracking = false;
	bDropArmed = false;
}

void DualWield::Pulse(float duration, float frequency, float amplitude, float delay) const
{
	Game::instance.GetVR()->TriggerHapticVibration(HandInputs::FreeHand(), delay, duration, frequency, amplitude);
}

void DualWield::Buzz() const
{
	Pulse(0.02f, 60.0f, 0.2f);
	Pulse(0.02f, 60.0f, 0.2f, 0.08f);
}

float DualWield::MuzzleLength() const
{
	const float configured = c_MuzzleLength ? c_MuzzleLength->Value() : 0.0f;
	if (configured > 0.0f)
	{
		return (std::min)(configured, 1.5f);
	}
	const float length = Game::instance.weaponVisuals.GetGunLength(offTag);
	return length > 0.05f ? (std::min)(length, 1.5f) : 0.25f;
}

// ---- Where the off-hand gun is ----

static Matrix3 RotationOf(const Matrix4& m)
{
	Matrix3 r;
	r.setColumn(0, m.getLeftAxis());     // column 0
	r.setColumn(1, m.getUpAxis());       // column 1
	r.setColumn(2, m.getForwardAxis());  // column 2
	return r;
}

static Matrix3 Transposed(const Matrix3& m)
{
	Matrix3 t = m;
	t.transpose();
	return t;
}

bool DualWield::CaptureGrip()
{
	// The gun hand's grip, relative to its controller: barrel/left/up of the visible gun and where it sits
	IVR* vr = Game::instance.GetVR();
	const Matrix4 controller = vr->GetControllerTransform(HandInputs::GunHand());
	const Matrix4 gun = Game::instance.GetGunHandTransform();
	const Matrix3 controllerRot = RotationOf(controller);
	const Vector3 controllerPos = controller * Vector3(0.0f, 0.0f, 0.0f);
	const Matrix3 gunRot = RotationOf(gun);
	const Vector3 gunPos = gun * Vector3(0.0f, 0.0f, 0.0f);

	const Matrix3 inverse = Transposed(controllerRot);
	Matrix3 rel = inverse * gunRot;
	Vector3 offset = inverse * (gunPos - controllerPos);

	// Sanity: a proper rotation and the gun near the hand, otherwise hold it straight out of the controller
	const float det = rel.getDeterminant();
	if (det < 0.9f || det > 1.1f || offset.length() > 0.3f)
	{
		Logger::log << "[DualWield] Couldn't read how your gun hand holds its gun (det " << det << ", offset " << offset.length() << " m), using a straight grip" << std::endl;
		rel = Matrix3();
		offset = Vector3(0.0f, 0.0f, 0.0f);
	}

	// Mirror left/right (controller y is left): S * rel * S, and S * offset
	Matrix3 mirrored;
	for (int c = 0; c < 3; c++)
	{
		Vector3 column = rel.getColumn(c);
		column.y = -column.y;
		if (c == 1)
		{
			column = -column;
		}
		mirrored.setColumn(c, column);
	}
	gripRotation = mirrored;
	gripOffset = Vector3(offset.x, -offset.y, offset.z);
	return true;
}

bool DualWield::GetOffFrame(bool bRenderPose, Matrix3& rotation, Vector3& originVR) const
{
	IVR* vr = Game::instance.GetVR();
	const Matrix4 controller = vr->GetControllerTransform(HandInputs::FreeHand(), bRenderPose);
	const Matrix3 controllerRot = RotationOf(controller);
	const Vector3 controllerPos = controller * Vector3(0.0f, 0.0f, 0.0f);

	rotation = controllerRot * gripRotation;
	originVR = controllerPos + controllerRot * gripOffset + rotation * c_ModelOffset->Value();
	return rotation.getColumn(0).lengthSqr() > 0.5f;
}

bool DualWield::GetAimVR(Vector3& muzzleVR, Vector3& barrel) const
{
	// The animated first person gun's own muzzle and barrel when it's posed, else the simple mirrored grip
	Vector3 muzzleWorld, direction;
	if (viewModel.GetAim(muzzleWorld, direction))
	{
		muzzleVR = (muzzleWorld - Helpers::GetCamera().position) * Game::instance.WorldToMetres(1.0f);
		barrel = direction;
		return true;
	}
	Matrix3 rotation;
	Vector3 originVR;
	if (!GetOffFrame(true, rotation, originVR))
	{
		return false;
	}
	barrel = rotation.getColumn(0);
	barrel.normalize();
	muzzleVR = originVR + barrel * MuzzleLength();
	return true;
}

// ---- Starting and stopping ----

void DualWield::Start(const HaloID& weapon, const char* how)
{
	BaseDynamicObject* object = HolsterHandler::GetObjectChecked(weapon);
	if (!object)
	{
		return;
	}
	CaptureGrip();
	bActive = true;
	offWeapon = weapon;
	offTag = object->tagID;
	ResetGesture();
	bTriggerWasDown = Game::instance.hands.Get(HandInputs::FreeHand()).bTrigger; // a trigger already held doesn't fire
	bCharging = false;
	charge = 0.0f;
	shotsThisPull = 1;
	nextShotTime = std::chrono::steady_clock::now();
	lastFireUpdate = nextShotTime;
	tickAccum = 0.0f;
	ticksSinceShot = 127; // the first pull fires straight away
	bMenuBackWasDown = true; // needs a fresh press
	spinUp = 0.0f;
	// Halo's own first person animations for it, starting with it being readied
	if (viewModel.SetWeapon(offTag))
	{
		viewModel.Play(OffhandViewModel::SlotReady);
	}
	if (c_FireSounds && c_FireSounds->Value())
	{
		fireSounds.SetWeapon(offTag);
	}
	Logger::log << "[DualWield] Off hand took weapon " << std::hex << Key(weapon) << std::dec << " (type "
		<< static_cast<int>(Game::instance.holsters.TypeOf(weapon)) << ") " << how << std::endl;
	Pulse(0.05f, 120.0f, 0.7f);
}

void DualWield::End(const char* why)
{
	if (bActive)
	{
		ResetReload(true);
	}
	bSpringing = false;
	if (bActive)
	{
		Logger::log << "[DualWield] Stopped dual wielding: " << why << std::endl;
	}
	bActive = false;
	offWeapon = NoID;
	offTag = NoID;
	viewModel.Clear();
	bCharging = false;
	charge = 0.0f;
	ResetGesture();
}

void DualWield::Promote(const char* why)
{
	// Your gun hand let go of its gun: the off-hand gun becomes the main gun and that hand the gun hand
	const HaloID weapon = offWeapon;
	End(why);
	if (!Game::instance.holsters.DrawToHand(weapon))
	{
		Logger::log << "[DualWield] Couldn't hand the off-hand gun over to Halo" << std::endl;
		return;
	}
	Game::instance.FlipWeaponHand();
	Logger::log << "[DualWield] Off-hand gun is now your main gun, gun hand is now the " << (Game::instance.bLeftHanded ? "left" : "right") << std::endl;
	Game::instance.GetVR()->TriggerHapticVibration(HandInputs::GunHand(), 0.0f, 0.05f, 120.0f, 0.6f);
}

void DualWield::PutAway(const char* why, bool bAllowDrop)
{
	HolsterHandler& holsters = Game::instance.holsters;
	const HaloID weapon = offWeapon;
	const WeaponType type = holsters.TypeOf(weapon);
	const int order[] = { HolsterHandler::SlotHipRight, HolsterHandler::SlotHipLeft, HolsterHandler::SlotBackRight, HolsterHandler::SlotBackLeft };
	for (int slot : order)
	{
		if (HolsterHandler::SlotAcceptsType(slot, type) && holsters.IsSlotFree(slot))
		{
			holsters.StowInSlot(weapon, slot);
			End(why);
			return;
		}
	}

	// Nowhere to put it: drop it rather than leave it stuck in the inventory where no hand can reach it
	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	HaloID playerID;
	if (bAllowDrop && player && Helpers::GetLocalPlayerID(playerID) && Drop(player, playerID, std::chrono::steady_clock::now()))
	{
		Logger::log << "[DualWield] (no free holster, so it was dropped)" << std::endl;
		return;
	}
	End(why); // the holsters will give it a slot if one frees up
}

// ---- Firing ----

// Halo's own FireWeapon without our Pre/PostFireWeapon (they'd move the character to the gun hand)
static __declspec(noinline) bool CallFireWeapon(HaloID weapon, short trigger)
{
	return Hooks::FireWeaponDirect(weapon, trigger);
}

bool DualWield::FireOnce(BaseDynamicObject* player, const HaloID& playerID, int triggerIndex)
{
	BaseDynamicObject* object = HolsterHandler::GetObjectChecked(offWeapon);
	if (!object || object->N0000027E != ObjectType::WEAPON)
	{
		return false;
	}
	WeaponDynamicObject* weapon = static_cast<WeaponDynamicObject*>(object);
	uint8_t* weaponRaw = reinterpret_cast<uint8_t*>(weapon);

	WeaponVisuals::TriggerInfo trigger;
	if (!WeaponVisuals::GetTriggerInfo(offTag, triggerIndex, trigger) || (trigger.flags & TriggerAimsFromWeapon) != 0)
	{
		return false;
	}

	// It must still be a hidden inventory gun: Halo then takes the shot's origin from your character (which we move
	// to the muzzle). A visible gun would use its own stale marker, which could be anywhere.
	uint32_t objectFlags;
	memcpy(&objectFlags, weaponRaw + ObjectFlags, sizeof(objectFlags));
	if ((objectFlags & 0x1) == 0 || weapon->parent.id != 0xffff)
	{
		return false;
	}

	// Halo's own trigger gates: magazine idle with enough rounds, not overheated, battery not flat
	const int mag = trigger.magazine;
	const bool bMagazine = mag >= 0 && mag < 2;
	if (bMagazine)
	{
		const Weapon& magazine = weapon->weaponData[mag];
		if (magazine.reloadState != 0)
		{
			return false;
		}
		if (magazine.ammo < static_cast<uint16_t>((std::max)(static_cast<int16_t>(0), trigger.roundsPerShot)) && (trigger.flags & TriggerPartialAmmo) == 0)
		{
			return false;
		}
		if (trigger.roundsPerShot > 0 && magazine.ammo == 0)
		{
			return false;
		}
	}
	if (weaponRaw[WeaponOverheated] & 0x1)
	{
		return false;
	}
	if (trigger.weaponFlags & TagBattery)
	{
		float used;
		memcpy(&used, weaponRaw + WeaponBatteryUsed, sizeof(used));
		if (!(used < 1.0f))
		{
			return false;
		}
	}
	if (!Game::instance.manualReload.CanWeaponFire(offWeapon))
	{
		return false; // magazine out / not chambered
	}

	// Muzzle and barrel of the off-hand gun, in the same space the main gun's shots use
	Vector3 muzzleVR, barrel;
	if (!GetAimVR(muzzleVR, barrel))
	{
		return false;
	}

	UnitDynamicObject* unit = static_cast<UnitDynamicObject*>(player);
	const Vector3 realPosition = unit->position;
	const Vector3 realAim = unit->aim;
	const HaloID realParent = weapon->parent;
	const uint16_t ammoBefore = bMagazine ? weapon->weaponData[mag].ammo : 0;
	float usedBefore;
	memcpy(&usedBefore, weaponRaw + WeaponBatteryUsed, sizeof(usedBefore));

	if (Game::instance.bUse3DOFAiming)
	{
		const Vector3 hmd = Game::instance.GetVR()->GetHMDTransform(true) * Vector3(0.0f, 0.0f, 0.0f);
		unit->position = realPosition + hmd * Game::instance.MetresToWorld(1.0f);
	}
	else
	{
		unit->position = realPosition + muzzleVR * Game::instance.MetresToWorld(1.0f);
	}
	unit->aim = barrel;
	weapon->parent = playerID;
	// The trigger's "spin up" (+0x270, 0..1). It only rises for the gun Halo itself is firing, so keep it up to date
	// for the off-hand gun (UpdateFire) so it behaves like a held gun. (It doesn't make the firing sound audible -
	// that's created on Chief's body where you can't hear it - so FireSounds plays the sound instead.)
	memcpy(weaponRaw + WeaponSpinUp, &spinUp, sizeof(spinUp));

	const bool bOk = CallFireWeapon(offWeapon, static_cast<short>(triggerIndex));

	// Put everything back (the gun may have been deleted if that was its last charge)
	unit->position = realPosition;
	unit->aim = realAim;
	weapon = static_cast<WeaponDynamicObject*>(HolsterHandler::GetObjectChecked(offWeapon));
	if (weapon)
	{
		weapon->parent = realParent;
	}

	if (!bOk)
	{
		bFireFaulted = true;
		Logger::log << "[DualWield] Halo faulted (or FireWeapon isn't hooked) firing the off-hand gun, off-hand firing is off for this level" << std::endl;
		return false;
	}

	if (weapon)
	{
		weaponRaw = reinterpret_cast<uint8_t*>(weapon);
		float usedAfter;
		memcpy(&usedAfter, weaponRaw + WeaponBatteryUsed, sizeof(usedAfter));
		const uint16_t ammoAfter = bMagazine ? weapon->weaponData[mag].ammo : 0;

		if (!bLoggedFirstShot)
		{
			bLoggedFirstShot = true;
			Logger::log << "[DualWield] First off-hand shot: rounds " << ammoBefore << " -> " << ammoAfter << ", battery used " << usedBefore << " -> " << usedAfter
				<< ", rate " << trigger.rateFrom << "->" << trigger.rateTo << "/s, flags " << std::hex << trigger.flags << std::dec << std::endl;
		}

		// (FireWeapon takes the rounds, heat and battery itself)
		Game::instance.manualReload.NoteWeaponFired(offWeapon);
	}
	viewModel.Play(OffhandViewModel::SlotFire);
	if (c_FireSounds && c_FireSounds->Value())
	{
		fireSounds.SetWeapon(offTag); // no-op unless it changed
		fireSounds.Play(c_FireVolume ? c_FireVolume->Value() : 0.8f, triggerIndex);
	}

	if (triggerIndex > 0)
	{
		Pulse(0.08f, 120.0f, 1.0f); // overcharged shot
	}
	else
	{
		Pulse(0.03f, 160.0f, 0.6f);
	}
	return true;
}

bool DualWield::CanStartCharge() const
{
	// Halo's own checks before it starts charging: not overheated, battery not flat
	const BaseDynamicObject* object = HolsterHandler::GetObjectChecked(offWeapon);
	if (!object)
	{
		return false;
	}
	const uint8_t* raw = reinterpret_cast<const uint8_t*>(object);
	if (raw[WeaponOverheated] & 0x1)
	{
		return false;
	}
	WeaponVisuals::TriggerInfo trigger;
	if (WeaponVisuals::GetTriggerInfo(offTag, 0, trigger) && (trigger.weaponFlags & TagBattery))
	{
		float used;
		memcpy(&used, raw + WeaponBatteryUsed, sizeof(used));
		if (!(used < 1.0f))
		{
			return false;
		}
	}
	return Game::instance.manualReload.CanWeaponFire(offWeapon);
}

void DualWield::UpdateCharge(BaseDynamicObject* player, const HaloID& playerID, std::chrono::steady_clock::time_point now,
	bool bTrigger, bool bPressed, float chargingTime)
{
	// Like Halo (halo.exe 0x4C3280: a trigger with a charging time goes into a "charging" state for that many ticks
	// instead of firing): nothing fires on the pull. Let go early -> the normal shot (trigger 0); let go after the
	// charging time -> the overcharged shot, which is the weapon's second trigger (0x4C3D00 fires trigger 1 for it).
	if (bFireFaulted)
	{
		bCharging = false;
		charge = 0.0f;
		return;
	}
	if (bPressed)
	{
		// (No rate limit: the plasma pistol's trigger has none - every pull counts, as fast as you can tap)
		if (CanStartCharge())
		{
			bCharging = true;
			bChargedNotified = false;
			chargeStart = now;
			nextChargePulse = now;
		}
		else
		{
			Pulse(0.01f, 40.0f, 0.3f); // dry click
		}
	}
	if (!bCharging)
	{
		charge = 0.0f;
		return;
	}

	if (bTrigger)
	{
		const float held = std::chrono::duration<float>(now - chargeStart).count();
		charge = (std::min)(1.0f, held / chargingTime);
		if (charge >= 1.0f && !bChargedNotified)
		{
			bChargedNotified = true;
			Pulse(0.06f, 220.0f, 0.8f); // fully charged
			nextChargePulse = now + std::chrono::milliseconds(300);
		}
		else if (now >= nextChargePulse)
		{
			// A building hum while charging, a slow one once it's charged
			Pulse(0.015f, 60.0f + 140.0f * charge, 0.12f + 0.3f * charge);
			nextChargePulse = now + std::chrono::milliseconds(charge >= 1.0f ? 300 : 70);
		}
		return;
	}

	// Let go
	const bool bOvercharged = charge >= 1.0f;
	bCharging = false;
	charge = 0.0f;
	if (FireOnce(player, playerID, bOvercharged ? 1 : 0))
	{
		nextShotTime = now + std::chrono::milliseconds(33); // one game tick
	}
	else
	{
		Pulse(0.01f, 40.0f, 0.3f);
	}
}

void DualWield::UpdateFire(BaseDynamicObject* player, const HaloID& playerID, std::chrono::steady_clock::time_point now)
{
	const bool bTrigger = Game::instance.hands.Get(HandInputs::FreeHand()).bTrigger;
	const bool bPressed = bTrigger && !bTriggerWasDown;
	bTriggerWasDown = bTrigger;

	// Charging triggers (the plasma pistol) work differently: see UpdateCharge
	{
		WeaponVisuals::TriggerInfo first;
		if (WeaponVisuals::GetTriggerInfo(offTag, 0, first) && first.chargingTime > 0.0f && first.triggerCount >= 2)
		{
			UpdateCharge(player, playerID, now, bTrigger, bPressed, first.chargingTime);
			return;
		}
		bCharging = false;
		charge = 0.0f;
	}

	// Time since the last update (measured, capped so a hitch doesn't count as a long hold)
	float dt = std::chrono::duration<float>(now - lastFireUpdate).count();
	lastFireUpdate = now;
	dt = (std::min)(0.1f, (std::max)(0.0f, dt));

	// Trigger spin up, per Halo tick (30 a second), the way Halo does it for the gun in its hand
	{
		WeaponVisuals::TriggerInfo spin;
		if (WeaponVisuals::GetTriggerInfo(offTag, 0, spin))
		{
			float ticks = dt * TicksPerSecond;
			if (bPressed)
			{
				ticks = (std::max)(ticks, 1.0f); // the first shot of a pull already counts a whole tick held
			}
			spinUp += (bTrigger && !bFireFaulted ? spin.rateUp : -spin.rateDown) * ticks;
			spinUp = (std::max)(0.0f, (std::min)(spinUp, 1.0f));
		}
	}

	WeaponVisuals::TriggerInfo trigger;
	const bool bHaveTrigger = WeaponVisuals::GetTriggerInfo(offTag, 0, trigger);
	const float fastest = bHaveTrigger ? (std::max)(trigger.rateFrom, trigger.rateTo) : 0.0f;
	// One shot per pull: guns that don't repeat automatically, and ones that fire as fast as you can pull (plasma pistol)
	const bool bSemi = !bHaveTrigger || (trigger.flags & TriggerNoRepeat) != 0 || fastest <= 0.0f;

	// Automatic guns: Halo's own trigger, tick by tick (30 a second; halo.exe 0x4C3190). The ticks since the last shot
	// count up whether or not the trigger is held (up to 127), and a shot goes on a tick where (ticks since + 1) is at
	// least 30 / rate, rate = from + (to - from) x spin up. A battery gun's age stretches that by (1 + age x its age
	// rate-of-fire penalty: the plasma rifle slows by up to 20%). So fire rates come in whole ticks: the plasma rifle
	// fires 6, then 7.5, then 10 a second as it spins up, the needler 3, 3.75... up to 10. (Before, the off hand counted
	// shots at the exact rate in between, so the plasma rifle ran up to a quarter faster than Halo fires it, and its
	// battery never slowed it.) A fresh pull fires straight away; tapping can't beat the gun's rate.
	float ticksPerShot = 0.0f;
	if (!bSemi)
	{
		const uint8_t* weaponBytes = reinterpret_cast<const uint8_t*>(HolsterHandler::GetObjectChecked(offWeapon));
		float fraction = spinUp;
		if ((trigger.flags & 0x200) && weaponBytes)
		{
			// (Triggers with this flag take their rate from a value in the weapon instead)
			fraction = *reinterpret_cast<const float*>(weaponBytes + 0x234);
		}
		if (!(fraction >= 0.0f)) fraction = 0.0f;
		if (fraction > 1.0f) fraction = 1.0f;
		const float rate = trigger.rateFrom + (trigger.rateTo - trigger.rateFrom) * fraction;
		ticksPerShot = rate > 0.0f ? TicksPerSecond / rate : 0.0f;
		if (trigger.ageRatePenalty > 0.0f && weaponBytes)
		{
			float age = *reinterpret_cast<const float*>(weaponBytes + 0x240);
			if (!(age >= 0.0f)) age = 0.0f;
			if (age > 1.0f) age = 1.0f;
			ticksPerShot *= 1.0f + age * trigger.ageRatePenalty;
		}
		tickAccum += dt * TicksPerSecond;
	}
	// Whole ticks gone by since the last update (a few at most after a hitch)
	auto takeTicks = [this]()
	{
		const int ticks = (std::min)(static_cast<int>(tickAccum), 4);
		tickAccum -= static_cast<float>(static_cast<int>(tickAccum));
		return ticks;
	};
	auto ready = [this, ticksPerShot]() { return static_cast<float>(ticksSinceShot) + 1.0f >= ticksPerShot; };

	if (bPressed)
	{
		triggerDownTime = now;
		shotsThisPull = 0;
		if (nextShotTime < now)
		{
			nextShotTime = now;
		}
	}
	if (!bTrigger || bFireFaulted)
	{
		if (!bSemi)
		{
			ticksSinceShot = (std::min)(ticksSinceShot + takeTicks(), 127);
		}
		return;
	}

	auto interval = [](float rate)
	{
		return std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<float>(1.0f / rate));
	};

	if (bSemi)
	{
		if (shotsThisPull == 0 && now >= nextShotTime)
		{
			shotsThisPull = 1;
			if (FireOnce(player, playerID))
			{
				nextShotTime = now + interval(fastest > 0.0f ? (std::min)(fastest, 10.0f) : 10.0f);
			}
			else
			{
				Pulse(0.01f, 40.0f, 0.3f); // dry click
			}
		}
		return;
	}

	// Automatic
	auto fire = [&]()
	{
		if (!FireOnce(player, playerID))
		{
			if (shotsThisPull == 0)
			{
				Pulse(0.01f, 40.0f, 0.3f);
			}
			shotsThisPull = 1;
			nextShotTime = now + interval(2.0f);
			return false;
		}
		shotsThisPull++;
		ticksSinceShot = 0;
		return bActive && HolsterHandler::GetObjectChecked(offWeapon) != nullptr;
	};

	if (now < nextShotTime)
	{
		ticksSinceShot = (std::min)(ticksSinceShot + takeTicks(), 127);
		return; // waiting after a dry fire
	}
	if (bPressed && ready())
	{
		// The pull itself fires (rather than on the next tick), and the gun's ticks count from this shot
		tickAccum = 0.0f;
		if (!fire())
		{
			return;
		}
	}
	const int ticks = takeTicks();
	for (int i = 0; i < ticks; i++)
	{
		if (ready())
		{
			if (!fire())
			{
				return;
			}
		}
		else
		{
			ticksSinceShot = (std::min)(ticksSinceShot + 1, 127);
		}
	}
}

// ---- Dropping ----

Vector3 DualWield::GetThrowVelocity(std::chrono::steady_clock::time_point now) const
{
	// Fastest moment of the last 0.1 s, averaged with its neighbours (same as the gun hand)
	int peak = -1;
	float peakSpeedSqr = -1.0f;
	for (int i = 0; i < VelocitySamples; i++)
	{
		const float age = std::chrono::duration<float>(now - velocityTimes[i]).count();
		if (age < 0.0f || age > 0.1f)
		{
			continue;
		}
		const float speedSqr = velocityHistory[i].lengthSqr();
		if (speedSqr > peakSpeedSqr)
		{
			peakSpeedSqr = speedSqr;
			peak = i;
		}
	}
	if (peak < 0)
	{
		return Vector3(0.0f, 0.0f, 0.0f);
	}
	const int prev = (peak + VelocitySamples - 1) % VelocitySamples;
	const int next = (peak + 1) % VelocitySamples;
	Vector3 sum = velocityHistory[peak] * 2.0f;
	float weight = 2.0f;
	for (int n : { prev, next })
	{
		const float age = std::chrono::duration<float>(now - velocityTimes[n]).count();
		if (age >= 0.0f && age <= 0.15f)
		{
			sum += velocityHistory[n];
			weight += 1.0f;
		}
	}
	return sum * (1.0f / weight);
}

bool DualWield::Drop(BaseDynamicObject* player, const HaloID& playerID, std::chrono::steady_clock::time_point now)
{
	HolsterHandler& holsters = Game::instance.holsters;
	EngineWeapons& engine = holsters.engine;

	auto refuse = [&](const char* reason)
	{
		Logger::log << "[DualWield] Didn't drop the off-hand gun: " << reason << std::endl;
		Buzz();
		return false;
	};

	BaseDynamicObject* weapon = HolsterHandler::GetObjectChecked(offWeapon);
	if (!weapon || weapon->N0000027E != ObjectType::WEAPON)
	{
		return refuse("it's gone");
	}
	if (!holsters.CanCallEngine(now))
	{
		return refuse("too soon after the previous action");
	}

	HolsterHandler::Inventory inv;
	if (!holsters.ReadInventory(player, inv))
	{
		return refuse("couldn't read your inventory");
	}
	int index = -1;
	for (int i = 0; i < HolsterHandler::InventorySize; i++)
	{
		if (inv.bHas[i] && inv.keys[i] == Key(offWeapon))
		{
			index = i;
		}
	}
	if (index < 0 || index == inv.current)
	{
		return refuse("it isn't in your inventory as an off-hand gun");
	}

	// Scripted "this character never drops weapons": Halo would delete it instead
	uint32_t unitFlags;
	memcpy(&unitFlags, reinterpret_cast<const uint8_t*>(player) + 0x204, sizeof(unitFlags));
	if (unitFlags & 0x100000)
	{
		return refuse("the level script says this character can't drop weapons");
	}

	const uint8_t* weaponRaw = reinterpret_cast<const uint8_t*>(weapon);
	uint16_t magState0, magState1;
	memcpy(&magState0, weaponRaw + 0x2B0, sizeof(magState0));
	memcpy(&magState1, weaponRaw + 0x2BC, sizeof(magState1));
	if (magState0 != 0 || magState1 != 0)
	{
		return refuse("it's mid-reload");
	}

	// Where it goes and how fast, before anything changes
	IVR* vr = Game::instance.GetVR();
	const Vector3 handVR = vr->GetControllerTransform(HandInputs::FreeHand()) * Vector3(0.0f, 0.0f, 0.0f);
	const Vector3 handWorld = handVR * Game::instance.MetresToWorld(1.0f) + Helpers::GetCamera().position;
	const Vector3 throwVelocity = GetThrowVelocity(now) * holsters.c_ThrowMultiplier->Value();
	Matrix3 rotation;
	Vector3 originVR;
	const bool bHaveFrame = GetOffFrame(false, rotation, originVR);

	holsters.lastEngineCall = now;
	const HaloID weaponID = offWeapon;
	if (inv.desired == index && inv.current >= 0 && engine.CanSetDesired())
	{
		engine.SetDesiredWeapon(playerID, static_cast<int16_t>(inv.current)); // don't let Halo try to ready a gun that's leaving
	}
	if (!engine.DetachToWorld(playerID, weaponID))
	{
		return refuse("Halo refused");
	}

	// Halo's own drop clears the inventory slot after detaching; do the same
	const int inventoryOffset = holsters.c_InventoryOffset->Value();
	uint8_t* unitRaw = reinterpret_cast<uint8_t*>(player);
	HaloID inSlot;
	memcpy(&inSlot, unitRaw + inventoryOffset + 4 * index, sizeof(inSlot));
	if (Key(inSlot) == Key(weaponID))
	{
		const uint32_t none = 0xffffffff;
		memcpy(unitRaw + inventoryOffset + 4 * index, &none, sizeof(none));
	}

	Game::instance.husks.IgnoreObject(weaponID);
	holsters.ReleaseSlot(weaponID);
	End("dropped");

	// Into your real hand, then Halo's wall check from the character's eyes (same as the gun hand's drop)
	weapon = HolsterHandler::GetObjectChecked(weaponID);
	if (weapon)
	{
		Vector3 eye;
		if (!engine.GetUnitEyePoint(playerID, eye))
		{
			eye = Helpers::GetCamera().position;
		}
		const Vector3 haloPos = weapon->position;
		if (engine.SetObjectPosition(weaponID, handWorld) && HolsterHandler::GetObjectChecked(weaponID))
		{
			if (!engine.KeepOnNearSideOf(weaponID, playerID, eye) && HolsterHandler::GetObjectChecked(weaponID))
			{
				engine.SetObjectPosition(weaponID, haloPos);
			}
		}
		weapon = HolsterHandler::GetObjectChecked(weaponID);
	}
	if (weapon)
	{
		weapon->velocity = throwVelocity * (1.0f / TicksPerSecond) + player->velocity;
		weapon->rotVelPitch = 0.0f;
		weapon->rotVelYaw = 0.0f;
		weapon->rotVelRoll = 0.0f;
		if (bHaveFrame)
		{
			Vector3 forward = rotation.getColumn(0);
			Vector3 up = rotation.getColumn(2);
			if (forward.lengthSqr() > 1e-6f)
			{
				forward.normalize();
				up = up - forward * up.dot(forward);
				if (up.lengthSqr() > 1e-6f)
				{
					up.normalize();
					weapon->facingDir = forward;
					weapon->upDirection = up;
				}
			}
		}
		Logger::log << "[DualWield] Dropped off-hand weapon " << std::hex << Key(weaponID) << std::dec << " at "
			<< (throwVelocity.length() * Game::instance.WorldToMetres(1.0f)) << " m/s" << std::endl;
	}
	else
	{
		Logger::log << "[DualWield] Dropped off-hand weapon " << std::hex << Key(weaponID) << std::dec << ", and Halo removed it" << std::endl;
	}
	Pulse(0.05f, 90.0f, 0.5f);
	return true;
}

// ---- Reloading the off-hand gun with your empty hand ----

void DualWield::ResetReload(bool bReturnHeldMag)
{
	if (bReturnHeldMag && reloadHand == ReloadHand::HoldingMag && heldMagRounds > 0 && offWeapon.id != 0xffff)
	{
		Game::instance.manualReload.ReturnHeldMagazine(offWeapon, heldMagRounds);
	}
	reloadHand = ReloadHand::Empty;
	heldMagRounds = -1;
	bHeldMagLeftWell = false;
	rackMaxPull = 0.0f;
	rackPullShown = 0.0f;
}

void DualWield::ReloadPulse(bool bReloadingHand, float duration, float frequency, float amplitude, float delay) const
{
	// The reloading hand is the (empty) gun hand; the off-hand gun is in the free hand
	Game::instance.GetVR()->TriggerHapticVibration(bReloadingHand ? HandInputs::GunHand() : HandInputs::FreeHand(), delay, duration, frequency, amplitude);
}

void DualWield::UpdateReload(std::chrono::steady_clock::time_point now)
{
	ManualReloadHandler& reload = Game::instance.manualReload;
	ManualReloadHandler::OffGunReload info;
	bReloadInfoValid = reload.GetOffGunReload(offWeapon, info);
	if (bReloadInfoValid)
	{
		reloadInfo = info;
	}

	// Slide springing forward after a full pull
	if (bSpringing)
	{
		const float t = std::chrono::duration<float>(now - springStart).count() / 0.08f;
		rackPullShown = t >= 1.0f ? 0.0f : reloadInfo.rackTravel * (1.0f - t);
		bSpringing = t < 1.0f;
	}

	// Only with a gun that reloads by hand, and a really empty other hand
	if (!bReloadInfoValid || !Game::instance.holsters.bUnarmed || Game::instance.grenades.IsHolding())
	{
		// Say why a squeeze with the gun hand did nothing (the first few times), for play test logs
		const HandInputs::Hand& gunHand = Game::instance.hands.Get(HandInputs::GunHand());
		if (bReloadInfoValid && gunHand.bGrip && gunHand.bGripChanged && reloadGripLogs < 6)
		{
			reloadGripLogs++;
			Logger::log << "[DualWield] Off-gun reload grip ignored: " << (!Game::instance.holsters.bUnarmed ? "gun hand isn't empty (holster its gun first)" : "holding a grenade") << std::endl;
		}
		if (reloadHand != ReloadHand::Empty)
		{
			ResetReload(true);
		}
		return;
	}

	IVR* vr = Game::instance.GetVR();
	const ControllerRole handRole = HandInputs::GunHand();
	const HandInputs::Hand& hand = Game::instance.hands.Get(handRole);
	// Reach with the palm, like the normal reload does (controllers track from the wrist, which sits several cm
	// back: from there the pouches, magwell and slide were too far away to grab). The wrist still counts too.
	const Matrix4 handTransform = vr->GetControllerTransform(handRole, true);
	const Vector3 wristVR = handTransform * Vector3(0.0f, 0.0f, 0.0f);
	const Vector3 handVR = reload.GetGunHandGrabPoint(handTransform);

	Matrix3 rotation;
	Vector3 originVR;
	if (!GetOffFrame(true, rotation, originVR))
	{
		return;
	}
	Vector3 muzzleVR, barrel;
	if (!GetAimVR(muzzleVR, barrel))
	{
		return;
	}

	// Magwell and slide: on the animated gun's own parts, else the configured points
	// (set up for a gun in the right hand, so mirrored when the off-hand gun is in the left)
	const float toMetres = Game::instance.WorldToMetres(1.0f);
	const Vector3 camera = Helpers::GetCamera().position;
	auto configured = [&](Vector3 local)
	{
		if (HandInputs::FreeHand() == ControllerRole::Left)
		{
			local.y = -local.y;
		}
		return originVR + rotation * local;
	};
	Vector3 world;
	const Vector3 insertVR = viewModel.GetBoneWorld(reloadInfo.magBones, world) ? (world - camera) * toMetres : configured(reloadInfo.insertLocal);
	Vector3 rackVR = configured(reloadInfo.rackLocal);
	if (reloadInfo.bHasRack && viewModel.GetBoneWorld(reloadInfo.rackBones, world))
	{
		rackVR = (world - camera) * toMetres;
	}

	const float grab = reloadInfo.grabDistance;
	auto isNear = [&](const Vector3& point) { return (std::min)((handVR - point).lengthSqr(), (wristVR - point).lengthSqr()) < grab * grab; };
	const bool bNearInsert = isNear(insertVR);
	const bool bNearRack = reloadInfo.bHasRack && isNear(rackVR);
	const bool bNearPouch = reload.IsNearPouch(handVR, ManualReloadHandler::OffGunPouchReach) || reload.IsNearPouch(wristVR, ManualReloadHandler::OffGunPouchReach);

	// What the hand was near when you squeezed, in the log (the first few times), to tune reaches
	if (hand.bGrip && hand.bGripChanged && reloadHand == ReloadHand::Empty && reloadGripLogs < 6)
	{
		reloadGripLogs++;
		Logger::log << "[DualWield] Off-gun reload grip: pouch " << (bNearPouch ? "yes" : "no")
			<< ", magwell palm/wrist " << (handVR - insertVR).length() << "/" << (wristVR - insertVR).length()
			<< " m, slide " << (reloadInfo.bHasRack ? (handVR - rackVR).length() : -1.0f) << "/" << (reloadInfo.bHasRack ? (wristVR - rackVR).length() : -1.0f)
			<< " m (reach " << grab << " m, palm " << (reload.HasPalm() ? "known" : "unknown") << "), mag "
			<< (reloadInfo.bMagInserted ? "in" : "out") << std::endl;
	}
	const float along = handVR.dot(barrel);

	if (hand.bGrip && hand.bGripChanged && reloadHand == ReloadHand::Empty)
	{
		if (bNearRack)
		{
			reloadHand = ReloadHand::Racking;
			rackStart = along;
			rackMaxPull = 0.0f;
			bSpringing = false;
			ReloadPulse(true, 0.03f, 200.0f, 0.4f);
		}
		else if (bNearInsert && reloadInfo.bMagInserted && reloadInfo.bPullByHand)
		{
			reloadHand = ReloadHand::PullingMag;
			pullStart = handVR;
			ReloadPulse(true, 0.03f, 120.0f, 0.4f);
		}
		else if (bNearPouch)
		{
			if (reload.TakeMagFromPouch(offWeapon))
			{
				reloadHand = ReloadHand::HoldingMag;
				heldMagRounds = -1;
				ReloadPulse(true, 0.06f, 100.0f, 0.5f);
			}
			else
			{
				// Pouch is empty - two weak taps
				ReloadPulse(true, 0.02f, 60.0f, 0.2f);
				ReloadPulse(true, 0.02f, 60.0f, 0.2f, 0.08f);
			}
		}
	}
	else if (!hand.bGrip && reloadHand != ReloadHand::Empty)
	{
		// Let go: a fresh mag goes back in the pouch (it was never taken from reserve), a pulled one is pocketed
		ResetReload(true);
	}

	switch (reloadHand)
	{
	case ReloadHand::PullingMag:
		if (!reloadInfo.bMagInserted)
		{
			reloadHand = ReloadHand::Done; // dropped with B meanwhile
		}
		else if ((handVR - pullStart).length() >= reloadInfo.pullDistance)
		{
			const int rounds = reload.PullMagazine(offWeapon);
			if (rounds >= 0)
			{
				reloadHand = ReloadHand::HoldingMag;
				heldMagRounds = rounds;
				bHeldMagLeftWell = false;
				ReloadPulse(true, 0.05f, 120.0f, 0.6f);
				ReloadPulse(false, 0.03f, 120.0f, 0.3f);
			}
		}
		break;

	case ReloadHand::HoldingMag:
	{
		// A mag you've just pulled out has to leave the magwell before it can go back in
		if (!bHeldMagLeftWell && (handVR - insertVR).lengthSqr() > (grab * 1.5f) * (grab * 1.5f))
		{
			bHeldMagLeftWell = true;
		}
		const bool bCanInsert = heldMagRounds < 0 || bHeldMagLeftWell;
		if (bNearInsert && !reloadInfo.bMagInserted && bCanInsert && reload.InsertMagazine(offWeapon, heldMagRounds))
		{
			heldMagRounds = -1;
			reloadHand = ReloadHand::Done; // hand is empty now, wait for the grip to be released
			ReloadPulse(true, 0.08f, 150.0f, 0.9f);
			ReloadPulse(false, 0.08f, 150.0f, 0.9f);
		}
		break;
	}

	case ReloadHand::Racking:
	{
		// Positive pull = hand moved back towards you along the gun
		const float travel = reloadInfo.rackTravel;
		const float pull = rackStart - along;
		rackPullShown = (std::max)(0.0f, (std::min)(pull, travel));
		if (pull > rackMaxPull)
		{
			if (rackMaxPull < travel && pull >= travel)
			{
				ReloadPulse(true, 0.03f, 250.0f, 0.6f);
				ReloadPulse(false, 0.03f, 250.0f, 0.4f);
			}
			rackMaxPull = pull;
		}
		const bool bSprung = reloadInfo.bSpringForward;
		if (rackMaxPull >= travel && (bSprung || pull <= travel * 0.3f))
		{
			reload.RackWeapon(offWeapon);
			if (bSprung)
			{
				bSpringing = true;
				springStart = now;
			}
			else
			{
				rackPullShown = 0.0f;
			}
			reloadHand = ReloadHand::Done;
			ReloadPulse(true, 0.06f, 220.0f, 0.9f);
			ReloadPulse(false, 0.06f, 220.0f, 0.9f);
		}
		break;
	}

	default:
		break;
	}
	if (reloadHand != ReloadHand::Racking && !bSpringing)
	{
		rackPullShown = 0.0f;
	}
}

// ---- Green crosshair for the off-hand gun ----

void DualWield::DrawCrosshair() const
{
	if (!c_Crosshair || !c_Crosshair->Value() || !Game::instance.c_ShowCrosshair->Value())
	{
		return;
	}
	Vector3 muzzleVR, barrel;
	if (!GetAimVR(muzzleVR, barrel))
	{
		return;
	}

	// Same distance as the normal crosshair, along the off-hand gun's barrel from its muzzle
	const float distance = (std::max)(1.0f, Game::instance.c_CrosshairDistance->Value());
	const float toWorld = Game::instance.MetresToWorld(1.0f);
	const Vector3 camera = Helpers::GetCamera().position;
	const Vector3 targetVR = muzzleVR + barrel * distance;
	const Vector3 target = targetVR * toWorld + camera;

	// Facing your head
	const Vector3 headVR = Game::instance.GetVR()->GetHMDTransform(true) * Vector3(0.0f, 0.0f, 0.0f);
	Vector3 facing = headVR - targetVR;
	if (facing.lengthSqr() < 1e-6f)
	{
		return;
	}
	facing.normalize();
	Vector3 side = facing.cross(Vector3(0.0f, 0.0f, 1.0f));
	if (side.lengthSqr() < 1e-6f)
	{
		side = facing.cross(Vector3(1.0f, 0.0f, 0.0f));
	}
	side.normalize();
	const Vector3 upward = side.cross(facing);

	// A ring about 0.6 degrees across with a dot in the middle
	const float radius = distance * 0.0105f * toWorld;
	const float inner = radius * 0.72f;
	const float dot = radius * 0.18f;
	const unsigned long colour = 0xC028FF50; // green, slightly see-through
	std::vector<InGameRenderer::MeshVertex> triangles;
	const int segments = 24;
	auto point = [&](float angle, float r)
	{
		const Vector3 p = target + (side * cosf(angle) + upward * sinf(angle)) * r;
		return InGameRenderer::MeshVertex{ p.x, p.y, p.z, colour };
	};
	for (int i = 0; i < segments; i++)
	{
		const float a0 = 6.2831853f * i / segments;
		const float a1 = 6.2831853f * (i + 1) / segments;
		triangles.push_back(point(a0, inner));
		triangles.push_back(point(a0, radius));
		triangles.push_back(point(a1, radius));
		triangles.push_back(point(a0, inner));
		triangles.push_back(point(a1, radius));
		triangles.push_back(point(a1, inner));
		triangles.push_back({ target.x, target.y, target.z, colour });
		triangles.push_back(point(a0, dot));
		triangles.push_back(point(a1, dot));
	}
	Matrix4 anchor;
	const WeaponVisuals::Anchor offAnchor = WeaponVisuals::HandAnchor(false);
	if (WeaponVisuals::GetAnchorTransform(offAnchor, anchor))
	{
		Game::instance.inGameRenderer.BeginMeshAnchor(offAnchor, anchor); // rides on the off hand, like the gun
	}
	Game::instance.inGameRenderer.DrawMesh(std::move(triangles), true);
	Game::instance.inGameRenderer.EndMeshAnchor();
}

// ---- Drawing ----

void DualWield::Draw() const
{
	WeaponVisuals& visuals = Game::instance.weaponVisuals;
	if (!visuals.IsEnabled())
	{
		return;
	}

	// Reload state on the gun: magazine out, slide being racked, magazine in your other hand
	WeaponVisuals::PoseTweaks tweaks;
	if (bReloadInfoValid)
	{
		if (!reloadInfo.bMagInserted)
		{
			tweaks.hiddenBones = reloadInfo.magBones;
		}
		Vector3 muzzleVR, barrel;
		if (rackPullShown > 0.0f && reloadInfo.bHasRack && GetAimVR(muzzleVR, barrel))
		{
			tweaks.movedBones = reloadInfo.rackBones;
			tweaks.moveWorld = barrel * (-rackPullShown * Game::instance.MetresToWorld(1.0f));
		}
		if (reloadHand == ReloadHand::HoldingMag)
		{
			const Vector3 handVR = Game::instance.GetVR()->GetControllerTransform(HandInputs::GunHand(), true) * Vector3(0.0f, 0.0f, 0.0f);
			tweaks.heldBones = reloadInfo.magBones;
			tweaks.bDrawHeld = true;
			tweaks.heldAtWorld = handVR * Game::instance.MetresToWorld(1.0f) + Helpers::GetCamera().position;
			tweaks.heldAnchor = WeaponVisuals::HandAnchor(true);
		}
	}

	// The animated first person gun in Chief's hand. While a drop is armed it's drawn see-through (let go now to
	// drop it) instead of jumping to the plain world model.
	// Its gauges (plasma rifle heat, plasma pistol charge) read the gun's live values
	float outputs[4] = {};
	WeaponVisuals::GetWeaponFunctionOutputs(offTag, reinterpret_cast<const uint8_t*>(HolsterHandler::GetObjectChecked(offWeapon)), charge, outputs);
	if (viewModel.IsPosed() && visuals.DrawFirstPerson(offTag, viewModel.BoneNames(), viewModel.BoneWorld(),
		bReloadInfoValid ? &tweaks : nullptr, viewModel.Anchor(), viewModel.AnchorTransform(), bDropArmed ? 110 : 255, outputs))
	{
		DrawCrosshair();
		return;
	}

	// Fallback if its first person model or animations couldn't be read: the plain world model
	const WeaponVisuals::Mesh* mesh = visuals.GetWeaponWorldModel(offTag);
	Matrix3 rotation;
	Vector3 originVR;
	if (!mesh || !GetOffFrame(true, rotation, originVR))
	{
		DrawCrosshair();
		return;
	}
	const Vector3 world = originVR * Game::instance.MetresToWorld(1.0f) + Helpers::GetCamera().position;
	const unsigned long colour = WeaponVisuals::ColourFor(static_cast<int>(Game::instance.holsters.TypeOf(offWeapon)));
	visuals.BeginAnchor(WeaponVisuals::HandAnchor(false)); // follows the off hand to this frame's pose before drawing
	if (bDropArmed)
	{
		visuals.DrawModel(*mesh, rotation, world, WeaponVisuals::HighlightColour, 255); // let go now to drop it
	}
	else
	{
		visuals.DrawModelTextured(*mesh, rotation, world, colour);
	}
	visuals.EndAnchor();
	DrawCrosshair();
}

void DualWield::TakeFromFloor(BaseDynamicObject* player, const HaloID& playerID, const HolsterHandler::Inventory& inv, const HaloID& weaponID, std::chrono::steady_clock::time_point now)
{
	HolsterHandler& holsters = Game::instance.holsters;
	const int maxWeapons = holsters.MaxWeapons();
	if (inv.count >= maxWeapons)
	{
		Logger::log << "[DualWield] Can't pick up: already carrying " << inv.count << " weapons (max " << maxWeapons << ")" << std::endl;
		holsters.BuzzFull();
		return;
	}
	if (!holsters.CanCallEngine(now) || !holsters.engine.CanSetDesired())
	{
		Buzz();
		return;
	}
	holsters.lastEngineCall = now;
	if (!holsters.c_AllowDuplicates->Value() && holsters.engine.UnitHasWeaponWithTag(playerID, weaponID))
	{
		Logger::log << "[DualWield] Can't pick up: already carrying one of these (PhysicalWeaponsAllowDuplicates is off)" << std::endl;
		Buzz();
		return;
	}

	// Into the inventory without readying it (mode 0), then make sure Halo keeps the gun-hand gun ready
	const int keepIndex = inv.current;
	if (!holsters.engine.AddWeapon(playerID, weaponID, 0))
	{
		Logger::log << "[DualWield] Halo refused to add weapon " << std::hex << Key(weaponID) << std::dec << std::endl;
		Buzz();
		return;
	}
	// Halo only runs a weapon's per-tick update (cooling, overheat) for active objects; guns it puts away itself
	// are activated, but unit_add_weapon doesn't do it
	if (!holsters.engine.ActivateObject(weaponID))
	{
		Logger::log << "[DualWield] Couldn't activate the picked-up gun (it won't cool down)" << std::endl;
	}
	holsters.engine.SetDesiredWeapon(playerID, static_cast<int16_t>(keepIndex));

	HolsterHandler::Inventory after;
	bool bInInventory = false;
	if (holsters.ReadInventory(player, after))
	{
		for (int i = 0; i < HolsterHandler::InventorySize; i++)
		{
			bInInventory |= after.bHas[i] && after.keys[i] == Key(weaponID);
		}
	}
	if (!bInInventory)
	{
		Logger::log << "[DualWield] Picked-up weapon " << std::hex << Key(weaponID) << std::dec << " didn't show up in the inventory" << std::endl;
		Buzz();
		return;
	}
	if (after.currentKey != inv.currentKey)
	{
		Logger::log << "[DualWield] Halo changed the gun-hand gun during the pickup" << std::endl;
	}
	Start(weaponID, "off the ground");
}

void DualWield::TakeAsMain(BaseDynamicObject* player, const HaloID& playerID, const HolsterHandler::Inventory& inv, const HaloID& target, int fromSlot, std::chrono::steady_clock::time_point now)
{
	// The off hand takes this gun as the one Halo holds; that hand becomes the gun hand
	HolsterHandler& holsters = Game::instance.holsters;
	const bool bMainHeld = inv.current >= 0 && !holsters.bUnarmed;
	const WeaponType targetType = holsters.TypeOf(target);

	// The gun in the other hand needs a holster first (checked before anything changes)
	int stowSlot = HolsterHandler::NoSlot;
	HaloID mainGun = NoID;
	if (bMainHeld)
	{
		mainGun = inv.weapons[inv.current];
		stowSlot = holsters.FreeSlotFor(inv.keys[inv.current], holsters.TypeOf(mainGun), fromSlot);
		if (stowSlot == HolsterHandler::NoSlot)
		{
			Logger::log << "[DualWield] No free holster for the gun in your other hand, so the grab was refused" << std::endl;
			Buzz();
			return;
		}
	}

	if (fromSlot >= 0)
	{
		if (!holsters.DrawToHand(target))
		{
			Buzz();
			return;
		}
	}
	else if (!holsters.PickUpWeapon(player, playerID, inv, target, now))
	{
		return; // refused (it buzzed and logged why)
	}

	if (bMainHeld)
	{
		holsters.StowInSlot(mainGun, stowSlot);
	}
	Game::instance.FlipWeaponHand();
	Logger::log << "[DualWield] Your " << (Game::instance.bLeftHanded ? "left" : "right") << " hand took weapon " << std::hex << Key(target) << std::dec
		<< " (type " << static_cast<int>(targetType) << ")" << (fromSlot >= 0 ? " from a holster" : " off the ground")
		<< (bMainHeld ? ", the other gun went into a holster" : "") << std::endl;
	Game::instance.GetVR()->TriggerHapticVibration(HandInputs::GunHand(), 0.0f, 0.05f, 120.0f, 0.7f);
}

// ---- Every frame ----

void DualWield::Update(bool bInVehicle)
{
	if (!IsEnabled())
	{
		End("turned off");
		return;
	}
	if (bInVehicle)
	{
		if (bActive)
		{
			PutAway("got in a vehicle (off-hand gun holstered)", false);
		}
		ResetGesture();
		return;
	}
	if (Helpers::IsMouseVisible() || Helpers::GetCutsceneData()->bInCutscene)
	{
		// Paused or watching: keep the gun in your hand, just don't do anything with it
		ResetGesture();
		bTriggerWasDown = true;
		bCharging = false; // a charge doesn't survive the pause menu
		charge = 0.0f;
		return;
	}

	HolsterHandler& holsters = Game::instance.holsters;
	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	HaloID playerID;
	HolsterHandler::Inventory inv;
	if (!player || !Helpers::GetLocalPlayerID(playerID) || !holsters.ReadInventory(player, inv))
	{
		End("no player");
		return;
	}
	if (player->health <= 0.0f || player->parent.id != 0xffff)
	{
		End("dead or seated");
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	IVR* vr = Game::instance.GetVR();
	const ControllerRole offRole = HandInputs::FreeHand();
	const HandInputs::Hand& offHand = Game::instance.hands.Get(offRole);
	const Vector3 offPosVR = vr->GetControllerTransform(offRole, true) * Vector3(0.0f, 0.0f, 0.0f);
	const Vector3 offWorld = (vr->GetControllerTransform(offRole) * Vector3(0.0f, 0.0f, 0.0f)) * Game::instance.MetresToWorld(1.0f) + Helpers::GetCamera().position;

	velocityHistory[velocityCursor] = vr->GetControllerVelocity(offRole);
	velocityTimes[velocityCursor] = now;
	velocityCursor = (velocityCursor + 1) % VelocitySamples;

	// What the gun hand holds
	const bool bMainBusy = holsters.drawTarget != 0xffffffff || holsters.bDropTransition;
	const bool bMainHeld = inv.current >= 0 && !holsters.bUnarmed;
	const WeaponType mainType = bMainHeld ? holsters.TypeOf(inv.weapons[inv.current]) : WeaponType::Unknown;

	const bool bGripDown = offHand.bGrip && offHand.bGripChanged;
	const bool bGripUp = !offHand.bGrip && offHand.bGripChanged;

	if (bActive)
	{
		// ---- Is it all still true? ----
		int offIndex = -1;
		for (int i = 0; i < HolsterHandler::InventorySize; i++)
		{
			if (inv.bHas[i] && inv.keys[i] == Key(offWeapon))
			{
				offIndex = i;
			}
		}
		if (offIndex < 0)
		{
			End("the off-hand gun left your inventory");
			return;
		}
		if (offIndex == inv.current)
		{
			if (holsters.bUnarmed)
			{
				// You dropped the gun-hand gun and Halo readied the off-hand one in its place: it's Halo's gun now,
				// still in the same hand
				Promote("Halo readied the off-hand gun after a drop");
			}
			else
			{
				End("Halo readied the off-hand gun itself");
			}
			return;
		}
		// (Gun hand holstered or dropped its gun: the off-hand gun stays where it is, and the empty hand can reload it)
		if (bMainHeld && !bMainBusy && !MainGunAllows(mainType))
		{
			PutAway("your gun hand now holds a gun you can't dual wield with (off-hand gun holstered)", true);
			return;
		}

		// ---- Off-hand B: drop the magazine ----
		const bool bMenuBack = Game::instance.bIsCustom ? Helpers::GetControlsCustom().MenuBack != 0 : Helpers::GetControls().MenuBack != 0;
		if (bMenuBack && !bMenuBackWasDown)
		{
			if (Game::instance.manualReload.EjectMagazine(offWeapon, true))
			{
				Logger::log << "[DualWield] Off-hand magazine out" << std::endl;
				reloadGripLogs = 0; // log this reload's grabs
			}
		}
		bMenuBackWasDown = bMenuBack;

		// The off trigger is Zoom and the off B is MenuBack; neither means anything while dual wielding
		if (Game::instance.bIsCustom)
		{
			Helpers::GetControlsCustom().Zoom = 0;
			Helpers::GetControlsCustom().MenuBack = 0;
		}
		else
		{
			Helpers::GetControls().Zoom = 0;
			Helpers::GetControls().MenuBack = 0;
		}

		// ---- Off-hand grip: holster, swap, or start a drop ----
		if (bGripDown)
		{
			const int slot = holsters.SlotAt(offPosVR);
			const WeaponType offType = holsters.TypeOf(offWeapon);
			if (slot >= 0)
			{
				HaloID stowed;
				if (holsters.GetStowedWeapon(slot, stowed))
				{
					if (CanTake(stowed) && HolsterHandler::SlotAcceptsType(slot, offType))
					{
						// Swap: this one goes in, that one comes out
						const HaloID old = offWeapon;
						holsters.StowInSlot(old, slot);
						bActive = false;
						Start(stowed, "(swapped at a holster)");
						Pulse(0.05f, 120.0f, 0.6f, 0.1f);
					}
					else
					{
						Buzz();
					}
				}
				else if (HolsterHandler::SlotAcceptsType(slot, offType))
				{
					holsters.StowInSlot(offWeapon, slot);
					End("holstered");
					Pulse(0.06f, 80.0f, 0.6f);
					return;
				}
				else
				{
					Buzz();
				}
			}
			else
			{
				bGripTracking = true;
				bDropArmed = false;
				gripStart = now;
			}
		}

		if (bGripTracking)
		{
			if (offHand.bGrip)
			{
				if (!bDropArmed && std::chrono::duration<float>(now - gripStart).count() >= c_DropHoldTime->Value())
				{
					bDropArmed = true;
					Pulse(0.015f, 200.0f, 0.35f); // tick: let go now to drop
				}
			}
			else
			{
				const bool bDrop = bGripUp && bDropArmed;
				ResetGesture();
				if (bDrop && Drop(player, playerID, now))
				{
					return;
				}
			}
		}

		// ---- This frame's animated pose (muzzle, magwell and slide positions come from it) ----
		viewModel.Update();

		// ---- The empty gun hand reloading the off-hand gun ----
		UpdateReload(now);

		// ---- Trigger ----
		if (bActive)
		{
			UpdateFire(player, playerID, now);
		}
		if (bActive && HolsterHandler::GetObjectChecked(offWeapon))
		{
			Draw();
		}
		return;
	}

	// ---- Not dual wielding: the off hand grabs whatever it touches ----
	// A gun in the gun hand (any gun with DualWieldWithAnyGun, otherwise one handed) + one handed gun grabbed -> dual wield.
	// Anything else (gun hand empty, or grabbing a two handed gun) -> the grabbing hand becomes the gun hand, and
	// the gun in the other hand (if any) goes into a holster by itself.
	const bool bMainAllows = bMainHeld && !bMainBusy && MainGunAllows(mainType);
	const bool bOffFree = !Game::instance.grenades.IsHolding() && !Game::instance.manualReload.IsGripClaimed()
		&& !Game::instance.manualReload.IsUsingOffhand() && !Game::instance.bUseTwoHandAim;

	if (bGripDown && bOffFree)
	{
		HaloID target;
		int fromSlot = -1;
		const int slot = holsters.SlotAt(offPosVR);
		if (slot >= 0)
		{
			if (!holsters.GetStowedWeapon(slot, target))
			{
				return; // empty holster
			}
			fromSlot = slot;
		}
		else if (!holsters.FindPickupCandidate(offWorld, target))
		{
			return; // grabbed at nothing
		}

		if (bMainBusy)
		{
			Buzz(); // the gun hand is mid-swap or mid-drop
			return;
		}

		if (bMainAllows && CanTake(target))
		{
			if (fromSlot >= 0)
			{
				holsters.ReleaseSlot(target);
				Start(target, "from a holster");
			}
			else
			{
				TakeFromFloor(player, playerID, inv, target, now);
			}
			return;
		}

		TakeAsMain(player, playerID, inv, target, fromSlot, now);
		return;
	}

	// The weapon an empty off hand would grab: light blue ghost over it
	if (bOffFree && !bMainBusy && !offHand.bGrip && Game::instance.weaponVisuals.IsEnabled())
	{
		if (--framesUntilCandidateScan <= 0)
		{
			framesUntilCandidateScan = 5;
			holsters.FindPickupCandidate(offWorld, candidateID);
		}
		BaseDynamicObject* candidate = HolsterHandler::GetObjectChecked(candidateID);
		if (candidate && WeaponHusks::IsLooseWeapon(candidate))
		{
			const WeaponVisuals::Mesh* mesh = Game::instance.weaponVisuals.GetWeaponWorldModel(candidate->tagID);
			Vector3 forward = candidate->facingDir;
			Vector3 top = candidate->upDirection;
			if (mesh && forward.lengthSqr() > 1e-6f && top.lengthSqr() > 1e-6f)
			{
				forward.normalize();
				top = top - forward * top.dot(forward);
				if (top.lengthSqr() > 1e-6f)
				{
					top.normalize();
					Matrix3 rotation;
					rotation.setColumn(0, forward);
					rotation.setColumn(1, top.cross(forward));
					rotation.setColumn(2, top);
					// Orange-red instead of light blue when you can't carry another (drop or swap one first)
					const bool bFull = inv.count >= holsters.MaxWeapons();
					Game::instance.weaponVisuals.DrawModel(*mesh, rotation, candidate->position,
						bFull ? WeaponVisuals::FullHighlightColour : WeaponVisuals::HighlightColour, 110, 1.04f);
				}
			}
		}
	}
	else
	{
		candidateID = NoID;
	}
}
