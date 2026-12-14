#include "ManualReload.h"
#include "Game.h"
#include "Logger.h"
#include "Config/Config.h"
#include "Helpers/Controls.h"
#include "Helpers/Camera.h"
#include "Helpers/Assets.h"
#include "Helpers/Maths.h"
#include "Helpers/Menus.h"
#include "Helpers/Cutscene.h"
#include <algorithm>
#include <cstring>
#include <sstream>
#include <unordered_map>

// ---------------------------------------------------------------------------------------------
// Manual reloading
//
// Halo only knows "rounds loaded" (Weapon::ammo) and "reserve" (Weapon::reserveAmmo).
// Everything else (is a mag inserted, is a round chambered) lives here, and we only write
// ammo/reserve back to the game when the player has physically earned it.
//
// Model:  Weapon::ammo == rounds in mag + (chambered ? 1 : 0)
//
// Controls (right handed, mirrored for left handed):
//   B (Reload) on gun hand   -> drop the magazine / tube (ignored while looking at a vehicle/switch, B is also Interact)
//   Left grip at left hip    -> pull a fresh mag (or shotgun shell) from your pouch
//   Bring it to the magwell  -> seats the mag (shell: loads one shell)
//   Left grip on slide/handle/bolt/pump, pull back along the gun and return -> rack
// ---------------------------------------------------------------------------------------------

static uint32_t MakeKey(const HaloID& id)
{
	return (static_cast<uint32_t>(id.index) << 16) | id.id;
}

void ManualReloadHandler::RegisterConfig(Config& config)
{
	c_Enabled = config.RegisterBool("ManualReload", "Weapons must be reloaded by hand: drop mags, pull new ones from your pouch, seat them, and rack slides/charging handles/pumps", true);
	c_KeepPartialMags = config.RegisterBool("ManualReloadKeepPartialMags", "When dropping a magazine that still has rounds in it, return those rounds to your reserve ammo (false = they're gone)", true);
	c_PumpTriggerLock = config.RegisterBool("ManualReloadPumpTriggerLock", "Shotgun: the pump is locked unless you hold the trigger of the hand holding it (grip the front of the shotgun, hold that trigger, pump). Off = the pump moves whenever you hold the front of the gun", true);
	c_RackEjectsLiveRound = config.RegisterBool("ManualReloadRackEjectsLiveRound", "Racking a weapon that already has a live round chambered throws that round away, like a real gun", true);
	c_DebugDraw = config.RegisterBool("ManualReloadDebugDraw", "Draw markers for the pouch, magwell and rack points to help tune the offsets (turn off once you're happy)", true);
	c_AnimateViewModel = config.RegisterBool("ManualReloadAnimateViewModel", "Move the gun's own magazine into your hand, hide it when dropped, and slide the slide/charging handle/pump as you rack it", true);
	c_ExtraMagBoneNames = config.RegisterString("ManualReloadExtraMagBoneNames", "Extra comma separated parts of bone names to treat as the magazine, on top of the built in list (bone names are listed in VR/inject.log when you pick up a weapon)", "");
	c_ExtraRackBoneNames = config.RegisterString("ManualReloadExtraRackBoneNames", "Extra comma separated parts of bone names to treat as the slide/charging handle/bolt/pump, on top of the built in list", "");
	// Two pouches on the front of your belt (Pavlov style), clear of the hip holsters and grenade slots
	c_PouchLeft = config.RegisterVector3("ManualReloadPouchLeft", "The (forward, left, up) offset of the left magazine pouch on your belt from the headset (yaw only)", Vector3(0.22f, 0.06f, -0.62f));
	c_PouchRight = config.RegisterVector3("ManualReloadPouchRight", "The (forward, left, up) offset of the right magazine pouch on your belt from the headset (yaw only)", Vector3(0.22f, -0.06f, -0.62f));
	c_PouchDistance = config.RegisterFloat("ManualReloadPouchRadius", "How close in metres your off hand must be to a pouch to grab a magazine/shell (shrinks automatically if it would overlap a holster or grenade slot)", 0.09f);
	c_GrabDistance = config.RegisterFloat("ManualReloadGrabDistance", "How close in metres your off hand must be to a magwell/slide/pump to interact with it", 0.09f);
	c_HandSnap = config.RegisterBool("ManualReloadHandSnap", "While racking a slide/charging handle/pump, your visible off hand sticks to it and rides along", true);
	c_FingerCurl = config.RegisterBool("ManualReloadFingerCurlExperimental", "Experimental: curl the off hand's fingers (copying the gun hand's grip) while holding a slide, magazine, shell or grenade. If they bend the wrong way, try ManualReloadFingerMirrorAxis 1, 2 or 3", false);
	c_FingerMirrorAxis = config.RegisterInt("ManualReloadFingerMirrorAxis", "If the curled off hand fingers bend the wrong way, try 1, 2 or 3 (0 = copy the gun hand's grip as is)", 0);
	c_SpringForward = config.RegisterBool("ManualReloadSpringForward", "Slides and charging handles spring forward by themselves once pulled all the way back (the shotgun pump is always manual)", true);
	c_UseModelPoints = config.RegisterBool("ManualReloadUseModelPoints", "Put the magwell and slide/charging handle grab points on the gun model's own magazine and slide parts (the per weapon Nudge settings fine tune them). Off = use the per weapon offsets instead", true);
	c_PullDistance = config.RegisterFloat("ManualReloadPullDistance", "How far in metres you have to pull a gripped magazine before it comes out (weapons with PullMagByHand)", 0.06f);
	c_Sounds = config.RegisterBool("ManualReloadSounds", "Play Halo's own reload sounds (read from MAPS/sounds.map) for each step of a manual reload", true);
	c_SoundVolume = config.RegisterFloat("ManualReloadSoundVolume", "Volume of the manual reload sounds, 0 to 1", 0.8f);
	c_RackTravelScale = config.RegisterFloat("ManualReloadRackTravelScale", "Multiplier on how far slides/charging handles/pumps need to be pulled back", 1.0f);
	c_NoSwapMidReload = config.RegisterBool("ManualReloadNoHandSwapMidReload", "Never swap the gun to your other hand while a reload is half done (magazine out, or a new one in but not racked yet)", true);

	// Per weapon settings. Points are in the visible gun's space, (forward, left, up) in metres, mirrored when left handed.
	// Held offsets are where the gun's own magazine model sits relative to your off hand while you carry it.
	auto set = [this, &config](WeaponType t, const char* name, ManualReloadStyle style, int capacity, const char* insertWhat, Vector3 insert, const char* rackWhat, bool bHasRack, Vector3 rack, float travel, bool bHasHeld, Vector3 held)
	{
		WeaponSpec& s = specs[static_cast<int>(t)];
		const std::string n(name);
		s.style = style;
		s.capacity = config.RegisterInt("ManualReloadCapacity" + n, n + ": rounds in a full magazine/tube", capacity);
		s.insertPoint = config.RegisterVector3("ManualReload" + std::string(insertWhat) + n, n + ": " + insertWhat + " offset from the gun hand (forward, left, up)", insert);
		s.rackPoint = bHasRack ? config.RegisterVector3("ManualReload" + std::string(rackWhat) + n, n + ": " + rackWhat + " grab point offset from the gun hand (forward, left, up)", rack) : nullptr;
		s.heldOffset = bHasHeld ? config.RegisterVector3("ManualReloadMagInHand" + n, n + ": nudge for where the top of the magazine sits relative to your off hand controller while carrying it (forward, left, up)", held) : nullptr;
		s.rackTravel = travel;
		s.insertNudge = config.RegisterVector3("ManualReloadMagwellNudge" + n, n + ": adjusts the magwell point found on the gun model (forward, left, up)", Vector3(0.0f, 0.0f, 0.0f));
		s.rackNudge = bHasRack ? config.RegisterVector3("ManualReloadRackNudge" + n, n + ": adjusts the slide/charging handle point found on the gun model (forward, left, up)", Vector3(0.0f, 0.0f, 0.0f)) : nullptr;
		if (style == ManualReloadStyle::MagAndRack || style == ManualReloadStyle::MagOnly)
		{
			// The needler unloads with a simple grab at the back and the AR's mag is pulled out by hand. (The rocket
			// launcher's tubes drop with the B button: that's how the mod was tuned and played.)
			const bool bPullDefault = t == WeaponType::AssaultRifle || t == WeaponType::Needler;
			s.pullByHand = config.RegisterBool("ManualReloadPullMagByHand" + n, n + ": grab the seated magazine with your off hand and pull it out (the B button still drops it too)", bPullDefault);
		}
		if (t == WeaponType::Needler)
		{
			s.pullDistance = 0.0f;
		}

		const char* defaultBones =
			t == WeaponType::Shotgun ? "shell" :
			t == WeaponType::RocketLauncher ? "tube,rocket,clip,magazine,mag" :
			t == WeaponType::Needler ? "needle,crystal,clip,magazine,mag" :
			"magazine,mag,clip";
		if (bHasRack)
		{
			const char* defaultRack =
				t == WeaponType::Pistol ? "slide" :
				t == WeaponType::AssaultRifle ? "ophandle,charg" :
				t == WeaponType::Sniper ? "bolt,charg,ophandle" :
				t == WeaponType::Shotgun ? "pump,forend" : "";
			s.rackBoneNames = config.RegisterString("ManualReloadRackBones" + n, n + ": comma separated parts of the first person model's bone names that are its slide/charging handle/bolt/pump (see VR/inject.log)", defaultRack);
		}
		s.magBoneNames = config.RegisterString("ManualReloadMagBones" + n, n + ": comma separated parts of the first person model's bone names that are its magazine/tubes/shell (see VR/inject.log for the names)", defaultBones);
	};

	const Vector3 none(0.0f, 0.0f, 0.0f);
	//  type                            name             style                             cap  insert                                        rack                                                   travel  held mag offset
	set(WeaponType::Pistol,         "Pistol",        ManualReloadStyle::MagAndRack,    12,  "Magwell", Vector3(-0.01f, 0.0f, -0.1f),  "Slide",          true,  Vector3(-0.02f, 0.0f, 0.07f), 0.045f, true, none);
	set(WeaponType::AssaultRifle,   "Rifle",         ManualReloadStyle::MagAndRack,    60,  "Magwell", Vector3(0.12f, 0.0f, -0.08f),  "ChargingHandle", true,  Vector3(0.08f, 0.0f, 0.1f),   0.07f,  true, none);
	set(WeaponType::Sniper,         "Sniper",        ManualReloadStyle::MagAndRack,    4,   "Magwell", Vector3(-0.1f, 0.0f, -0.06f),  "Bolt",           true,  Vector3(-0.05f, 0.0f, 0.09f), 0.07f,  true, none);
	set(WeaponType::Shotgun,        "Shotgun",       ManualReloadStyle::ShellsAndPump, 12,  "Port",    Vector3(0.1f, 0.0f, -0.06f),   "Pump",           true,  Vector3(0.3f, 0.0f, -0.03f),  0.08f,  false, none);
	set(WeaponType::RocketLauncher, "Rocket",        ManualReloadStyle::MagOnly,       2,   "Tube",    Vector3(-0.2f, 0.0f, 0.08f),   "",               false, none,                         0.0f,   true, none);
	set(WeaponType::Flamethrower,   "Flamethrower",  ManualReloadStyle::MagOnly,       100, "Canister",Vector3(0.15f, 0.0f, -0.1f),   "",               false, none,                         0.0f,   true, none);
	set(WeaponType::FuelRod,        "FuelRod",       ManualReloadStyle::MagOnly,       5,   "Cell",    Vector3(-0.15f, 0.0f, -0.05f), "",               false, none,                         0.0f,   true, none);
	set(WeaponType::Needler,        "Needler",       ManualReloadStyle::MagOnly,       20,  "Crystal", Vector3(-0.04f, 0.0f, 0.1f),   "",               false, none,                         0.0f,   true, Vector3(0.04f, 0.0f, -0.1f));
	// Plasma pistol, plasma rifle and plasma cannon stay as they are (they overheat, there is nothing to reload)
}

