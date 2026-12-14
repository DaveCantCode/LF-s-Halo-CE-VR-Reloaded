#pragma once
#include <vector>
#include <string>
#include <cstdint>
#include <chrono>
#include "Maths/Vectors.h"
#include "Maths/Matrices.h"
#include "Helpers/Objects.h"
#include "Helpers/Maths.h"

// The off-hand gun as a real first person gun: Halo's own first person animations for it (idle, fire, ready), played
// by the mod, posed the same way the mod poses Halo's main gun (arms hidden, gun hand's wrist on the controller,
// mirrored for a left hand exactly like left handed mode), and drawn with its first person model and Chief's hands.
//
// Animation data (checked on bloodgulch, all four dual wieldable guns): weapon tag +0x46C references the first person
// animations ('antr'). antr: nodes +0x68 (64 bytes: name, sibling +0x20, child +0x22, parent +0x24; parents come
// before children), animations +0x74 (0xB4 bytes each), first person weapons +0x48 -> element +0x10 = slot -> animation
// index (0 idle, 2 fire-1, 10 ready). Animation: frames +0x22, frame size +0x24, nodes +0x2C, translation / rotation /
// scale flag bits (2 x uint32 each) at +0x5C / +0x6C / +0x7C, compressed offset +0x88 (must be 0), default data
// +0x8C and frame data +0xA0 (tag data references: size first, pointer at +0x0C). Each frame (and the default data,
// for the parts that aren't animated) is node by node: rotation (4 x int16, /32767), translation (3 floats), scale.
class OffhandViewModel
{
public:
	enum Slot { SlotIdle = 0, SlotFire = 2, SlotReady = 10 };

	// Loads this weapon's first person animations and muzzle. False = not possible (fall back to the plain model).
	bool SetWeapon(const HaloID& weaponTag);
	void Clear();
	bool HasWeapon() const { return bLoaded; }

	// Fire / ready play once, then it goes back to idle
	void Play(int slot);

	// This frame's pose on the off hand (VR render pose). False = can't (3DOF aiming, nothing loaded).
	bool Update();
	bool IsPosed() const { return bPosed; }

	const std::vector<std::string>& BoneNames() const { return names; }
	const std::vector<Transform>& BoneWorld() const { return world; }
	int Anchor() const { return anchor; }
	const Matrix4& AnchorTransform() const { return anchorTransform; }

	// Where shots leave the gun and which way they go (world), like the main gun's fire offset / rotation
	bool GetAim(Vector3& muzzleWorld, Vector3& direction) const;
	// First gun bone whose name matches (comma separated parts): its origin, world
	bool GetBoneWorld(const std::string& csvNeedles, Vector3& outWorld) const;

protected:
	struct Animation
	{
		bool bValid = false;
		int frames = 0;
		int frameSize = 0;
		std::vector<uint8_t> frameData;
		std::vector<uint8_t> defaultData;
		// Per node: byte offset of its rotation / translation / scale inside a frame (animated) or the default data
		std::vector<int> rotation, translation, scale;
		std::vector<bool> rotationAnimated, translationAnimated, scaleAnimated;
	};

	bool LoadAnimation(const uint8_t* animation, Animation& out) const;
	void Sample(const Animation& animation, float frame, bool bLoop, std::vector<TransformQuat>& out) const;
	Matrix4 OffHandTransform(const Vector3& cameraPos);

	bool bLoaded = false;
	bool bPosed = false;
	HaloID weapon = { 0xffff, 0xffff };

	std::vector<std::string> names;
	std::vector<int> parents;
	int gunIndex = -1;
	int rightWrist = -1;
	int leftWrist = -1;
	Animation idle, fire, ready;

	// Muzzle ("primary trigger" marker of the first person model), in gun bone space
	Vector3 cookedFireOffset;
	Matrix3 cookedFireRotation;
	Matrix3 fireRotation; // last frame's, like the main gun (used to line the barrel up with your aim)

	// Playback: current animation and the one fading out
	int currentSlot = SlotIdle;
	float currentTime = 0.0f;
	int previousSlot = SlotIdle;
	float previousTime = 0.0f;
	float fade = 1.0f; // 0 -> 1 over FadeSeconds
	std::chrono::steady_clock::time_point lastUpdate;
	bool bHaveLastUpdate = false;

	// Off hand aim smoothing (same setting as the main gun)
	Vector3 smoothedDirection; // a direction (not a point), so walking doesn't drag the aim and snap turns can rotate it
	bool bHaveSmoothed = false;
	float lastYawOffset = 0.0f;

	std::vector<Transform> world;
	int anchor = 0;
	Matrix4 anchorTransform;
	Vector3 muzzle;
	Vector3 aimDirection;
};
