#include "GrenadeHandler.h"
#include "Game.h"
#include "Logger.h"
#include "Config/Config.h"
#include "Helpers/Controls.h"
#include "Helpers/Camera.h"
#include "Helpers/Menus.h"
#include "Helpers/Cutscene.h"
#include "Hooking/Hooks.h"
#include <algorithm>

// ---------------------------------------------------------------------------------------------
// Physical grenades (Pavlov style)
//
//   Off hand over the frag slot (left chest) or plasma slot (right chest) -> game switches to that grenade type
//   Grip                      -> pull the grenade off your chest
//   Off hand trigger          -> arm it (that trigger is Zoom otherwise; zoom is ignored while holding a grenade)
//   Let go of the grip        -> armed: it leaves your palm with your hand's velocity. Not armed: it goes back on your chest.
//
// Arming presses Halo's grenade button, so Halo plays its throw and creates the real grenade in the character's hand.
// Halo's own release (at its throw animation's key frame, along the crosshair) is held back in the ThrowGrenade hook
// for as long as you keep hold of it. When you let go, the mod releases it there and then and moves it to your palm
// with your hand's velocity, so the throw is entirely your arm: no crosshair, no waiting for the animation.
// Fuse, bounce and sticking are all stock (a frag's fuse starts on its first bounce, a plasma's when it sticks).
// ---------------------------------------------------------------------------------------------

static const float TicksPerSecond = 30.0f;
// Halo's grenade throw state in the unit: 0 = none, 1 = throw animation started, 2 = grenade created in the
// character's hand, 3 = released (back to 0 once the animation is over and the grenade button is up)
static const int HaloThrowStateOffset = 0x28D;
// If Halo only creates the grenade a moment after you let go, it's moved along the path it would have taken by then,
// up to this long (Halo's own wall check still keeps it on your side of walls)
static const float MaxCatchUp = 0.15f;
static const float GravityMetres = 9.78f; // Halo's gravity, for that catch-up

static uint32_t GrenadeKey(const HaloID& id)
{
	return (static_cast<uint32_t>(id.index) << 16) | id.id;
}

static bool IsValidID(const HaloID& id)
{
	return id.id != 0xffff;
}

static const HaloID NoGrenade = { 0xffff, 0xffff };

void GrenadeHandler::RegisterConfig(Config& config)
{
	c_Enabled = config.RegisterBool("PhysicalGrenades", "Grab grenades off your chest with your off hand, arm them with the off hand trigger and throw them", true);
	c_PhysicalOnly = config.RegisterBool("PhysicalGrenadesOnly", "Disable the normal grenade throw button so grenades can only be thrown by hand", true);
	c_DebugDraw = config.RegisterBool("PhysicalGrenadesDebugDraw", "Draw the chest grenade slots to help tune their positions", true);
	c_FragSlot = config.RegisterVector3("PhysicalGrenadesFragSlot", "The (forward, left, up) offset of the frag grenade slot from the headset (yaw only)", Vector3(0.1f, 0.12f, -0.38f));
	c_PlasmaSlot = config.RegisterVector3("PhysicalGrenadesPlasmaSlot", "The (forward, left, up) offset of the plasma grenade slot from the headset (yaw only)", Vector3(0.1f, -0.12f, -0.38f));
	c_ModelScale = config.RegisterFloat("PhysicalGrenadesModelScale", "Size of the grenade models marking the chest slots and in your hand (1 = Halo's own size, which is chunky)", 0.6f);
	c_SlotRadius = config.RegisterFloat("PhysicalGrenadesSlotRadius", "How close in metres your off hand must be to a grenade slot to switch to / grab that grenade", 0.11f);
	c_ThrowStrength = config.RegisterFloat("PhysicalGrenadesThrowMultiplier", "Multiplier on your hand's speed when throwing (Spartans throw harder than you do; 1 = your real arm)", 2.0f);
	c_MinThrowSpeed = config.RegisterFloat("PhysicalGrenadesMinThrowSpeed", "Throws slower than this (metres per second) are treated as a gentle drop at this speed", 0.5f);
	c_MaxThrowSpeed = config.RegisterFloat("PhysicalGrenadesMaxThrowSpeed", "Fastest a grenade can leave your hand, in metres per second after the multiplier (Halo's own throw is about 30; stops tracking glitches launching it across the map)", 30.0f);
	// Where the selected grenade type and grenade counts live in the player's unit. If switching picks the wrong
	// type, check VR/inject.log ("[Grenades] index=...") while pressing the flatscreen switch grenade button.
	c_IndexOffset = config.RegisterInt("PhysicalGrenadesIndexOffset", "Advanced: byte offset of the current grenade type in the player unit (default 796 = 0x31C)", 0x31C);
	c_CountOffset = config.RegisterInt("PhysicalGrenadesCountOffset", "Advanced: byte offset of the frag/plasma grenade counts in the player unit (default 798 = 0x31E)", 0x31E);
}