bool ManualReloadHandler::IsEnabled() const
{
	return c_Enabled && c_Enabled->Value();
}

void ManualReloadHandler::OnMapLoaded()
{
	weaponStates.clear();
	tagTypeCache.clear();
	ResetOffhand();
	bNeedlerInsertValid = false;
	needlerGripLogs = 0;
	magBoneIndex = -1;
	rackBoneIndex = -1;
	shellPortBoneIndex = -1;
	pumpLogs = 0;
}

const ManualReloadHandler::WeaponSpec& ManualReloadHandler::GetSpec(WeaponType type) const
{
	int i = static_cast<int>(type);
	if (i < 0 || i >= 12)
	{
		return noSpec;
	}
	return specs[i];
}

uint16_t ManualReloadHandler::GetCapacity(const WeaponSpec& spec) const
{
	// Clamp so a 0/negative/huge config value can't wrap and swallow the whole reserve
	return static_cast<uint16_t>(std::clamp(spec.capacity ? spec.capacity->Value() : 1, 1, 0xFFFE));
}

Vector3 ManualReloadHandler::MirrorForHand(const Vector3& v) const
{
	return Game::instance.bLeftHanded ? Vector3(v.x, -v.y, v.z) : v;
}

WeaponType ManualReloadHandler::GetWeaponTypeFromObject(BaseDynamicObject* weaponObject)
{
	// Work the type out from the weapon object itself rather than the view model cache,
	// which can be stale for a frame or two after swapping weapons or loading a level
	const uint32_t key = MakeKey(weaponObject->tagID);
	auto it = tagTypeCache.find(key);
	if (it != tagTypeCache.end())
	{
		return it->second;
	}

	Asset_Weapon* asset = Helpers::GetTypedAsset<Asset_Weapon>(weaponObject->tagID);
	if (!asset || !asset->WeaponAsset)
	{
		return WeaponType::Unknown; // Don't cache, the asset might just not be ready yet
	}

	const WeaponType type = WeaponHandler::GetWeaponType(asset);
	tagTypeCache[key] = type;
	return type;
}

ManualWeaponState& ManualReloadHandler::GetState(HaloID& weaponID, Weapon& weapon, uint32_t tagKey)
{
	// Don't let the map grow forever over a long session (it's also cleared on every level load)
	if (weaponStates.size() > 512)
	{
		weaponStates.clear();
	}

	const uint32_t key = MakeKey(weaponID);
	auto it = weaponStates.find(key);
	if (it != weaponStates.end() && it->second.tagKey == tagKey)
	{
		return it->second;
	}

	// First time we've seen this weapon (picked up, spawned with, etc): it arrives loaded and chambered
	ManualWeaponState state;
	state.tagKey = tagKey;
	state.bMagInserted = true;
	state.bChambered = weapon.ammo > 0;
	state.lastSeenAmmo = weapon.ammo;
	state.lastReloadState = weapon.reloadState;

	return weaponStates[key] = state;
}

bool ManualReloadHandler::ShouldAllowGameReload(HaloID& weaponID, short magazineIndex)
{
	if (!IsEnabled() || magazineIndex != 0)
	{
		// We only manage the primary magazine
		return true;
	}

	BaseDynamicObject* weaponObject = Helpers::GetDynamicObject(weaponID);

	HaloID playerID{};
	if (!weaponObject || !Helpers::GetLocalPlayerID(playerID) || weaponObject->parent != playerID)
	{
		// Not ours, leave AI alone
		return true;
	}

	return GetSpec(GetWeaponTypeFromObject(weaponObject)).style == ManualReloadStyle::None;
}

bool ManualReloadHandler::IsUsingOffhand() const
{
	if (!IsEnabled())
	{
		return false;
	}

	switch (offhandState)
	{
	case OffhandState::HoldingMag:
	case OffhandState::HoldingShell:
	case OffhandState::PullingMag:
		return true;
	case OffhandState::Racking:
	case OffhandState::RackDone:
		// Holding the shotgun pump is basically a two handed grip anyway
		return offhandWeaponType != WeaponType::Shotgun;
	default:
		return false;
	}
}

bool ManualReloadHandler::WantsRealOffhand() const
{
	return IsEnabled() && visual.bActive && visual.style == ManualReloadStyle::ShellsAndPump && c_AnimateViewModel->Value();
}

bool ManualReloadHandler::IsGripClaimed() const
{
	return IsEnabled() && (offhandState != OffhandState::Empty || bSuppressSwapThisFrame);
}

bool ManualReloadHandler::WasOffhandJustBusy() const
{
	// Short grace period after letting go of a mag/slide: re-gripping straight away to rack, or squeezing the gun hand,
	// shouldn't count as "swap weapon hand"
	const float sinceBusy = std::chrono::duration<float>(std::chrono::steady_clock::now() - lastOffhandBusy).count();
	return IsEnabled() && sinceBusy < 0.6f;
}

bool ManualReloadHandler::IsReloadInProgress() const
{
	return IsEnabled() && c_NoSwapMidReload && c_NoSwapMidReload->Value() && bReloadInProgress;
}

bool ManualReloadHandler::IsLookingAtVehicleOrDevice() const
{
	// B is bound to both Reload and Interact. Don't drop the mag when B is about to put you in a Warthog
	// or flip a switch. Weapons on the floor are fine: picking one up needs a hold, and floors are covered in them.
	PlayerTable& table = Helpers::GetPlayerTable();
	if (table.currentSize == 0)
	{
		return false;
	}

	HaloID interactID = table.elements[0].interactionObjectID;
	if (interactID.id == 0xffff)
	{
		return false;
	}

	BaseDynamicObject* object = Helpers::GetDynamicObject(interactID);
	if (!object)
	{
		return false;
	}

	const ObjectType type = object->N0000027E; // Object type
	return type != ObjectType::WEAPON && type != ObjectType::EQUIPMENT;
}

Vector3 ManualReloadHandler::GetOffhandGrabPoint(const Matrix4& offTransform) const
{
	// Controllers track from the wrist; you reach for parts with your palm and fingers
	const bool bUsePalm = bPalmValid && c_AnimateViewModel->Value() && !Game::instance.bUse3DOFAiming;
	Vector3 local = bUsePalm ? palmLocal : Vector3(0.0f, 0.0f, 0.0f);
	if (palmRole >= 0 && static_cast<int>(HandInputs::FreeHand()) != palmRole)
	{
		local.y = -local.y; // learned before the hands swapped: mirror left/right
	}
	return offTransform * local;
}

Vector3 ManualReloadHandler::GetGunHandGrabPoint(const Matrix4& gunTransform) const
{
	const bool bUsePalm = bPalmValid && c_AnimateViewModel->Value() && !Game::instance.bUse3DOFAiming;
	Vector3 local = bUsePalm ? palmLocal : Vector3(0.0f, 0.0f, 0.0f);
	if (static_cast<int>(HandInputs::GunHand()) != palmRole)
	{
		local.y = -local.y; // measured on the other hand: mirror left/right
	}
	return gunTransform * local;
}

void ManualReloadHandler::PlaySound(ReloadSound sound, WeaponType weapon)
{
	if (c_Sounds->Value())
	{
		sounds.Play(sound, weapon, c_SoundVolume->Value());
	}
}

void ManualReloadHandler::ResetOffhand()
{
	bOffhandNearGunParts = false;
	bOffhandOnPump = false;
	heldMagRounds = -1; // A pulled magazine is dropped if you switch away mid-reload
	offhandState = OffhandState::Empty;
	rackMaxPull = 0.0f;
	visual = VisualState();
}

void ManualReloadHandler::SetFireAndReloadControls(bool bBlockFire, bool bBlockReload)
{
	if (Game::instance.bIsCustom)
	{
		Controls_Custom& controls = Helpers::GetControlsCustom();
		if (bBlockFire) controls.Fire = 0;
		if (bBlockReload) controls.Reload = 0;
	}
	else
	{
		Controls& controls = Helpers::GetControls();
		if (bBlockFire) controls.Fire = 0;
		if (bBlockReload) controls.Reload = 0;
	}

	if (bBlockFire)
	{
		Game::instance.bIsFiring = false;
	}
}

void ManualReloadHandler::Pulse(bool bDominant, float duration, float frequency, float amplitude, float delay) const
{
	bool bLeft = Game::instance.bLeftHanded ? bDominant : !bDominant;
	Game::instance.GetVR()->TriggerHapticVibration(bLeft ? ControllerRole::Left : ControllerRole::Right, delay, duration, frequency, amplitude);
}

Vector3 ManualReloadHandler::ToWorld(const Vector3& vrPos) const
{
	return vrPos * Game::instance.MetresToWorld(1.0f) + Helpers::GetCamera().position;
}

void ManualReloadHandler::DrawMarker(const Vector3& vrPos, const Vector3& headPos, float radius, unsigned long colour) const
{
	Vector3 facing = headPos - vrPos;
	if (facing.lengthSqr() < 1e-6f)
	{
		return;
	}
	facing.normalize();

	// The polygon's up vector has to be perpendicular to its facing or it gets squashed into a sliver
	Vector3 right = facing.cross(Vector3(0.0f, 0.0f, 1.0f));
	if (right.lengthSqr() < 1e-6f)
	{
		right = Vector3(0.0f, 1.0f, 0.0f);
	}
	right.normalize();
	const Vector3 up = right.cross(facing);

	Game::instance.inGameRenderer.DrawPolygon(ToWorld(vrPos), facing, up, 12, Game::instance.MetresToWorld(radius), colour, false, 1.0f);
}

