#include "HolsterHandler.h"
#include "Game.h"
#include "Logger.h"
#include "Config/Config.h"
#include "Helpers/Controls.h"
#include "Helpers/Camera.h"
#include "Helpers/Menus.h"
#include "Helpers/Cutscene.h"
#include "Helpers/Assets.h"
#include <cstring>
#include <algorithm>

// ---------------------------------------------------------------------------------------------
// Holsters + physical weapons
//
//   Gun hand grip at a holster:
//     holding a gun, holster empty & allowed (or the gun's own) -> stow it (hand now empty)
//     holding a gun, holster has another gun                    -> swap
//     hand empty, holster has a gun                             -> draw it
//   Gun hand grip anywhere else:
//     hand empty, near a weapon in the world                    -> pick it up
//     holding a gun: hold ~0.5 s (tick), let go                 -> drop / throw it
//
// One handed guns (pistol, plasma pistol, plasma rifle, needler) fit the hips; the back takes anything.
// Inventory: the player unit keeps 4 weapon IDs at +0x2F8, the current index at +0x2F2 and the desired index at +0x2F4.
// The engine functions are documented in WeaponHusks.h (EngineWeapons).
// ---------------------------------------------------------------------------------------------

static uint32_t Key(const HaloID& id)
{
	return (static_cast<uint32_t>(id.index) << 16) | id.id;
}

static const char* SlotNames[] = { "HipLeft", "HipRight", "BackLeft", "BackRight" };
static const float TicksPerSecond = 30.0f;
static const float EngineCallSpacing = 0.1f; // seconds; more than one 30 Hz tick

void HolsterHandler::RegisterConfig(Config& config)
{
	c_Enabled = config.RegisterBool("Holsters", "Stow and draw your weapons from hip and back holsters with your gun hand's grip (replaces EnableWeaponHolsters)", true);
	c_DebugDraw = config.RegisterBool("HolstersDebugDraw", "With game models turned off: draw circles at the holster positions (and a ring on the weapon your empty hand would pick up)", true);
	// Offsets are (forward, left, up) from the headset, following head yaw only
	// (Renamed from HolsterHipLeft/Right when the default moved up, so old saved values don't keep them low)
	c_Slots[HipLeft] = config.RegisterVector3("HolsterHipLeftPosition", "Left hip holster (dual wieldable weapons) offset from the headset (forward, left, up)", Vector3(0.02f, 0.22f, -0.55f));
	c_Slots[HipRight] = config.RegisterVector3("HolsterHipRightPosition", "Right hip holster (dual wieldable weapons) offset from the headset (forward, left, up)", Vector3(0.02f, -0.22f, -0.55f));
	c_Slots[BackLeft] = config.RegisterVector3("HolsterBackLeft", "Left back holster, reached over your left shoulder (two handed weapons, plasma rifle, needler) offset from the headset (forward, left, up)", Vector3(-0.15f, 0.2f, -0.05f));
	c_Slots[BackRight] = config.RegisterVector3("HolsterBackRight", "Right back holster, reached over your right shoulder (two handed weapons, plasma rifle, needler) offset from the headset (forward, left, up)", Vector3(-0.15f, -0.2f, -0.05f));
	c_ShowBack = config.RegisterBool("HolsterShowBack", "Show the guns (and empty markers) on your back holsters. Off by default: they clip into your view. The back holsters still work either way", false);
	c_SlotRadius = config.RegisterFloat("HolsterRadius", "How close in metres your gun hand must be to a holster to use it", 0.16f);
	c_InventoryOffset = config.RegisterInt("HolsterInventoryOffset", "Advanced: byte offset of the weapon slots in the player unit (default 760 = 0x2F8)", 0x2F8);
	c_CurrentIndexOffset = config.RegisterInt("HolsterCurrentIndexOffset", "Advanced: byte offset of the current weapon index in the player unit (default 754 = 0x2F2)", 0x2F2);

	c_Physical = config.RegisterBool("PhysicalWeapons", "Drop the gun in your hand (hold the gun hand grip until it ticks, then let go; flick to throw) and pick weapons up off the ground by gripping them with an empty hand. Up to 4 weapons", true);
	c_DropHoldTime = config.RegisterFloat("PhysicalWeaponsDropHoldTime", "Seconds you hold the gun hand grip before letting go drops the gun", 0.5f);
	// (Renamed from PhysicalWeaponsPickupRadius when the default grew, so the old saved 0.2 doesn't stick)
	c_PickupRadius = config.RegisterFloat("PhysicalWeaponsGrabRadius", "How close in metres your empty hand must be to a weapon on the ground to grab it", 0.22f);
	c_FloorReach = config.RegisterFloat("PhysicalWeaponsFloorReach", "Extra reach in metres straight down when grabbing weapons, because the Chief is taller than you and the real floor stops your hand first", 0.35f);
	c_ForegripOnly = config.RegisterBool("TwoHandForegripOnly", "Two handed aim only grabs on when your off hand is actually on the gun, ahead of your gun hand (otherwise any off hand grip within TwoHandDistance does)", true);
	c_ForegripRadius = config.RegisterFloat("TwoHandForegripRadius", "How close in metres your off hand's palm must be to the gun's barrel line for two handed aim", 0.12f);
	c_ThrowMultiplier = config.RegisterFloat("PhysicalWeaponsThrowMultiplier", "Multiplier on your hand speed when you throw a gun", 1.0f);
	c_MaxWeapons = config.RegisterInt("PhysicalWeaponsMaxWeapons", "Most weapons you can carry when picking them up by hand (2 to 4; Halo's own pickups still stop at 2)", 4);
	c_AllowDuplicates = config.RegisterBool("PhysicalWeaponsAllowDuplicates", "Let you carry two of the same weapon when you pick one up by hand", true);
}

bool HolsterHandler::IsEnabled() const
{
	return c_Enabled && c_Enabled->Value();
}

bool HolsterHandler::IsPhysicalEnabled() const
{
	return IsEnabled() && c_Physical && c_Physical->Value() && engine.IsReady() && !engine.HasFaulted();
}

bool HolsterHandler::IsOneHanded(WeaponType type)
{
	return type == WeaponType::Pistol || type == WeaponType::PlasmaPistol || type == WeaponType::PlasmaRifle || type == WeaponType::Needler;
}