bool GrenadeHandler::IsEnabled() const
{
	return c_Enabled && c_Enabled->Value();
}

void GrenadeHandler::Reset()
{
	// Empties your hand. Halo's side of a throw that's under way is left alone (see ResetAll)
	heldType = -1;
	bArmed = false;
}

void GrenadeHandler::ResetAll()
{
	// Forget everything, including Halo's side: if Halo still has the grenade in the character's hand it's no longer
	// held back, so Halo finishes its own throw
	Reset();
	bThrowPending = false;
	pendingType = -1;
	bRequested = false;
	bHaveHaloGrenade = false;
	haloGrenade = NoGrenade;
	bLetHaloRelease = false;
}

bool GrenadeHandler::ReadGrenadeState(BaseDynamicObject* player, int& outIndex, int& outFrag, int& outPlasma) const
{
	const int indexOffset = c_IndexOffset->Value();
	const int countOffset = c_CountOffset->Value();
	// Keep reads inside the unit struct
	if (indexOffset < 0x200 || indexOffset > 0x400 || countOffset < 0x200 || countOffset > 0x400)
	{
		return false;
	}

	const uint8_t* base = reinterpret_cast<const uint8_t*>(player);
	outIndex = static_cast<int8_t>(base[indexOffset]);
	outFrag = base[countOffset];
	outPlasma = base[countOffset + 1];
	return true;
}

int GrenadeHandler::ReadHaloThrowState(BaseDynamicObject* player) const
{
	return static_cast<int8_t>(reinterpret_cast<const uint8_t*>(player)[HaloThrowStateOffset]);
}

void GrenadeHandler::SetGrenadeControls(int switchGrenades, int throwGrenade, int zoom) const
{
	// -1 = leave alone
	auto apply = [&](auto& controls)
	{
		if (switchGrenades >= 0) controls.SwitchGrenades = static_cast<unsigned char>(switchGrenades);
		if (throwGrenade >= 0) controls.Grenade = static_cast<unsigned char>(throwGrenade);
		if (zoom >= 0) controls.Zoom = static_cast<unsigned char>(zoom);
	};

	if (Game::instance.bIsCustom)
	{
		apply(Helpers::GetControlsCustom());
	}
	else
	{
		apply(Helpers::GetControls());
	}
}

void GrenadeHandler::Pulse(float duration, float frequency, float amplitude, float delay) const
{
	const ControllerRole offRole = HandInputs::FreeHand();
	Game::instance.GetVR()->TriggerHapticVibration(offRole, delay, duration, frequency, amplitude);
}