void ManualReloadHandler::UpdatePouches(bool bHolding)
{
	IVR* vr = Game::instance.GetVR();
	WeaponVisuals& visuals = Game::instance.weaponVisuals;

	// Follow head yaw, not pitch/roll
	const Matrix4 hmd = vr->GetHMDTransform(true);
	const Vector3 headPos = hmd * Vector3(0.0f, 0.0f, 0.0f);
	Vector3 headForward = hmd.getLeftAxis();
	headForward.z = 0.0f;
	if (headForward.lengthSqr() < 1e-6f)
	{
		headForward = Vector3(1.0f, 0.0f, 0.0f);
	}
	headForward.normalize();
	const Vector3 up(0.0f, 0.0f, 1.0f);
	const Vector3 headLeft = up.cross(headForward);

	const Vector3 offsets[2] = { c_PouchLeft->Value(), c_PouchRight->Value() };
	visuals.SetZone(WeaponVisuals::PouchLeft, offsets[0], c_PouchDistance->Value());
	visuals.SetZone(WeaponVisuals::PouchRight, offsets[1], c_PouchDistance->Value());

	const Vector3 offHandPos = GetOffhandGrabPoint(vr->GetControllerTransform(HandInputs::FreeHand(), true));
	nearPouch = -1;
	float nearest = 1e9f;
	for (int p = 0; p < 2; p++)
	{
		pouchPositions[p] = headPos + headForward * offsets[p].x + headLeft * offsets[p].y + up * offsets[p].z;
		pouchRadii[p] = visuals.ZoneRadius(p == 0 ? WeaponVisuals::PouchLeft : WeaponVisuals::PouchRight);
		const float d = (offHandPos - pouchPositions[p]).length();
		if (d < pouchRadii[p] && d < nearest)
		{
			nearest = d;
			nearPouch = p;
		}
	}

	// Dual wielding with the off-hand gun's magazine out: light up the pouch your empty gun hand is reaching into
	// (the same generous reach DualWield uses for that grab)
	int highlightPouch = nearPouch;
	if (Game::instance.dualWield.WantsPouchGrab() && Game::instance.holsters.IsUnarmed())
	{
		const Matrix4 gunHand = vr->GetControllerTransform(HandInputs::GunHand(), true);
		const Vector3 points[2] = { gunHand * Vector3(0.0f, 0.0f, 0.0f), GetGunHandGrabPoint(gunHand) };
		float best = 1e9f;
		for (int p = 0; p < 2; p++)
		{
			for (const Vector3& point : points)
			{
				const float d = (point - pouchPositions[p]).length();
				if (d < pouchRadii[p] * OffGunPouchReach && d < best)
				{
					best = d;
					highlightPouch = p;
				}
			}
		}
	}

	// Magazine tops showing = the gun in your hand has reserve ammo (or isn't a gun we track)
	bool bHasMags = true;
	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	if (player)
	{
		const uint8_t* raw = reinterpret_cast<const uint8_t*>(player);
		int16_t index;
		memcpy(&index, raw + 0x2F2, sizeof(index));
		if (index >= 0 && index < 4)
		{
			HaloID weaponID;
			memcpy(&weaponID, raw + 0x2F8 + 4 * index, sizeof(weaponID));
			WeaponDynamicObject* weapon = static_cast<WeaponDynamicObject*>(Helpers::GetDynamicObject(weaponID));
			if (weapon && weapon->N0000027E == ObjectType::WEAPON && !Game::instance.holsters.IsUnarmed())
			{
				bHasMags = weapon->weaponData[0].reserveAmmo > 0;
			}
		}
	}

	const bool bModels = visuals.IsEnabled();
	visuals.BeginAnchor(WeaponVisuals::AnchorHead); // moved to this frame's head position just before drawing
	for (int p = 0; p < 2; p++)
	{
		if (bModels)
		{
			visuals.DrawPouch(ToWorld(pouchPositions[p]), headForward, headLeft, up, highlightPouch == p && !bHolding, bHasMags);
		}
		else if (c_DebugDraw->Value())
		{
			DrawMarker(pouchPositions[p], headPos, pouchRadii[p], bHolding ? D3DCOLOR_ARGB(80, 0, 255, 0) : D3DCOLOR_ARGB(80, 255, 200, 0));
		}
	}
	visuals.EndAnchor();
}

