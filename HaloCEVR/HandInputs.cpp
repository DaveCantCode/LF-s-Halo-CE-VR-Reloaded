#include "HandInputs.h"
#include "Game.h"
#include "Logger.h"
#include "Helpers/Objects.h"
#include <iomanip>
#include <cstring>

void HandInputs::Register(IVR* vr)
{
	gripLeft = vr->RegisterBoolInput("default", "HandGripLeft");
	gripRight = vr->RegisterBoolInput("default", "HandGripRight");
	triggerLeft = vr->RegisterBoolInput("default", "HandTriggerLeft");
	triggerRight = vr->RegisterBoolInput("default", "HandTriggerRight");
	bRegistered = true;
}

ControllerRole HandInputs::GunHand()
{
	return Game::instance.bLeftHanded ? ControllerRole::Left : ControllerRole::Right;
}

ControllerRole HandInputs::FreeHand()
{
	return Game::instance.bLeftHanded ? ControllerRole::Right : ControllerRole::Left;
}

void HandInputs::Update(IVR* vr)
{
	if (!bRegistered)
	{
		return;
	}

	left.bGrip = vr->GetBoolInput(gripLeft, left.bGripChanged);
	right.bGrip = vr->GetBoolInput(gripRight, right.bGripChanged);
	left.bTrigger = vr->GetBoolInput(triggerLeft, left.bTriggerChanged);
	right.bTrigger = vr->GetBoolInput(triggerRight, right.bTriggerChanged);

	if (!bSeenInput && (left.bGrip || right.bGrip || left.bTrigger || right.bTrigger))
	{
		bSeenInput = true;
		Logger::log << "[Hands] Per-hand grip/trigger bindings are working" << std::endl;
	}

	ReconWeaponSlots();
}

// ---------------------------------------------------------------------------------------------
// Recon: find where the player unit keeps its weapon slots and current weapon index.
// Every time the held weapon changes, log every offset in the unit that contains that weapon's ID,
// plus a dump of the area we expect the inventory to be in. Switching back and forth between two
// weapons in game is enough to pin it down.
// ---------------------------------------------------------------------------------------------
void HandInputs::ReconWeaponSlots()
{
	if (reconLogsLeft <= 0)
	{
		return;
	}

	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	if (!player)
	{
		return;
	}

	const uint32_t key = (static_cast<uint32_t>(player->weapon.index) << 16) | player->weapon.id;
	if (key == lastWeaponKey)
	{
		return;
	}
	lastWeaponKey = key;
	reconLogsLeft--;

	const uint8_t* base = reinterpret_cast<const uint8_t*>(player);
	uint32_t weaponRaw;
	memcpy(&weaponRaw, &player->weapon, sizeof(weaponRaw));

	Logger::log << "[Recon] Held weapon now " << std::hex << weaponRaw << std::dec << " (index " << player->weapon.index << ")";
	if (player->weapon.id != 0xffff)
	{
		Logger::log << ", found at unit offsets:";
		for (int offset = 0x100; offset <= 0x400; offset += 2)
		{
			uint32_t value;
			memcpy(&value, base + offset, sizeof(value));
			if (value == weaponRaw)
			{
				Logger::log << " 0x" << std::hex << offset << std::dec;
			}
		}
	}
	Logger::log << std::endl;

	// The block before the grenade data (0x31C), where the weapon slots should live
	Logger::log << "[Recon] Unit 0x2E0-0x31F:";
	for (int offset = 0x2E0; offset < 0x320; offset += 4)
	{
		uint32_t value;
		memcpy(&value, base + offset, sizeof(value));
		Logger::log << " " << std::hex << std::setw(8) << std::setfill('0') << value;
	}
	Logger::log << std::dec << std::setfill(' ') << std::endl;
}