bool GrenadeHandler::Update(bool bInVehicle, bool bGripPressed, bool bGripChanged, bool bArmPressed, bool bArmChanged)
{
	const auto now = std::chrono::steady_clock::now();
	lastUpdateTime = now;

	if (!IsEnabled())
	{
		ResetAll();
		return false;
	}

	// Pause menu: Halo isn't running, so leave whatever's in your hand as it is
	if (Helpers::IsMouseVisible())
	{
		return heldType >= 0;
	}

	if (bInVehicle || Helpers::GetCutsceneData()->bInCutscene)
	{
		ResetAll();
		return false;
	}

	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	HaloID playerID;
	int index = 0, frags = 0, plasmas = 0;
	if (!player || !Helpers::GetLocalPlayerID(playerID) || !ReadGrenadeState(player, index, frags, plasmas))
	{
		ResetAll();
		return false;
	}
	UnitDynamicObject* unit = static_cast<UnitDynamicObject*>(player);
	const int haloState = ReadHaloThrowState(player);

	if (index != lastLoggedIndex)
	{
		Logger::log << "[Grenades] index=" << index << " frags=" << frags << " plasmas=" << plasmas << std::endl;
		lastLoggedIndex = index;
	}

	// ---- Halo's side of the throw ----
	if (bHaveHaloGrenade && GrenadeKey(unit->thrownGrenade) != GrenadeKey(haloGrenade))
	{
		// It left the character's hand without going through the hook. Nothing more we can do with it.
		Logger::log << "[Grenades] Halo let go of the grenade by itself (throw state " << haloState << ")" << std::endl;
		ResetAll();
	}

	const bool bWantsHaloThrow = (heldType >= 0 && bArmed) || bThrowPending;
	if (bWantsHaloThrow && bRequested && !bHaveHaloGrenade && haloState == 2 && IsValidID(unit->thrownGrenade))
	{
		haloGrenade = unit->thrownGrenade;
		bHaveHaloGrenade = true;
		Logger::log << "[Grenades] Halo made the grenade " << std::chrono::duration<float>(now - armedAt).count() << " s after arming" << std::endl;
	}

	IVR* vr = Game::instance.GetVR();
	const ControllerRole offRole = HandInputs::FreeHand();

	// Hand velocity, smoothed over the last few frames so the release frame's jitter doesn't decide the throw
	velocityHistory[velocityCursor] = vr->GetControllerVelocity(offRole);
	velocityTimes[velocityCursor] = now;
	velocityCursor = (velocityCursor + 1) % VelocitySamples;

	// Chest slots follow head yaw but not pitch/roll, like the reload pouch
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

	auto slotPos = [&](const Vector3& o) { return headPos + headForward * o.x + headLeft * o.y + up * o.z; };
	const Vector3 slots[2] = { slotPos(c_FragSlot->Value()), slotPos(c_PlasmaSlot->Value()) };
	const int counts[2] = { frags, plasmas };

	const float toWorld = Game::instance.MetresToWorld(1.0f);
	const Vector3 camera = Helpers::GetCamera().position;

	const Vector3 handPos = vr->GetControllerTransform(offRole, true) * Vector3(0.0f, 0.0f, 0.0f);
	// Report the slots so the magazine pouches stay clear of them (they only shrink in extreme setups)
	WeaponVisuals& visuals = Game::instance.weaponVisuals;
	visuals.SetZone(WeaponVisuals::GrenadeFrag, c_FragSlot->Value(), c_SlotRadius->Value());
	visuals.SetZone(WeaponVisuals::GrenadePlasma, c_PlasmaSlot->Value(), c_SlotRadius->Value());
	const float radius = (std::min)(visuals.ZoneRadius(WeaponVisuals::GrenadeFrag), visuals.ZoneRadius(WeaponVisuals::GrenadePlasma));

	// Reach with the palm as well as the wrist (where the controller tracks from)
	const Vector3 palmPos = Game::instance.manualReload.GetOffhandGrabPoint(vr->GetControllerTransform(offRole, true));
	int hovered = -1;
	float bestDist = radius * radius;
	for (int i = 0; i < 2; i++)
	{
		const float d = (std::min)((handPos - slots[i]).lengthSqr(), (palmPos - slots[i]).lengthSqr());
		if (d < bestDist)
		{
			bestDist = d;
			hovered = i;
		}
	}
	// The off hand is holding a gun (dual wielding): it can't grab one, so passing the chest doesn't light up a slot or
	// switch Halo's grenade type
	if (Game::instance.dualWield.IsActive())
	{
		hovered = -1;
	}

	// ---- Grab ----
	// (Not when the hand is on the gun's magwell/slide or half way through a reload: with the gun held close to the
	// chest that squeeze is for the gun. Not while the last grenade is still leaving your hand.)
	if (bGripChanged && bGripPressed && heldType < 0 && hovered >= 0 && !bThrowPending && !Game::instance.manualReload.IsGripClaimed()
		&& !Game::instance.manualReload.IsOffhandNearGunParts() && !Game::instance.manualReload.IsReloadInProgress()
		&& !Game::instance.manualReload.IsOffhandOnPump()) // (holding a shotgun low across your chest: that squeeze is the pump)
	{
		if (counts[hovered] > 0)
		{
			heldType = hovered;
			bArmed = false;
			bRequested = false;
			bHaveHaloGrenade = false;
			haloGrenade = NoGrenade;
			Pulse(0.05f, 90.0f, 0.5f);
		}
		else
		{
			// Empty slot
			Pulse(0.02f, 60.0f, 0.2f);
			Pulse(0.02f, 60.0f, 0.2f, 0.08f);
		}
	}

	// ---- Arm ----
	if (heldType >= 0 && bArmPressed && bArmChanged && !bArmed)
	{
		bArmed = true;
		armedAt = now;
		bLetHaloRelease = false;
		Pulse(0.04f, 250.0f, 0.8f);
		Pulse(0.04f, 250.0f, 0.8f, 0.07f);
	}

	// ---- Let go ----
	if (heldType >= 0 && !bGripPressed)
	{
		// (Once Halo has made the grenade its count has already gone down, so the count can read 0 here)
		if (bArmed && (bHaveHaloGrenade || counts[heldType] > 0))
		{
			Vector3 velocity = GetThrowVelocity(now) * c_ThrowStrength->Value();

			// A gentle let-go still drops it in the direction of the hand rather than straight down
			const float minSpeed = Game::instance.MetresToWorld(c_MinThrowSpeed->Value());
			if (velocity.lengthSqr() < minSpeed * minSpeed)
			{
				Vector3 dir = velocity.lengthSqr() > 1e-8f ? velocity : headForward;
				dir.normalize();
				velocity = dir * minSpeed;
			}
			const float maxSpeed = Game::instance.MetresToWorld((std::max)(c_MaxThrowSpeed->Value(), c_MinThrowSpeed->Value()));
			const float speed = velocity.length();
			if (speed > maxSpeed && speed > 1e-6f)
			{
				velocity = velocity * (maxSpeed / speed);
			}

			bThrowPending = true;
			pendingType = heldType;
			pendingVelocity = velocity;
			pendingSince = now;
			releasePosition = palmPos * toWorld + camera;
			releasePlayerVelocity = player->velocity;
		}
		else
		{
			// Not armed - put it back on the chest
			Pulse(0.02f, 80.0f, 0.3f);
		}
		Reset();
	}

	// ---- Release it the moment you let go ----
	if (bThrowPending)
	{
		const float pendingFor = std::chrono::duration<float>(now - pendingSince).count();
		if (bHaveHaloGrenade && haloState == 2 && GrenadeKey(unit->thrownGrenade) == GrenadeKey(haloGrenade) && !bDirectReleaseFailed && !bLetHaloRelease)
		{
			ReleaseNow(playerID);
		}
		else if (!bHaveHaloGrenade && haloState == 0 && pendingFor > 0.5f)
		{
			// Halo never started its throw (reloading, meleeing, switching guns...). Nothing was used up.
			Logger::log << "[Grenades] Halo wouldn't start the throw (busy?), the grenade went back on your chest" << std::endl;
			Pulse(0.03f, 60.0f, 0.4f);
			Pulse(0.03f, 60.0f, 0.4f, 0.09f);
			ResetAll();
		}
		else if (pendingFor > 2.5f)
		{
			Logger::log << "[Grenades] Throw timed out (Halo throw state " << haloState << ", made=" << bHaveHaloGrenade << ")" << std::endl;
			ResetAll();
		}
	}

	// ---- Controls ----
	const int throwType = bThrowPending ? pendingType : heldType;
	const bool bHaloThrowBusy = haloState != 0 || bRequested || bHaveHaloGrenade;

	// Keep Halo's selected grenade type in step with what you're reaching for (not in the middle of a throw)
	int wanted = bThrowPending ? pendingType : (heldType >= 0 ? heldType : hovered);
	bool bSwitchNow = false;
	if (!bHaloThrowBusy && wanted >= 0 && counts[wanted] > 0 && index != wanted)
	{
		if (std::chrono::duration<float>(now - lastSwitchTime).count() > 0.25f)
		{
			bSwitchNow = true;
			lastSwitchTime = now;
		}
	}

	// Start Halo's throw as soon as the grenade is armed, so the real grenade is ready by the time you let go.
	// Keeps asking while Halo is busy (or cancels its throw before making the grenade).
	bool bThrowNow = false;
	if (((heldType >= 0 && bArmed) || bThrowPending) && !bHaveHaloGrenade && haloState == 0 && throwType >= 0 && index == throwType)
	{
		bThrowNow = true;
		bRequested = true;
	}

	const bool bBlockNormalThrow = c_PhysicalOnly->Value() && !bThrowNow;
	SetGrenadeControls(bSwitchNow ? 127 : -1, bThrowNow ? 127 : (bBlockNormalThrow ? 0 : -1), heldType >= 0 ? 0 : -1);

	// ---- Visuals ----
	// The grenades themselves, from the game's own models: one sitting in each chest slot (where to grab - faded when
	// you're out of that type, outlined when your hand is on it) and the one in your hand (outlined red once armed).
	// Plain circles if the models can't be read or game models are turned off.
	const bool bModels = visuals.IsEnabled() && player->health > 0.0f; // (nothing floating in front of the death camera)
	const float modelScale = (std::max)(0.1f, (std::min)(c_ModelScale->Value(), 2.0f));
	const WeaponVisuals::Mesh* models[2] = { bModels ? visuals.GetGrenadeModel(Frag) : nullptr, bModels ? visuals.GetGrenadeModel(Plasma) : nullptr };

	if (heldType >= 0)
	{
		const Matrix4 hand = vr->GetControllerTransform(offRole, true);
		if (models[heldType])
		{
			// In the palm, lying along the hand
			Vector3 forward = hand.getLeftAxis();
			Vector3 handUp = hand.getForwardAxis(); // (column 2: up, in Halo's x forward / y left / z up)
			visuals.BeginAnchor(WeaponVisuals::HandAnchor(false));
			visuals.DrawModelCentred(*models[heldType], palmPos * toWorld + camera, forward, handUp, 255, bArmed, 0xFF2814, modelScale);
			visuals.EndAnchor();
		}
		else
		{
			const unsigned long colour = heldType == Frag ? D3DCOLOR_ARGB(200, 60, 160, 60) : D3DCOLOR_ARGB(200, 60, 140, 255);
			Vector3 facing = headPos - handPos;
			if (facing.lengthSqr() > 1e-6f)
			{
				facing.normalize();
				Vector3 right = facing.cross(up);
				if (right.lengthSqr() < 1e-6f) right = Vector3(0.0f, 1.0f, 0.0f);
				right.normalize();
				const Vector3 markerUp = right.cross(facing);
				const Vector3 world = handPos * toWorld + camera;
				Game::instance.inGameRenderer.DrawPolygon(world, facing, markerUp, 10, Game::instance.MetresToWorld(0.035f), colour, false, 1.0f);
				if (bArmed)
				{
					Game::instance.inGameRenderer.DrawPolygon(world, facing, markerUp, 10, Game::instance.MetresToWorld(0.05f), D3DCOLOR_ARGB(160, 255, 40, 20), false, 1.0f);
				}
			}
		}
	}

	visuals.BeginAnchor(WeaponVisuals::AnchorHead); // the slots follow the headset
	for (int i = 0; i < 2; i++)
	{
		// What's left on your chest: Halo only takes a grenade off its count once it has made the real one
		const bool bOneOut = (heldType == i || (bThrowPending && pendingType == i)) && !bHaveHaloGrenade;
		const int onChest = counts[i] - (bOneOut ? 1 : 0);
		if (heldType == i && onChest <= 0)
		{
			continue; // the last one is in your hand
		}
		const bool bActive = hovered == i && heldType < 0;
		if (models[i])
		{
			visuals.DrawModelCentred(*models[i], slots[i] * toWorld + camera, headForward, up, onChest > 0 ? 255 : 70, bActive, 0, modelScale);
			continue;
		}
		if (!c_DebugDraw->Value())
		{
			continue;
		}
		const int alpha = onChest > 0 ? (bActive || heldType == i ? 120 : 60) : 25;
		const unsigned long colour = i == Frag ? D3DCOLOR_ARGB(alpha, 60, 200, 60) : D3DCOLOR_ARGB(alpha, 60, 140, 255);
		Vector3 facing = headPos - slots[i];
		if (facing.lengthSqr() < 1e-6f) continue;
		facing.normalize();
		Vector3 right = facing.cross(up);
		if (right.lengthSqr() < 1e-6f) right = Vector3(0.0f, 1.0f, 0.0f);
		right.normalize();
		const Vector3 world = slots[i] * toWorld + camera;
		Game::instance.inGameRenderer.DrawPolygon(world, facing, right.cross(facing), 12, Game::instance.MetresToWorld(radius), colour, false, 1.0f);
	}
	visuals.EndAnchor();

	return heldType >= 0;
}