void ManualReloadHandler::Update(bool bInVehicle, bool bReloadPressed, bool bReloadChanged, bool bGripPressed, bool bGripChanged, bool bPumpTrigger)
{
	// Letting go of the grip after seating a mag/racking is also a "release" for the swap-weapon-hand logic,
	// which would throw the gun into the other hand (and flip the whole control scheme to left handed).
	// Keep the grip claimed for that one release frame.
	bSuppressSwapThisFrame = IsEnabled() && offhandState != OffhandState::Empty && bGripChanged && !bGripPressed;
	if (offhandState != OffhandState::Empty)
	{
		lastOffhandBusy = std::chrono::steady_clock::now();
	}
	bReloadInProgress = false; // set again below once we know which gun we're holding

	if (!IsEnabled() || bInVehicle || Helpers::IsMouseVisible() || Helpers::GetCutsceneData()->bInCutscene)
	{
		ResetOffhand();
		nearPouch = -1;
		return;
	}

	// The pouches are on your belt whatever you're holding (or not holding) - while you're alive and in the level
	if (Helpers::GetLocalPlayer() && !Helpers::IsCampaignLoading() && !Helpers::IsLoading())
	{
		UpdatePouches(offhandState == OffhandState::HoldingMag || offhandState == OffhandState::HoldingShell);
	}
	else
	{
		nearPouch = -1;
	}

	if (Game::instance.holsters.IsUnarmed())
	{
		ResetOffhand();
		return;
	}

	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	if (!player || player->weapon.id == 0xffff)
	{
		ResetOffhand();
		return;
	}

	WeaponDynamicObject* weaponObject = static_cast<WeaponDynamicObject*>(Helpers::GetDynamicObject(player->weapon));
	if (!weaponObject)
	{
		ResetOffhand();
		return;
	}

	const WeaponType type = GetWeaponTypeFromObject(weaponObject);
	const WeaponSpec& spec = GetSpec(type);

	if (spec.style == ManualReloadStyle::None)
	{
		// Game handles this one normally
		ResetOffhand();
		return;
	}

	// Swapped weapons while holding something - drop it
	if (offhandState != OffhandState::Empty && offhandWeaponType != type)
	{
		ResetOffhand();
	}

	if (c_Sounds->Value())
	{
		sounds.Preload();
	}

	Weapon& weapon = weaponObject->weaponData[0];
	ManualWeaponState& state = GetState(player->weapon, weapon, MakeKey(weaponObject->tagID));
	const uint16_t capacity = GetCapacity(spec);

	// ---- Did Halo reload by itself? (Should be impossible with the ReloadStart hook, but worth knowing) ----
	if (weapon.reloadState != 0 && state.lastReloadState == 0)
	{
		Logger::log << "[ManualReload] Game started a reload without going through the hook (reloadState = " << weapon.reloadState << ")" << std::endl;
	}
	state.lastReloadState = weapon.reloadState;

	// ---- Resync if something other than us changed the ammo (checkpoint revert, script, settings toggle, AI) ----
	if (weapon.ammo > state.lastSeenAmmo)
	{
		// We only ever raise ammo inside this function, and lastSeenAmmo is updated at the end of it,
		// so a rise here means the gun was refilled from outside: treat it as freshly loaded.
		state.bMagInserted = true;
		state.bChambered = weapon.ammo > 0;
	}
	else
	{
		const uint16_t maxWithMagOut = (spec.style == ManualReloadStyle::MagAndRack && state.bChambered) ? 1 : 0;
		if (!state.bMagInserted && weapon.ammo > maxWithMagOut)
		{
			state.bMagInserted = true;
		}
	}

	// ---- Detect shots fired since last frame ----
	if (weapon.ammo < state.lastSeenAmmo)
	{
		if (spec.style == ManualReloadStyle::ShellsAndPump)
		{
			// Spent shell stays in the chamber until you pump
			state.bChambered = false;
		}
		else if (weapon.ammo == 0)
		{
			// Last round fired, slide/bolt locks back
			state.bChambered = false;
		}
	}

	// Half way through a reload: the mag is out, or a fresh one is in but the slide/bolt/pump still needs racking.
	// (An empty gun you haven't started reloading yet doesn't count, so you can still swap it over.)
	bReloadInProgress = !state.bMagInserted
		|| (spec.style != ManualReloadStyle::MagOnly && !state.bChambered && weapon.ammo > 0);

	IVR* vr = Game::instance.GetVR();

	const ControllerRole offRole = HandInputs::FreeHand();

	// Everything in render poses so it lines up with the gun model you can see
	const Matrix4 gunTransform = Game::instance.GetGunHandTransform();
	const Matrix4 offTransform = vr->GetControllerTransform(offRole, true);
	const Vector3 offHandPos = GetOffhandGrabPoint(offTransform);
	const Vector3 gunPos = gunTransform * Vector3(0.0f, 0.0f, 0.0f);
	Vector3 gunForward = gunTransform.getLeftAxis(); // column 0 = barrel direction
	gunForward.normalize();

	// Pouch lives on your off hand hip and follows head yaw, but not pitch/roll
	const Matrix4 hmd = vr->GetHMDTransform(true);
	const Vector3 headPos = hmd * Vector3(0.0f, 0.0f, 0.0f);
	Vector3 headForward = hmd.getLeftAxis();
	headForward.z = 0.0f;
	if (headForward.lengthSqr() < 1e-6f)
	{
		headForward = Vector3(1.0f, 0.0f, 0.0f);
	}
	headForward.normalize();
	const Vector3 up(0.0f, 0.0f, 1.0f);
	const Vector3 headLeft = up.cross(headForward);
	WeaponVisuals& visuals = Game::instance.weaponVisuals;

	// The needler: its magazine part is one of its needles, which Halo's ammunition animation sinks into the gun as it
	// empties - with the crystals out, "where the magazine sits" ended up inside the gun body, out of reach (the
	// off-hand needler poses its own model without that animation, so it never had the problem). Take the point from
	// the model only while it's full and keep that spot; until it's been seen full, the configured point is used.
	const bool bNeedler = type == WeaponType::Needler;
	bNeedlerHeld = bNeedler;
	bCaptureInsertPoint = !bNeedler || (state.bMagInserted && weapon.ammo >= capacity);
	if (bNeedler && !bCaptureInsertPoint)
	{
		bModelInsertValid = bNeedlerInsertValid;
		if (bNeedlerInsertValid)
		{
			modelInsertLocal = needlerInsertLocal;
			if (bNeedlerInsertLeftHanded != Game::instance.bLeftHanded)
			{
				modelInsertLocal.y = -modelInsertLocal.y;
			}
		}
	}

	// Grab points: on the gun model's own magazine/slide parts when we've found them, otherwise the configured offsets
	const bool bUseModel = c_UseModelPoints->Value() && c_AnimateViewModel->Value() && !Game::instance.bUse3DOFAiming;
	const Vector3 insertLocal = (bUseModel && bModelInsertValid)
		? modelInsertLocal + MirrorForHand(spec.insertNudge->Value())
		: MirrorForHand(spec.insertPoint->Value());
	const Vector3 insertPos = gunTransform * insertLocal;
	const bool bHasRack = spec.rackPoint != nullptr;
	const Vector3 rackLocal = !bHasRack ? Vector3(0.0f, 0.0f, 0.0f)
		: (bUseModel && bModelRackValid)
		? modelRackLocal + MirrorForHand(spec.rackNudge->Value())
		: MirrorForHand(spec.rackPoint->Value());
	const Vector3 rackPos = gunTransform * rackLocal;

	const float grab = c_GrabDistance->Value();
	const bool bNearPouch = nearPouch >= 0; // worked out in UpdatePouches()
	bool bNearInsert = (offHandPos - insertPos).lengthSqr() < grab * grab;
	if (bNeedler)
	{
		// The crystals go in on top of the needler: palm or wrist, and a little further out (as the off-hand needler does)
		const Vector3 wristPos = offTransform * Vector3(0.0f, 0.0f, 0.0f);
		const float reach = (std::max)(grab, 0.12f);
		const float palmDist = (offHandPos - insertPos).length();
		const float wristDist = (wristPos - insertPos).length();
		bNearInsert = (std::min)(palmDist, wristDist) < reach;
		if (bGripPressed && bGripChanged && needlerGripLogs < 8)
		{
			needlerGripLogs++;
			Logger::log << "[ManualReload] Needler grip: palm/wrist " << palmDist << "/" << wristDist << " m from where the crystals go (reach "
				<< reach << " m, point from " << ((bUseModel && bModelInsertValid) ? "the model" : "the config") << "), crystals "
				<< (state.bMagInserted ? "in" : "out") << ", ammo " << weapon.ammo << "/" << capacity << " + " << weapon.reserveAmmo << std::endl;
		}
	}
	bool bNearRack = bHasRack && (offHandPos - rackPos).lengthSqr() < grab * grab;
	const bool bPump = bHasRack && spec.style == ManualReloadStyle::ShellsAndPump;
	if (bPump && !bNearRack)
	{
		// Anywhere you'd hold the shotgun's front end is the pump: a capsule along the barrel from a bit behind the
		// pump to well in front of it, as wide as the two handed foregrip zone (TwoHandForegripRadius 0.12), palm or
		// wrist. (Before, a foregrip hold outside a small zone round the pump gave two handed aim but no pump, so
		// pumping "sometimes didn't work".) Where along it you take hold doesn't matter: the pump's stop follows
		// your hand forward (see the Racking case), so any 6 cm pull back and push forward is a pump.
		const Vector3 wristPos = offTransform * Vector3(0.0f, 0.0f, 0.0f);
		const Vector3 back = rackPos - gunForward * 0.12f;
		const float length = 0.80f; // to the end of the two handed foregrip zone: people hold it right up by the muzzle
		const float reach = (std::max)(grab, 0.12f);
		auto toSegment = [&](const Vector3& p)
		{
			const float t = (std::max)(0.0f, (std::min)((p - back).dot(gunForward), length));
			return (p - (back + gunForward * t)).lengthSqr();
		};
		bNearRack = (std::min)(toSegment(offHandPos), toSegment(wristPos)) < reach * reach;
	}
	if (bPump && Game::instance.bUseTwoHandAim && bGripPressed)
	{
		// Holding the shotgun two handed: that hand IS on the front of the gun, wherever exactly it is
		// (the zone test missed grips 12-17 cm off the barrel line)
		bNearRack = true;
	}
	if (bPump && bNearPouch)
	{
		// The pump zone reaches a long way down the barrel, and with the shotgun held low it can sweep over the
		// pouches: a hand at a pouch is always reaching for a shell
		bNearRack = false;
	}

	bOffhandOnPump = bPump && (bNearRack || offhandState == OffhandState::Racking);

	// Generous zone around the gun's parts where a grip is never treated as "swap weapon hand"
	{
		const float noSwap = grab * 2.0f;
		bOffhandNearGunParts = (offHandPos - insertPos).lengthSqr() < noSwap * noSwap
			|| (bHasRack && (offHandPos - rackPos).lengthSqr() < noSwap * noSwap);
	}

	// Position of the off hand along the gun, positive = towards the muzzle
	const float alongGun = offHandPos.dot(gunForward) - gunPos.dot(gunForward);
	const float travel = spec.rackTravel * c_RackTravelScale->Value();

	// Two handed aim re-aims the gun at the off hand, which rotates the frame we measure the rack in.
	// If that toggles mid-rack, start measuring again from here rather than registering a fake pull.
	if (offhandState == OffhandState::Racking && Game::instance.bUseTwoHandAim != bLastTwoHandAim)
	{
		rackStart = alongGun;
		rackMaxPull = 0.0f;
	}
	bLastTwoHandAim = Game::instance.bUseTwoHandAim;

	// ---- Mag release (gun hand) ----
	if (bReloadPressed && bReloadChanged && spec.style != ManualReloadStyle::ShellsAndPump && !IsLookingAtVehicleOrDevice())
	{
		if (state.bMagInserted)
		{
			const uint16_t chamberedRound = (spec.style == ManualReloadStyle::MagAndRack && state.bChambered && weapon.ammo > 0) ? 1 : 0;
			const uint16_t magRounds = weapon.ammo - chamberedRound;

			if (c_KeepPartialMags->Value() && magRounds > 0)
			{
				weapon.reserveAmmo = static_cast<uint16_t>((std::min<int>)(0xffff, weapon.reserveAmmo + magRounds));
			}

			weapon.ammo = chamberedRound;
			state.bMagInserted = false;

			Pulse(true, 0.05f, 120.0f, 0.6f);
			PlaySound(ReloadSound::MagOut, type);
		}
	}

	// ---- Off hand ----
	// Pump play test log: where the off hand was when it squeezed with a shotgun, and whether that took the pump
	if (bPump && bGripChanged && bGripPressed && pumpLogs < 20)
	{
		pumpLogs++;
		const Vector3 fromPump = offHandPos - rackPos;
		const float along = fromPump.dot(gunForward);
		const float across = (fromPump - gunForward * along).length();
		Logger::log << "[ManualReload] Shotgun grip: " << (bNearRack ? "on the pump" : "missed the pump") << " (" << along << " m along the barrel from it, "
			<< across << " m off the barrel line), state " << static_cast<int>(offhandState) << ", two handed aim " << Game::instance.bUseTwoHandAim
			<< ", chambered " << state.bChambered << std::endl;
	}

	// Shotgun pump lock: holding the front of the shotgun is just holding the gun (two handed aim). The pump only moves
	// while that hand's trigger is held too - squeeze the trigger, pump, let go of the trigger to lock it again.
	const bool bPumpLock = bPump && c_PumpTriggerLock->Value();
	if (bPumpLock)
	{
		if (offhandState == OffhandState::Racking && (!bPumpTrigger || !bGripPressed))
		{
			// Locked again: a half done stroke doesn't count, the pump goes back forward
			if (pumpLogs < 40 && rackMaxPull > 0.005f)
			{
				pumpLogs++;
				Logger::log << "[ManualReload] Pump locked again mid-stroke (" << (!bPumpTrigger ? "trigger" : "grip") << " let go, pulled back "
					<< rackMaxPull << " m of " << travel * PumpPullFraction << " m)" << std::endl;
			}
			offhandState = bGripPressed ? OffhandState::RackDone : OffhandState::Empty;
			rackMaxPull = 0.0f;
		}
		else if (bPumpTrigger && bGripPressed && bNearRack
			&& (offhandState == OffhandState::Empty || offhandState == OffhandState::RackDone))
		{
			offhandWeaponType = type;
			offhandState = OffhandState::Racking;
			rackStart = alongGun;
			rackMaxPull = 0.0f;
			Pulse(false, 0.02f, 200.0f, 0.35f); // unlocked
			if (pumpLogs < 40)
			{
				pumpLogs++;
				Logger::log << "[ManualReload] Pump unlocked (trigger held), chambered " << state.bChambered << std::endl;
			}
		}
	}

	// Shotgun: already squeezing when your hand reaches the pump (or the squeeze landed a frame early) still grabs it.
	// (Not with the trigger lock, which unlocks the pump above. This used to be an empty "if (bPumpLock)" at the head
	// of this chain, which skipped everything below it - grabbing shells from the pouch included.)
	if (!bPumpLock && bPump && bGripPressed && !bGripChanged && bNearRack
		&& (offhandState == OffhandState::Empty || offhandState == OffhandState::RackDone)) // (RackDone: just loaded a shell, still squeezing)
	{
		offhandWeaponType = type;
		offhandState = OffhandState::Racking;
		rackStart = alongGun;
		rackMaxPull = 0.0f;
		Pulse(false, 0.03f, 200.0f, 0.4f);
	}
	else if (bGripChanged && bGripPressed && offhandState == OffhandState::Empty)
	{
		offhandWeaponType = type;

		if (bNearRack && bPumpLock)
		{
			// Just holding the shotgun's front end: the pump stays locked until that hand's trigger is held
		}
		else if (bNearRack)
		{
			offhandState = OffhandState::Racking;
			rackStart = alongGun;
			rackMaxPull = 0.0f;
			Pulse(false, 0.03f, 200.0f, 0.4f);
		}
		else if (bNearInsert && state.bMagInserted && spec.pullByHand && spec.pullByHand->Value())
		{
			// Got hold of the seated magazine - it comes out once you've pulled it far enough
			offhandState = OffhandState::PullingMag;
			Matrix4 toGun = gunTransform;
			pullStartLocal = toGun.invertAffine() * offHandPos;
			Pulse(false, 0.03f, 120.0f, 0.4f);
		}
		else if (bNearPouch)
		{
			if (weapon.reserveAmmo > 0)
			{
				offhandState = spec.style == ManualReloadStyle::ShellsAndPump ? OffhandState::HoldingShell : OffhandState::HoldingMag;
				heldMagRounds = -1;
				Pulse(false, 0.06f, 100.0f, 0.5f);
				PlaySound(ReloadSound::MagGrab, type);
			}
			else
			{
				// Pouch is empty - two weak taps
				Pulse(false, 0.02f, 60.0f, 0.2f);
				Pulse(false, 0.02f, 60.0f, 0.2f, 0.08f);
			}
		}
	}
	else if (!bGripPressed)
	{
		// Let go: a fresh mag/shell just goes back in the pouch (it was never taken from reserve).
		// A magazine you pulled out of the gun is pocketed with whatever rounds it had (or dropped, if partial mags aren't kept)
		if (offhandState == OffhandState::HoldingMag && heldMagRounds > 0 && c_KeepPartialMags->Value())
		{
			weapon.reserveAmmo = static_cast<uint16_t>((std::min<int>)(0xffff, weapon.reserveAmmo + heldMagRounds));
		}
		heldMagRounds = -1;
		offhandState = OffhandState::Empty;
		rackMaxPull = 0.0f;
	}

	switch (offhandState)
	{
	case OffhandState::PullingMag:
	{
		Matrix4 toGun = gunTransform;
		const Vector3 handLocal = toGun.invertAffine() * offHandPos;
		const float pullDistance = spec.pullDistance >= 0.0f ? spec.pullDistance : c_PullDistance->Value();

		if (!state.bMagInserted)
		{
			// Dropped with B while gripping it - nothing left to pull
			offhandState = OffhandState::RackDone;
		}
		else if ((handLocal - pullStartLocal).lengthSqr() >= pullDistance * pullDistance)
		{
			// Out it comes, rounds and all
			const uint16_t chamberedRound = (spec.style == ManualReloadStyle::MagAndRack && state.bChambered && weapon.ammo > 0) ? 1 : 0;
			heldMagRounds = weapon.ammo - chamberedRound;
			weapon.ammo = chamberedRound;
			state.bMagInserted = false;
			bHeldMagLeftWell = false;
			offhandState = OffhandState::HoldingMag;

			Pulse(false, 0.05f, 120.0f, 0.6f);
			Pulse(true, 0.03f, 120.0f, 0.3f);
			PlaySound(ReloadSound::MagOut, type);
		}
		break;
	}

	case OffhandState::HoldingMag:
	{
		// A mag you've just pulled out has to leave the magwell before it can go back in, or it'd snap straight back
		if (!bHeldMagLeftWell && (offHandPos - insertPos).lengthSqr() > (grab * 1.5f) * (grab * 1.5f))
		{
			bHeldMagLeftWell = true;
		}

		const bool bHasRounds = heldMagRounds >= 0 ? true : weapon.reserveAmmo > 0;
		const bool bCanInsert = heldMagRounds < 0 || bHeldMagLeftWell;

		if (bNearInsert && !state.bMagInserted && bHasRounds && bCanInsert)
		{
			const uint16_t chamberedRound = (spec.style == ManualReloadStyle::MagAndRack && state.bChambered && weapon.ammo > 0) ? 1 : 0;
			uint16_t magRounds;
			if (heldMagRounds >= 0)
			{
				// Putting the same magazine back in
				magRounds = static_cast<uint16_t>((std::min<int>)(heldMagRounds, capacity));
			}
			else
			{
				magRounds = (std::min<uint16_t>)(capacity, weapon.reserveAmmo);
				weapon.reserveAmmo -= magRounds;
			}
			heldMagRounds = -1;

			weapon.ammo = magRounds + chamberedRound;
			state.bMagInserted = true;

			if (spec.style == ManualReloadStyle::MagOnly)
			{
				state.bChambered = weapon.ammo > 0;
			}

			offhandState = OffhandState::RackDone; // Hand is now empty, wait for grip release
			Pulse(false, 0.08f, 150.0f, 0.9f);
			Pulse(true, 0.08f, 150.0f, 0.9f);
			PlaySound(ReloadSound::MagIn, type);
		}
		break;
	}

	case OffhandState::HoldingShell:
		if (bNearInsert && weapon.ammo < capacity && weapon.reserveAmmo > 0)
		{
			weapon.reserveAmmo -= 1;
			weapon.ammo += 1;

			// Shell goes into the tube, you still need to pump if nothing's chambered.
			// Hand is empty now, grab another from the pouch.
			offhandState = OffhandState::RackDone;
			Pulse(false, 0.04f, 180.0f, 0.7f);
			Pulse(true, 0.03f, 180.0f, 0.5f);
			PlaySound(ReloadSound::ShellIn, type);
		}
		break;

	case OffhandState::Racking:
	{
		// Positive pull = hand moved back towards the stock
		float pull = rackStart - alongGun;
		// The pump is forgiving: about two thirds of its travel back (5 cm), then forward again, is a pump
		const float fullPull = spec.style == ManualReloadStyle::ShellsAndPump ? travel * PumpPullFraction : travel;

		// The pump can't go further forward than its stop: if the hand took hold behind it, or is pushing it home after
		// a pump, the stop follows the hand forward (so a pump is always measured from where the pump really is)
		if (spec.style == ManualReloadStyle::ShellsAndPump && pull < 0.0f && rackMaxPull < fullPull)
		{
			rackStart = alongGun;
			rackMaxPull = 0.0f;
			pull = 0.0f;
		}

		if (pull > rackMaxPull)
		{
			if (rackMaxPull < fullPull && pull >= fullPull)
			{
				// Hit the back of the travel
				Pulse(false, 0.03f, 250.0f, 0.6f);
				Pulse(true, 0.03f, 250.0f, 0.4f);
			}
			rackMaxPull = pull;
		}

		// Slides and charging handles are sprung: a full pull is enough, it slams forward by itself.
		// The shotgun pump has to be pushed back forward by hand.
		const bool bSprung = spec.style == ManualReloadStyle::MagAndRack && c_SpringForward->Value();
		// Pump: back far enough, then forward again by half that (from wherever it got to - you don't have to find the
		// exact spot you started from). Slides and handles: back to within 30% of home.
		const bool bReturned = spec.style == ManualReloadStyle::ShellsAndPump
			? (rackMaxPull - pull) >= PumpReturn
			: pull <= travel * 0.3f;
		if (rackMaxPull >= fullPull && (bSprung || bReturned))
		{
			if (bSprung)
			{
				bSpringing = true;
				springTravel = travel;
				springStart = std::chrono::steady_clock::now();
			}

			// Full rack. Anything already in the chamber goes flying
			if (state.bChambered && weapon.ammo > 0 && c_RackEjectsLiveRound->Value())
			{
				weapon.ammo -= 1;
			}

			state.bChambered = weapon.ammo > 0;

			Pulse(false, 0.06f, 220.0f, 0.9f);
			Pulse(true, 0.06f, 220.0f, 0.9f);
			PlaySound(ReloadSound::Rack, type);
			if (spec.style == ManualReloadStyle::ShellsAndPump && pumpLogs < 40)
			{
				pumpLogs++;
				Logger::log << "[ManualReload] Pumped (pulled back " << rackMaxPull << " m), chambered " << state.bChambered << std::endl;
			}

			if (spec.style == ManualReloadStyle::ShellsAndPump)
			{
				// Keep hold of the pump: fire, pump, fire without re-gripping
				rackStart = alongGun;
				rackMaxPull = 0.0f;
			}
			else
			{
				offhandState = OffhandState::RackDone;
			}
		}
		break;
	}

	default:
		break;
	}

	// ---- Fire gating ----
	const bool bCanFire = (spec.style == ManualReloadStyle::MagOnly) ? weapon.ammo > 0 : (state.bChambered && weapon.ammo > 0);

	const bool bFirePressed = Game::instance.bIsFiring;
	if (!bCanFire && bFirePressed && !bWasFirePressed)
	{
		// Dead trigger click
		Pulse(true, 0.015f, 300.0f, 0.3f);
		PlaySound(ReloadSound::DryFire, type);
		if (spec.style == ManualReloadStyle::ShellsAndPump && weapon.ammo > 0)
		{
			pumpReminderUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500); // "pump it"
		}
	}
	if (spec.style == ManualReloadStyle::ShellsAndPump)
	{
		if (weapon.ammo == 0)
		{
			bPumpAfterEmpty = true; // once a shell goes in, remind to pump
		}
		else if (state.bChambered)
		{
			bPumpAfterEmpty = false;
		}
	}
	bWasFirePressed = bFirePressed;

	SetFireAndReloadControls(!bCanFire, true);

	state.lastSeenAmmo = weapon.ammo;

	// ---- Visual state for the view model ----
	visual.bActive = true;
	visual.style = spec.style;
	visual.bMagInserted = state.bMagInserted;
	visual.bHoldingMag = offhandState == OffhandState::HoldingMag;
	visual.bHoldingShell = offhandState == OffhandState::HoldingShell;
	visual.heldOffset = spec.heldOffset ? spec.heldOffset->Value() : Vector3(0.0f, 0.0f, 0.0f);
	visual.barrelForward = gunForward;
	float springPull = -1.0f;
	if (bSpringing)
	{
		// ~80ms slam home
		const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - springStart).count() / 0.08f;
		if (t >= 1.0f)
		{
			bSpringing = false;
		}
		else
		{
			springPull = springTravel * (1.0f - t);
		}
	}

	if (springPull >= 0.0f)
	{
		visual.rackPull = springPull;
	}
	else if (offhandState == OffhandState::Racking)
	{
		// (The pump model reaches the back of its travel when the pull counts, see the Racking case)
		const float fullPull = spec.style == ManualReloadStyle::ShellsAndPump ? travel * PumpPullFraction : travel;
		visual.rackPull = fullPull > 0.0f ? travel * std::clamp((rackStart - alongGun) / fullPull, 0.0f, 1.0f) : 0.0f;
	}
	else if (type == WeaponType::Pistol && !state.bChambered)
	{
		// Slide stays locked back until it's racked
		visual.rackPull = travel;
	}
	else
	{
		visual.rackPull = 0.0f;
	}

	// Pin the visible hand to the part it's working, and curl its fingers around whatever it's holding
	// (Not the shotgun: you hold its front end wherever you like, often well in front of the pump, and pinning the
	// hand to the pump made it jump back 20 cm when the pump unlocked)
	visual.bSnapHand = c_HandSnap->Value() && offhandState == OffhandState::Racking && bHasRack && spec.style != ManualReloadStyle::ShellsAndPump;
	visual.handTarget = rackPos - gunForward * (std::max)(0.0f, visual.rackPull);
	visual.bCurlFingers = c_FingerCurl->Value() && (offhandState == OffhandState::Racking || offhandState == OffhandState::HoldingMag
		|| offhandState == OffhandState::HoldingShell || offhandState == OffhandState::PullingMag);

	// ---- What you see: pouches, and a light blue highlight on the part of the gun to work next ----
	{
		const bool bHolding = offhandState == OffhandState::HoldingMag || offhandState == OffhandState::HoldingShell;
		const bool bModels = visuals.IsEnabled();


		// Only when they're relevant, so they don't cover the gun all the time
		const bool bModelParts = c_AnimateViewModel->Value() && !Game::instance.bUse3DOFAiming;
		const bool bCanPull = spec.pullByHand && spec.pullByHand->Value() && state.bMagInserted;
		if (spec.style == ManualReloadStyle::ShellsAndPump)
		{
			// The shotgun is left alone unless it needs you: empty -> a small shell outline on the loading port on top;
			// shell in but not pumped since it was empty, or you pulled the trigger with nothing chambered -> the pump
			const bool bEmpty = weapon.ammo == 0;
			const bool bPumpReminder = !bEmpty && !state.bChambered
				&& (bPumpAfterEmpty || std::chrono::steady_clock::now() < pumpReminderUntil);
			if (bEmpty)
			{
				bool bShown = false;
				if (bModels && bModelParts && magBoneIndex >= 0 && viewGunBoneIndex >= 0)
				{
					bShown = visuals.HighlightViewModelPart(magBoneIndex, viewGunBoneIndex); // the shell, where it sits in the port
				}
				if (!bShown && c_DebugDraw->Value())
				{
					DrawMarker(insertPos, headPos, grab * 0.5f, D3DCOLOR_ARGB(80, 255, 0, 0));
				}
			}
			else if (bHasRack && bPumpReminder && offhandState != OffhandState::Racking)
			{
				bool bShown = false;
				if (bModels && bModelParts && rackBoneIndex >= 0)
				{
					bShown = visuals.HighlightViewModelPart(rackBoneIndex, rackBoneIndex);
				}
				if (!bShown && c_DebugDraw->Value())
				{
					DrawMarker(rackPos, headPos, grab, D3DCOLOR_ARGB(80, 255, 0, 255));
				}
			}
		}
		else if (bHolding || !state.bMagInserted || offhandState == OffhandState::PullingMag || (bCanPull && bNearInsert))
		{
			// Seated magazine: highlight it where it is. Magazine out: a ghost of it where it goes in.
			bool bShown = false;
			if (bModels && bModelParts && magBoneIndex >= 0 && spec.style != ManualReloadStyle::ShellsAndPump)
			{
				// (The needler: all of its needles, not one stray one)
				for (const int part : magGroup)
				{
					bShown = visuals.HighlightViewModelPart(part, state.bMagInserted ? part : viewGunBoneIndex) || bShown;
				}
			}
			if (!bShown && c_DebugDraw->Value())
			{
				DrawMarker(insertPos, headPos, grab, state.bMagInserted ? D3DCOLOR_ARGB(80, 80, 80, 255) : D3DCOLOR_ARGB(80, 255, 0, 0));
			}
		}

		if (bHasRack && spec.style != ManualReloadStyle::ShellsAndPump && (!state.bChambered || bNearRack || offhandState == OffhandState::Racking))
		{
			bool bShown = false;
			if (bModels && bModelParts && rackBoneIndex >= 0)
			{
				bShown = visuals.HighlightViewModelPart(rackBoneIndex, rackBoneIndex);
			}
			if (!bShown && c_DebugDraw->Value())
			{
				DrawMarker(rackPos, headPos, grab, state.bChambered ? D3DCOLOR_ARGB(80, 80, 80, 255) : D3DCOLOR_ARGB(80, 255, 0, 255));
			}
		}
	}

	// Stand-in for things we don't have a model for: shotgun shells, or a magazine when the gun has no mag bone
	// (or its mag bone is still in the gun because you haven't dropped the old one yet)
	const bool bModelParts = c_AnimateViewModel->Value() && magBoneIndex != -1 && !Game::instance.bUse3DOFAiming;
	const bool bMagBoneInHand = bModelParts && (spec.style == ManualReloadStyle::ShellsAndPump ? true : !state.bMagInserted);
	if ((offhandState == OffhandState::HoldingShell || offhandState == OffhandState::HoldingMag) && !bMagBoneInHand)
	{
		const float length = offhandState == OffhandState::HoldingMag ? 0.12f : 0.06f;
		const unsigned long colour = offhandState == OffhandState::HoldingShell ? D3DCOLOR_XRGB(200, 30, 30) : D3DCOLOR_XRGB(200, 200, 200);
		const Vector3 itemEnd = offTransform * Vector3(0.0f, 0.0f, -length);
		Game::instance.inGameRenderer.DrawLine3D(ToWorld(offHandPos), ToWorld(itemEnd), colour, false);
	}
}

