#pragma once
#include <vector>
#include <string>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <cstdint>
#include <chrono>
#include "Maths/Vectors.h"
#include "Maths/Matrices.h"
#include "Helpers/Objects.h"
#include "Helpers/Maths.h"

class Config;
class BoolProperty;
struct Bone;

// Draws Halo's own models for things on your body and the parts of your gun you can work with.
//
// Models come straight from the map: the model's layout (nodes, regions, parts) is read from the tag data Halo
// has loaded at 0x40440000, and the vertex/index data from the matching .map file on disk (found by comparing
// its tag header with the one in memory). Checked offline against the user's bloodgulch.map:
//   weapon tag +0x28 = world model, +0x45C = first person model (tag references, ID at +0xC)
//   gbxmodel: nodes +0xB8 (156 bytes), regions +0xC4 (76; permutations at +0x40, 88 bytes, LOD geometry indices
//   at +0x40, super high = +0x48), geometries +0xD0 (48; parts at +0x24, 132 bytes)
//   part: triangle count +0x48, triangle offset +0x4C, vertex count +0x58, vertex offset +0x64
//   vertex: 68 bytes, position/normal/binormal/tangent/uv, node indices +56, weights +60; positions are in
//   model space. Indices: uint16 triangle strip. Node default rotations are stored conjugated.
//
// Textures: each part's shader (model +0xDC, part +0x04) -> shader_model base map (+0xA4) -> the bitmap's first image,
// whose pixels are read from bitmaps.map (or the .map) and uploaded once per map. See LoadTexture.
//
// Everything degrades gracefully: if the map file or a model can't be found, callers fall back to the old markers.
class WeaponVisuals
{
public:
	struct Node
	{
		std::string name;
		int parent = -1;
		Matrix3 rotation;   // default pose, model space
		Vector3 position;   // default pose, model space (world units)
	};

	struct Vertex
	{
		Vector3 position;   // model space, world units
		Vector3 normal;
		int16_t node;
		int16_t node1 = -1;       // second node for skinned models (Chief's hands), -1 = none
		float weight = 1.0f;      // how much of node (the rest is node1)
		float u = 0.0f, v = 0.0f; // texture coordinates, already scaled by the model and shader
	};

	// A run of triangles (in indices) painted with one texture; nullptr = no texture (drawn in a flat colour)
	enum class Blend : uint8_t
	{
		Opaque,   // normal solid part
		Additive, // glowing (Covenant plasma, needle cores, displays): added on top
		Glass,    // see-through tinted (the needler's glass needles): flat tint colour
		Meter     // a gauge (plasma pistol charge, plasma rifle heat): lit up to the weapon's current value
	};
	// shader_transparent_meter ('smet'), checked on bloodgulch: map +0x4C, gradient min / max / background colours
	// (RGB floats) at +0x7C / +0x88 / +0x94, meter / background transparency at +0xB8 / +0xBC, value source at
	// +0xDC (0 none, 1-4 = the weapon's A-D out)
	struct MeterInfo
	{
		float minColour[3] = { 0.0f, 1.0f, 0.0f };
		float maxColour[3] = { 1.0f, 0.0f, 0.0f };
		float backgroundColour[3] = { 0.0f, 0.0f, 0.0f };
		float meterOpacity = 1.0f;
		float backgroundOpacity = 0.0f;
		uint16_t source = 0;
	};
	struct Section
	{
		uint32_t firstIndex = 0;
		uint32_t indexCount = 0;
		struct IDirect3DTexture9* texture = nullptr;
		Blend blend = Blend::Opaque;
		unsigned long tint = 0xFFFFFFFF; // Glass: ARGB
		MeterInfo meter;                 // Meter only
	};

	struct Mesh
	{
		std::vector<Vertex> vertices;
		std::vector<uint32_t> indices; // triangle list
		std::vector<Node> nodes;
		std::vector<Section> sections; // covers all of indices, in order
		Vector3 boundsMin;
		Vector3 boundsMax;
		int FindNode(const char* name) const;
	};

	// Places a body zone can be grabbed. Offsets are (forward, left, up) metres from the headset, following head yaw.
	enum Zone { HipLeft, HipRight, BackLeft, BackRight, PouchLeft, PouchRight, GrenadeFrag, GrenadePlasma, NumZones };

	void RegisterConfig(Config& config);
	void OnMapLoaded();

	// Models are available (feature on and the map file found)
	bool IsEnabled();

