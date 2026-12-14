#include "OffhandViewModel.h"
#include "Game.h"
#include "Logger.h"
#include "Helpers/Assets.h"
#include "Helpers/Camera.h"
#include "Helpers/Maths.h"
#include "HandInputs.h"
#include <windows.h>
#include <cstring>
#include <cmath>
#include <algorithm>

static const uint32_t TagBase = 0x40440000;
static const uint32_t TagSpace = 0x1800000;
static const uint32_t FourCC_Animations = 0x616E7472; // 'antr'
static const uint32_t FourCC_Weapon = 0x77656170;     // 'weap'
static const uint32_t FourCC_Model = 0x6D6F6432;      // 'mod2'
static const float FramesPerSecond = 30.0f;           // Halo's tick rate, one animation frame per tick
static const float FadeSeconds = 0.1f;
static const int MaxBones = 64;

static bool InTagSpace(uint32_t address, uint32_t size)
{
	return address >= TagBase && size < TagSpace && address - TagBase <= TagSpace - size;
}

static __declspec(noinline) bool SafeCopy(void* destination, uint32_t address, uint32_t size)
{
	if (!InTagSpace(address, size))
	{
		return false;
	}
	__try
	{
		memcpy(destination, reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), size);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

template <typename T>
static T Read(uint32_t address)
{
	T value{};
	SafeCopy(&value, address, sizeof(T));
	return value;
}

// A tag's data, checked: right group, right ID
static uint32_t TagData(const HaloID& tag, uint32_t group)
{
	if (tag.id == 0xffff)
	{
		return 0;
	}
	const uint32_t tagArray = Read<uint32_t>(TagBase);
	const uint32_t count = Read<uint32_t>(TagBase + 0x0C);
	if (tag.index >= count || count > 65535)
	{
		return 0;
	}
	const uint32_t entry = tagArray + tag.index * 32;
	uint32_t wanted;
	memcpy(&wanted, &tag, sizeof(wanted));
	if (Read<uint32_t>(entry) != group || Read<uint32_t>(entry + 0x0C) != wanted)
	{
		return 0;
	}
	const uint32_t data = Read<uint32_t>(entry + 0x14);
	return InTagSpace(data, 0x80) ? data : 0;
}

void OffhandViewModel::Clear()
{
	bLoaded = false;
	bPosed = false;
	weapon = { 0xffff, 0xffff };
	names.clear();
	parents.clear();
	world.clear();
	idle = Animation();
	fire = Animation();
	ready = Animation();
	gunIndex = rightWrist = leftWrist = -1;
	fireRotation = Matrix3();
	currentSlot = previousSlot = SlotIdle;
	currentTime = previousTime = 0.0f;
	fade = 1.0f;
	bHaveLastUpdate = false;
	bHaveSmoothed = false;
}

bool OffhandViewModel::LoadAnimation(const uint8_t* raw, Animation& out) const
{
	out = Animation();
	uint16_t frames, frameSize, nodeCount;
	memcpy(&frames, raw + 0x22, 2);
	memcpy(&frameSize, raw + 0x24, 2);
	memcpy(&nodeCount, raw + 0x2C, 2);
	uint32_t flags[3][2], compressed, defaultSize, defaultPointer, frameDataSize, frameDataPointer;
	memcpy(flags[0], raw + 0x5C, 8); // translation
	memcpy(flags[1], raw + 0x6C, 8); // rotation
	memcpy(flags[2], raw + 0x7C, 8); // scale
	memcpy(&compressed, raw + 0x88, 4);
	memcpy(&defaultSize, raw + 0x8C, 4);
	memcpy(&defaultPointer, raw + 0x8C + 0x0C, 4);
	memcpy(&frameDataSize, raw + 0xA0, 4);
	memcpy(&frameDataPointer, raw + 0xA0 + 0x0C, 4);

	const int nodes = static_cast<int>(names.size());
	if (nodeCount != nodes || frames == 0 || frames > 2000 || compressed != 0)
	{
		return false;
	}
	auto isSet = [&](int kind, int node) { return ((node < 32 ? flags[kind][0] >> node : flags[kind][1] >> (node - 32)) & 1) != 0; };

	out.rotation.resize(nodes);
	out.translation.resize(nodes);
	out.scale.resize(nodes);
	out.rotationAnimated.resize(nodes);
	out.translationAnimated.resize(nodes);
	out.scaleAnimated.resize(nodes);
	int frameOffset = 0, defaultOffset = 0;
	for (int n = 0; n < nodes; n++)
	{
		out.rotationAnimated[n] = isSet(1, n);
		out.translationAnimated[n] = isSet(0, n);
		out.scaleAnimated[n] = isSet(2, n);
		int& rotationOffset = out.rotationAnimated[n] ? frameOffset : defaultOffset;
		out.rotation[n] = rotationOffset;
		rotationOffset += 8;
		int& translationOffset = out.translationAnimated[n] ? frameOffset : defaultOffset;
		out.translation[n] = translationOffset;
		translationOffset += 12;
		int& scaleOffset = out.scaleAnimated[n] ? frameOffset : defaultOffset;
		out.scale[n] = scaleOffset;
		scaleOffset += 4;
	}
	// The sizes have to add up exactly, or this isn't the layout we think it is
	if (frameOffset != frameSize || static_cast<uint32_t>(defaultOffset) != defaultSize
		|| frameDataSize < static_cast<uint32_t>(frames) * frameSize || frameDataSize > 4 * 1024 * 1024 || defaultSize > 64 * 1024)
	{
		return false;
	}
	out.frames = frames;
	out.frameSize = frameSize;
	out.frameData.resize(static_cast<size_t>(frames) * frameSize);
	out.defaultData.resize(defaultSize);
	if ((!out.frameData.empty() && !SafeCopy(out.frameData.data(), frameDataPointer, static_cast<uint32_t>(out.frameData.size())))
		|| (!out.defaultData.empty() && !SafeCopy(out.defaultData.data(), defaultPointer, defaultSize)))
	{
		return false;
	}
	out.bValid = true;
	return true;
}

bool OffhandViewModel::SetWeapon(const HaloID& weaponTag)
{
	Clear();
	auto fail = [&](const char* why)
	{
		Logger::log << "[OffhandViewModel] " << why << " (the off-hand gun is drawn without animations)" << std::endl;
		Clear();
		return false;
	};

	const uint32_t weaponData = TagData(weaponTag, FourCC_Weapon);
	if (!weaponData)
	{
		return fail("Couldn't read the weapon");
	}
	// First person model (+0x45C) and first person animations (+0x46C), tag references: group first, ID at +0x0C
	HaloID modelTag, animationTag;
	const uint32_t modelID = Read<uint32_t>(weaponData + 0x45C + 0x0C);
	const uint32_t animationID = Read<uint32_t>(weaponData + 0x46C + 0x0C);
	memcpy(&modelTag, &modelID, 4);
	memcpy(&animationTag, &animationID, 4);
	const uint32_t animations = TagData(animationTag, FourCC_Animations);
	const uint32_t model = TagData(modelTag, FourCC_Model);
	if (!animations || !model)
	{
		return fail("No first person animations or model");
	}

	// Nodes
	const uint32_t nodeCount = Read<uint32_t>(animations + 0x68);
	const uint32_t nodeArray = Read<uint32_t>(animations + 0x6C);
	if (nodeCount == 0 || nodeCount > MaxBones || !InTagSpace(nodeArray, nodeCount * 64))
	{
		return fail("Unexpected animation nodes");
	}
	for (uint32_t n = 0; n < nodeCount; n++)
	{
		char name[33] = {};
		SafeCopy(name, nodeArray + n * 64, 32);
		names.push_back(name);
		int16_t parent = Read<int16_t>(nodeArray + n * 64 + 0x24);
		if (n == 0 || parent < 0 || parent >= static_cast<int>(n))
		{
			parent = -1; // the root (its parent field is 0); anything pointing forward is treated as a root too
		}
		parents.push_back(parent);
	}
	for (size_t n = 0; n < names.size(); n++)
	{
		// Same rules the mod uses for Halo's own first person gun
		if (leftWrist < 0 && names[n].find("l wrist") != std::string::npos) leftWrist = static_cast<int>(n);
		else if (rightWrist < 0 && names[n].find("r wrist") != std::string::npos) rightWrist = static_cast<int>(n);
		else if (gunIndex < 0 && (names[n].find("gun") != std::string::npos || names[n].find("body") != std::string::npos)) gunIndex = static_cast<int>(n);
	}
	if (rightWrist < 0 || gunIndex < 0)
	{
		return fail("Couldn't find the gun hand's wrist or the gun in the animation");
	}

	// Slot -> animation index (first person weapons block, first entry)
	const uint32_t weaponsCount = Read<uint32_t>(animations + 0x48);
	const uint32_t weaponsBlock = Read<uint32_t>(animations + 0x4C);
	const uint32_t slotCount = weaponsCount >= 1 ? Read<uint32_t>(weaponsBlock + 0x10) : 0;
	const uint32_t slotArray = weaponsCount >= 1 ? Read<uint32_t>(weaponsBlock + 0x14) : 0;
	const uint32_t animationCount = Read<uint32_t>(animations + 0x74);
	const uint32_t animationArray = Read<uint32_t>(animations + 0x78);
	if (slotCount == 0 || slotCount > 64 || !InTagSpace(slotArray, slotCount * 2) || animationCount == 0 || animationCount > 512
		|| !InTagSpace(animationArray, animationCount * 0xB4))
	{
		return fail("Unexpected first person animation list");
	}
	auto load = [&](int slot, Animation& out)
	{
		if (static_cast<uint32_t>(slot) >= slotCount)
		{
			return;
		}
		const int16_t index = Read<int16_t>(slotArray + slot * 2);
		if (index < 0 || static_cast<uint32_t>(index) >= animationCount)
		{
			return;
		}
		uint8_t raw[0xB4];
		if (SafeCopy(raw, animationArray + index * 0xB4, sizeof(raw)) && !LoadAnimation(raw, out))
		{
			char name[33] = {};
			memcpy(name, raw, 32);
			Logger::log << "[OffhandViewModel] Animation \"" << name << "\" isn't in the expected format, skipped" << std::endl;
		}
	};
	load(SlotIdle, idle);
	load(SlotFire, fire);
	load(SlotReady, ready);
	if (!idle.bValid)
	{
		return fail("No usable idle animation");
	}

	// Muzzle: the first person model's "primary trigger" marker (markers +0xAC: 64 bytes, name first, instances
	// at +0x34: 32 bytes, translation +0x04, rotation quaternion +0x10), like the mod finds it for the main gun
	cookedFireOffset = Vector3();
	cookedFireRotation = Matrix3();
	const uint32_t markerCount = Read<uint32_t>(model + 0xAC);
	const uint32_t markers = Read<uint32_t>(model + 0xB0);
	if (markerCount < 256 && InTagSpace(markers, markerCount * 64))
	{
		for (uint32_t m = 0; m < markerCount; m++)
		{
			char name[33] = {};
			SafeCopy(name, markers + m * 64, 32);
			if (strstr(name, "primary trigger") && Read<uint32_t>(markers + m * 64 + 0x34) > 0)
			{
				const uint32_t instance = Read<uint32_t>(markers + m * 64 + 0x38);
				Vector4 rotation;
				SafeCopy(&cookedFireOffset, instance + 0x04, 12);
				SafeCopy(&rotation, instance + 0x10, 16);
				Transform t;
				Helpers::MakeTransformFromQuat(&rotation, &t);
				for (int k = 0; k < 9; k++)
				{
					const_cast<float*>(cookedFireRotation.get())[k] = t.rotation[k];
				}
				break;
			}
		}
	}

	weapon = weaponTag;
	bLoaded = true;
	world.resize(names.size());
	Logger::log << "[OffhandViewModel] Loaded " << names.size() << " bones, idle " << idle.frames << " / fire " << fire.frames << " / ready " << ready.frames << " frames" << std::endl;
	return true;
}

void OffhandViewModel::Play(int slot)
{
	const Animation* animation = slot == SlotFire ? &fire : slot == SlotReady ? &ready : &idle;
	if (!bLoaded || !animation->bValid)
	{
		return;
	}
	// Re-firing restarts the fire animation straight away (no fade from itself), anything else fades over
	if (!(slot == SlotFire && currentSlot == SlotFire))
	{
		previousSlot = currentSlot;
		previousTime = currentTime;
		fade = 0.0f;
	}
	currentSlot = slot;
	currentTime = 0.0f;
}

void OffhandViewModel::Sample(const Animation& animation, float frame, bool bLoop, std::vector<TransformQuat>& out) const
{
	const int nodes = static_cast<int>(names.size());
	out.resize(nodes);
	const int frames = animation.frames;
	if (bLoop)
	{
		frame = fmodf(frame, static_cast<float>(frames));
		if (frame < 0.0f) frame += frames;
	}
	else
	{
		frame = (std::max)(0.0f, (std::min)(frame, static_cast<float>(frames - 1)));
	}
	const int f0 = (std::min)(static_cast<int>(frame), frames - 1);
	const int f1 = bLoop ? (f0 + 1) % frames : (std::min)(f0 + 1, frames - 1);
	const float t = frame - f0;
	const uint8_t* a = animation.frameData.data() + static_cast<size_t>(f0) * animation.frameSize;
	const uint8_t* b = animation.frameData.data() + static_cast<size_t>(f1) * animation.frameSize;
	const uint8_t* d = animation.defaultData.data();

	auto quat = [](const uint8_t* p)
	{
		int16_t q[4];
		memcpy(q, p, 8);
		return Vector4(q[0] / 32767.0f, q[1] / 32767.0f, q[2] / 32767.0f, q[3] / 32767.0f);
	};
	for (int n = 0; n < nodes; n++)
	{
		TransformQuat& o = out[n];
		if (animation.rotationAnimated[n])
		{
			Vector4 q0 = quat(a + animation.rotation[n]);
			Vector4 q1 = quat(b + animation.rotation[n]);
			if (q0.x * q1.x + q0.y * q1.y + q0.z * q1.z + q0.w * q1.w < 0.0f)
			{
				q1 = Vector4(-q1.x, -q1.y, -q1.z, -q1.w);
			}
			o.rotation = Vector4(q0.x + (q1.x - q0.x) * t, q0.y + (q1.y - q0.y) * t, q0.z + (q1.z - q0.z) * t, q0.w + (q1.w - q0.w) * t);
		}
		else
		{
			o.rotation = quat(d + animation.rotation[n]);
		}
		if (animation.translationAnimated[n])
		{
			Vector3 p0, p1;
			memcpy(&p0, a + animation.translation[n], 12);
			memcpy(&p1, b + animation.translation[n], 12);
			o.translation = p0 + (p1 - p0) * t;
		}
		else
		{
			memcpy(&o.translation, d + animation.translation[n], 12);
		}
		if (animation.scaleAnimated[n])
		{
			float s0, s1;
			memcpy(&s0, a + animation.scale[n], 4);
			memcpy(&s1, b + animation.scale[n], 4);
			o.scale = s0 + (s1 - s0) * t;
		}
		else
		{
			memcpy(&o.scale, d + animation.scale[n], 4);
		}
	}
}

Matrix4 OffhandViewModel::OffHandTransform(const Vector3& cameraPos)
{
	// The main gun's hand transform (WeaponHandler::GetDominantHandTransform + CalculateHandTransform), for the off
	// controller: aim along the controller's pointing direction, Halo's axes, minus the gun's own barrel offset
	IVR* vr = Game::instance.GetVR();
	const ControllerRole role = HandInputs::FreeHand();
	Matrix4 controller = vr->GetControllerTransform(role, true);
	const Vector3 position = controller * Vector3(0.0f, 0.0f, 0.0f);

	Vector3 direction;
	if (vr->TryGetControllerFacing(role, direction) && direction.lengthSqr() > 1e-8f)
	{
		direction.normalize();

		// Snap turns rotate the whole world: turn the smoothed direction with it (like the main gun) so the gun
		// doesn't swing round after every snap
		const float yawOffset = vr->GetYawOffset();
		if (bHaveSmoothed)
		{
			Helpers::RotateForSnapTurn(smoothedDirection, yawOffset - lastYawOffset, Game::instance.c_SnapTurnAmount->Value());
		}
		lastYawOffset = yawOffset;

		// Same smoothing as the main gun (unzoomed setting)
		const float amount = (std::max)(0.0f, (std::min)(Game::instance.c_WeaponSmoothingAmountNoZoom->Value(), 2.0f));
		if (!bHaveSmoothed || amount == 0.0f)
		{
			smoothedDirection = direction;
			bHaveSmoothed = true;
		}
		else
		{
			const float h = 90.0f * log2f(1.0f - expf(amount * (-20.0f / 9.0f)));
			const float t = 1.0f - powf(2.0f, Game::instance.lastDeltaTime * h);
			smoothedDirection = Helpers::Lerp(smoothedDirection, direction, t);
			if (smoothedDirection.lengthSqr() < 1e-8f)
			{
				smoothedDirection = direction;
			}
		}
		const Vector3 smoothedTarget = position + smoothedDirection;

		Vector3 up = controller.getForwardAxis();
		if (up.dot(direction) == 1.0f)
		{
			up += controller.getUpAxis() * 0.001f;
		}
		controller.lookAt(smoothedTarget, up);
		controller.translate(-position);
		controller.rotate(-90.0f, controller.getUpAxis());
		controller.rotate(-90.0f, controller.getLeftAxis());
		controller.translate(position);

		Matrix4 fireRotation4;
		for (int i = 0; i < 3; i++)
		{
			fireRotation4.setColumn(i, fireRotation.getColumn(i));
		}
		controller *= fireRotation4.invertAffine();
	}

	// Into the world (metres -> world units, around the camera)
	Vector3 translation = controller * Vector3(0.0f, 0.0f, 0.0f);
	controller.translate(-translation);
	translation *= Game::instance.MetresToWorld(1.0f);
	translation += cameraPos;
	controller.translate(translation);
	return controller;
}

bool OffhandViewModel::Update()
{
	bPosed = false;
	if (!bLoaded || Game::instance.bUse3DOFAiming)
	{
		return false;
	}

	// ---- Time ----
	const auto now = std::chrono::steady_clock::now();
	const float delta = bHaveLastUpdate ? (std::min)(0.1f, std::chrono::duration<float>(now - lastUpdate).count()) : 0.0f;
	lastUpdate = now;
	bHaveLastUpdate = true;
	currentTime += delta;
	previousTime += delta;
	fade = (std::min)(1.0f, fade + delta / FadeSeconds);

	const Animation* current = currentSlot == SlotFire ? &fire : currentSlot == SlotReady ? &ready : &idle;
	if (!current->bValid)
	{
		current = &idle;
		currentSlot = SlotIdle;
	}
	if (currentSlot != SlotIdle && currentTime * FramesPerSecond >= current->frames - 1)
	{
		// One-shot finished: back to idle
		Play(SlotIdle);
		current = &idle;
	}

	// ---- Local pose (with a short fade from the previous animation) ----
	std::vector<TransformQuat> local, previous;
	Sample(*current, currentTime * FramesPerSecond, currentSlot == SlotIdle, local);
	if (fade < 1.0f)
	{
		const Animation* from = previousSlot == SlotFire ? &fire : previousSlot == SlotReady ? &ready : &idle;
		if (from->bValid)
		{
			Sample(*from, previousTime * FramesPerSecond, previousSlot == SlotIdle, previous);
			for (size_t n = 0; n < local.size(); n++)
			{
				Vector4 a = previous[n].rotation, b = local[n].rotation;
				if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f)
				{
					b = Vector4(-b.x, -b.y, -b.z, -b.w);
				}
				local[n].rotation = Vector4(a.x + (b.x - a.x) * fade, a.y + (b.y - a.y) * fade, a.z + (b.z - a.z) * fade, a.w + (b.w - a.w) * fade);
				local[n].translation = previous[n].translation + (local[n].translation - previous[n].translation) * fade;
				local[n].scale = previous[n].scale + (local[n].scale - previous[n].scale) * fade;
			}
		}
	}

	// ---- World pose: the same steps as WeaponHandler::UpdateViewModel for Halo's own first person gun ----
	const Vector3 cameraPos = Helpers::GetCamera().position;
	const ControllerRole offRole = HandInputs::FreeHand();
	const bool bMirror = offRole == ControllerRole::Left; // a left hand is drawn like left handed mode
	Matrix4 handTransform = OffHandTransform(cameraPos);

	Vector3 up(0.0f, 0.0f, 1.0f), facing(1.0f, 0.0f, 0.0f);
	Transform root;
	Helpers::MakeTransformFromXZ(&up, &facing, &root);
	root.translation = cameraPos;

	const int nodes = static_cast<int>(names.size());
	std::vector<Transform> real(nodes);
	world.assign(nodes, Transform());
	std::vector<bool> otherHand(nodes, false);
	const Vector3& localOffset = Game::instance.GetWeaponHandler().localOffset;
	const Vector3& localRotation = Game::instance.GetWeaponHandler().localRotation;

	for (int n = 0; n < nodes; n++)
	{
		const int parent = parents[n];
		Transform bone;
		Helpers::MakeTransformFromQuat(&local[n].rotation, &bone);
		bone.scale = local[n].scale;
		bone.translation = local[n].translation;
		Helpers::CombineTransforms(parent < 0 ? &root : &real[parent], &bone, &world[n]);
		real[n] = world[n];

		const bool bArm = n == 0 || parent == 0 || (parent > 0 && parents[parent] == 0);
		if (bArm)
		{
			world[n].scale = 0.0f; // root, upper arms and forearms are hidden, like the main gun
		}
		else if (n == rightWrist)
		{
			// The gun hand's wrist goes where it puts the gun on the controller
			Matrix4 newTransform = handTransform;
			Transform gunLocal;
			Helpers::MakeTransformFromQuat(&local[gunIndex].rotation, &gunLocal);
			if (parents[gunIndex] == rightWrist)
			{
				Matrix4 rotation;
				for (int x = 0; x < 3; x++)
				{
					for (int y = 0; y < 3; y++)
					{
						rotation[x + y * 4] = gunLocal.rotation[x + y * 3];
					}
				}
				if (bMirror)
				{
					Matrix4 flip;
					flip.scale(1.0f, -1.0f, 1.0f);
					rotation = flip * rotation * flip;
				}
				newTransform = newTransform * rotation.invert();
			}

			// WeaponHandler::MoveBoneToTransform, with the mirror for a left hand
			Vector3 newTranslation = newTransform * Vector3(0.0f, 0.0f, 0.0f);
			Matrix4 newRotation4 = bMirror ? newTransform * Matrix4().scale(1.0f, -1.0f, 1.0f) : newTransform;
			newRotation4.translate(-newTranslation);
			newRotation4.rotateZ(localRotation.z);
			newRotation4.rotateY(localRotation.y);
			newRotation4.rotateX(localRotation.x);
			newTranslation += newRotation4 * localOffset;
			world[n].translation = newTranslation;
			for (int x = 0; x < 3; x++)
			{
				for (int y = 0; y < 3; y++)
				{
					world[n].rotation[x + y * 3] = newRotation4.get()[x + y * 4];
				}
			}
			real[n] = world[n];

			// End cap: the forearm collapses onto the wrist
			if (parent >= 0)
			{
				world[parent].translation = world[n].translation;
				memcpy(world[parent].rotation, world[n].rotation, sizeof(world[n].rotation));
				world[parent].scale = 0.0f;
			}
		}

		// The animation's other hand stays in your gun hand's place: not drawn here
		otherHand[n] = n == leftWrist || (parent >= 0 && otherHand[parent]);
		if (otherHand[n])
		{
			world[n].scale = 0.0f;
		}
	}

	// ---- Aim: muzzle and barrel, like the main gun's fire offset / rotation ----
	const Vector3 gunPos = world[gunIndex].translation;
	Matrix3 gunRot;
	for (int k = 0; k < 9; k++)
	{
		const_cast<float*>(gunRot.get())[k] = world[gunIndex].rotation[k];
	}
	if (bMirror)
	{
		gunRot = gunRot * Matrix3(1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f);
	}
	const Vector3 handPos = handTransform * Vector3(0.0f, 0.0f, 0.0f);
	Matrix4 handRotation = handTransform;
	handRotation.translate(-handPos);
	Matrix3 handRotation3;
	for (int i = 0; i < 3; i++)
	{
		handRotation3.setColumn(i, &handRotation.get()[i * 4]);
	}
	Matrix3 inverseHand = handRotation3;
	inverseHand.invert();
	fireRotation = cookedFireRotation * gunRot * inverseHand;
	muzzle = gunPos + gunRot * cookedFireOffset;
	aimDirection = (fireRotation * handRotation3) * Vector3(1.0f, 0.0f, 0.0f);
	if (aimDirection.lengthSqr() < 1e-8f)
	{
		return false;
	}
	aimDirection.normalize();

	// What it hangs off, so it's moved to the latest controller pose just before drawing
	anchor = WeaponVisuals::HandAnchor(false);
	if (!WeaponVisuals::GetAnchorTransform(anchor, anchorTransform))
	{
		anchor = WeaponVisuals::AnchorNone;
	}
	bPosed = true;
	return true;
}

bool OffhandViewModel::GetAim(Vector3& muzzleWorld, Vector3& direction) const
{
	if (!bPosed)
	{
		return false;
	}
	muzzleWorld = muzzle;
	direction = aimDirection;
	return true;
}

bool OffhandViewModel::GetBoneWorld(const std::string& csvNeedles, Vector3& outWorld) const
{
	if (!bPosed || csvNeedles.empty())
	{
		return false;
	}
	for (size_t n = 0; n < names.size(); n++)
	{
		if (ManualReloadHandler::BoneNameMatches(names[n].c_str(), csvNeedles))
		{
			outWorld = world[n].translation;
			return true;
		}
	}
	return false;
}