// ---------------------------------------------------------------------------------------------
// Phase two: use the gun's own first person model parts
// ---------------------------------------------------------------------------------------------

bool ManualReloadHandler::NameMatches(const char* boneName, const std::string& csvNeedles)
{
	std::stringstream ss(csvNeedles);
	std::string needle;
	while (std::getline(ss, needle, ','))
	{
		// Trim spaces so "mag, clip" works too
		needle.erase(0, needle.find_first_not_of(' '));
		needle.erase(needle.find_last_not_of(' ') + 1);
		if (!needle.empty() && strstr(boneName, needle.c_str()))
		{
			return true;
		}
	}
	return false;
}

void ManualReloadHandler::TransformToMatrix(const Transform& in, Matrix4& out)
{
	out = Matrix4();
	for (int x = 0; x < 3; x++)
	{
		for (int y = 0; y < 3; y++)
		{
			const_cast<float*>(out.get())[x + y * 4] = in.rotation[x + y * 3];
		}
	}
	out.setColumn(3, in.translation);
}

void ManualReloadHandler::MatrixToTransform(const Matrix4& in, Transform& out)
{
	for (int x = 0; x < 3; x++)
	{
		for (int y = 0; y < 3; y++)
		{
			out.rotation[x + y * 3] = in.get()[x + y * 4];
		}
	}
	out.translation = in * Vector3(0.0f, 0.0f, 0.0f);
}

