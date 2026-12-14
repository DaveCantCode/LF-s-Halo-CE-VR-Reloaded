#pragma once
#include <unordered_map>
#include <cstdint>
#include <string>
#include <vector>
#include <chrono>
#include "Maths/Vectors.h"
#include "Maths/Matrices.h"
#include "Helpers/Objects.h"
#include "WeaponHandler.h"
#include "ReloadSounds.h"

class Config;
class BoolProperty;
class IntProperty;
class FloatProperty;
class Vector3Property;
class StringProperty;
struct Bone;
struct Transform;

// How a weapon gets reloaded by hand
enum class ManualReloadStyle
{
	None,          // Not handled (plasma weapons, needler, unknown) - game behaves normally
	MagAndRack,    // Detachable magazine + slide/charging handle/bolt that must be racked to chamber a round
	MagOnly,       // Detachable magazine/tube/canister, no chambering (rocket launcher, flamethrower, fuel rod)
	ShellsAndPump  // Load shells one at a time, pump to chamber, pump after every shot
};

// Everything the mod tracks per weapon that Halo itself has no concept of
struct ManualWeaponState
{
	uint32_t tagKey = 0;          // Which weapon tag this object was, so a reused object slot isn't mistaken for the old gun
	bool bMagInserted = true;
	bool bChambered = true;
	uint16_t lastSeenAmmo = 0;
	uint16_t lastReloadState = 0;
};

enum class OffhandState
{
	Empty,
	HoldingMag,
	HoldingShell,
	PullingMag, // Gripping the seated magazine, it comes out once you pull it far enough
	Racking,
	RackDone // Finished with whatever was in the hand, waiting for the grip to be released
};

class ManualReloadHandler
{
public:
	void RegisterConfig(Config& config);

	// Called from InputHandler every frame after the game controls have been written,
	// but before the two handed grip / swap hand logic runs
	// bPumpTrigger: the off hand's trigger is held (unlocks the shotgun pump, see ManualReloadPumpTriggerLock)
	void Update(bool bInVehicle, bool bReloadPressed, bool bReloadChanged, bool bGripPressed, bool bGripChanged, bool bPumpTrigger = false);

	// Return false to stop Halo starting its own reload on the player's weapon
	bool ShouldAllowGameReload(HaloID& weaponID, short magazineIndex);

	// True when the off hand grip is busy with a magazine/shell/slide, so two handed aiming shouldn't engage
	bool IsUsingOffhand() const;

	// True whenever manual reload has taken ownership of the off hand grip this press (blocks swap-weapon-hand)
	bool IsGripClaimed() const;

	// True while the off hand is close to the gun's magwell or slide/handle, so a grip there is never a hand swap
	bool IsOffhandNearGunParts() const { return IsEnabled() && bOffhandNearGunParts; }
	// Shotgun: the off hand is on (or holding) the pump - a squeeze there is for the pump, not a grenade
	bool IsOffhandOnPump() const { return IsEnabled() && bOffhandOnPump; }
	// Holding a shotgun: Chief's off hand should follow your real hand even in two handed aim, instead of the
	// animation's hand (Halo's fire animation pumps the shotgun with it, which you now do yourself)
	bool WantsRealOffhand() const;

	// True while the held gun is half way through a reload (mag out, or a new mag in but not racked yet),
	// so the gun never jumps to the other hand in the middle of it
	bool IsReloadInProgress() const;

	// True for a moment after the off hand let go of a mag/shell/slide (blocks swap-weapon-hand only)
	bool WasOffhandJustBusy() const;

	// For logging: 0 Empty, 1 HoldingMag, 2 HoldingShell, 3 PullingMag, 4 Racking, 5 RackDone
	int GetOffhandStateForLog() const { return static_cast<int>(offhandState); }

	// Dual wielding: the same rules for a gun that isn't Halo's current weapon
	bool CanWeaponFire(const HaloID& weaponID);
	void NoteWeaponFired(const HaloID& weaponID);
	bool EjectMagazine(const HaloID& weaponID, bool bOffHand);