Vector3 GrenadeHandler::GetThrowVelocity(std::chrono::steady_clock::time_point now) const
{
	// A throw accelerates right up to the release, so averaging the whole swing throws away most of the speed.
	// Find the fastest sample in the last tenth of a second and average it with its neighbours to smooth out tracking jitter.
	// (The same as throwing a gun away.)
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
		if (age >= 0.0f && age <= 0.12f)
		{
			sum += velocityHistory[n];
			weight += 1.0f;
		}
	}
	return sum * (1.0f / weight);
}

bool GrenadeHandler::ShouldHoldRelease(HaloID& unitID, bool bNormalRelease)
{
	// Only Halo's normal releases (throw animation key frame / animation change). Its other release (dying, getting
	// into a vehicle...) always goes ahead.
	if (!bNormalRelease || heldType < 0 || !bArmed || bThrowPending || !IsEnabled())
	{
		return false;
	}
	// Only while Update is running, so a grenade can never get stuck in the character's hand
	if (std::chrono::duration<float>(std::chrono::steady_clock::now() - lastUpdateTime).count() > 1.0f)
	{
		return false;
	}

	HaloID playerID;
	if (!Helpers::GetLocalPlayerID(playerID) || playerID != unitID)
	{
		return false;
	}
	UnitDynamicObject* unit = static_cast<UnitDynamicObject*>(Helpers::GetDynamicObject(unitID));
	if (!unit || !IsValidID(unit->thrownGrenade))
	{
		return false;
	}

	// Halo made it and is releasing it in the same tick, before Update saw it
	if (!bHaveHaloGrenade && bRequested && ReadHaloThrowState(unit) == 2)
	{
		haloGrenade = unit->thrownGrenade;
		bHaveHaloGrenade = true;
	}

	return bHaveHaloGrenade && GrenadeKey(unit->thrownGrenade) == GrenadeKey(haloGrenade);
}