void ManualReloadHandler::OnViewModelCached(Bone* bones, int numBones, int gunIndex, int leftWristIndex, int rightWristIndex, int displayIndex)
{
	viewGunBoneIndex = gunIndex;
	magBoneIndex = -1;
	rackBoneIndex = -1;
	bPumpRestValid = false;
	shellPortBoneIndex = -1;
	bModelInsertValid = false;
	bModelRackValid = false;
	// (The palm offset is kept: it's relative to the controller, not the model, and with the gun hand empty there may
	// be nothing to learn it from again for a while)
	palmBoneIndex = -1;

	// Pair up "frame l index low" with "frame r index low" etc. Some models spell it "middlelow", so compare without spaces.
	boneParents.assign(numBones, -1);
	leftToRightFinger.assign(numBones, -1);
	isRightFinger.assign(numBones, 0);
	rightFingerLocal.assign(numBones, Matrix4());
	rightFingerLocalValid.assign(numBones, 0);
	{
		auto fingerKey = [](const char* name, char& side) -> std::string
		{
			// "frame l index low" -> side 'l', key "indexlow"
			if (strncmp(name, "frame ", 6) != 0 || (name[6] != 'l' && name[6] != 'r') || name[7] != ' ')
			{
				return "";
			}
			side = name[6];
			std::string key;
			for (const char* c = name + 8; *c; c++)
			{
				if (*c != ' ') key += *c;
			}
			for (const char* finger : { "index", "middle", "ring", "pinky", "thumb" })
			{
				if (key.rfind(finger, 0) == 0) return key;
			}
			return "";
		};

		std::unordered_map<std::string, int> rightByKey;
		for (int i = 0; i < numBones; i++)
		{
			boneParents[i] = bones[i].Parent;
			char side = 0;
			const std::string key = fingerKey(bones[i].BoneName, side);
			if (!key.empty() && side == 'r')
			{
				rightByKey[key] = i;
				isRightFinger[i] = 1;
			}
		}
		for (int i = 0; i < numBones; i++)
		{
			char side = 0;
			const std::string key = fingerKey(bones[i].BoneName, side);
			if (!key.empty() && side == 'l')
			{
				auto it = rightByKey.find(key);
				if (it != rightByKey.end()) leftToRightFinger[i] = it->second;
			}
		}
	}
	for (int i = 0; i < numBones; i++)
	{
		// Off hand index knuckle ("frame l index low"); with the wrist it gives us the middle of the palm
		if (strstr(bones[i].BoneName, "l index low"))
		{
			palmBoneIndex = i;
			break;
		}
	}

	if (!c_ExtraMagBoneNames || !c_ExtraRackBoneNames)
	{
		return;
	}

	// Each weapon has its own idea of what its magazine is called (shotgun shell, rocket tubes, needler crystals)
	std::string weaponMagNames = "magazine,mag,clip";
	WeaponType heldType = WeaponType::Unknown;
	if (BaseDynamicObject* player = Helpers::GetLocalPlayer())
	{
		if (player->weapon.id != 0xffff)
		{
			if (BaseDynamicObject* weaponObject = Helpers::GetDynamicObject(player->weapon))
			{
				heldType = GetWeaponTypeFromObject(weaponObject);
				const WeaponSpec& heldSpec = GetSpec(heldType);
				if (heldSpec.magBoneNames)
				{
					weaponMagNames = heldSpec.magBoneNames->Value();
				}
			}
		}
	}

	// "ophandle" = the assault rifle's operating (charging) handle
	const std::string magNames = weaponMagNames + "," + c_ExtraMagBoneNames->Value();
	std::string weaponRackNames = "";
	{
		const WeaponSpec& heldSpec = GetSpec(heldType);
		if (heldSpec.rackBoneNames)
		{
			weaponRackNames = heldSpec.rackBoneNames->Value();
		}
	}
	const std::string rackNames = weaponRackNames + "," + c_ExtraRackBoneNames->Value();

	Logger::log << "[ManualReload] View model bones:";
	for (int i = 0; i < numBones; i++)
	{
		Logger::log << " [" << i << "] '" << bones[i].BoneName << "'";

		if (i == gunIndex || i == leftWristIndex || i == rightWristIndex || i == displayIndex)
		{
			continue;
		}

		if (heldType == WeaponType::Shotgun && shellPortBoneIndex == -1 && NameMatches(bones[i].BoneName, "bullet"))
		{
			shellPortBoneIndex = i;
		}
		if (magBoneIndex == -1 && NameMatches(bones[i].BoneName, magNames))
		{
			magBoneIndex = i;
		}
		else if (rackBoneIndex == -1 && NameMatches(bones[i].BoneName, rackNames))
		{
			rackBoneIndex = i;
		}
	}
	Logger::log << std::endl;
	// The shotgun has no "magazine": its shell part (the same one Chief loads in Halo's reload animation) is what you
	// hold. It rides in your off hand while you hold a shell, instead of the plain stand-in.
	if (heldType == WeaponType::Shotgun && magBoneIndex == -1 && shellPortBoneIndex >= 0)
	{
		magBoneIndex = shellPortBoneIndex;
	}

	// The needler's crystals are all of its needle bones, not just the first one found
	magGroup.clear();
	magGroupFull.clear();
	bMagGroupFullValid = false;
	bMagGroupHeldValid = false;
	if (magBoneIndex >= 0)
	{
		magGroup.push_back(magBoneIndex);
		if (heldType == WeaponType::Needler)
		{
			for (int i = magBoneIndex + 1; i < numBones; i++)
			{
				if (i == gunIndex || i == leftWristIndex || i == rightWristIndex || i == displayIndex || !NameMatches(bones[i].BoneName, magNames))
				{
					continue;
				}
				// (A bone hanging off one already in the group comes along with it)
				const int parent = bones[i].Parent;
				if (std::find(magGroup.begin(), magGroup.end(), parent) != magGroup.end())
				{
					continue;
				}
				magGroup.push_back(i);
			}
			Logger::log << "[ManualReload] Needler crystals: " << magGroup.size() << " needle bones" << std::endl;
		}
		magGroupFull.resize(magGroup.size());
	}

	Logger::log << "[ManualReload] Weapon type " << static_cast<int>(heldType)
		<< ": magazine bone = " << magBoneIndex << " '" << (magBoneIndex >= 0 ? bones[magBoneIndex].BoneName : "") << "'"
		<< ", rack bone = " << rackBoneIndex << " '" << (rackBoneIndex >= 0 ? bones[rackBoneIndex].BoneName : "") << "'";
	if (shellPortBoneIndex >= 0)
	{
		Logger::log << ", shell port bone = " << shellPortBoneIndex << " '" << bones[shellPortBoneIndex].BoneName << "'";
	}
	Logger::log << std::endl;
}

int ManualReloadHandler::MagGroupSlot(int boneIndex) const
{
	for (size_t i = 0; i < magGroup.size(); i++)
	{
		if (magGroup[i] == boneIndex)
		{
			return static_cast<int>(i);
		}
	}
	return -1;
}

static bool HasRotation(const Transform& t)
{
	// A bone that hasn't been processed yet this frame is all zeros
	return t.rotation[0] * t.rotation[0] + t.rotation[1] * t.rotation[1] + t.rotation[2] * t.rotation[2] > 1e-6f;
}

void ManualReloadHandler::AdjustOffhandTransform(Matrix4& controllerTransform) const
{
	if (!IsEnabled() || !visual.bActive || !visual.bSnapHand || !bPalmValid)
	{
		return;
	}

	// Move the hand so its palm sits exactly on the slide/handle you're pulling
	const Vector3 palmNow = controllerTransform * palmLocal;
	controllerTransform.translate(visual.handTarget - palmNow);
}