	// Dual wielding: reloading the off-hand gun with your other (empty) hand, same rules as the gun in Halo's hand
	struct OffGunReload
	{
		ManualReloadStyle style = ManualReloadStyle::None;
		bool bMagInserted = true;
		bool bChambered = true;
		bool bHasRack = false;
		bool bPullByHand = false;    // the seated magazine can be grabbed and pulled out
		bool bSpringForward = true;
		uint16_t ammo = 0;
		uint16_t reserve = 0;
		float rackTravel = 0.05f;    // metres
		float grabDistance = 0.09f;  // metres
		float pullDistance = 0.06f;  // metres to pull a gripped magazine out
		Vector3 insertLocal;         // magwell, (forward, left, up) metres from the grip, for a gun held in the RIGHT hand
		Vector3 rackLocal;           // slide/handle, same
		std::string magBones;        // bone name parts of the magazine (comma separated)
		std::string rackBones;       // bone name parts of the slide/handle
	};
	bool GetOffGunReload(const HaloID& weaponID, OffGunReload& out);
	bool IsNearPouch(const Vector3& handPosVR, float radiusScale = 1.0f) const;   // this frame's pouches
	// How much further than the pouch radius the empty gun hand may be when fetching a magazine for the off-hand gun
	// (you reach across your body with the "wrong" hand, so it's more forgiving)
	static constexpr float OffGunPouchReach = 1.5f;
	bool TakeMagFromPouch(const HaloID& weaponID);      // false (empty pouch) if no reserve ammo
	int PullMagazine(const HaloID& weaponID);           // seated mag out by hand: its rounds (-1 = couldn't)
	void ReturnHeldMagazine(const HaloID& weaponID, int rounds); // let go of a pulled mag: rounds back to reserve
	bool InsertMagazine(const HaloID& weaponID, int heldRounds); // heldRounds -1 = fresh mag from the pouch
	bool RackWeapon(const HaloID& weaponID);
	static bool BoneNameMatches(const char* boneName, const std::string& csvNeedles) { return NameMatches(boneName, csvNeedles); }

	// The off hand's palm (controllers track from the wrist)
	Vector3 GetOffhandGrabPoint(const Matrix4& offTransform) const;
	// The same point for the other (gun) hand: the off hand's palm offset mirrored left/right
	Vector3 GetGunHandGrabPoint(const Matrix4& gunTransform) const;
	bool HasPalm() const { return bPalmValid; }

	// Map loaded or reverted: object IDs and tag IDs are no longer meaningful
	void OnMapLoaded();

	bool IsEnabled() const;

	// ---- View model (phase two visuals) ----
	// Called from WeaponHandler::UpdateCache when the first person model changes, finds the magazine and slide/pump bones
	void OnViewModelCached(Bone* bones, int numBones, int gunIndex, int leftWristIndex, int rightWristIndex, int displayIndex);
	// Called from WeaponHandler::UpdateViewModel for every bone, right after its world transform is calculated
	void ApplyViewModelBone(int boneIndex, Transform* realTransforms, Transform* outBoneTransforms, int gunIndex, int leftWristIndex, int rightWristIndex);
	// Called by WeaponHandler with the off hand controller transform (VR metres) before it places the off hand wrist,
	// so the visible hand can be pinned to a slide/charging handle while you work it
	void AdjustOffhandTransform(Matrix4& controllerTransform) const;

protected:
	struct WeaponSpec
	{
		ManualReloadStyle style = ManualReloadStyle::None;
		IntProperty* capacity = nullptr;
		Vector3Property* insertPoint = nullptr; // magwell / loading port, gun space (forward, left, up)
		Vector3Property* rackPoint = nullptr;   // slide / charging handle / bolt / pump, gun space
		Vector3Property* heldOffset = nullptr;  // where the magazine model sits relative to your off hand
		float rackTravel = 0.06f;               // metres the off hand must pull back along the gun
		Vector3Property* insertNudge = nullptr; // adjusts the model-based magwell point
		Vector3Property* rackNudge = nullptr;   // adjusts the model-based slide/handle point
		BoolProperty* pullByHand = nullptr;     // magazine can be grabbed and pulled out
		StringProperty* magBoneNames = nullptr; // parts of the first person model's bone names that are its magazine/tube/shell
		StringProperty* rackBoneNames = nullptr; // parts of bone names that are its slide/charging handle/bolt/pump
		float pullDistance = -1.0f;             // metres to pull a gripped magazine out (-1 = ManualReloadPullDistance, 0 = comes out as soon as you grab it)
	};

