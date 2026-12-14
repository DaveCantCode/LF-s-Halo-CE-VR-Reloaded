#pragma once
#include <cstdint>
#include "VR/IVR.h"

// Raw per-hand buttons and hand roles.
//
// The game actions (Fire, Zoom, TwoHandGrip...) are tied to a fixed hand. Physical interactions (holsters,
// dual wielding, either hand reloading) need to know what each hand's grip and trigger are doing regardless
// of which game action they're mapped to, so these read /actions/default/in/HandGrip{Left,Right} and
// HandTrigger{Left,Right} directly.
class HandInputs
{
public:
	struct Hand
	{
		bool bGrip = false;
		bool bGripChanged = false;
		bool bTrigger = false;
		bool bTriggerChanged = false;
	};

	void Register(IVR* vr);
	// Once per frame, after the VR input state has been updated
	void Update(IVR* vr);

	const Hand& Get(ControllerRole role) const { return role == ControllerRole::Left ? left : right; }

	// Which physical hand holds the gun / is free (today: fixed by the left handed setting)
	static ControllerRole GunHand();
	static ControllerRole FreeHand();

	// True once any raw hand button has been seen, i.e. the bindings for these actions are installed
	bool AreBindingsWorking() const { return bSeenInput; }

protected:
	void ReconWeaponSlots();

	InputBindingID gripLeft = 0;
	InputBindingID gripRight = 0;
	InputBindingID triggerLeft = 0;
	InputBindingID triggerRight = 0;
	bool bRegistered = false;

	Hand left;
	Hand right;
	bool bSeenInput = false;

	uint32_t lastWeaponKey = 0xffffffff;
	int reconLogsLeft = 40; // don't spam the log forever
};