void ManualReloadHandler::ApplyViewModelBone(int boneIndex, Transform* realTransforms, Transform* outBoneTransforms, int gunIndex, int leftWristIndex, int rightWristIndex)
{
	// ---- Finger curl: off hand copies the gun hand's grip while it's holding something ----
	if (IsEnabled() && boneIndex >= 0 && boneIndex < static_cast<int>(boneParents.size()) && c_FingerCurl->Value() && !Game::instance.bUse3DOFAiming)
	{
		const int parent = boneParents[boneIndex];
		if (parent >= 0 && parent < static_cast<int>(boneParents.size()) && HasRotation(realTransforms[parent]))
		{
			if (isRightFinger[boneIndex])
			{
				// Remember this finger joint's rotation relative to its parent
				Matrix4 parentWorld, world;
				TransformToMatrix(realTransforms[parent], parentWorld);
				TransformToMatrix(realTransforms[boneIndex], world);
				parentWorld.setColumn(3, Vector3(0.0f, 0.0f, 0.0f));
				world.setColumn(3, Vector3(0.0f, 0.0f, 0.0f));
				rightFingerLocal[boneIndex] = parentWorld.invertAffine() * world;
				rightFingerLocalValid[boneIndex] = 1;
			}
			else if (leftToRightFinger[boneIndex] >= 0 && rightFingerLocalValid[leftToRightFinger[boneIndex]]
				&& (visual.bCurlFingers || Game::instance.grenades.IsHolding()) && !Game::instance.bUseTwoHandAim)
			{
				Matrix4 local = rightFingerLocal[leftToRightFinger[boneIndex]];

				// Optional mirror, in case the left hand's bones are set up as a reflection of the right's
				const int axis = c_FingerMirrorAxis->Value();
				if (axis >= 1 && axis <= 3)
				{
					Matrix4 mirror;
					Vector3 scale(1.0f, 1.0f, 1.0f);
					if (axis == 1) scale.x = -1.0f;
					if (axis == 2) scale.y = -1.0f;
					if (axis == 3) scale.z = -1.0f;
					mirror.scale(scale.x, scale.y, scale.z);
					local = mirror * local * mirror;
				}

				Matrix4 parentWorld;
				TransformToMatrix(realTransforms[parent], parentWorld);
				parentWorld.setColumn(3, Vector3(0.0f, 0.0f, 0.0f));
				const Matrix4 curled = parentWorld * local;

				for (int x = 0; x < 3; x++)
				{
					for (int y = 0; y < 3; y++)
					{
						const float v = curled.get()[x + y * 4];
						outBoneTransforms[boneIndex].rotation[x + y * 3] = v;
						realTransforms[boneIndex].rotation[x + y * 3] = v;
					}
				}
			}
		}
	}

	// Where's the palm of the off hand you can see? Stored relative to the off hand controller. Learned whatever the
	// gun hand holds (Chief's off hand follows its controller even with the gun hand empty or while dual wielding), so
	// an empty hand reaching for a pouch, a grenade or the off-hand gun's parts reaches with the palm too.
	if (IsEnabled() && c_AnimateViewModel->Value() && boneIndex == palmBoneIndex && leftWristIndex >= 0
		&& HasRotation(realTransforms[leftWristIndex]) && !Game::instance.bUseTwoHandAim && !visual.bSnapHand)
	{
		const Vector3 palmWorld = (realTransforms[boneIndex].translation + realTransforms[leftWristIndex].translation) * 0.5f;
		const Vector3 palmVR = (palmWorld - Helpers::GetCamera().position) * Game::instance.WorldToMetres(1.0f);
		const ControllerRole offRole = HandInputs::FreeHand();
		Matrix4 toController = Game::instance.GetVR()->GetControllerTransform(offRole, true);
		const Vector3 local = toController.invertAffine() * palmVR;
		if (local.lengthSqr() < 0.04f) // within 20cm of the controller, or something's off
		{
			palmLocal = local;
			palmRole = static_cast<int>(offRole);
			bPalmValid = true;
		}
	}

	if (!IsEnabled() || !visual.bActive || !c_AnimateViewModel->Value() || gunIndex < 0 || !HasRotation(realTransforms[gunIndex]))
	{
		return;
	}

	if (boneIndex == rackBoneIndex && visual.style == ManualReloadStyle::ShellsAndPump && viewGunBoneIndex >= 0 && viewGunBoneIndex < boneIndex)
	{
		// Undo Halo's own pump animation (its fire animation pumps by itself): pin the pump at its forward stop
		const Vector3 relative = realTransforms[boneIndex].translation - realTransforms[viewGunBoneIndex].translation;
		const float along = relative.dot(visual.barrelForward);
		if (!bPumpRestValid || along > pumpRestAlong)
		{
			pumpRestAlong = along;
			bPumpRestValid = true;
		}
		const Vector3 toRest = visual.barrelForward * (pumpRestAlong - along);
		outBoneTransforms[boneIndex].translation += toRest;
		realTransforms[boneIndex].translation += toRest;
	}

	// Remember where the magazine and slide/handle sit on the model (before we move anything) in gun space,
	// using the same frame Update() measures in, so the grab points stay glued to the parts you can see
	const bool bShellPort = boneIndex == shellPortBoneIndex && visual.style == ManualReloadStyle::ShellsAndPump;
	const int groupSlot = visual.style != ManualReloadStyle::ShellsAndPump ? MagGroupSlot(boneIndex) : -1;
	const bool bCrystals = groupSlot >= 0 && magGroup.size() > 1; // one of the needler's needles

	// The needler, while it's full: remember how each needle sits (to hold a full set of crystals in your hand) and
	// where the middle of them is (where the crystals go back in)
	if (bCrystals && bCaptureInsertPoint && groupSlot < static_cast<int>(magGroupFull.size()))
	{
		auto toWorldMatrix = [this](Matrix4 m)
		{
			const Vector3 t = m * Vector3(0.0f, 0.0f, 0.0f);
			m.translate(-t);
			m.translate(ToWorld(t));
			return m;
		};
		Matrix4 gunController = toWorldMatrix(Game::instance.GetVR()->GetControllerTransform(HandInputs::GunHand(), true));
		Matrix4 needle;
		TransformToMatrix(realTransforms[boneIndex], needle);
		magGroupFull[groupSlot] = gunController.invertAffine() * needle;
		if (groupSlot == static_cast<int>(magGroup.size()) - 1)
		{
			bMagGroupFullValid = true;
		}
	}

	if (((boneIndex == magBoneIndex && visual.style != ManualReloadStyle::ShellsAndPump) || bCrystals || bShellPort || boneIndex == rackBoneIndex) && c_UseModelPoints->Value())
	{
		const Vector3 boneVR = (realTransforms[boneIndex].translation - Helpers::GetCamera().position) * Game::instance.WorldToMetres(1.0f);
		Matrix4 toGun = Game::instance.GetGunHandTransform();
		const Vector3 local = toGun.invertAffine() * boneVR;

		if (bCrystals)
		{
			// The middle of all the needles (they're processed in bone order, the first one first)
			if (groupSlot == 0)
			{
				magGroupSum = Vector3(0.0f, 0.0f, 0.0f);
				magGroupCount = 0;
			}
			if (local.lengthSqr() < 0.25f)
			{
				magGroupSum += local;
				magGroupCount++;
			}
			if (groupSlot == static_cast<int>(magGroup.size()) - 1 && magGroupCount > 0 && bCaptureInsertPoint)
			{
				modelInsertLocal = magGroupSum * (1.0f / magGroupCount);
				bModelInsertValid = true;
				needlerInsertLocal = modelInsertLocal;
				bNeedlerInsertValid = true;
				bNeedlerInsertLeftHanded = Game::instance.bLeftHanded;
			}
		}
		// Sanity check: a part more than half a metre from your hand isn't the one we want
		else if (local.lengthSqr() < 0.25f)
		{
			if (bShellPort || (boneIndex == magBoneIndex && visual.style != ManualReloadStyle::ShellsAndPump))
			{
				// (Not the needler's needle while it's part-empty or the crystals are out: see Update)
				if (bShellPort || bCaptureInsertPoint)
				{
					modelInsertLocal = local;
					bModelInsertValid = true;
					if (bNeedlerHeld && !bShellPort)
					{
						needlerInsertLocal = local;
						bNeedlerInsertValid = true;
						bNeedlerInsertLeftHanded = Game::instance.bLeftHanded;
					}
				}
			}
			else
			{
				modelRackLocal = local;
				bModelRackValid = true;
			}
		}
	}

	if (boneIndex == rackBoneIndex && visual.rackPull > 0.0f
		&& (visual.style == ManualReloadStyle::MagAndRack || visual.style == ManualReloadStyle::ShellsAndPump))
	{
		// Slide back down the barrel. The gun bone's own axes are offset from the barrel
		// (the mod counter-rotates it so the model lines up with your hand), so use the real barrel direction.
		const Vector3 offset = visual.barrelForward * -Game::instance.MetresToWorld(visual.rackPull);
		outBoneTransforms[boneIndex].translation += offset;
		realTransforms[boneIndex].translation += offset; // children (e.g. rear sights) come along
		return;
	}

	const bool bShellInHand = visual.style == ManualReloadStyle::ShellsAndPump && visual.bHoldingShell;
	if ((boneIndex == magBoneIndex || bCrystals) && ((visual.style != ManualReloadStyle::ShellsAndPump && !visual.bMagInserted) || bShellInHand))
	{
		if (visual.bHoldingMag || bShellInHand)
		{
			// Hold the mag in the off hand the same way it sits relative to the gun hand controller,
			// with the top of the mag (the bone's origin) in your palm:
			//   held = offController * T(nudge) * rotationOnly(inverse(gunController) * mag)
			IVR* vr = Game::instance.GetVR();
			const ControllerRole domRole = HandInputs::GunHand();
			const ControllerRole offRole = HandInputs::FreeHand();

			auto toWorldMatrix = [this](Matrix4 m)
			{
				const Vector3 t = m * Vector3(0.0f, 0.0f, 0.0f);
				m.translate(-t);
				m.translate(ToWorld(t));
				return m;
			};

			Matrix4 gunController = toWorldMatrix(vr->GetControllerTransform(domRole, true));
			const Matrix4 offController = toWorldMatrix(vr->GetControllerTransform(offRole, true));

			Matrix4 mag;
			TransformToMatrix(realTransforms[boneIndex], mag);

			Matrix4 relative = gunController.invertAffine() * mag;

			Matrix4 nudge;
			nudge.translate(visual.heldOffset * Game::instance.MetresToWorld(1.0f));

			// Put the top of the mag in the palm you can see, not at the controller's wrist origin
			Matrix4 toPalm;
			if (bPalmValid)
			{
				toPalm.translate(palmLocal * Game::instance.MetresToWorld(1.0f));
			}

			Matrix4 held;
			float scale = outBoneTransforms[boneIndex].scale;
			if (bCrystals)
			{
				// The needler's crystals: every needle, laid out as they stand in a full needler (seen while it was
				// full; otherwise as they are now), moved together with the first needle's base in your palm. At full
				// size: the gun's own needles are sunk/hidden while it's empty, but what you're holding is a full set.
				const bool bFull = bMagGroupFullValid && groupSlot < static_cast<int>(magGroupFull.size());
				if (groupSlot == 0)
				{
					const Matrix4 first = bFull ? magGroupFull[0] : relative;
					Matrix4 shift;
					shift.translate(-(first * Vector3(0.0f, 0.0f, 0.0f)));
					magGroupHeld = offController * toPalm * nudge * shift;
					bMagGroupHeldValid = true;
				}
				if (!bMagGroupHeldValid)
				{
					outBoneTransforms[boneIndex].scale = 0.0f;
					realTransforms[boneIndex].scale = 0.0f;
					return;
				}
				held = magGroupHeld * (bFull ? magGroupFull[groupSlot] : relative);
				scale = 1.0f;
			}
			else
			{
				relative.setColumn(3, Vector3(0.0f, 0.0f, 0.0f));
				held = offController * toPalm * nudge * relative;
			}

			MatrixToTransform(held, outBoneTransforms[boneIndex]);
			outBoneTransforms[boneIndex].scale = scale;
			realTransforms[boneIndex] = outBoneTransforms[boneIndex];
		}
		else
		{
			// Dropped - hide it (and anything parented to it, like visible rounds)
			outBoneTransforms[boneIndex].scale = 0.0f;
			realTransforms[boneIndex].scale = 0.0f;
		}
	}
}