// Hips: weapons you could dual wield (pistol, plasma pistol, plasma rifle, needler).
// Back: weapons that take two hands to fire - plus the plasma rifle and needler, which fit either.
bool HolsterHandler::FitsHip(WeaponType type)
{
	return IsOneHanded(type);
}

bool HolsterHandler::FitsBack(WeaponType type)
{
	return type != WeaponType::Pistol && type != WeaponType::PlasmaPistol;
}

bool HolsterHandler::SlotAccepts(int slot, WeaponType type)
{
	if (slot == HipLeft || slot == HipRight)
	{
		return FitsHip(type);
	}
	return (slot == BackLeft || slot == BackRight) && FitsBack(type);
}

void HolsterHandler::OnMapLoaded()
{
	slotOf.clear();
	tagTypes.clear();
	loggedNoSlot.clear();
	bUnarmed = false;
	drawTarget = 0xffffffff;
	drawSlot = -1;
	bDirectDraw = false;
	lastCurrentKey = 0xffffffff;
	bDropTransition = false;
	droppedKey = 0xffffffff;
	keysAtDrop.clear();
	candidateID = { 0xffff, 0xffff };
	bDropPending = false;
	ResetGesture();
}

void HolsterHandler::ResetGesture()
{
	bGripTracking = false;
	bDropArmed = false;
	bDropCancelled = false;
}