	const Mesh* GetModel(const HaloID& modelTag);
	const Mesh* GetWeaponWorldModel(const HaloID& weaponTag);
	const Mesh* GetWeaponFirstPersonModel(const HaloID& weaponTag);
	// The grenade's own model (0 = frag, 1 = plasma): globals tag grenades block (+0x128, 68 bytes each) ->
	// equipment reference at +0x24 -> its object model reference at +0x28
	const Mesh* GetGrenadeModel(int type);
	// Draws a whole model centred on a point (in world units), e.g. a grenade, upright and facing `forward`
	void DrawModelCentred(const Mesh& mesh, const Vector3& centreWorld, const Vector3& forward, const Vector3& up, int alpha, bool bHighlight,
		unsigned long highlightColour = 0, float scale = 1.0f);
	bool FindWeaponTag(const char* nameEnding, HaloID& out);
	// Distance from the grip to the muzzle in metres, or a negative number if unknown
	float GetGunLength(const HaloID& weaponTag);

	// rotation's columns are the world directions of the model's X (barrel), Y (left) and Z (up); origin in world units.
	// colour is RGB, alpha 255 = solid. Lit from above.
	void DrawModel(const Mesh& mesh, const Matrix3& rotation, const Vector3& origin, unsigned long colour, int alpha, float scale = 1.0f);
	// Same, with the model's own textures (each part's shader base map, read from the map / bitmaps.map files).
	// Parts without a usable texture, or everything with WeaponModelsTextured off, use fallbackColour.
	void DrawModelTextured(const Mesh& mesh, const Matrix3& rotation, const Vector3& origin, unsigned long fallbackColour, int alpha = 255, float scale = 1.0f);
	// A Pavlov style magazine pouch. Directions are world space unit vectors, centre in world units.
	void DrawPouch(const Vector3& centre, const Vector3& forward, const Vector3& left, const Vector3& up, bool bHighlighted, bool bHasMagazines);
	static unsigned long ColourFor(int weaponType);
	static constexpr unsigned long HighlightColour = 0x78C8FF; // light blue
	static constexpr unsigned long FullHighlightColour = 0xFF6A40; // orange-red: you're carrying all you can

	// What a drawn model hangs off, so it can be moved to this frame's camera and poses just before drawing
	// (see InGameRenderer::BeginMeshAnchor). Head = headset position with its yaw only (holsters, pouches).
	enum Anchor { AnchorNone = 0, AnchorHead = 1, AnchorLeftHand = 2, AnchorRightHand = 3 };
	static Anchor HandAnchor(bool bGunHand);
	static bool GetAnchorTransform(int anchor, Matrix4& outWorldTransform);
	void BeginAnchor(Anchor anchor);
	void EndAnchor();
	// Once per frame, after the headset/controller poses are updated and before anything is drawn
	void ReanchorQueuedMeshes();

	// ---- A second first person gun (the off-hand gun) ----
	// Draws a weapon's first person model and Chief's hands, posed by bone world transforms (world units, the same
	// kind the mod gives Halo for its own first person gun; scale 0 hides a bone's part). Bones are matched to the
	// models' nodes by name. False if the gun's first person model isn't available.
	struct PoseTweaks
	{
		std::string hiddenBones;   // comma separated bone name parts not drawn on the gun (magazine out)
		std::string movedBones;    // ... moved by moveWorld (slide being racked)
		Vector3 moveWorld;         // world units
		std::string heldBones;     // ... also drawn with their first bone's origin at heldAtWorld (mag in your other hand)
		bool bDrawHeld = false;
		Vector3 heldAtWorld;
		Anchor heldAnchor = AnchorNone; // what the held part follows
	};
	// functionOutputs: the weapon's A-D out values its gauges show (see GetWeaponFunctionOutputs), or nullptr
	bool DrawFirstPerson(const HaloID& weaponTag, const std::vector<std::string>& boneNames, const std::vector<Transform>& boneWorld,
		const PoseTweaks* tweaks, int anchor, const Matrix4& anchorTransform, int alpha = 255, const float* functionOutputs = nullptr);

	// A weapon's exported function values ("A out".."D out", 0-1) that its shaders read, worked out like Halo does
	// from its tag. Weapon tag inputs A-D in at +0x330 (int16: 1 heat, 10 primary charged, 12 illumination, 13 age);
	// object functions at +0x158 (360 bytes each, one per output): flags +0x00 (bit 0 = invert), "scale function by"
	// +0x0C (0 none, 1-4 = A-D in). Weapon object: heat float +0x23C, age (battery used) +0x240, illumination +0x244.
	// charge = the off-hand trigger's charge (0-1), which isn't in the weapon object.
	static void GetWeaponFunctionOutputs(const HaloID& weaponTag, const uint8_t* weaponObject, float charge, float outputs[4]);

	// First person model: called once the view model's bones are final for this frame
	void CaptureViewModel(const Bone* bones, int numBones, const Transform* transforms, const HaloID& weaponTag);
	// Tag of the weapon in the local player's hands (from the unit's weapon slots), or an invalid ID
	static HaloID CurrentWeaponTag();