// ---------------------------------------------------------------------------------------------
// The same rules for a gun that isn't Halo's current weapon (the off-hand gun while dual wielding).
// They share the per-gun state, so a gun keeps its mag-out / not-racked state when it moves between hands.
// ---------------------------------------------------------------------------------------------

bool ManualReloadHandler::GetWeaponAndState(const HaloID& weaponID, WeaponDynamicObject*& outObject, Weapon*& outWeapon, ManualWeaponState*& outState, WeaponType& outType)
{
	HaloID id = weaponID;
	WeaponDynamicObject* object = static_cast<WeaponDynamicObject*>(Helpers::GetDynamicObject(id));
	if (!object || object->N0000027E != ObjectType::WEAPON)
	{
		return false;
	}
	outObject = object;
	outType = GetWeaponTypeFromObject(object);
	outWeapon = &object->weaponData[0];
	outState = &GetState(id, *outWeapon, MakeKey(object->tagID));
	return true;
}

bool ManualReloadHandler::CanWeaponFire(const HaloID& weaponID)
{
	WeaponDynamicObject* object;
	Weapon* weapon;
	ManualWeaponState* state;
	WeaponType type;
	if (!GetWeaponAndState(weaponID, object, weapon, state, type))
	{
		return false;
	}
	const WeaponSpec& spec = GetSpec(type);
	if (!IsEnabled() || spec.style == ManualReloadStyle::None)
	{
		return true; // Halo's own rules (ammo, battery) apply inside FireWeapon
	}
	return spec.style == ManualReloadStyle::MagOnly ? weapon->ammo > 0 : (state->bChambered && weapon->ammo > 0);
}

void ManualReloadHandler::NoteWeaponFired(const HaloID& weaponID)
{
	WeaponDynamicObject* object;
	Weapon* weapon;
	ManualWeaponState* state;
	WeaponType type;
	if (!GetWeaponAndState(weaponID, object, weapon, state, type))
	{
		return;
	}
	const WeaponSpec& spec = GetSpec(type);
	if (spec.style == ManualReloadStyle::ShellsAndPump || (spec.style == ManualReloadStyle::MagAndRack && weapon->ammo == 0))
	{
		state->bChambered = false; // last round fired: slide locks back
	}
	state->lastSeenAmmo = weapon->ammo;
}

bool ManualReloadHandler::EjectMagazine(const HaloID& weaponID, bool bOffHand)
{
	WeaponDynamicObject* object;
	Weapon* weapon;
	ManualWeaponState* state;
	WeaponType type;
	if (!IsEnabled() || !GetWeaponAndState(weaponID, object, weapon, state, type))
	{
		return false;
	}
	const WeaponSpec& spec = GetSpec(type);
	if (spec.style == ManualReloadStyle::None || spec.style == ManualReloadStyle::ShellsAndPump || !state->bMagInserted)
	{
		return false; // nothing to eject (energy weapon, shotgun, or the mag's already out)
	}

	// Same as B on the gun hand: the mag drops out, a chambered round stays in
	const uint16_t chamberedRound = (spec.style == ManualReloadStyle::MagAndRack && state->bChambered && weapon->ammo > 0) ? 1 : 0;
	const uint16_t magRounds = weapon->ammo - chamberedRound;
	if (c_KeepPartialMags->Value() && magRounds > 0)
	{
		weapon->reserveAmmo = static_cast<uint16_t>((std::min<int>)(0xffff, weapon->reserveAmmo + magRounds));
	}
	weapon->ammo = chamberedRound;
	state->bMagInserted = false;
	state->lastSeenAmmo = weapon->ammo;

	Pulse(!bOffHand, 0.05f, 120.0f, 0.6f);
	PlaySound(ReloadSound::MagOut, type);
	return true;
}

// ---- Dual wielding: reloading the off-hand gun (same rules as Update() uses for the gun in Halo's hand) ----

bool ManualReloadHandler::GetOffGunReload(const HaloID& weaponID, OffGunReload& out)
{
	WeaponDynamicObject* object;
	Weapon* weapon;
	ManualWeaponState* state;
	WeaponType type;
	if (!IsEnabled() || !GetWeaponAndState(weaponID, object, weapon, state, type))
	{
		return false;
	}
	const WeaponSpec& spec = GetSpec(type);
	if (spec.style == ManualReloadStyle::None || spec.style == ManualReloadStyle::ShellsAndPump)
	{
		return false; // nothing to reload by hand (energy weapons), or the shotgun (two handed anyway)
	}
	out.style = spec.style;
	out.bMagInserted = state->bMagInserted;
	out.bChambered = state->bChambered;
	out.bHasRack = spec.rackPoint != nullptr && spec.style == ManualReloadStyle::MagAndRack;
	out.bPullByHand = spec.pullByHand && spec.pullByHand->Value();
	out.bSpringForward = c_SpringForward->Value();
	out.ammo = weapon->ammo;
	out.reserve = weapon->reserveAmmo;
	out.rackTravel = spec.rackTravel * c_RackTravelScale->Value();
	out.grabDistance = c_GrabDistance->Value();
	out.pullDistance = spec.pullDistance >= 0.0f ? spec.pullDistance : c_PullDistance->Value();
	out.insertLocal = spec.insertPoint->Value() + spec.insertNudge->Value();
	out.rackLocal = spec.rackPoint ? spec.rackPoint->Value() + (spec.rackNudge ? spec.rackNudge->Value() : Vector3(0.0f, 0.0f, 0.0f)) : Vector3(0.0f, 0.0f, 0.0f);
	out.magBones = spec.magBoneNames ? spec.magBoneNames->Value() : std::string();
	if (!c_ExtraMagBoneNames->Value().empty())
	{
		out.magBones += "," + c_ExtraMagBoneNames->Value();
	}
	out.rackBones = spec.rackBoneNames ? spec.rackBoneNames->Value() : std::string();
	if (!c_ExtraRackBoneNames->Value().empty())
	{
		out.rackBones += "," + c_ExtraRackBoneNames->Value();
	}
	return true;
}

bool ManualReloadHandler::IsNearPouch(const Vector3& handPosVR, float radiusScale) const
{
	for (int p = 0; p < 2; p++)
	{
		if (pouchRadii[p] > 0.0f && (handPosVR - pouchPositions[p]).length() < pouchRadii[p] * radiusScale)
		{
			return true;
		}
	}
	return false;
}

bool ManualReloadHandler::TakeMagFromPouch(const HaloID& weaponID)
{
	WeaponDynamicObject* object;
	Weapon* weapon;
	ManualWeaponState* state;
	WeaponType type;
	if (!IsEnabled() || !GetWeaponAndState(weaponID, object, weapon, state, type) || weapon->reserveAmmo == 0)
	{
		return false;
	}
	if (c_Sounds->Value())
	{
		sounds.Preload();
	}
	PlaySound(ReloadSound::MagGrab, type);
	return true;
}

int ManualReloadHandler::PullMagazine(const HaloID& weaponID)
{
	WeaponDynamicObject* object;
	Weapon* weapon;
	ManualWeaponState* state;
	WeaponType type;
	if (!IsEnabled() || !GetWeaponAndState(weaponID, object, weapon, state, type) || !state->bMagInserted)
	{
		return -1;
	}
	const WeaponSpec& spec = GetSpec(type);
	const uint16_t chamberedRound = (spec.style == ManualReloadStyle::MagAndRack && state->bChambered && weapon->ammo > 0) ? 1 : 0;
	const int rounds = weapon->ammo - chamberedRound;
	weapon->ammo = chamberedRound;
	state->bMagInserted = false;
	state->lastSeenAmmo = weapon->ammo;
	PlaySound(ReloadSound::MagOut, type);
	return rounds;
}

void ManualReloadHandler::ReturnHeldMagazine(const HaloID& weaponID, int rounds)
{
	WeaponDynamicObject* object;
	Weapon* weapon;
	ManualWeaponState* state;
	WeaponType type;
	if (rounds > 0 && c_KeepPartialMags->Value() && GetWeaponAndState(weaponID, object, weapon, state, type))
	{
		weapon->reserveAmmo = static_cast<uint16_t>((std::min<int>)(0xffff, weapon->reserveAmmo + rounds));
	}
}

bool ManualReloadHandler::InsertMagazine(const HaloID& weaponID, int heldRounds)
{
	WeaponDynamicObject* object;
	Weapon* weapon;
	ManualWeaponState* state;
	WeaponType type;
	if (!IsEnabled() || !GetWeaponAndState(weaponID, object, weapon, state, type) || state->bMagInserted)
	{
		return false;
	}
	const WeaponSpec& spec = GetSpec(type);
	const uint16_t capacity = GetCapacity(spec);
	if (heldRounds < 0 && weapon->reserveAmmo == 0)
	{
		return false;
	}
	const uint16_t chamberedRound = (spec.style == ManualReloadStyle::MagAndRack && state->bChambered && weapon->ammo > 0) ? 1 : 0;
	uint16_t magRounds;
	if (heldRounds >= 0)
	{
		magRounds = static_cast<uint16_t>((std::min<int>)(heldRounds, capacity)); // the same magazine back in
	}
	else
	{
		magRounds = (std::min<uint16_t>)(capacity, weapon->reserveAmmo);
		weapon->reserveAmmo -= magRounds;
	}
	weapon->ammo = magRounds + chamberedRound;
	state->bMagInserted = true;
	if (spec.style == ManualReloadStyle::MagOnly)
	{
		state->bChambered = weapon->ammo > 0;
	}
	state->lastSeenAmmo = weapon->ammo;
	PlaySound(ReloadSound::MagIn, type);
	return true;
}

bool ManualReloadHandler::RackWeapon(const HaloID& weaponID)
{
	WeaponDynamicObject* object;
	Weapon* weapon;
	ManualWeaponState* state;
	WeaponType type;
	if (!IsEnabled() || !GetWeaponAndState(weaponID, object, weapon, state, type))
	{
		return false;
	}
	// Anything already in the chamber goes flying
	if (state->bChambered && weapon->ammo > 0 && c_RackEjectsLiveRound->Value())
	{
		weapon->ammo -= 1;
	}
	state->bChambered = weapon->ammo > 0;
	state->lastSeenAmmo = weapon->ammo;
	PlaySound(ReloadSound::Rack, type);
	return true;
}