	const WeaponSpec& GetSpec(WeaponType type) const;
	WeaponType GetWeaponTypeFromObject(BaseDynamicObject* weaponObject);
	ManualWeaponState& GetState(HaloID& weaponID, struct Weapon& weapon, uint32_t tagKey);
	bool GetWeaponAndState(const HaloID& weaponID, struct WeaponDynamicObject*& outObject, struct Weapon*& outWeapon, ManualWeaponState*& outState, WeaponType& outType);
	uint16_t GetCapacity(const WeaponSpec& spec) const;
	Vector3 MirrorForHand(const Vector3& v) const;
	bool IsLookingAtVehicleOrDevice() const;

	void SetFireAndReloadControls(bool bBlockFire, bool bBlockReload);
	void Pulse(bool bDominant, float duration, float frequency, float amplitude, float delay = 0.0f) const;
	void DrawMarker(const Vector3& vrPos, const Vector3& headPos, float radius, unsigned long colour) const;
	Vector3 ToWorld(const Vector3& vrPos) const;

	void ResetOffhand();

	static bool NameMatches(const char* boneName, const std::string& csvNeedles);
	static void TransformToMatrix(const Transform& in, Matrix4& out);
	static void MatrixToTransform(const Matrix4& in, Transform& out);

	std::unordered_map<uint32_t, ManualWeaponState> weaponStates;
	std::unordered_map<uint32_t, WeaponType> tagTypeCache;

	OffhandState offhandState = OffhandState::Empty;
	float rackStart = 0.0f;
	float rackMaxPull = 0.0f;
	bool bLastTwoHandAim = false;
	WeaponType offhandWeaponType = WeaponType::Unknown;
	bool bWasFirePressed = false;
	bool bSuppressSwapThisFrame = false; // grip release frame after a reload action
	bool bReloadInProgress = false;      // worked out each frame in Update()
	std::chrono::steady_clock::time_point lastOffhandBusy; // last frame the off hand held a mag/shell/slide

	// A magazine taken out of the gun by hand keeps its rounds: -1 = fresh mag from the pouch
	bool bOffhandNearGunParts = false;
	bool bOffhandOnPump = false;
	// How much of the shotgun pump's travel (8 cm) a pull back must cover to count
	static constexpr float PumpPullFraction = 0.5f; // 4 cm back...
	static constexpr float PumpReturn = 0.02f;      // ...then 2 cm forward again
	int pumpLogs = 0;
	// Shotgun reminders (the gun is otherwise left un-outlined): the pump lights up for a moment when you pull the
	// trigger with nothing chambered, and after loading a shell into an empty gun until you pump it
	std::chrono::steady_clock::time_point pumpReminderUntil;
	bool bPumpAfterEmpty = false;
	// Halo's own fire animation slides the pump back and forth by itself. The pump is pinned to its forward stop
	// instead (the most forward it's been seen relative to the gun, along the barrel), so only your hand moves it.
	bool bPumpRestValid = false;
	float pumpRestAlong = 0.0f; // play test log lines for pump grabs/pumps (a few per level)
	int heldMagRounds = -1;
	bool bHeldMagLeftWell = false;   // must move the pulled mag away before it can go back in
	Vector3 pullStartLocal;          // off hand position in gun space when the mag was gripped

	// Grab points taken from the gun model itself (gun space, metres), captured while posing the view model
	Vector3 modelInsertLocal;
	Vector3 modelRackLocal;
	bool bModelInsertValid = false;
	bool bModelRackValid = false;
	// The needler's "magazine" part is one of its needles, and Halo's own ammunition animation sinks the needles into
	// the gun as it empties. So its magwell point is only taken from the model while it's full, and that spot is kept
	// (across weapon swaps) for when the crystals are out.
	bool bNeedlerHeld = false;
	bool bCaptureInsertPoint = true;
	bool bNeedlerInsertValid = false;
	bool bNeedlerInsertLeftHanded = false;
	Vector3 needlerInsertLocal;
	int needlerGripLogs = 0;
	// The needler's crystals aren't one part: they're 16 needle bones (needle01-16, number 13 is named 'eneedle13'),
	// all on the body. Before, only the first match (eneedle13) counted as the magazine, so a single stray needle was
	// what got held, hidden and outlined. Now they're all one magazine. Other guns: just magBoneIndex.
	std::vector<int> magGroup;          // magBoneIndex first, then the rest in bone order (needler only)
	std::vector<Matrix4> magGroupFull;  // each relative to the gun hand controller (world units), seen while full
	bool bMagGroupFullValid = false;
	Matrix4 magGroupHeld;               // this frame: held needle = magGroupHeld * its relative transform
	bool bMagGroupHeldValid = false;
	Vector3 magGroupSum;
	int magGroupCount = 0;
	int MagGroupSlot(int boneIndex) const;