	// A weapon tag's trigger (weapon tag +0x4FC, 0x114 bytes each, checked on bloodgulch): rounds per second
	// from/to (+0x04/+0x08), time to spin up (+0x0C), magazine index (+0x20), rounds used per shot (+0x22)
	struct TriggerInfo
	{
		uint32_t weaponFlags = 0; // weapon tag +0x308; 0x800 = uses a battery
		float rateUp = 1.0f;   // trigger +0xF8: how much the trigger's "spin up" (weapon +0x270) rises per tick held
		float rateDown = 1.0f; // trigger +0xFC: and falls per tick released
		uint32_t flags = 0; // trigger flags: 0x4 can fire with partial ammo, 0x8 does not repeat automatically, 0x20 / 0x800 aim from the weapon itself
		float rateFrom = 0.0f;
		float rateTo = 0.0f;
		float spinUp = 0.0f;
		int16_t magazine = -1;
		int16_t roundsPerShot = 0;
		float chargingTime = 0.0f; // +0x48: seconds held to charge (plasma pistol 0.6); such triggers fire on release
		uint32_t triggerCount = 0; // how many triggers the weapon has (the plasma pistol's overcharged shot is trigger 1)
		float ageRatePenalty = 0.0f; // weapon tag +0x444: the time between shots grows by age x this (plasma rifle 0.2)
	};
	static bool GetTriggerInfo(const HaloID& weaponTag, int trigger, TriggerInfo& out);
	// Light blue highlight over the part of the gun attached to a view model bone. poseBone = which bone's current
	// transform to use (the part's own bone, or the gun's to show where a part would sit). False if not possible.
	bool HighlightViewModelPart(int partBone, int poseBone);

	// Body zones: each owner reports its zones every frame, then asks for the radius to use. Overlapping zones
	// are shrunk until they don't touch (pouches give way first), so a grab is never ambiguous.
	void SetZone(Zone zone, const Vector3& offset, float radius);
	float ZoneRadius(Zone zone) const;

protected:
	struct TagHeader
	{
		uint32_t tagArray, scenario, crc, count, partCount, modelDataOffset, partCount2, indexOffset, modelDataSize, magic;
	};

	bool FindMapFile();
	std::unique_ptr<Mesh> LoadModel(const HaloID& modelTag);
	// A bitmap tag's first image as a texture (cached; nullptr if unsupported or unreadable)
	struct IDirect3DTexture9* GetTexture(uint32_t bitmapTagID);
	struct IDirect3DTexture9* LoadTexture(uint32_t bitmapTagID);
	void ReleaseTextures();
	static const uint8_t* GetTagData(const HaloID& tag, uint32_t groupFourCC);
	static bool GetTagRef(const uint8_t* data, uint32_t offset, HaloID& out);

	BoolProperty* c_Enabled = nullptr;
	BoolProperty* c_Textured = nullptr;
	BoolProperty* c_FlipTextureV = nullptr;

	bool bSearchedMap = false;
	bool bMapFound = false;
	std::string mapPath;
	uint32_t fileTagOffset = 0;
	TagHeader header{};
	std::unordered_map<uint32_t, std::unique_ptr<Mesh>> meshes;
	std::unordered_set<uint32_t> failedModels;
	std::unordered_map<uint32_t, struct IDirect3DTexture9*> textures; // bitmap tag ID -> texture (nullptr = failed)
	std::unordered_map<uint32_t, float> gunLengths;
	std::unordered_map<std::string, uint32_t> weaponTagsByName; // 0xffffffff = not in this map

	// Last posed first person model
	std::vector<Transform> viewTransforms;
	std::vector<std::string> viewBoneNames;
	HaloID viewWeaponTag = { 0xffff, 0xffff };
	bool bViewValid = false;

	bool bHandsModelResolved = false;
	bool bGrenadeModelsResolved = false;
	HaloID grenadeModelTags[2] = { { 0xffff, 0xffff }, { 0xffff, 0xffff } };
	HaloID handsModelTag = { 0xffff, 0xffff };
	const Mesh* GetHandsModel();
	void DrawSkinned(const Mesh& mesh, const std::vector<Matrix4>& nodeMatrices, const std::vector<bool>& nodeShown, unsigned long fallbackColour, int alpha);
	const float* drawOutputs = nullptr; // during DrawFirstPerson: the gun's function values for its gauges
	Anchor viewAnchor = AnchorNone;  // gun hand when the view model was captured
	Matrix4 viewAnchorTransform;

	struct ZoneInfo
	{
		Vector3 offset;
		float radius = 0.0f;
		bool bSet = false;
	};
	ZoneInfo zones[NumZones];
	mutable float resolved[NumZones] = {};
	mutable bool bResolvedDirty = true;
};