BaseDynamicObject* HolsterHandler::GetObjectChecked(const HaloID& id)
{
	// Checks the salt too, so a new object reusing the slot isn't mistaken for the old one
	if (id.id == 0xffff)
	{
		return nullptr;
	}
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

bool HolsterHandler::ReadInventory(BaseDynamicObject* player, Inventory& out) const
{
	const int inventory = c_InventoryOffset->Value();
	const int current = c_CurrentIndexOffset->Value();
	if (inventory < 0x200 || inventory > 0x400 || current < 0x200 || current > 0x400)
	{
		return false;
	}

	const uint8_t* base = reinterpret_cast<const uint8_t*>(player);
	out.count = 0;
	for (int i = 0; i < InventorySize; i++)
	{
		memcpy(&out.weapons[i], base + inventory + 4 * i, sizeof(HaloID));
		out.bHas[i] = GetObjectChecked(out.weapons[i]) != nullptr;
		out.keys[i] = out.bHas[i] ? Key(out.weapons[i]) : 0xffffffff;
		if (out.bHas[i])
		{
			out.count++;
		}
	}

	int16_t index;
	memcpy(&index, base + current, sizeof(index));
	out.current = (index >= 0 && index < InventorySize && out.bHas[index]) ? index : -1;
	memcpy(&index, base + current + 2, sizeof(index)); // desired weapon index sits right after the current one
	out.desired = (index >= 0 && index < InventorySize) ? index : -1;
	out.currentKey = out.current >= 0 ? out.keys[out.current] : 0xffffffff;
	return true;
}

WeaponType HolsterHandler::TypeOf(const HaloID& weaponID)
{
	BaseDynamicObject* object = GetObjectChecked(weaponID);
	if (!object)
	{
		return WeaponType::Unknown;
	}

	const uint32_t tagKey = Key(object->tagID);
	auto it = tagTypes.find(tagKey);
	if (it != tagTypes.end())
	{
		return it->second;
	}

	Asset_Weapon* asset = Helpers::GetTypedAsset<Asset_Weapon>(object->tagID);
	if (!asset || !asset->WeaponAsset)
	{
		return WeaponType::Unknown;
	}
	const WeaponType type = WeaponHandler::GetWeaponType(asset);
	tagTypes[tagKey] = type;
	return type;
}

int HolsterHandler::AssignSlot(uint32_t weaponKey, WeaponType type)
{
	// Right side first, then left; guns that fit both prefer the hips
	int choices[4];
	int numChoices = 0;
	if (FitsHip(type))
	{
		choices[numChoices++] = HipRight;
		choices[numChoices++] = HipLeft;
	}
	if (FitsBack(type))
	{
		choices[numChoices++] = BackRight;
		choices[numChoices++] = BackLeft;
	}

	for (int c = 0; c < numChoices; c++)
	{
		const int slot = choices[c];
		bool bTaken = false;
		for (const auto& entry : slotOf)
		{
			if (entry.first != weaponKey && entry.second == slot)
			{
				bTaken = true;
				break;
			}
		}
		if (!bTaken)
		{
			slotOf[weaponKey] = slot;
			loggedNoSlot.erase(weaponKey);
			Logger::log << "[Holsters] Weapon " << std::hex << weaponKey << std::dec << " (type " << static_cast<int>(type) << ") goes in " << SlotNames[slot] << std::endl;
			return slot;
		}
	}

	if (loggedNoSlot.insert(weaponKey).second)
	{
		Logger::log << "[Holsters] No free holster for weapon " << std::hex << weaponKey << std::dec << " (type " << static_cast<int>(type) << "), it can only be held or dropped" << std::endl;
	}
	return NoSlot;
}

void HolsterHandler::SetControls(bool bBlockFire, int switchWeapons, bool bBlockPickup) const
{
	auto apply = [&](auto& controls)
	{
		if (bBlockFire)
		{
			controls.Fire = 0;
			controls.Zoom = 0;
			controls.Reload = 0;
		}
		if (bBlockPickup)
		{
			controls.Interact = 0;
			controls.PickupWeapon = 0;
			controls.Reload = 0;
		}
		controls.SwitchWeapons = static_cast<unsigned char>(switchWeapons);
	};

	if (Game::instance.bIsCustom)
	{
		apply(Helpers::GetControlsCustom());
	}
	else
	{
		apply(Helpers::GetControls());
	}

	if (bBlockFire)
	{
		Game::instance.bIsFiring = false;
	}
}

void HolsterHandler::Pulse(float duration, float frequency, float amplitude, float delay) const
{
	Game::instance.GetVR()->TriggerHapticVibration(HandInputs::GunHand(), delay, duration, frequency, amplitude);
}

int HolsterHandler::MaxWeapons() const
{
	// Halo's player has 4 weapon slots: that's the most there can ever be
	return (std::max)(1, (std::min)(InventorySize, c_MaxWeapons->Value()));
}

void HolsterHandler::BuzzFull() const
{
	for (int i = 0; i < 3; i++)
	{
		Game::instance.GetVR()->TriggerHapticVibration(HandInputs::GunHand(), 0.07f * i, 0.02f, 60.0f, 0.25f);
		Game::instance.GetVR()->TriggerHapticVibration(HandInputs::FreeHand(), 0.07f * i, 0.02f, 60.0f, 0.25f);
	}
}

void HolsterHandler::Buzz() const
{
	Pulse(0.02f, 60.0f, 0.2f);
	Pulse(0.02f, 60.0f, 0.2f, 0.08f);
}

bool HolsterHandler::CanCallEngine(std::chrono::steady_clock::time_point now) const
{
	return std::chrono::duration<float>(now - lastEngineCall).count() > EngineCallSpacing;
}

bool HolsterHandler::IsInteractingWithWeapon() const
{
	PlayerTable& table = Helpers::GetPlayerTable();
	if (table.currentSize == 0)
	{
		return false;
	}
	HaloID interactID = table.elements[0].interactionObjectID;
	BaseDynamicObject* object = GetObjectChecked(interactID);
	return object && object->N0000027E == ObjectType::WEAPON;
}

void HolsterHandler::StartDraw(const Inventory& inv, int index, HaloID playerID, std::chrono::steady_clock::time_point now)
{
	drawTarget = inv.keys[index];
	drawSlot = index;
	drawRequested = now;
	bDirectDraw = false;

	if (IsPhysicalEnabled() && engine.CanSetDesired())
	{
		// Straight to that slot: Halo reads this on its next tick and readies the gun
		if (engine.SetDesiredWeapon(playerID, static_cast<int16_t>(index)))
		{
			bDirectDraw = true;
			lastEngineCall = now;
		}
	}
}

Vector3 HolsterHandler::GetThrowVelocity(std::chrono::steady_clock::time_point now) const
{
	// Fastest moment of the last 0.1 s, averaged with its neighbours (same as the grenades)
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

BaseDynamicObject* HolsterHandler::FindPickupCandidate(const Vector3& handWorld, HaloID& outID) const
{
	outID = { 0xffff, 0xffff };
	const float radius = Game::instance.MetresToWorld(c_PickupRadius->Value());
	const float floorReach = Game::instance.MetresToWorld((std::max)(0.0f, c_FloorReach->Value()));
	float best = radius;
	BaseDynamicObject* bestObject = nullptr;

	ObjectTable& table = Helpers::GetObjectTable();
	for (uint16_t i = 0; i < table.currentSize; i++)
	{
		ObjectDatum& datum = table.elements[i];
		BaseDynamicObject* object = datum.dynamicObject;
		if (!object || datum.id == 0 || !WeaponHusks::IsLooseWeapon(object))
		{
			continue;
		}

		// Long guns: being near any part of them counts, so use the bounding sphere as well as the origin.
		// Below your hand, the first FloorReach doesn't count (the Chief's floor is further down than yours).
		auto reach = [&](const Vector3& target)
		{
			Vector3 d = target - handWorld;
			if (d.z < 0.0f)
			{
				d.z = (std::min)(0.0f, d.z + floorReach);
			}
			return d.length();
		};
		const float toOrigin = reach(object->position);
		const float toCentre = reach(object->centre) - 0.5f * object->N0000027C;
		const float dist = (std::min)(toOrigin, toCentre);
		if (dist < best)
		{
			best = dist;
			bestObject = object;
			outID.index = i;
			outID.id = datum.id;
		}
	}
	return bestObject;
}

void HolsterHandler::TryPickup(BaseDynamicObject* player, HaloID playerID, const Inventory& inv, const Vector3& handWorld, std::chrono::steady_clock::time_point now)
{
	HaloID weaponID;
	BaseDynamicObject* weapon = FindPickupCandidate(handWorld, weaponID);
	if (!weapon)
	{
		return; // grabbed at nothing
	}
	PickUpWeapon(player, playerID, inv, weaponID, now);
}

bool HolsterHandler::PickUpWeapon(BaseDynamicObject* player, HaloID playerID, const Inventory& inv, const HaloID& weaponID, std::chrono::steady_clock::time_point now)
{
	const int maxWeapons = MaxWeapons();
	if (inv.count >= maxWeapons)
	{
		Logger::log << "[PhysicalWeapons] Can't pick up: already carrying " << inv.count << " weapons (max " << maxWeapons << ")" << std::endl;
		BuzzFull();
		return false;
	}

	if (!CanCallEngine(now))
	{
		Logger::log << "[PhysicalWeapons] Didn't pick up: too soon after the previous action" << std::endl;
		Buzz();
		return false;
	}

	lastEngineCall = now;
	if (!c_AllowDuplicates->Value() && engine.UnitHasWeaponWithTag(playerID, weaponID))
	{
		Logger::log << "[PhysicalWeapons] Can't pick up: already carrying one of these (PhysicalWeaponsAllowDuplicates is off)" << std::endl;
		Buzz();
		return false;
	}

	if (!engine.AddWeapon(playerID, weaponID, 1))
	{
		Logger::log << "[PhysicalWeapons] Halo refused to add weapon " << std::hex << Key(weaponID) << std::dec << " to the inventory" << std::endl;
		Buzz();
		return false;
	}

	Logger::log << "[PhysicalWeapons] Picked up weapon " << std::hex << Key(weaponID) << std::dec << " (type " << static_cast<int>(TypeOf(weaponID)) << "), now carrying " << (inv.count + 1) << std::endl;
	bUnarmed = false;
	bDropTransition = false;
	drawTarget = 0xffffffff;
	drawSlot = -1;
	bDirectDraw = false;
	Pulse(0.06f, 120.0f, 0.7f);
	return true;
}

int HolsterHandler::FreeSlotFor(uint32_t weaponKey, WeaponType type, int alsoFreeSlot)
{
	// Its own holster first, then any free one that fits (hips first for one handed guns)
	auto own = slotOf.find(weaponKey);
	if (own != slotOf.end() && SlotAccepts(own->second, type))
	{
		return own->second;
	}
	const int order[] = { SlotHipRight, SlotHipLeft, SlotBackRight, SlotBackLeft };
	for (int slot : order)
	{
		if (SlotAccepts(slot, type) && (slot == alsoFreeSlot || IsSlotFree(slot)))
		{
			return slot;
		}
	}
	return NoSlot;
}

void HolsterHandler::TryDrop(BaseDynamicObject* player, HaloID playerID, const Inventory& inv, std::chrono::steady_clock::time_point now)
{
	// Any refusal below is final; only waiting for the engine call spacing re-arms this
	bDropPending = false;

	if (inv.current < 0)
	{
		return;
	}

	const HaloID weaponID = inv.weapons[inv.current];
	BaseDynamicObject* weapon = GetObjectChecked(weaponID);
	if (!weapon || weapon->N0000027E != ObjectType::WEAPON)
	{
		return;
	}

	const uint8_t* unitRaw = reinterpret_cast<const uint8_t*>(player);
	const uint8_t* weaponRaw = reinterpret_cast<const uint8_t*>(weapon);

	auto refuse = [&](const char* reason)
	{
		Logger::log << "[PhysicalWeapons] Didn't drop: " << reason << std::endl;
		Buzz();
	};

	// Scripted "this unit never drops its weapons" (Halo would delete it instead)
	uint32_t unitFlags;
	memcpy(&unitFlags, unitRaw + 0x204, sizeof(unitFlags));
	if (unitFlags & 0x100000)
	{
		refuse("the level script says this character can't drop weapons");
		return;
	}

	// Still hidden: Halo is in the middle of readying it
	uint32_t objectFlags;
	memcpy(&objectFlags, weaponRaw + 0x10, sizeof(objectFlags));
	if (objectFlags & 0x1)
	{
		refuse("the gun isn't fully in your hand yet");
		return;
	}

	if (Game::instance.grenades.IsHolding() || Game::instance.grenades.IsThrowPending())
	{
		refuse("a grenade is being thrown");
		return;
	}

	if (Game::instance.manualReload.IsGripClaimed())
	{
		refuse("your other hand is busy with the gun");
		return;
	}

	const bool bMeleeHeld = Game::instance.bIsCustom ? Helpers::GetControlsCustom().Melee != 0 : Helpers::GetControls().Melee != 0;
	if (bMeleeHeld)
	{
		refuse("meleeing");
		return;
	}

	// Firing, charging, reloading or overheated. With 2+ weapons Halo checks this itself (force = false);
	// for your last weapon Halo would refuse unless forced, so check the same fields here first.
	bool bForce = false;
	if (inv.count < 2)
	{
		uint16_t magState0, magState1;
		memcpy(&magState0, weaponRaw + 0x2B0, sizeof(magState0));
		memcpy(&magState1, weaponRaw + 0x2BC, sizeof(magState1));
		const bool bBusy = weaponRaw[0x261] != 0 || weaponRaw[0x289] != 0 || magState0 != 0 || magState1 != 0 || weaponRaw[0x238] != 0;
		if (bBusy)
		{
			refuse("the gun is busy (firing, charging, reloading or overheated)");
			return;
		}
		bForce = true;
	}

	if (!CanCallEngine(now))
	{
		// Another engine call happened a moment ago: try again in a few frames rather than losing the drop
		if (!bDropPending)
		{
			bDropPending = true;
			dropPendingSince = now;
		}
		return;
	}
	bDropPending = false;

	// Work out the throw before anything changes
	IVR* vr = Game::instance.GetVR();
	const Vector3 handVR = vr->GetControllerTransform(HandInputs::GunHand()) * Vector3(0.0f, 0.0f, 0.0f);
	const Vector3 handWorld = handVR * Game::instance.MetresToWorld(1.0f) + Helpers::GetCamera().position;
	const Vector3 throwVelocity = GetThrowVelocity(now) * c_ThrowMultiplier->Value();
	const Matrix4 gunFrame = Game::instance.GetGunHandTransform();
	Vector3 forward = gunFrame * Vector3(1.0f, 0.0f, 0.0f) - gunFrame * Vector3(0.0f, 0.0f, 0.0f);
	Vector3 up = gunFrame * Vector3(0.0f, 0.0f, 1.0f) - gunFrame * Vector3(0.0f, 0.0f, 0.0f);

	std::vector<uint32_t> others;
	for (int i = 0; i < InventorySize; i++)
	{
		if (inv.bHas[i] && i != inv.current)
		{
			others.push_back(inv.keys[i]);
		}
	}

	lastEngineCall = now;
	if (!engine.DropCurrentWeapon(playerID, bForce))
	{
		refuse(bForce ? "Halo refused" : "Halo refused (busy, or no other weapon to switch to)");
		return;
	}

	Game::instance.husks.IgnoreObject(weaponID);

	// Halo has put it in the world near the character's hand marker. Move it to your real hand the way Halo moves
	// objects (so it knows which part of the map it's in), then run Halo's own drop wall check from the character's
	// eye point: if a wall is between the eyes and your hand (room scale lets your real hand go through one), the gun
	// is pulled back to the hit point on your side. Then give it your hand's motion.
	weapon = GetObjectChecked(weaponID);
	if (weapon)
	{
		Vector3 eye;
		if (!engine.GetUnitEyePoint(playerID, eye))
		{
			eye = Helpers::GetCamera().position;
		}
		const Vector3 haloPos = weapon->position; // where Halo's own drop put it, safely inside the map
		if (engine.SetObjectPosition(weaponID, handWorld))
		{
			// A hand through an outside wall puts the gun outside the map, which Halo may clean up straight away
			if (!GetObjectChecked(weaponID))
			{
				Logger::log << "[PhysicalWeapons] Dropped gun ended up outside the map and Halo removed it" << std::endl;
			}
			else if (!engine.KeepOnNearSideOf(weaponID, playerID, eye) && GetObjectChecked(weaponID))
			{
				Logger::log << "[PhysicalWeapons] Halo's wall check couldn't place the dropped gun, putting it back where Halo dropped it" << std::endl;
				engine.SetObjectPosition(weaponID, haloPos);
			}
		}
		else
		{
			Logger::log << "[PhysicalWeapons] Couldn't move the dropped gun to your hand, throwing it from where Halo put it" << std::endl;
		}
		weapon = GetObjectChecked(weaponID);
	}
	if (weapon)
	{
		const float pulledBack = (weapon->position - handWorld).length();
		if (pulledBack > Game::instance.MetresToWorld(0.01f))
		{
			Logger::log << "[PhysicalWeapons] Your hand was through a wall: dropped gun pulled back " << (pulledBack * Game::instance.WorldToMetres(1.0f)) << " m" << std::endl;
		}

		Vector3 velocity = throwVelocity * (1.0f / TicksPerSecond);
		velocity += player->velocity;
		weapon->velocity = velocity;
		weapon->rotVelPitch = 0.0f;
		weapon->rotVelYaw = 0.0f;
		weapon->rotVelRoll = 0.0f;

		if (forward.lengthSqr() > 1e-6f && up.lengthSqr() > 1e-6f)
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

		Logger::log << "[PhysicalWeapons] Dropped weapon " << std::hex << Key(weaponID) << std::dec << " at "
			<< (throwVelocity.length() * Game::instance.WorldToMetres(1.0f)) << " m/s" << (bForce ? " (last weapon)" : "") << std::endl;
	}
	else
	{
		Logger::log << "[PhysicalWeapons] Dropped weapon " << std::hex << Key(weaponID) << std::dec << ", and Halo removed it (e.g. a drained plasma gun)" << std::endl;
	}

	bUnarmed = true;
	drawTarget = 0xffffffff;
	drawSlot = -1;
	bDirectDraw = false;
	droppedKey = Key(weaponID);
	keysAtDrop = others;
	bDropTransition = !others.empty(); // Halo will ready one of these next, and it has to stay hidden
	dropTime = now;
	lastCurrentKey = 0xffffffff;
	Pulse(0.05f, 90.0f, 0.5f);
}

void HolsterHandler::Update(bool bInVehicle)
{
	if (!IsEnabled())
	{
		bUnarmed = false;
		return;
	}

	if (bInVehicle || Helpers::IsMouseVisible() || Helpers::GetCutsceneData()->bInCutscene)
	{
		ResetGesture();
		return;
	}

	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	HaloID playerID;
	Inventory inv;
	if (!player || !Helpers::GetLocalPlayerID(playerID) || !ReadInventory(player, inv))
	{
		ResetGesture();
		return;
	}

	if (c_Physical->Value())
	{
		engine.Init();
	}

	const auto now = std::chrono::steady_clock::now();
	const bool bAlive = player->health > 0.0f;
	const bool bPhysical = IsPhysicalEnabled() && bAlive && player->parent.id == 0xffff;
	const uint32_t currentKey = inv.currentKey;
	const bool bHasCurrent = inv.current >= 0;

	// Hands swapped: the gun hand is a different controller now
	if (Game::instance.bLeftHanded != bLastLeftHanded)
	{
		ResetGesture();
		bLastLeftHanded = Game::instance.bLeftHanded;
	}

	// ---- Keep holster assignments in step with the inventory ----
	for (auto it = slotOf.begin(); it != slotOf.end();)
	{
		bool bStillHave = false;
		for (int i = 0; i < InventorySize; i++)
		{
			if (inv.bHas[i] && inv.keys[i] == it->first)
			{
				bStillHave = true;
				break;
			}
		}
		it = bStillHave ? std::next(it) : slotOf.erase(it);
	}
	for (int i = 0; i < InventorySize; i++)
	{
		// The gun in your hand doesn't need a holster until you try to stow it (it may have to be dropped instead)
		if (inv.bHas[i] && slotOf.find(inv.keys[i]) == slotOf.end() && (i != inv.current || bUnarmed)
			&& !Game::instance.dualWield.IsOffWeapon(inv.weapons[i]))
		{
			AssignSlot(inv.keys[i], TypeOf(inv.weapons[i]));
		}
	}

	// ---- The weapon in Halo's hand changed ----
	if (currentKey != lastCurrentKey)
	{
		if (bDropTransition)
		{
			// After a drop, Halo readies one of the guns you already had: it stays hidden, your hand is empty.
			// Something you didn't have before (picked up by walking over it) shows up as normal.
			if (currentKey != 0xffffffff && currentKey != droppedKey)
			{
				bDropTransition = false;
				if (std::find(keysAtDrop.begin(), keysAtDrop.end(), currentKey) == keysAtDrop.end())
				{
					bUnarmed = false;
				}
			}
		}
		else if (currentKey == drawTarget)
		{
			drawTarget = 0xffffffff;
			drawSlot = -1;
			bDirectDraw = false;
		}
		else if (currentKey != 0xffffffff && drawTarget == 0xffffffff)
		{
			// Halo changed weapon by itself (picked one up, scripted swap...): you're holding it now
			bUnarmed = false;
		}
		lastCurrentKey = currentKey;
	}

	if (bDropTransition && std::chrono::duration<float>(now - dropTime).count() > 3.0f && currentKey == 0xffffffff)
	{
		// Halo hasn't readied anything after the drop - just note it once; the hand stays empty either way
		Logger::log << "[PhysicalWeapons] Halo hasn't readied another weapon since the drop" << std::endl;
		dropTime = now + std::chrono::hours(1);
	}

	// ---- Where's the gun hand? ----
	IVR* vr = Game::instance.GetVR();
	const ControllerRole gunRole = HandInputs::GunHand();
	const Vector3 handPos = vr->GetControllerTransform(gunRole, true) * Vector3(0.0f, 0.0f, 0.0f);
	const Vector3 handWorld = (vr->GetControllerTransform(gunRole) * Vector3(0.0f, 0.0f, 0.0f)) * Game::instance.MetresToWorld(1.0f) + Helpers::GetCamera().position;

	velocityHistory[velocityCursor] = vr->GetControllerVelocity(gunRole);
	velocityTimes[velocityCursor] = now;
	velocityCursor = (velocityCursor + 1) % VelocitySamples;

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

	Vector3 slotPos[NumSlots];
	for (int s = 0; s < NumSlots; s++)
	{
		const Vector3 o = c_Slots[s]->Value();
		slotPos[s] = headPos + headForward * o.x + headLeft * o.y + up * o.z;
	}

	// Each holster's reach, after making sure it doesn't overlap a magazine pouch
	WeaponVisuals& visuals = Game::instance.weaponVisuals;
	const WeaponVisuals::Zone zoneOf[NumSlots] = { WeaponVisuals::HipLeft, WeaponVisuals::HipRight, WeaponVisuals::BackLeft, WeaponVisuals::BackRight };
	float slotRadius[NumSlots];
	for (int s = 0; s < NumSlots; s++)
	{
		visuals.SetZone(zoneOf[s], c_Slots[s]->Value(), c_SlotRadius->Value());
	}
	for (int s = 0; s < NumSlots; s++)
	{
		slotRadius[s] = visuals.ZoneRadius(zoneOf[s]);
	}

	int hovered = NoSlot;
	float best = 1e9f;
	for (int s = 0; s < NumSlots; s++)
	{
		const float d = (handPos - slotPos[s]).length();
		if (d < slotRadius[s] && d / slotRadius[s] < best)
		{
			best = d / slotRadius[s];
			hovered = s;
		}
	}

	auto occupantOf = [&](int slot) -> int
	{
		for (int i = 0; i < InventorySize; i++)
		{
			if (inv.bHas[i] && !Game::instance.dualWield.IsOffWeapon(inv.weapons[i]))
			{
				auto it = slotOf.find(inv.keys[i]);
				if (it != slotOf.end() && it->second == slot)
				{
					return i;
				}
			}
		}
		return -1;
	};

	const bool bHandEmpty = bUnarmed || !bHasCurrent;

	// Dual wielding with the off-hand gun's magazine out: a grip with the empty gun hand at the pouch (palm or wrist)
	// is the reload, even if the wrist is also inside a hip holster
	bool bPouchReload = false;
	if (bHandEmpty && Game::instance.dualWield.WantsPouchGrab())
	{
		const Vector3 palm = Game::instance.manualReload.GetGunHandGrabPoint(vr->GetControllerTransform(gunRole, true));
		bPouchReload = Game::instance.manualReload.IsNearPouch(handPos, ManualReloadHandler::OffGunPouchReach)
			|| Game::instance.manualReload.IsNearPouch(palm, ManualReloadHandler::OffGunPouchReach);
	}

	// ---- Gun hand grip ----
	const HandInputs::Hand& gunHand = Game::instance.hands.Get(gunRole);
	const HandInputs::Hand& offHand = Game::instance.hands.Get(HandInputs::FreeHand());
	const bool bGripDown = gunHand.bGrip && gunHand.bGripChanged;
	const bool bGripUp = !gunHand.bGrip && gunHand.bGripChanged;

	// Reaching down for a weapon on the floor can pass through a hip holster: with an empty hand,
	// a weapon in reach wins over the holster
	bool bPickupFirst = false;
	if (bGripDown && bHandEmpty && bPhysical && hovered != NoSlot && !bPouchReload)
	{
		HaloID nearby;
		bPickupFirst = FindPickupCandidate(handWorld, nearby) != nullptr;
	}

	if (bGripDown && bPouchReload)
	{
		// DualWield takes it from here
	}
	else if (bGripDown && hovered != NoSlot && inv.count > 0 && !bPickupFirst)
	{
		ResetGesture();
		const int occupant = occupantOf(hovered);
		const WeaponType currentType = bHasCurrent ? TypeOf(inv.weapons[inv.current]) : WeaponType::Unknown;

		if (!bHandEmpty)
		{
			if (occupant >= 0 && inv.keys[occupant] == currentKey)
			{
				// Back in its own holster
				bUnarmed = true;
				Pulse(0.06f, 80.0f, 0.6f);
			}
			else if (occupant >= 0)
			{
				// Swap: the gun in your hand needs a holster of its own first
				auto own = slotOf.find(currentKey);
				int ownSlot = own != slotOf.end() ? own->second : AssignSlot(currentKey, currentType);
				if (ownSlot == NoSlot)
				{
					Logger::log << "[Holsters] No holster for the gun in your hand - drop it first" << std::endl;
					Buzz();
				}
				else
				{
					StartDraw(inv, occupant, playerID, now);
					Pulse(0.05f, 120.0f, 0.6f);
					Pulse(0.05f, 120.0f, 0.6f, 0.1f);
				}
			}
			else if (SlotAccepts(hovered, currentType))
			{
				// Empty holster that fits: it lives here now
				slotOf[currentKey] = hovered;
				loggedNoSlot.erase(currentKey);
				bUnarmed = true;
				Pulse(0.06f, 80.0f, 0.6f);
			}
			else
			{
				// Wrong size holster
				Buzz();
			}
		}
		else if (occupant >= 0)
		{
			// Empty hand: draw whatever's in this holster
			bUnarmed = false;
			bDropTransition = false;
			if (inv.keys[occupant] != currentKey)
			{
				StartDraw(inv, occupant, playerID, now);
			}
			Pulse(0.05f, 120.0f, 0.7f);
		}
	}
	else if (bGripDown && (hovered == NoSlot || bPickupFirst) && bPhysical)
	{
		if (bHandEmpty)
		{
			// Dual wielding with this hand empty: a grip at the pouch is for reloading the off-hand gun
			if (!(Game::instance.dualWield.IsActive() && Game::instance.manualReload.IsNearPouch(handPos)))
			{
				TryPickup(player, playerID, inv, handWorld, now);
			}
		}
		else
		{
			// Start of a possible drop: hold until the tick, then let go
			bGripTracking = true;
			bDropArmed = false;
			bDropCancelled = offHand.bGrip;
			gripStart = now;
		}
	}

	if (bGripTracking)
	{
		if (offHand.bGrip || bHandEmpty || !bPhysical)
		{
			// Two handing, passing the gun to the other hand, reloading... - not a drop until the grip is let go
			bDropCancelled = true;
		}

		if (gunHand.bGrip)
		{
			if (!bDropArmed && !bDropCancelled && std::chrono::duration<float>(now - gripStart).count() >= c_DropHoldTime->Value())
			{
				bDropArmed = true;
				Pulse(0.015f, 200.0f, 0.35f); // tick: let go now to drop
			}
		}
		else
		{
			if (bGripUp && bDropArmed && !bDropCancelled && hovered == NoSlot && !offHand.bGrip)
			{
				TryDrop(player, playerID, inv, now);
			}
			ResetGesture();
		}
	}

	// ---- A drop that had to wait for the previous engine call ----
	if (bDropPending)
	{
		if (std::chrono::duration<float>(now - dropPendingSince).count() > 0.25f || bHandEmpty || !bPhysical)
		{
			bDropPending = false;
			Logger::log << "[PhysicalWeapons] Didn't drop: timed out waiting for the previous action" << std::endl;
			Buzz();
		}
		else if (CanCallEngine(now))
		{
			TryDrop(player, playerID, inv, now);
		}
	}

	// ---- Draws ----
	int switchWeapons = 0; // the normal switch button is replaced by the holsters
	if (drawTarget != 0xffffffff)
	{
		if (std::chrono::duration<float>(now - drawRequested).count() > 3.0f)
		{
			Logger::log << "[Holsters] Gave up switching weapon" << std::endl;
			drawTarget = 0xffffffff;
			drawSlot = -1;
			bDirectDraw = false;
		}
		else if (!bDirectDraw && inv.desired != drawSlot && std::chrono::duration<float>(now - lastSwitchPulse).count() > 0.3f)
		{
			// Fallback without player_set_desired_weapon: step Halo's chosen weapon along until it's the one we want
			switchWeapons = 127;
			lastSwitchPulse = now;
		}
	}

	// While your hand is empty but you still carry guns, Halo's "hold to swap" would drop the hidden one
	const bool bBlockPickup = bUnarmed && bHasCurrent && inv.count >= 2 && IsInteractingWithWeapon();
	SetControls(bUnarmed, switchWeapons, bBlockPickup);

	// ---- What you see ----
	const bool bModels = visuals.IsEnabled();
	const float toWorld = Game::instance.MetresToWorld(1.0f);
	const Vector3 camera = Helpers::GetCamera().position;

	visuals.BeginAnchor(WeaponVisuals::AnchorHead); // moved to this frame's head position just before drawing
	for (int s = 0; s < NumSlots; s++)
	{
		const int occupant = occupantOf(s);
		const bool bStowedHere = occupant >= 0 && (inv.keys[occupant] != currentKey || bHandEmpty);
		const bool bHip = s == HipLeft || s == HipRight;
		const bool bHovered = hovered == s;
		const Vector3 world = slotPos[s] * toWorld + camera;

		// Back holsters are reached over your shoulder: drawing them only gets in the way of your view
		if (!bHip && !c_ShowBack->Value())
		{
			continue;
		}

		if (bModels)
		{
			// Hips: hanging barrel down, top of the gun facing forward. Back: barrel down behind you, slanting
			// towards the middle of your back, top of the gun facing away from you. The grip sits on the holster.
			const float side = (s == HipLeft || s == BackLeft) ? 1.0f : -1.0f;
			Vector3 barrel = bHip ? (up * -0.95f + headForward * 0.25f) : (up * -0.9f - headLeft * (0.35f * side) - headForward * 0.1f);
			barrel.normalize();
			Vector3 top = bHip ? headForward : -headForward;
			top = top - barrel * top.dot(barrel);
			top.normalize();
			const Vector3 left = top.cross(barrel);
			Matrix3 rotation;
			rotation.setColumn(0, barrel);
			rotation.setColumn(1, left);
			rotation.setColumn(2, top);

			const WeaponVisuals::Mesh* mesh = nullptr;
			unsigned long colour = 0x8C968C;
			if (bStowedHere)
			{
				BaseDynamicObject* weapon = GetObjectChecked(inv.weapons[occupant]);
				if (weapon)
				{
					mesh = visuals.GetWeaponWorldModel(weapon->tagID);
					colour = WeaponVisuals::ColourFor(static_cast<int>(TypeOf(inv.weapons[occupant])));
				}
			}

			if (mesh)
			{
				// Textured; light blue and see-through while your hand is in the holster, so it never hides your hand
				if (bHovered)
				{
					visuals.DrawModel(*mesh, rotation, world, WeaponVisuals::HighlightColour, 150);
				}
				else
				{
					visuals.DrawModelTextured(*mesh, rotation, world, colour);
				}
				continue;
			}
			if (!bStowedHere)
			{
				// Empty: a faint ghost of a pistol on the hips (a rifle on the back) shows where a gun would go
				HaloID ghostTag;
				const WeaponVisuals::Mesh* ghost = nullptr;
				if (bHip ? visuals.FindWeaponTag("\\pistol\\pistol", ghostTag) : visuals.FindWeaponTag("\\assault rifle\\assault rifle", ghostTag))
				{
					ghost = visuals.GetWeaponWorldModel(ghostTag);
				}
				if (!ghost && bHasCurrent)
				{
					// A level without that gun: a ghost of the one in your hand instead
					BaseDynamicObject* held = GetObjectChecked(inv.weapons[inv.current]);
					ghost = held ? visuals.GetWeaponWorldModel(held->tagID) : nullptr;
				}
				if (ghost)
				{
					visuals.DrawModel(*ghost, rotation, world, WeaponVisuals::HighlightColour, bHovered ? 90 : 35);
				}
			}
			// With game models on, holsters are only ever shown as guns (no coloured circles)
			continue;
		}

		if (c_DebugDraw->Value())
		{
			const int alpha = bHovered ? 130 : (bStowedHere ? 70 : 25);
			const unsigned long colour = bHip ? D3DCOLOR_ARGB(alpha, 230, 230, 230) : D3DCOLOR_ARGB(alpha, 120, 90, 200);
			Vector3 facing = headPos - slotPos[s];
			if (facing.lengthSqr() < 1e-6f)
			{
				continue;
			}
			facing.normalize();
			Vector3 right = facing.cross(up);
			if (right.lengthSqr() < 1e-6f) right = Vector3(0.0f, 1.0f, 0.0f);
			right.normalize();
			Game::instance.inGameRenderer.DrawPolygon(world, facing, right.cross(facing), bStowedHere ? 6 : 12, Game::instance.MetresToWorld(slotRadius[s]), colour, false, 1.0f);
		}
	}

	visuals.EndAnchor();

	// The weapon an empty hand would grab: light blue ghost over it (or a ring without models)
	if (bPhysical && bHandEmpty && (bModels || c_DebugDraw->Value()))   // (the ring is only drawn without game models)
	{
		if (--framesUntilCandidateScan <= 0)
		{
			framesUntilCandidateScan = 5;
			FindPickupCandidate(handWorld, candidateID);
		}
		BaseDynamicObject* candidate = GetObjectChecked(candidateID);
		if (candidate && WeaponHusks::IsLooseWeapon(candidate))
		{
			const WeaponVisuals::Mesh* mesh = bModels ? visuals.GetWeaponWorldModel(candidate->tagID) : nullptr;
			Vector3 forward = candidate->facingDir;
			Vector3 top = candidate->upDirection;
			if (mesh && forward.lengthSqr() > 1e-6f && top.lengthSqr() > 1e-6f)
			{
				forward.normalize();
				top = top - forward * top.dot(forward);
				top.normalize();
				Matrix3 rotation;
				rotation.setColumn(0, forward);
				rotation.setColumn(1, top.cross(forward));
				rotation.setColumn(2, top);
				// Orange-red instead of light blue when you can't carry another (drop or swap one first)
				const bool bFull = inv.count >= MaxWeapons();
				visuals.DrawModel(*mesh, rotation, candidate->position, bFull ? WeaponVisuals::FullHighlightColour : WeaponVisuals::HighlightColour, 110, 1.04f);
			}
			else if (!bModels)
			{
				const Vector3 headWorld = headPos * toWorld + camera;
				Vector3 facing = headWorld - candidate->centre;
				if (facing.lengthSqr() > 1e-6f)
				{
					facing.normalize();
					Vector3 right = facing.cross(up);
					if (right.lengthSqr() < 1e-6f) right = Vector3(0.0f, 1.0f, 0.0f);
					right.normalize();
					Game::instance.inGameRenderer.DrawPolygon(candidate->centre, facing, right.cross(facing), 16, Game::instance.MetresToWorld(0.12f), D3DCOLOR_ARGB(120, 90, 230, 120), false, 1.0f);
				}
			}
		}
	}
	else
	{
		candidateID = { 0xffff, 0xffff };
	}
}

bool HolsterHandler::IsOffhandOnForegrip() const
{
	if (!c_ForegripOnly || !c_ForegripOnly->Value())
	{
		return true;
	}

	// (Grabbing a slide/charging handle/magazine is handled before this: UpdateTwoHandedHold bails out while a reload
	// is using the off hand. Don't refuse near the parts here - the shotgun's pump IS its foregrip.)

	IVR* vr = Game::instance.GetVR();
	const Matrix4 gun = Game::instance.GetGunHandTransform();
	const Vector3 handPos = gun * Vector3(0.0f, 0.0f, 0.0f);
	Vector3 barrel = gun * Vector3(1.0f, 0.0f, 0.0f) - handPos;
	if (barrel.lengthSqr() < 1e-6f)
	{
		return false;
	}
	barrel.normalize();

	const Matrix4 offTransform = vr->GetControllerTransform(HandInputs::FreeHand(), true);
	const Vector3 palm = Game::instance.manualReload.GetOffhandGrabPoint(offTransform);

	// Along the gun, from just past your gun hand to the muzzle (the real model's length when we have it)
	float length = Game::instance.weaponVisuals.GetGunLength(WeaponVisuals::CurrentWeaponTag());
	if (length <= 0.0f)
	{
		length = 0.6f;
	}
	length = (std::max)(0.15f, length + 0.05f);

	const float along = (palm - handPos).dot(barrel);
	if (along < 0.04f || along > length)
	{
		return false;
	}
	const Vector3 closest = handPos + barrel * along;
	return (palm - closest).length() < c_ForegripRadius->Value();
}

// ---------------------------------------------------------------------------------------------
// Dual wielding helpers
// ---------------------------------------------------------------------------------------------

int HolsterHandler::SlotAt(const Vector3& handPosVR) const
{
	if (!IsEnabled())
	{
		return NoSlot;
	}

	IVR* vr = Game::instance.GetVR();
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

	const WeaponVisuals::Zone zoneOf[NumSlots] = { WeaponVisuals::HipLeft, WeaponVisuals::HipRight, WeaponVisuals::BackLeft, WeaponVisuals::BackRight };
	int hovered = NoSlot;
	float best = 1e9f;
	for (int s = 0; s < NumSlots; s++)
	{
		const Vector3 o = c_Slots[s]->Value();
		const Vector3 slotPos = headPos + headForward * o.x + headLeft * o.y + up * o.z;
		const float radius = Game::instance.weaponVisuals.ZoneRadius(zoneOf[s]);
		const float d = (handPosVR - slotPos).length();
		if (radius > 0.0f && d < radius && d / radius < best)
		{
			best = d / radius;
			hovered = s;
		}
	}
	return hovered;
}

bool HolsterHandler::GetStowedWeapon(int slot, HaloID& out)
{
	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	Inventory inv;
	if (!player || !ReadInventory(player, inv))
	{
		return false;
	}
	for (int i = 0; i < InventorySize; i++)
	{
		if (!inv.bHas[i] || Game::instance.dualWield.IsOffWeapon(inv.weapons[i]))
		{
			continue;
		}
		if (i == inv.current && !bUnarmed)
		{
			continue; // in the gun hand
		}
		auto it = slotOf.find(inv.keys[i]);
		if (it != slotOf.end() && it->second == slot)
		{
			out = inv.weapons[i];
			return true;
		}
	}
	return false;
}

bool HolsterHandler::IsSlotFree(int slot)
{
	HaloID unused;
	if (GetStowedWeapon(slot, unused))
	{
		return false;
	}
	// A gun in hand still "owns" its holster; only count it as taken if a stowed gun sits there
	return true;
}

void HolsterHandler::StowInSlot(const HaloID& weapon, int slot)
{
	const uint32_t key = Key(weapon);
	// Anything else that thought it lived here moves out (it'll be given a free holster again)
	for (auto it = slotOf.begin(); it != slotOf.end();)
	{
		it = (it->second == slot && it->first != key) ? slotOf.erase(it) : std::next(it);
	}
	slotOf[key] = slot;
	loggedNoSlot.erase(key);
}

void HolsterHandler::ReleaseSlot(const HaloID& weapon)
{
	slotOf.erase(Key(weapon));
}

bool HolsterHandler::DrawToHand(const HaloID& weapon)
{
	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	HaloID playerID;
	Inventory inv;
	if (!player || !Helpers::GetLocalPlayerID(playerID) || !ReadInventory(player, inv))
	{
		return false;
	}
	const uint32_t key = Key(weapon);
	for (int i = 0; i < InventorySize; i++)
	{
		if (inv.bHas[i] && inv.keys[i] == key)
		{
			bUnarmed = false;
			bDropTransition = false;
			ResetGesture();
			if (inv.current != i)
			{
				StartDraw(inv, i, playerID, std::chrono::steady_clock::now());
			}
			return true;
		}
	}
	return false;
}