	// The visible off hand's palm, relative to the off hand controller (so it can be used without a frame of lag)
	int palmBoneIndex = -1;
	Vector3 palmLocal;
	bool bPalmValid = false;
	int palmRole = -1; // the controller (ControllerRole) palmLocal was measured on

	ReloadSounds sounds;
	void PlaySound(ReloadSound sound, WeaponType weapon);

	WeaponSpec specs[12];
	WeaponSpec noSpec;

	// What the view model should look like this frame, written by Update() and read while posing bones
	struct VisualState
	{
		bool bActive = false;
		ManualReloadStyle style = ManualReloadStyle::None;
		bool bMagInserted = true;
		bool bHoldingMag = false;
		bool bHoldingShell = false;
		float rackPull = 0.0f;      // metres the slide/pump is pulled back
		Vector3 heldOffset;         // metres, off hand controller space
		Vector3 barrelForward = Vector3(1.0f, 0.0f, 0.0f); // down the barrel (VR and world share axes)
		bool bSnapHand = false;     // pin the visible off hand's palm to handTarget
		Vector3 handTarget;         // VR metres
		bool bCurlFingers = false;  // off hand is gripping something
	} visual;

	// Slide/charging handle springing forward on its own after a full pull
	bool bSpringing = false;
	float springTravel = 0.0f;
	std::chrono::steady_clock::time_point springStart;

	// Finger curl: copy the gun hand's grip pose onto the off hand
	std::vector<int> boneParents;
	std::vector<int> leftToRightFinger;      // per bone: matching right hand finger bone, or -1
	std::vector<int> isRightFinger;          // per bone: 1 if it's a right hand finger bone
	std::vector<Matrix4> rightFingerLocal;   // last seen local rotation of each right finger bone
	std::vector<char> rightFingerLocalValid;

	int magBoneIndex = -1;
	int viewGunBoneIndex = -1;
	// The shotgun's shell ('frame bullet'): at rest it sits in the loading port on top of the receiver, so that's
	// where shells go in (the configured port offset was under the gun, by the trigger)
	int shellPortBoneIndex = -1;

	// Belt pouches (VR space), refreshed every frame by UpdatePouches()
	void UpdatePouches(bool bHolding);
	Vector3 pouchPositions[2];
	float pouchRadii[2] = { 0.0f, 0.0f };
	int nearPouch = -1;
	int rackBoneIndex = -1;

	BoolProperty* c_Enabled = nullptr;
	BoolProperty* c_KeepPartialMags = nullptr;
	BoolProperty* c_RackEjectsLiveRound = nullptr;
	BoolProperty* c_PumpTriggerLock = nullptr;
	BoolProperty* c_DebugDraw = nullptr;
	BoolProperty* c_AnimateViewModel = nullptr;
	StringProperty* c_ExtraMagBoneNames = nullptr;
	StringProperty* c_ExtraRackBoneNames = nullptr;
	Vector3Property* c_PouchLeft = nullptr;
	Vector3Property* c_PouchRight = nullptr;
	FloatProperty* c_PouchDistance = nullptr;
	FloatProperty* c_GrabDistance = nullptr;
	FloatProperty* c_RackTravelScale = nullptr;
	BoolProperty* c_NoSwapMidReload = nullptr;
	BoolProperty* c_UseModelPoints = nullptr;
	BoolProperty* c_HandSnap = nullptr;
	BoolProperty* c_FingerCurl = nullptr;
	IntProperty* c_FingerMirrorAxis = nullptr;
	BoolProperty* c_SpringForward = nullptr;
	FloatProperty* c_PullDistance = nullptr;
	BoolProperty* c_Sounds = nullptr;
	FloatProperty* c_SoundVolume = nullptr;
};