void GrenadeHandler::BeforeGrenadeRelease(HaloID& unitID)
{
	releasingGrenade = NoGrenade;
	const bool bOurs = (heldType >= 0 && bArmed) || bThrowPending;
	if (!IsEnabled() || !bOurs || !bRequested)
	{
		return;
	}

	HaloID playerID;
	if (!Helpers::GetLocalPlayerID(playerID) || playerID != unitID)
	{
		return;
	}
	UnitDynamicObject* unit = static_cast<UnitDynamicObject*>(Helpers::GetDynamicObject(unitID));
	if (!unit || !IsValidID(unit->thrownGrenade))
	{
		return;
	}

	// Halo made it and is releasing it in the same tick, before Update saw it
	if (!bHaveHaloGrenade && ReadHaloThrowState(unit) == 2)
	{
		haloGrenade = unit->thrownGrenade;
		bHaveHaloGrenade = true;
	}
	if (bHaveHaloGrenade)
	{
		releasingGrenade = unit->thrownGrenade;
	}
}

void GrenadeHandler::OnGrenadeThrown(HaloID& unitID)
{
	if (!IsEnabled() || !IsValidID(releasingGrenade))
	{
		return;
	}
	const HaloID released = releasingGrenade;
	releasingGrenade = NoGrenade;

	HaloID playerID;
	if (!Helpers::GetLocalPlayerID(playerID) || playerID != unitID || !bHaveHaloGrenade || GrenadeKey(released) != GrenadeKey(haloGrenade))
	{
		return;
	}

	UnitDynamicObject* unit = static_cast<UnitDynamicObject*>(Helpers::GetDynamicObject(unitID));
	if (!unit || GrenadeKey(unit->thrownGrenade) == GrenadeKey(released))
	{
		return; // still in the character's hand
	}

	if (bThrowPending)
	{
		// You'd let go and Halo released it itself (its key frame came first, or the direct release isn't available)
		ApplyThrow(released);
	}
	else
	{
		// Halo dropped it while it was still in your hand (you died, got in a vehicle...)
		Logger::log << "[Grenades] Halo released the grenade from your hand itself" << std::endl;
		ResetAll();
	}
}

void GrenadeHandler::ReleaseNow(HaloID playerID)
{
	const HaloID grenadeID = haloGrenade;
	if (!Hooks::ReleaseGrenadeDirect(playerID))
	{
		bDirectReleaseFailed = true;
		Logger::log << "[Grenades] Couldn't release the grenade directly, Halo will release it at the end of its throw from now on" << std::endl;
		return;
	}

	UnitDynamicObject* unit = static_cast<UnitDynamicObject*>(Helpers::GetDynamicObject(playerID));
	if (unit && GrenadeKey(unit->thrownGrenade) == GrenadeKey(grenadeID))
	{
		// Halo kept hold of it - leave this one to Halo's own release
		bLetHaloRelease = true;
		Logger::log << "[Grenades] Halo didn't let go of the grenade, waiting for its own release" << std::endl;
		return;
	}

	ApplyThrow(grenadeID);
}

void GrenadeHandler::ApplyThrow(HaloID grenadeID)
{
	const auto now = std::chrono::steady_clock::now();
	const int type = pendingType;
	const Vector3 handVelocity = pendingVelocity;

	// If Halo made the grenade a moment after you let go, put it where it would be by now
	const float dt = (std::max)(0.0f, (std::min)(std::chrono::duration<float>(now - pendingSince).count(), MaxCatchUp));
	const Vector3 gravity(0.0f, 0.0f, -Game::instance.MetresToWorld(GravityMetres));

	// Hand velocity is relative to your play space; add your character's own movement on top (world units per second)
	Vector3 velocity = pendingVelocity + releasePlayerVelocity * TicksPerSecond;
	const Vector3 position = releasePosition + velocity * dt + gravity * (0.5f * dt * dt);
	velocity += gravity * dt;

	bThrowPending = false;
	pendingType = -1;
	bRequested = false;
	bHaveHaloGrenade = false;
	haloGrenade = NoGrenade;

	BaseDynamicObject* grenade = Helpers::GetDynamicObject(grenadeID);
	if (!grenade)
	{
		Logger::log << "[Grenades] The released grenade is gone already" << std::endl;
		return;
	}

	// Move it to your palm the way Halo moves objects (so it knows which part of the map it's in), then run Halo's own
	// wall check from the character's eyes (as Halo does for its own throws): if your real hand is through a wall the
	// grenade comes back to your side of it
	const Vector3 haloPos = grenade->position; // where Halo's own release put it, safely inside the map
	HaloID playerID;
	const bool bHavePlayer = Helpers::GetLocalPlayerID(playerID);
	engine.Init();
	bool bPlaced = false;
	if (engine.SetObjectPosition(grenadeID, position))
	{
		bPlaced = true;
		Vector3 eye;
		if (bHavePlayer && engine.GetUnitEyePoint(playerID, eye) && !engine.KeepOnNearSideOf(grenadeID, playerID, eye)
			&& Helpers::GetDynamicObject(grenadeID))
		{
			Logger::log << "[Grenades] Halo's wall check couldn't place the grenade at your hand, throwing it from where Halo put it" << std::endl;
			engine.SetObjectPosition(grenadeID, haloPos);
		}
	}

	grenade = Helpers::GetDynamicObject(grenadeID);
	if (!grenade)
	{
		Logger::log << "[Grenades] The grenade ended up outside the map and Halo removed it" << std::endl;
		return;
	}
	if (!bPlaced)
	{
		grenade->position = position;
	}
	grenade->velocity = velocity * (1.0f / TicksPerSecond);

	Pulse(0.06f, 120.0f, 0.6f);
	Logger::log << "[Grenades] Threw type " << type << " at " << (handVelocity.length() * Game::instance.WorldToMetres(1.0f))
		<< " m/s (after x" << c_ThrowStrength->Value() << " multiplier), " << dt << " s after you let go"
		<< ((grenade->position - position).length() > Game::instance.MetresToWorld(0.01f) ? ", pulled back from a wall" : "") << std::endl;
}
