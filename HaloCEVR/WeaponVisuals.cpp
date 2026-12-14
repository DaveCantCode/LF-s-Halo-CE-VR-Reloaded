#include "WeaponVisuals.h"
#include "Game.h"
#include "Logger.h"
#include "Config/Config.h"
#include "Helpers/Assets.h"
#include "Helpers/Menus.h"
#include "Helpers/DX9.h"
#include "Helpers/Camera.h"
#include "HandInputs.h"
#include <d3d9.h>
#include <fstream>
#include <filesystem>
#include <cstring>
#include <algorithm>
#include <cmath>

static const uintptr_t TagBase = 0x40440000;
static const uint32_t TagSpace = 0x1800000;    // Halo PC's tag data never gets near this big
static const uint32_t FourCC_Weapon = 0x77656170; // 'weap'
static const uint32_t FourCC_Model = 0x6D6F6432;  // 'mod2'
static const uint32_t FourCC_Tags = 0x74616773;   // 'tags'
static const uint32_t FourCC_ShaderModel = 0x736F736F; // 'soso'
static const uint32_t FourCC_ShaderChicago = 0x73636869; // 'schi' (glowing/transparent, e.g. needle cores)
static const uint32_t FourCC_ShaderChicagoEx = 0x73636578; // 'scex'
static const uint32_t FourCC_ShaderMeter = 0x736D6574; // 'smet' (plasma weapon gauges)
static const uint32_t FourCC_ShaderGlass = 0x73676C61; // 'sgla' (the needler's needles)
static const uint32_t FourCC_Bitmap = 0x6269746D;  // 'bitm'

static uint32_t KeyOf(const HaloID& id)
{
	return (static_cast<uint32_t>(id.index) << 16) | id.id;
}

static bool ValidTagRange(uint32_t address, uint32_t size)
{
	return address >= TagBase && size < TagSpace && address - TagBase <= TagSpace - size;
}

// Tag data is Halo's own memory: read it under an SEH guard so a protected/odd map can't take the game down.
// (A fault reads as zeros, which every caller treats as "not there".)
static __declspec(noinline) bool SafeCopy(void* destination, uint32_t address, uint32_t size)
{
	__try
	{
		memcpy(destination, reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), size);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		memset(destination, 0, size);
		return false;
	}
}

template <typename T>
static T ReadTag(uint32_t address)
{
	T value;
	SafeCopy(&value, address, sizeof(T));
	return value;
}

int WeaponVisuals::Mesh::FindNode(const char* name) const
{
	for (size_t i = 0; i < nodes.size(); i++)
	{
		if (nodes[i].name == name)
		{
			return static_cast<int>(i);
		}
	}
	return -1;
}

void WeaponVisuals::RegisterConfig(Config& config)
{
	c_Enabled = config.RegisterBool("WeaponModels", "Show Halo's own models for holstered weapons, empty holsters, magazine pouches and a light blue highlight on gun parts you can grab (off = the old coloured markers)", true);
	c_Textured = config.RegisterBool("WeaponModelsTextured", "Paint holstered and off-hand guns with their real textures (off = flat colours)", true);
	c_FlipTextureV = config.RegisterBool("WeaponModelsFlipTextureV", "Only if the gun textures look scrambled: flips them top to bottom", false);
}

void WeaponVisuals::OnMapLoaded()
{
	bSearchedMap = false;
	bMapFound = false;
	mapPath.clear();
	meshes.clear();
	ReleaseTextures(); // after the meshes, which point at them
	failedModels.clear();
	gunLengths.clear();
	weaponTagsByName.clear();
	bViewValid = false;
	viewTransforms.clear();
	viewBoneNames.clear();
	viewWeaponTag = { 0xffff, 0xffff };
	bHandsModelResolved = false;
	handsModelTag = { 0xffff, 0xffff };
	bGrenadeModelsResolved = false;
	grenadeModelTags[0] = grenadeModelTags[1] = { 0xffff, 0xffff };
}

bool WeaponVisuals::IsEnabled()
{
	if (!c_Enabled || !c_Enabled->Value())
	{
		return false;
	}
	// Tag memory is being replaced while a level loads: wait
	if (Helpers::IsLoading() || Helpers::IsCampaignLoading())
	{
		return false;
	}

	// A different map in memory than the one we read models from (any kind of map change): start over
	if (bSearchedMap)
	{
		const TagHeader live = ReadTag<TagHeader>(static_cast<uint32_t>(TagBase));
		if (live.crc != header.crc || live.scenario != header.scenario || live.count != header.count)
		{
			OnMapLoaded();
		}
	}

	if (!bSearchedMap)
	{
		bSearchedMap = true;
		bMapFound = FindMapFile();
		if (!bMapFound)
		{
			header = ReadTag<TagHeader>(static_cast<uint32_t>(TagBase)); // remember which map we gave up on
		}
	}
	return bMapFound;
}

bool WeaponVisuals::FindMapFile()
{
	const TagHeader live = ReadTag<TagHeader>(static_cast<uint32_t>(TagBase));
	if (live.magic != FourCC_Tags)
	{
		Logger::log << "[WeaponModels] Tag data isn't where it's expected, models off" << std::endl;
		return false;
	}

	char exePath[512] = {};
	GetModuleFileNameA(NULL, exePath, sizeof(exePath) - 1);
	std::filesystem::path mapsDir = std::filesystem::path(exePath).parent_path() / "MAPS";

	std::error_code error;
	for (const auto& entry : std::filesystem::directory_iterator(mapsDir, error))
	{
		if (!entry.is_regular_file(error) || entry.path().extension() != ".map")
		{
			continue;
		}

		std::ifstream file(entry.path().string(), std::ios::binary);
		uint32_t head[5] = {};
		if (!file.read(reinterpret_cast<char*>(head), sizeof(head)))
		{
			continue;
		}
		// 'head' magic, version 7 (Halo PC), then the tag data offset at +0x10
		if (head[0] != 0x68656164 || head[1] != 7)
		{
			continue;
		}

		TagHeader onDisk{};
		file.seekg(head[4]);
		if (!file.read(reinterpret_cast<char*>(&onDisk), sizeof(onDisk)))
		{
			continue;
		}

		if (onDisk.magic == live.magic && onDisk.crc == live.crc && onDisk.scenario == live.scenario && onDisk.count == live.count
			&& onDisk.modelDataOffset == live.modelDataOffset && onDisk.indexOffset == live.indexOffset && onDisk.modelDataSize == live.modelDataSize)
		{
			mapPath = entry.path().string();
			fileTagOffset = head[4];
			header = live;
			Logger::log << "[WeaponModels] Reading models from " << entry.path().filename().string() << std::endl; // file name only, so the log never holds the user's folder path
			return true;
		}
	}

	Logger::log << "[WeaponModels] Couldn't find the loaded map's file in the MAPS folder, using markers instead" << std::endl;
	return false;
}

const uint8_t* WeaponVisuals::GetTagData(const HaloID& tag, uint32_t groupFourCC)
{
	if (tag.id == 0xffff)
	{
		return nullptr;
	}
	const TagHeader live = ReadTag<TagHeader>(static_cast<uint32_t>(TagBase));
	if (live.magic != FourCC_Tags || tag.index >= live.count || !ValidTagRange(live.tagArray, live.count * 32))
	{
		return nullptr;
	}

	const uint32_t entry = live.tagArray + tag.index * 32;
	const uint32_t group = ReadTag<uint32_t>(entry);
	const uint32_t id = ReadTag<uint32_t>(entry + 0x0C);
	const uint32_t data = ReadTag<uint32_t>(entry + 0x14);
	uint32_t wanted;
	memcpy(&wanted, &tag, sizeof(wanted));
	if (group != groupFourCC || id != wanted)
	{
		return nullptr;
	}
	if (!ValidTagRange(data, 0x500))
	{
		return nullptr;
	}
	return reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(data));
}

bool WeaponVisuals::GetTagRef(const uint8_t* data, uint32_t offset, HaloID& out)
{
	const uint32_t raw = ReadTag<uint32_t>(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(data)) + offset + 0x0C);
	memcpy(&out, &raw, sizeof(out));
	return out.id != 0xffff;
}

std::unique_ptr<WeaponVisuals::Mesh> WeaponVisuals::LoadModel(const HaloID& modelTag)
{
	// Everything comes from the .map file, not Halo's memory: once a map is loaded Halo moves model geometry into
	// graphics memory and reuses some of the model's fields, so the in-memory layout can't be trusted for this.
	// Tag addresses in the file are the same as in memory (the tag data block is loaded at 0x40440000).
	std::ifstream file(mapPath, std::ios::binary);
	if (!file)
	{
		Logger::log << "[WeaponModels] Can't open " << mapPath << std::endl;
		return nullptr;
	}

	auto fail = [&](const char* why) -> std::unique_ptr<Mesh>
	{
		Logger::log << "[WeaponModels] Model " << std::hex << KeyOf(modelTag) << std::dec << ": " << why << std::endl;
		return nullptr;
	};

	// Read bytes at a tag address from the file's copy of the tag data
	auto read = [&](uint32_t address, void* out, uint32_t size) -> bool
	{
		if (!ValidTagRange(address, size))
		{
			return false;
		}
		file.clear();
		file.seekg(static_cast<std::streamoff>(fileTagOffset) + (address - static_cast<uint32_t>(TagBase)));
		return static_cast<bool>(file.read(reinterpret_cast<char*>(out), size));
	};
	auto u32 = [&](uint32_t address) { uint32_t v = 0; read(address, &v, 4); return v; };
	auto i16 = [&](uint32_t address) { int16_t v = -1; read(address, &v, 2); return v; };
	auto u8 = [&](uint32_t address) { uint8_t v = 0; read(address, &v, 1); return v; };
	auto f32 = [&](uint32_t address) { float v = 0.0f; read(address, &v, 4); return v; };
	auto reflexive = [&](uint32_t base, uint32_t offset, uint32_t stride, uint32_t maxCount, uint32_t& count, uint32_t& address) -> bool
	{
		count = u32(base + offset);
		address = u32(base + offset + 4);
		return count <= maxCount && (count == 0 || ValidTagRange(address, count * stride));
	};

	// ---- The model's tag entry ----
	if (modelTag.index >= header.count)
	{
		return fail("tag index out of range");
	}
	uint8_t entry[32] = {};
	if (!read(header.tagArray + modelTag.index * 32, entry, sizeof(entry)))
	{
		return fail("couldn't read its tag entry");
	}
	uint32_t group, id, modelAddress;
	memcpy(&group, entry, 4);
	memcpy(&id, entry + 0x0C, 4);
	memcpy(&modelAddress, entry + 0x14, 4);
	uint32_t wanted;
	memcpy(&wanted, &modelTag, sizeof(wanted));
	if (group != FourCC_Model || id != wanted)
	{
		return fail("tag entry isn't this model");
	}
	if (!ValidTagRange(modelAddress, 0xE8))
	{
		return fail("model data address out of range");
	}

	auto mesh = std::make_unique<Mesh>();

	// ---- Nodes (default pose) ----
	uint32_t nodeCount, nodeAddress;
	if (!reflexive(modelAddress, 0xB8, 156, 128, nodeCount, nodeAddress))
	{
		return fail("bad node list");
	}
	mesh->nodes.resize(nodeCount);
	std::vector<Vector3> localPos(nodeCount);
	std::vector<Matrix3> localRot(nodeCount);
	for (uint32_t i = 0; i < nodeCount; i++)
	{
		uint8_t node[156] = {};
		if (!read(nodeAddress + i * 156, node, sizeof(node)))
		{
			return fail("couldn't read a node");
		}
		char name[33] = {};
		memcpy(name, node, 32);
		mesh->nodes[i].name = name;
		int16_t parent;
		memcpy(&parent, node + 0x24, 2);
		mesh->nodes[i].parent = parent;

		float t[3], q[4];
		memcpy(t, node + 0x28, sizeof(t));
		memcpy(q, node + 0x34, sizeof(q));
		localPos[i] = Vector3(t[0], t[1], t[2]);

		// Halo stores these conjugated (checked on the cyborg skeleton: only this way round puts the joints on the body)
		const float x = -q[0], y = -q[1], z = -q[2], w = q[3];
		localRot[i] = Matrix3(
			1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w),   // column 0
			2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w),   // column 1
			2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y));  // column 2
	}

	// Compose into model space (parents can come after children in the list, so repeat until settled)
	std::vector<bool> done(nodeCount, false);
	for (uint32_t pass = 0; pass < nodeCount; pass++)
	{
		bool bProgress = false;
		for (uint32_t i = 0; i < nodeCount; i++)
		{
			if (done[i])
			{
				continue;
			}
			const int parent = mesh->nodes[i].parent;
			if (parent < 0 || parent >= static_cast<int>(nodeCount))
			{
				mesh->nodes[i].rotation = localRot[i];
				mesh->nodes[i].position = localPos[i];
				done[i] = true;
				bProgress = true;
			}
			else if (done[parent])
			{
				mesh->nodes[i].rotation = mesh->nodes[parent].rotation * localRot[i];
				mesh->nodes[i].position = mesh->nodes[parent].position + mesh->nodes[parent].rotation * localPos[i];
				done[i] = true;
				bProgress = true;
			}
		}
		if (!bProgress)
		{
			break;
		}
	}

	// ---- Geometry: the first permutation of every region, highest detail ----
	uint32_t regionCount, regionAddress, geometryCount, geometryAddress;
	if (!reflexive(modelAddress, 0xC4, 76, 64, regionCount, regionAddress))
	{
		return fail("bad region list");
	}
	if (!reflexive(modelAddress, 0xD0, 48, 256, geometryCount, geometryAddress))
	{
		return fail("bad geometry list");
	}

	// ---- Shaders: which texture each part uses ----
	// model +0xDC: shaders (32 bytes: tag reference, ID at +0x0C). A part's shader index is at part +0x04.
	// shader_model ('soso'): map u/v scale at +0x9C/+0xA0, base map reference at +0xA4 (checked on bloodgulch).
	// The model's own base map u/v scale is at +0x30/+0x34 (the sniper's isn't 1).
	struct ShaderInfo
	{
		IDirect3DTexture9* texture = nullptr;
		float uScale = 1.0f, vScale = 1.0f;
		Blend blend = Blend::Opaque;
		unsigned long tint = 0xFFFFFFFF;
		MeterInfo meter;
		bool bResolved = false;
	};
	auto scaleOr1 = [](float scale) { return (std::isfinite(scale) && scale > 0.0f && scale < 1000.0f) ? scale : 1.0f; };
	const float modelUScale = scaleOr1(f32(modelAddress + 0x30));
	const float modelVScale = scaleOr1(f32(modelAddress + 0x34));
	uint32_t shaderCount = 0, shaderAddress = 0;
	if (!reflexive(modelAddress, 0xDC, 32, 256, shaderCount, shaderAddress))
	{
		shaderCount = 0;
	}
	std::vector<ShaderInfo> shaders(shaderCount);
	const bool bWantTextures = c_Textured && c_Textured->Value();
	auto shaderFor = [&](int16_t index) -> const ShaderInfo*
	{
		if (!bWantTextures || index < 0 || static_cast<uint32_t>(index) >= shaderCount)
		{
			return nullptr;
		}
		ShaderInfo& info = shaders[index];
		if (info.bResolved)
		{
			return &info;
		}
		info.bResolved = true;
		const uint32_t ref = shaderAddress + index * 32;
		const uint32_t refGroup = u32(ref);
		if (refGroup != FourCC_ShaderModel && refGroup != FourCC_ShaderChicago && refGroup != FourCC_ShaderChicagoEx
			&& refGroup != FourCC_ShaderMeter && refGroup != FourCC_ShaderGlass)
		{
			return &info; // other shader kinds: flat colour
		}
		const uint32_t shaderID = u32(ref + 0x0C);
		if ((shaderID & 0xffff) >= header.count)
		{
			return &info;
		}
		uint8_t shaderEntry[32] = {};
		if (!read(header.tagArray + (shaderID & 0xffff) * 32, shaderEntry, sizeof(shaderEntry)))
		{
			return &info;
		}
		uint32_t shaderGroup, shaderEntryID, shaderData;
		memcpy(&shaderGroup, shaderEntry, 4);
		memcpy(&shaderEntryID, shaderEntry + 0x0C, 4);
		memcpy(&shaderData, shaderEntry + 0x14, 4);
		if (shaderGroup != refGroup || shaderEntryID != shaderID || !ValidTagRange(shaderData, 0x180))
		{
			return &info;
		}
		info.uScale = modelUScale;
		info.vScale = modelVScale;

		// (Checked on bloodgulch / b30: the needler's needle core is schi with an additive blend and its map at maps
		// +0x54, element +0x6C; the plasma gauges are smet with their map at +0x4C; the needles are sgla glass with
		// a tint at +0x54)
		if (shaderGroup == FourCC_ShaderChicago || shaderGroup == FourCC_ShaderChicagoEx)
		{
			uint16_t blendFunction = 0;
			read(shaderData + 0x2C, &blendFunction, 2);
			info.blend = Blend::Additive; // 3 = add; the others are close enough drawn as a glow
			if (blendFunction != 3)
			{
				Logger::log << "[WeaponModels] Shader " << std::hex << shaderID << std::dec << ": blend " << blendFunction << ", drawn as a glow" << std::endl;
			}
			const uint32_t mapCount = u32(shaderData + 0x54);
			const uint32_t maps = u32(shaderData + 0x58);
			if (mapCount >= 1 && mapCount < 16 && ValidTagRange(maps, 0x80) && u32(maps + 0x6C) == FourCC_Bitmap)
			{
				info.texture = GetTexture(u32(maps + 0x6C + 0x0C));
				// The map's own tiling (the needler's needle core strip is 3840x64 with a u scale of 0.0167 -
				// without it the whole strip is squashed onto each needle as stripes)
				info.uScale = modelUScale * scaleOr1(f32(maps + 0x54));
				info.vScale = modelVScale * scaleOr1(f32(maps + 0x58));
			}
			return &info;
		}
		if (shaderGroup == FourCC_ShaderMeter)
		{
			info.blend = Blend::Meter;
			if (u32(shaderData + 0x4C) == FourCC_Bitmap)
			{
				info.texture = GetTexture(u32(shaderData + 0x4C + 0x0C));
			}
			auto unit = [](float v, float fallback) { return std::isfinite(v) ? (std::max)(0.0f, (std::min)(v, 1.0f)) : fallback; };
			for (int c = 0; c < 3; c++)
			{
				info.meter.minColour[c] = unit(f32(shaderData + 0x7C + 4 * c), info.meter.minColour[c]);
				info.meter.maxColour[c] = unit(f32(shaderData + 0x88 + 4 * c), info.meter.maxColour[c]);
				info.meter.backgroundColour[c] = unit(f32(shaderData + 0x94 + 4 * c), info.meter.backgroundColour[c]);
			}
			info.meter.meterOpacity = 1.0f - unit(f32(shaderData + 0xB8), 0.0f);
			info.meter.backgroundOpacity = 1.0f - unit(f32(shaderData + 0xBC), 1.0f);
			uint16_t source = 0;
			read(shaderData + 0xDC, &source, 2);
			info.meter.source = source <= 4 ? source : 0;
			return &info;
		}
		if (shaderGroup == FourCC_ShaderGlass)
		{
			// Tinted glass: no texture, a see-through tint
			float tint[3] = { 0.66f, 0.70f, 1.0f };
			read(shaderData + 0x54, tint, sizeof(tint));
			auto channel = [](float v) { return static_cast<unsigned long>((std::max)(0.0f, (std::min)(1.0f, std::isfinite(v) ? v : 1.0f)) * 255.0f); };
			info.blend = Blend::Glass;
			info.tint = (0x90UL << 24) | (channel(tint[0]) << 16) | (channel(tint[1]) << 8) | channel(tint[2]);
			return &info;
		}

		info.uScale = modelUScale * scaleOr1(f32(shaderData + 0x9C));
		info.vScale = modelVScale * scaleOr1(f32(shaderData + 0xA0));
		if (u32(shaderData + 0xA4) == FourCC_Bitmap)
		{
			info.texture = GetTexture(u32(shaderData + 0xA4 + 0x0C));
		}
		return &info;
	};

	int partsSkipped = 0;
	bool bFirst = true;
	for (uint32_t r = 0; r < regionCount; r++)
	{
		uint32_t permCount, permAddress;
		if (!reflexive(regionAddress + r * 76, 0x40, 88, 64, permCount, permAddress) || permCount == 0)
		{
			continue;
		}
		const int16_t geometry = i16(permAddress + 0x48);
		if (geometry < 0 || static_cast<uint32_t>(geometry) >= geometryCount)
		{
			continue;
		}

		uint32_t partCount, partAddress;
		if (!reflexive(geometryAddress + geometry * 48, 0x24, 132, 256, partCount, partAddress))
		{
			continue;
		}

		for (uint32_t p = 0; p < partCount; p++)
		{
			uint8_t part[132] = {};
			if (!read(partAddress + p * 132, part, sizeof(part)))
			{
				partsSkipped++;
				continue;
			}
			uint32_t flags, triangleCount, stripOffset, vertexCount, vertexOffset;
			memcpy(&flags, part, 4);
			memcpy(&triangleCount, part + 0x48, 4);
			memcpy(&stripOffset, part + 0x50, 4); // where Halo itself reads the index offset (equal to +0x4C on stock maps)
			memcpy(&vertexCount, part + 0x58, 4);
			memcpy(&vertexOffset, part + 0x64, 4);
			const uint32_t stripLength = triangleCount + 2;
			int16_t shaderIndex;
			memcpy(&shaderIndex, part + 0x04, 2);
			const ShaderInfo* shader = shaderFor(shaderIndex);
			const bool bFlipV = c_FlipTextureV && c_FlipTextureV->Value();

			// Parts flagged "local nodes" (bit 2) number their vertices' nodes through their own table
			const bool bLocalNodes = (flags & 0x2) != 0;
			const uint8_t localCount = (std::min<uint8_t>)(part[0x6B], 22);
			const uint8_t* localNodes = part + 0x6C;

			if (vertexCount == 0 || vertexCount > 65535 || stripLength < 3 || stripLength > 200000
				|| static_cast<uint64_t>(vertexOffset) + vertexCount * 68ull > header.modelDataSize
				|| static_cast<uint64_t>(header.indexOffset) + stripOffset + stripLength * 2ull > header.modelDataSize)
			{
				partsSkipped++;
				continue;
			}

			std::vector<uint8_t> rawVertices(vertexCount * 68);
			std::vector<uint16_t> strip(stripLength);
			file.clear();
			file.seekg(static_cast<std::streamoff>(header.modelDataOffset) + vertexOffset);
			if (!file.read(reinterpret_cast<char*>(rawVertices.data()), rawVertices.size()))
			{
				partsSkipped++;
				continue;
			}
			file.seekg(static_cast<std::streamoff>(header.modelDataOffset) + header.indexOffset + stripOffset);
			if (!file.read(reinterpret_cast<char*>(strip.data()), strip.size() * 2))
			{
				partsSkipped++;
				continue;
			}

			const uint32_t base = static_cast<uint32_t>(mesh->vertices.size());
			for (uint32_t v = 0; v < vertexCount; v++)
			{
				const uint8_t* raw = rawVertices.data() + v * 68;
				float position[3], normal[3], uv[2], weight;
				int16_t node, node1;
				memcpy(position, raw, sizeof(position));
				memcpy(normal, raw + 12, sizeof(normal));
				memcpy(uv, raw + 48, sizeof(uv)); // after position, normal, binormal, tangent
				memcpy(&node, raw + 56, sizeof(node));
				memcpy(&node1, raw + 58, sizeof(node1));
				memcpy(&weight, raw + 60, sizeof(weight)); // node's weight (node1's is at +64)
				if (bLocalNodes)
				{
					node = (node >= 0 && node < localCount) ? localNodes[node] : -1;
					node1 = (node1 >= 0 && node1 < localCount) ? localNodes[node1] : -1;
				}
				if (!(weight > 0.0f && weight <= 1.0f) || node1 < 0)
				{
					weight = 1.0f;
					node1 = -1;
				}

				Vertex vertex;
				vertex.position = Vector3(position[0], position[1], position[2]);
				vertex.normal = Vector3(normal[0], normal[1], normal[2]);
				vertex.node = node;
				vertex.node1 = node1;
				vertex.weight = weight;
				if (shader)
				{
					vertex.u = uv[0] * shader->uScale;
					vertex.v = (bFlipV ? 1.0f - uv[1] : uv[1]) * shader->vScale;
				}
				mesh->vertices.push_back(vertex);

				if (bFirst)
				{
					mesh->boundsMin = mesh->boundsMax = vertex.position;
					bFirst = false;
				}
				else
				{
					mesh->boundsMin = Vector3((std::min)(mesh->boundsMin.x, position[0]), (std::min)(mesh->boundsMin.y, position[1]), (std::min)(mesh->boundsMin.z, position[2]));
					mesh->boundsMax = Vector3((std::max)(mesh->boundsMax.x, position[0]), (std::max)(mesh->boundsMax.y, position[1]), (std::max)(mesh->boundsMax.z, position[2]));
				}
			}

			// Triangle strip -> list (skip the degenerate joins, flip every other triangle)
			Section section;
			section.firstIndex = static_cast<uint32_t>(mesh->indices.size());
			section.texture = shader ? shader->texture : nullptr;
			section.blend = shader ? shader->blend : Blend::Opaque;
			section.tint = shader ? shader->tint : 0xFFFFFFFF;
			if (shader)
			{
				section.meter = shader->meter;
			}
			for (uint32_t t = 0; t + 2 < stripLength; t++)
			{
				const uint16_t a = strip[t], b = strip[t + 1], c = strip[t + 2];
				if (a == b || b == c || a == c || a >= vertexCount || b >= vertexCount || c >= vertexCount)
				{
					continue;
				}
				mesh->indices.push_back(base + a);
				mesh->indices.push_back(base + ((t & 1) ? c : b));
				mesh->indices.push_back(base + ((t & 1) ? b : c));
			}
			section.indexCount = static_cast<uint32_t>(mesh->indices.size()) - section.firstIndex;
			if (section.indexCount > 0)
			{
				mesh->sections.push_back(section);
			}
		}
	}

	if (mesh->indices.empty())
	{
		Logger::log << "[WeaponModels] Model " << std::hex << KeyOf(modelTag) << std::dec << ": no usable geometry (" << regionCount << " regions, "
			<< geometryCount << " geometries, " << partsSkipped << " parts skipped)" << std::endl;
		return nullptr;
	}
	if (partsSkipped > 0)
	{
		Logger::log << "[WeaponModels] Model " << std::hex << KeyOf(modelTag) << std::dec << ": " << partsSkipped << " parts skipped" << std::endl;
	}
	return mesh;
}

const WeaponVisuals::Mesh* WeaponVisuals::GetModel(const HaloID& modelTag)
{
	if (!IsEnabled() || modelTag.id == 0xffff)
	{
		return nullptr;
	}
	const uint32_t key = KeyOf(modelTag);
	auto it = meshes.find(key);
	if (it != meshes.end())
	{
		return it->second.get();
	}
	if (failedModels.count(key))
	{
		return nullptr;
	}

	std::unique_ptr<Mesh> mesh = LoadModel(modelTag);
	if (!mesh)
	{
		failedModels.insert(key);
		Logger::log << "[WeaponModels] Couldn't read model " << std::hex << key << std::dec << std::endl;
		return nullptr;
	}
	Logger::log << "[WeaponModels] Loaded model " << std::hex << key << std::dec << ": " << mesh->vertices.size() << " vertices, "
		<< mesh->indices.size() / 3 << " triangles, " << mesh->nodes.size() << " nodes" << std::endl;
	const Mesh* result = mesh.get();
	meshes[key] = std::move(mesh);
	return result;
}

// ---- Textures ----
//
// bitmap tag: images at +0x60 (48 bytes each): width +0x04, height +0x06, depth +0x08, type +0x0A (0 = 2D),
// format +0x0C, flags +0x0E (0x4 palettized, 0x8 swizzled, 0x100 pixels are in bitmaps.map), mipmap count +0x12,
// pixel offset +0x18 (in bitmaps.map, or in the .map file), pixel size +0x1C. Checked on bloodgulch: the gun base
// maps are 512x512 DXT1, and all 673 external images fit inside the user's bitmaps.map.
// Only the full size image is loaded (no mipmaps): these guns are always close to your face.

namespace
{
	struct HaloFormat
	{
		D3DFORMAT format;
		uint32_t blockBytes; // compressed: bytes per 4x4 block; otherwise 0
		uint32_t pixelBytes; // uncompressed: bytes per pixel
	};

	bool LookupFormat(uint16_t haloFormat, HaloFormat& out)
	{
		switch (haloFormat)
		{
		case 0:  out = { D3DFMT_A8, 0, 1 }; return true;
		case 1:  out = { D3DFMT_L8, 0, 1 }; return true;       // Y8
		case 3:  out = { D3DFMT_A8L8, 0, 2 }; return true;     // A8Y8
		case 6:  out = { D3DFMT_R5G6B5, 0, 2 }; return true;
		case 8:  out = { D3DFMT_A1R5G5B5, 0, 2 }; return true;
		case 9:  out = { D3DFMT_A4R4G4B4, 0, 2 }; return true;
		case 10: out = { D3DFMT_X8R8G8B8, 0, 4 }; return true;
		case 11: out = { D3DFMT_A8R8G8B8, 0, 4 }; return true;
		case 14: out = { D3DFMT_DXT1, 8, 0 }; return true;
		case 15: out = { D3DFMT_DXT3, 16, 0 }; return true;
		case 16: out = { D3DFMT_DXT5, 16, 0 }; return true;
		default: return false; // AY8, P8 bump maps...: not worth it for gun skins
		}
	}
}

IDirect3DTexture9* WeaponVisuals::GetTexture(uint32_t bitmapTagID)
{
	if ((bitmapTagID & 0xffff) == 0xffff)
	{
		return nullptr;
	}
	auto it = textures.find(bitmapTagID);
	if (it != textures.end())
	{
		return it->second;
	}
	IDirect3DTexture9* texture = LoadTexture(bitmapTagID);
	textures[bitmapTagID] = texture;
	return texture;
}

void WeaponVisuals::ReleaseTextures()
{
	for (auto& entry : textures)
	{
		if (entry.second)
		{
			entry.second->Release();
		}
	}
	textures.clear();
}

IDirect3DTexture9* WeaponVisuals::LoadTexture(uint32_t bitmapTagID)
{
	auto fail = [&](const char* why) -> IDirect3DTexture9*
	{
		Logger::log << "[WeaponModels] Texture " << std::hex << bitmapTagID << std::dec << ": " << why << " (that part stays a flat colour)" << std::endl;
		return nullptr;
	};

	std::ifstream mapFile(mapPath, std::ios::binary);
	if (!mapFile)
	{
		return fail("can't open the map file");
	}
	auto read = [&](uint32_t address, void* out, uint32_t size) -> bool
	{
		if (!ValidTagRange(address, size))
		{
			return false;
		}
		mapFile.clear();
		mapFile.seekg(static_cast<std::streamoff>(fileTagOffset) + (address - static_cast<uint32_t>(TagBase)));
		return static_cast<bool>(mapFile.read(reinterpret_cast<char*>(out), size));
	};

	// The bitmap's tag entry
	const uint32_t index = bitmapTagID & 0xffff;
	if (index >= header.count)
	{
		return fail("tag index out of range");
	}
	uint8_t entry[32] = {};
	if (!read(header.tagArray + index * 32, entry, sizeof(entry)))
	{
		return fail("couldn't read its tag entry");
	}
	uint32_t group, id, data;
	memcpy(&group, entry, 4);
	memcpy(&id, entry + 0x0C, 4);
	memcpy(&data, entry + 0x14, 4);
	if (group != FourCC_Bitmap || id != bitmapTagID || !ValidTagRange(data, 0x6C))
	{
		return fail("tag entry isn't this bitmap");
	}

	// First image
	uint32_t imageCount = 0, imageAddress = 0;
	read(data + 0x60, &imageCount, 4);
	read(data + 0x64, &imageAddress, 4);
	uint8_t image[48] = {};
	if (imageCount == 0 || imageCount > 4096 || !read(imageAddress, image, sizeof(image)))
	{
		return fail("no images");
	}
	uint16_t width, height, depth, type, format, flags;
	uint32_t pixelOffset, pixelSize;
	memcpy(&width, image + 0x04, 2);
	memcpy(&height, image + 0x06, 2);
	memcpy(&depth, image + 0x08, 2);
	memcpy(&type, image + 0x0A, 2);
	memcpy(&format, image + 0x0C, 2);
	memcpy(&flags, image + 0x0E, 2);
	memcpy(&pixelOffset, image + 0x18, 4);
	memcpy(&pixelSize, image + 0x1C, 4);

	if (memcmp(image, "mtib", 4) != 0)
	{
		return fail("image header isn't 'bitm'");
	}
	if (type != 0 || depth > 1 || width == 0 || height == 0 || width > 4096 || height > 4096)
	{
		return fail("not a plain 2D image");
	}
	if (flags & (0x4 | 0x8))
	{
		return fail("palettized or swizzled");
	}
	HaloFormat halo;
	if (!LookupFormat(format, halo))
	{
		return fail("unsupported pixel format");
	}

	uint32_t rows, rowBytes;
	if (halo.blockBytes)
	{
		if ((width & 3) || (height & 3))
		{
			return fail("compressed image size isn't a multiple of 4");
		}
		rows = height / 4;
		rowBytes = (width / 4) * halo.blockBytes;
	}
	else
	{
		rows = height;
		rowBytes = width * halo.pixelBytes;
	}
	const uint32_t level0Bytes = rows * rowBytes;
	if (level0Bytes > pixelSize)
	{
		return fail("pixel data is smaller than the image");
	}

	// Pixels: in bitmaps.map next to the map, or in the map itself
	std::vector<uint8_t> pixels(level0Bytes);
	{
		const std::string source = (flags & 0x100) ? (std::filesystem::path(mapPath).parent_path() / "bitmaps.map").string() : mapPath;
		std::ifstream pixelFile(source, std::ios::binary);
		if (!pixelFile)
		{
			return fail("can't open bitmaps.map");
		}
		pixelFile.seekg(0, std::ios::end);
		const uint64_t fileSize = static_cast<uint64_t>(pixelFile.tellg());
		if (static_cast<uint64_t>(pixelOffset) + level0Bytes > fileSize)
		{
			return fail("pixel data is past the end of the file");
		}
		pixelFile.seekg(pixelOffset);
		if (!pixelFile.read(reinterpret_cast<char*>(pixels.data()), pixels.size()))
		{
			return fail("couldn't read the pixel data");
		}
	}

	// Into a system memory texture, then copied to the graphics card (the device is D3D9Ex: no managed pool)
	IDirect3DDevice9* device = Helpers::GetDirect3DDevice9();
	if (!device)
	{
		return fail("no graphics device yet");
	}
	IDirect3DTexture9* staging = nullptr;
	if (FAILED(device->CreateTexture(width, height, 1, 0, halo.format, D3DPOOL_SYSTEMMEM, &staging, nullptr)) || !staging)
	{
		return fail("the graphics card refused the format");
	}
	D3DLOCKED_RECT locked;
	if (FAILED(staging->LockRect(0, &locked, nullptr, 0)))
	{
		staging->Release();
		return fail("couldn't fill the texture");
	}
	for (uint32_t row = 0; row < rows; row++)
	{
		memcpy(static_cast<uint8_t*>(locked.pBits) + row * locked.Pitch, pixels.data() + row * rowBytes, rowBytes);
	}
	staging->UnlockRect(0);

	IDirect3DTexture9* texture = nullptr;
	if (FAILED(device->CreateTexture(width, height, 1, 0, halo.format, D3DPOOL_DEFAULT, &texture, nullptr)) || !texture)
	{
		staging->Release();
		return fail("couldn't create the texture on the graphics card");
	}
	const HRESULT copied = device->UpdateTexture(staging, texture);
	staging->Release();
	if (FAILED(copied))
	{
		texture->Release();
		return fail("couldn't copy the texture to the graphics card");
	}

	Logger::log << "[WeaponModels] Loaded texture " << std::hex << bitmapTagID << std::dec << ": " << width << "x" << height << ", format " << format
		<< ((flags & 0x100) ? " (bitmaps.map)" : " (map)") << std::endl;
	return texture;
}

const WeaponVisuals::Mesh* WeaponVisuals::GetWeaponWorldModel(const HaloID& weaponTag)
{
	const uint8_t* weapon = GetTagData(weaponTag, FourCC_Weapon);
	HaloID model;
	return weapon && GetTagRef(weapon, 0x28, model) ? GetModel(model) : nullptr;
}

const WeaponVisuals::Mesh* WeaponVisuals::GetWeaponFirstPersonModel(const HaloID& weaponTag)
{
	const uint8_t* weapon = GetTagData(weaponTag, FourCC_Weapon);
	HaloID model;
	return weapon && GetTagRef(weapon, 0x45C, model) ? GetModel(model) : nullptr;
}

bool WeaponVisuals::FindWeaponTag(const char* nameEnding, HaloID& out)
{
	auto cached = weaponTagsByName.find(nameEnding);
	if (cached != weaponTagsByName.end())
	{
		memcpy(&out, &cached->second, sizeof(out));
		return cached->second != 0xffffffff;
	}
	weaponTagsByName[nameEnding] = 0xffffffff;

	const TagHeader live = ReadTag<TagHeader>(static_cast<uint32_t>(TagBase));
	if (live.magic != FourCC_Tags || live.count > 65535 || !ValidTagRange(live.tagArray, live.count * 32))
	{
		return false;
	}
	const size_t endingLength = strlen(nameEnding);
	for (uint32_t i = 0; i < live.count; i++)
	{
		const uint32_t entry = live.tagArray + i * 32;
		if (ReadTag<uint32_t>(entry) != FourCC_Weapon)
		{
			continue;
		}
		const uint32_t namePtr = ReadTag<uint32_t>(entry + 0x10);
		if (!ValidTagRange(namePtr, 1))
		{
			continue;
		}
		// Copy in small chunks up to the end of the name, so a name near the end of readable memory still works
		char name[257] = {};
		bool bRead = true;
		for (uint32_t chunk = 0; chunk < 256 && bRead; chunk += 32)
		{
			bRead = ValidTagRange(namePtr + chunk, 32) && SafeCopy(name + chunk, namePtr + chunk, 32);
			if (memchr(name + chunk, 0, 32))
			{
				break;
			}
		}
		if (!bRead && name[0] == 0)
		{
			continue;
		}
		const size_t length = strnlen(name, 256);
		if (length >= endingLength && strncmp(name + length - endingLength, nameEnding, endingLength) == 0)
		{
			const uint32_t raw = ReadTag<uint32_t>(entry + 0x0C);
			memcpy(&out, &raw, sizeof(out));
			weaponTagsByName[nameEnding] = raw;
			return true;
		}
	}
	return false;
}

float WeaponVisuals::GetGunLength(const HaloID& weaponTag)
{
	const uint32_t key = KeyOf(weaponTag);
	auto it = gunLengths.find(key);
	if (it != gunLengths.end())
	{
		return it->second;
	}
	const Mesh* mesh = GetWeaponWorldModel(weaponTag);
	const float length = mesh ? Game::instance.WorldToMetres(mesh->boundsMax.x) : -1.0f;
	if (mesh || !IsEnabled())
	{
		gunLengths[key] = length;
	}
	return length;
}

unsigned long WeaponVisuals::ColourFor(int weaponType)
{
	switch (static_cast<WeaponType>(weaponType))
	{
	case WeaponType::PlasmaPistol:
	case WeaponType::PlasmaRifle:
		return 0x8C82B4; // Covenant blue-purple
	case WeaponType::Needler:
		return 0xA07898;
	default:
		return 0x8C968C; // UNSC grey-green
	}
}

static unsigned long Shade(unsigned long colour, int alpha, const Vector3& normal)
{
	static const Vector3 light = []() { Vector3 l(0.3f, 0.2f, 0.93f); l.normalize(); return l; }();
	float lit = 0.5f + 0.5f * (std::max)(0.0f, normal.dot(light));
	lit += 0.15f * (std::max)(0.0f, -normal.dot(light)); // a little fill light from below
	const int r = (std::min)(255, static_cast<int>(((colour >> 16) & 255) * lit));
	const int g = (std::min)(255, static_cast<int>(((colour >> 8) & 255) * lit));
	const int b = (std::min)(255, static_cast<int>((colour & 255) * lit));
	return (static_cast<unsigned long>(alpha & 255) << 24) | (r << 16) | (g << 8) | b;
}

void WeaponVisuals::DrawModel(const Mesh& mesh, const Matrix3& rotation, const Vector3& origin, unsigned long colour, int alpha, float scale)
{
	std::vector<InGameRenderer::MeshVertex> out;
	out.reserve(mesh.indices.size());
	for (uint32_t index : mesh.indices)
	{
		const Vertex& v = mesh.vertices[index];
		const Vector3 p = origin + rotation * (v.position * scale);
		const Vector3 n = rotation * v.normal;
		out.push_back({ p.x, p.y, p.z, Shade(colour, alpha, n) });
	}
	Game::instance.inGameRenderer.DrawMesh(std::move(out), alpha < 255);
}

static unsigned long ShadeTextured(int alpha, const Vector3& normal)
{
	// Lighting only (the texture brings the colour): a bit brighter than the flat models so the skins read well
	static const Vector3 light = []() { Vector3 l(0.3f, 0.2f, 0.93f); l.normalize(); return l; }();
	float lit = 0.62f + 0.45f * (std::max)(0.0f, normal.dot(light)) + 0.12f * (std::max)(0.0f, -normal.dot(light));
	const int level = (std::min)(255, static_cast<int>(255.0f * lit));
	return (static_cast<unsigned long>(alpha & 255) << 24) | (level << 16) | (level << 8) | level;
}

void WeaponVisuals::DrawModelTextured(const Mesh& mesh, const Matrix3& rotation, const Vector3& origin, unsigned long fallbackColour, int alpha, float scale)
{
	if (!c_Textured || !c_Textured->Value() || mesh.sections.empty())
	{
		DrawModel(mesh, rotation, origin, fallbackColour, alpha, scale);
		return;
	}

	const bool bTranslucent = alpha < 255;
	std::vector<InGameRenderer::MeshVertex> flat;
	for (const Section& section : mesh.sections)
	{
		const uint32_t end = (std::min)(static_cast<uint32_t>(mesh.indices.size()), section.firstIndex + section.indexCount);
		if (section.blend == Blend::Meter)
		{
			continue; // gauges need the weapon's live values: only drawn on the animated first person gun
		}
		if (section.texture)
		{
			const bool bGlow = section.blend == Blend::Additive;
			const unsigned long glow = 0xFF000000UL | (static_cast<unsigned long>(alpha & 255) * 0x010101UL);
			std::vector<InGameRenderer::TexturedMeshVertex> out;
			out.reserve(end - section.firstIndex);
			for (uint32_t i = section.firstIndex; i < end; i++)
			{
				const Vertex& v = mesh.vertices[mesh.indices[i]];
				const Vector3 p = origin + rotation * (v.position * scale);
				const Vector3 n = rotation * v.normal;
				out.push_back({ p.x, p.y, p.z, bGlow ? glow : ShadeTextured(alpha, n), v.u, v.v });
			}
			if (bGlow)
			{
				Game::instance.inGameRenderer.DrawAdditiveMesh(std::move(out), section.texture);
			}
			else
			{
				Game::instance.inGameRenderer.DrawTexturedMesh(std::move(out), section.texture, bTranslucent);
			}
		}
		else if (section.blend == Blend::Glass)
		{
			std::vector<InGameRenderer::MeshVertex> glass;
			const int glassAlpha = (static_cast<int>(section.tint >> 24) * alpha) / 255;
			for (uint32_t i = section.firstIndex; i < end; i++)
			{
				const Vertex& v = mesh.vertices[mesh.indices[i]];
				const Vector3 p = origin + rotation * (v.position * scale);
				const Vector3 n = rotation * v.normal;
				glass.push_back({ p.x, p.y, p.z, Shade(section.tint, glassAlpha, n) });
			}
			Game::instance.inGameRenderer.DrawMesh(std::move(glass), true);
		}
		else
		{
			for (uint32_t i = section.firstIndex; i < end; i++)
			{
				const Vertex& v = mesh.vertices[mesh.indices[i]];
				const Vector3 p = origin + rotation * (v.position * scale);
				const Vector3 n = rotation * v.normal;
				flat.push_back({ p.x, p.y, p.z, Shade(fallbackColour, alpha, n) });
			}
		}
	}
	if (!flat.empty())
	{
		Game::instance.inGameRenderer.DrawMesh(std::move(flat), bTranslucent);
	}
}

void WeaponVisuals::DrawPouch(const Vector3& centre, const Vector3& forward, const Vector3& left, const Vector3& up, bool bHighlighted, bool bHasMagazines)
{
	std::vector<InGameRenderer::MeshVertex> out;
	const float m = Game::instance.MetresToWorld(1.0f);

	// Axis aligned box in the pouch's frame: half sizes in metres along forward/left/up
	auto box = [&](const Vector3& offset, const Vector3& half, unsigned long colour)
	{
		const Vector3 c = centre + (forward * offset.x + left * offset.y + up * offset.z) * m;
		const Vector3 axes[3] = { forward, left, up };
		const float h[3] = { half.x * m, half.y * m, half.z * m };
		for (int axis = 0; axis < 3; axis++)
		{
			for (int sign = -1; sign <= 1; sign += 2)
			{
				const Vector3 n = axes[axis] * static_cast<float>(sign);
				const Vector3 u = axes[(axis + 1) % 3] * h[(axis + 1) % 3];
				const Vector3 w = axes[(axis + 2) % 3] * h[(axis + 2) % 3];
				const Vector3 f = c + n * h[axis];
				const Vector3 corners[4] = { f - u - w, f + u - w, f + u + w, f - u + w };
				const unsigned long shaded = Shade(colour, bHighlighted ? 150 : 255, n);
				const int order[6] = { 0, 1, 2, 0, 2, 3 };
				for (int k : order)
				{
					out.push_back({ corners[k].x, corners[k].y, corners[k].z, shaded });
				}
			}
		}
	};

	const unsigned long cloth = bHighlighted ? 0x7FA0B8 : 0x4E5A34;  // olive drab, light blue tint when in reach
	const unsigned long flap = bHighlighted ? 0x6A8CA4 : 0x434E2C;
	box(Vector3(0.0f, 0.0f, 0.0f), Vector3(0.022f, 0.040f, 0.055f), cloth);            // body
	box(Vector3(0.026f, 0.0f, -0.005f), Vector3(0.004f, 0.034f, 0.035f), flap);       // front panel
	if (bHasMagazines)
	{
		box(Vector3(0.0f, 0.012f, 0.068f), Vector3(0.012f, 0.014f, 0.014f), 0x2A2A2A); // magazine tops
		box(Vector3(0.0f, -0.016f, 0.066f), Vector3(0.012f, 0.014f, 0.012f), 0x2A2A2A);
	}
	// See-through while your hand is in it, so it never hides your hand
	Game::instance.inGameRenderer.DrawMesh(std::move(out), bHighlighted);
}

bool WeaponVisuals::GetTriggerInfo(const HaloID& weaponTag, int trigger, TriggerInfo& out)
{
	const uint8_t* weapon = GetTagData(weaponTag, FourCC_Weapon);
	if (!weapon || trigger < 0)
	{
		return false;
	}
	const uint32_t base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(weapon));
	const uint32_t count = ReadTag<uint32_t>(base + 0x4FC);
	const uint32_t address = ReadTag<uint32_t>(base + 0x500);
	if (static_cast<uint32_t>(trigger) >= count || count > 8 || !ValidTagRange(address, count * 0x114))
	{
		return false;
	}
	const uint32_t t = address + trigger * 0x114;
	out.weaponFlags = ReadTag<uint32_t>(base + 0x308);
	out.rateUp = ReadTag<float>(t + 0xF8);
	out.rateDown = ReadTag<float>(t + 0xFC);
	out.flags = ReadTag<uint32_t>(t + 0x00);
	out.rateFrom = ReadTag<float>(t + 0x04);
	out.rateTo = ReadTag<float>(t + 0x08);
	out.spinUp = ReadTag<float>(t + 0x0C);
	out.magazine = ReadTag<int16_t>(t + 0x20);
	out.roundsPerShot = ReadTag<int16_t>(t + 0x22);
	out.chargingTime = ReadTag<float>(t + 0x48);
	if (!std::isfinite(out.chargingTime) || out.chargingTime < 0.0f || out.chargingTime > 30.0f)
	{
		out.chargingTime = 0.0f;
	}
	out.triggerCount = count;
	out.ageRatePenalty = ReadTag<float>(base + 0x444);
	if (!std::isfinite(out.ageRatePenalty) || out.ageRatePenalty < 0.0f || out.ageRatePenalty > 10.0f)
	{
		out.ageRatePenalty = 0.0f;
	}
	return true;
}

void WeaponVisuals::GetWeaponFunctionOutputs(const HaloID& weaponTag, const uint8_t* weaponObject, float charge, float outputs[4])
{
	for (int i = 0; i < 4; i++)
	{
		outputs[i] = 0.0f;
	}
	const uint8_t* weapon = GetTagData(weaponTag, FourCC_Weapon);
	if (!weapon || !weaponObject)
	{
		return;
	}
	auto objectFloat = [&](int offset)
	{
		float v;
		memcpy(&v, weaponObject + offset, sizeof(v));
		return std::isfinite(v) ? (std::max)(0.0f, (std::min)(v, 1.0f)) : 0.0f;
	};
	const uint32_t base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(weapon));
	float inputs[4];
	for (int i = 0; i < 4; i++)
	{
		switch (ReadTag<int16_t>(base + 0x330 + 2 * i))
		{
		case 1:  inputs[i] = objectFloat(0x23C); break; // heat
		case 10: inputs[i] = (std::max)(0.0f, (std::min)(charge, 1.0f)); break; // primary charged
		case 12: inputs[i] = objectFloat(0x244); break; // illumination
		case 13: inputs[i] = objectFloat(0x240); break; // age (battery used)
		default: inputs[i] = 0.0f; break;
		}
	}
	const uint32_t count = ReadTag<uint32_t>(base + 0x158);
	const uint32_t address = ReadTag<uint32_t>(base + 0x15C);
	if (count == 0 || count > 16 || !ValidTagRange(address, count * 360))
	{
		return;
	}
	for (uint32_t i = 0; i < count && i < 4; i++)
	{
		const uint32_t function = address + i * 360;
		const uint32_t flags = ReadTag<uint32_t>(function + 0x00);
		const uint16_t scaleBy = ReadTag<uint16_t>(function + 0x0C);
		float value = (scaleBy >= 1 && scaleBy <= 4) ? inputs[scaleBy - 1] : 0.0f;
		if (flags & 1)
		{
			value = 1.0f - value;
		}
		outputs[i] = value;
	}
}

HaloID WeaponVisuals::CurrentWeaponTag()
{
	HaloID none = { 0xffff, 0xffff };
	BaseDynamicObject* player = Helpers::GetLocalPlayer();
	if (!player)
	{
		return none;
	}
	const uint8_t* raw = reinterpret_cast<const uint8_t*>(player);
	int16_t index;
	memcpy(&index, raw + 0x2F2, sizeof(index));
	if (index < 0 || index > 3)
	{
		return none;
	}
	HaloID weaponID;
	memcpy(&weaponID, raw + 0x2F8 + 4 * index, sizeof(weaponID));
	ObjectTable& table = Helpers::GetObjectTable();
	if (weaponID.id == 0xffff || weaponID.index >= table.currentSize || table.elements[weaponID.index].id != weaponID.id)
	{
		return none;
	}
	BaseDynamicObject* weapon = table.elements[weaponID.index].dynamicObject;
	return weapon ? weapon->tagID : none;
}

// ---- Anchors ----

WeaponVisuals::Anchor WeaponVisuals::HandAnchor(bool bGunHand)
{
	const ControllerRole role = bGunHand ? HandInputs::GunHand() : HandInputs::FreeHand();
	return role == ControllerRole::Left ? AnchorLeftHand : AnchorRightHand;
}

bool WeaponVisuals::GetAnchorTransform(int anchor, Matrix4& out)
{
	IVR* vr = Game::instance.GetVR();
	if (!vr)
	{
		return false;
	}
	const Vector3 camera = Helpers::GetCamera().position;
	const float toWorld = Game::instance.MetresToWorld(1.0f);
	out = Matrix4();

	if (anchor == AnchorHead)
	{
		// Same frame the holsters and pouches are placed in: headset position, yaw only
		const Matrix4 hmd = vr->GetHMDTransform(true);
		const Vector3 headPos = hmd * Vector3(0.0f, 0.0f, 0.0f);
		Vector3 forward = hmd.getLeftAxis();
		forward.z = 0.0f;
		if (forward.lengthSqr() < 1e-6f)
		{
			forward = Vector3(1.0f, 0.0f, 0.0f);
		}
		forward.normalize();
		const Vector3 up(0.0f, 0.0f, 1.0f);
		out.setColumn(0, forward);
		out.setColumn(1, up.cross(forward));
		out.setColumn(2, up);
		out.setColumn(3, camera + headPos * toWorld);
		return true;
	}
	if (anchor == AnchorLeftHand || anchor == AnchorRightHand)
	{
		const Matrix4 controller = vr->GetControllerTransform(anchor == AnchorLeftHand ? ControllerRole::Left : ControllerRole::Right, true);
		const Vector3 position = controller * Vector3(0.0f, 0.0f, 0.0f);
		out.setColumn(0, controller.getLeftAxis());
		out.setColumn(1, controller.getUpAxis());
		out.setColumn(2, controller.getForwardAxis());
		out.setColumn(3, camera + position * toWorld);
		return true;
	}
	return false;
}

void WeaponVisuals::BeginAnchor(Anchor anchor)
{
	Matrix4 transform;
	if (anchor != AnchorNone && GetAnchorTransform(anchor, transform))
	{
		Game::instance.inGameRenderer.BeginMeshAnchor(anchor, transform);
	}
	else
	{
		Game::instance.inGameRenderer.EndMeshAnchor();
	}
}

void WeaponVisuals::EndAnchor()
{
	Game::instance.inGameRenderer.EndMeshAnchor();
}

void WeaponVisuals::ReanchorQueuedMeshes()
{
	Game::instance.inGameRenderer.ReanchorMeshes(&WeaponVisuals::GetAnchorTransform);
}

void WeaponVisuals::CaptureViewModel(const Bone* bones, int numBones, const Transform* transforms, const HaloID& weaponTag)
{
	if (!bones || !transforms || numBones <= 0 || numBones > 64)
	{
		bViewValid = false;
		return;
	}
	if (static_cast<int>(viewBoneNames.size()) != numBones || KeyOf(viewWeaponTag) != KeyOf(weaponTag))
	{
		viewBoneNames.resize(numBones);
		for (int i = 0; i < numBones; i++)
		{
			viewBoneNames[i].assign(bones[i].BoneName, strnlen(bones[i].BoneName, 32));
		}
	}
	viewTransforms.assign(transforms, transforms + numBones);
	viewWeaponTag = weaponTag;
	bViewValid = true;
	// The view model follows the gun hand: remember where it was, so a highlight drawn from these bones next frame
	// can be moved along with the hand
	viewAnchor = HandAnchor(true);
	if (!GetAnchorTransform(viewAnchor, viewAnchorTransform))
	{
		viewAnchor = AnchorNone;
	}
}

// ---- A second first person gun (the off-hand gun), posed by the mod's own animation player ----

static const uint32_t FourCC_Globals = 0x6D617467; // 'matg'

static Matrix4 ToMatrix4(const Matrix3& rotation, const Vector3& position, float scale = 1.0f)
{
	Matrix4 m;
	m.setColumn(0, rotation.getColumn(0) * scale);
	m.setColumn(1, rotation.getColumn(1) * scale);
	m.setColumn(2, rotation.getColumn(2) * scale);
	m.setColumn(3, position);
	return m;
}

static Matrix4 ToMatrix4(const Transform& t)
{
	Matrix3 rotation;
	for (int k = 0; k < 9; k++)
	{
		const_cast<float*>(rotation.get())[k] = t.rotation[k];
	}
	// Scale 0 is how the mod hides parts of a first person model (upper arms, forearms): keep it
	const float scale = std::isfinite(t.scale) ? (std::max)(0.0f, (std::min)(t.scale, 100.0f)) : 1.0f;
	return ToMatrix4(rotation, t.translation, scale);
}

const WeaponVisuals::Mesh* WeaponVisuals::GetHandsModel()
{
	// Chief's first person arms: globals tag, "first person interface" block (+0x17C), hands model reference first
	if (!bHandsModelResolved)
	{
		bHandsModelResolved = true;
		const TagHeader live = ReadTag<TagHeader>(static_cast<uint32_t>(TagBase));
		if (live.magic == FourCC_Tags && live.count < 65536 && ValidTagRange(live.tagArray, live.count * 32))
		{
			for (uint32_t i = 0; i < live.count; i++)
			{
				const uint32_t entry = live.tagArray + i * 32;
				if (ReadTag<uint32_t>(entry) != FourCC_Globals)
				{
					continue;
				}
				const uint32_t data = ReadTag<uint32_t>(entry + 0x14);
				const uint32_t count = ReadTag<uint32_t>(data + 0x17C);
				const uint32_t block = ReadTag<uint32_t>(data + 0x180);
				if (count >= 1 && ValidTagRange(block, 0x10) && ReadTag<uint32_t>(block) == FourCC_Model)
				{
					const uint32_t raw = ReadTag<uint32_t>(block + 0x0C);
					memcpy(&handsModelTag, &raw, sizeof(handsModelTag));
				}
				break;
			}
		}
		if (handsModelTag.id == 0xffff)
		{
			Logger::log << "[WeaponModels] Couldn't find Chief's first person hands model (no hand on the off-hand gun)" << std::endl;
		}
	}
	return handsModelTag.id != 0xffff ? GetModel(handsModelTag) : nullptr;
}

const WeaponVisuals::Mesh* WeaponVisuals::GetGrenadeModel(int type)
{
	if (type < 0 || type > 1)
	{
		return nullptr;
	}
	if (!bGrenadeModelsResolved)
	{
		bGrenadeModelsResolved = true;
		static const uint32_t FourCC_Equipment = 0x65716970; // 'eqip'
		const TagHeader live = ReadTag<TagHeader>(static_cast<uint32_t>(TagBase));
		if (live.magic == FourCC_Tags && live.count < 65536 && ValidTagRange(live.tagArray, live.count * 32))
		{
			for (uint32_t i = 0; i < live.count; i++)
			{
				const uint32_t entry = live.tagArray + i * 32;
				if (ReadTag<uint32_t>(entry) != FourCC_Globals)
				{
					continue;
				}
				const uint32_t data = ReadTag<uint32_t>(entry + 0x14);
				const uint32_t count = ReadTag<uint32_t>(data + 0x128);
				const uint32_t block = ReadTag<uint32_t>(data + 0x12C);
				for (uint32_t g = 0; g < count && g < 2 && ValidTagRange(block + g * 68, 68); g++)
				{
					const uint32_t element = block + g * 68;
					if (ReadTag<uint32_t>(element + 0x24) != FourCC_Equipment)
					{
						continue;
					}
					HaloID equipment;
					const uint32_t raw = ReadTag<uint32_t>(element + 0x30);
					memcpy(&equipment, &raw, sizeof(equipment));
					const uint8_t* equipmentData = GetTagData(equipment, FourCC_Equipment);
					if (!equipmentData)
					{
						continue;
					}
					const uint32_t base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(equipmentData));
					if (ReadTag<uint32_t>(base + 0x28) == FourCC_Model)
					{
						const uint32_t modelRaw = ReadTag<uint32_t>(base + 0x28 + 0x0C);
						memcpy(&grenadeModelTags[g], &modelRaw, sizeof(HaloID));
					}
				}
				break;
			}
		}
		if (grenadeModelTags[0].id == 0xffff || grenadeModelTags[1].id == 0xffff)
		{
			Logger::log << "[WeaponModels] Couldn't find both grenade models (chest slots fall back to circles)" << std::endl;
		}
	}
	return grenadeModelTags[type].id != 0xffff ? GetModel(grenadeModelTags[type]) : nullptr;
}

void WeaponVisuals::DrawModelCentred(const Mesh& mesh, const Vector3& centreWorld, const Vector3& forward, const Vector3& up, int alpha, bool bHighlight,
	unsigned long highlightColour, float scale)
{
	// Model x forward, z up
	Vector3 f = forward;
	Vector3 u = up;
	if (f.lengthSqr() < 1e-8f || u.lengthSqr() < 1e-8f)
	{
		return;
	}
	f.normalize();
	Vector3 l = u.cross(f);
	if (l.lengthSqr() < 1e-8f)
	{
		return;
	}
	l.normalize();
	u = f.cross(l);
	Matrix3 rotation;
	rotation.setColumn(0, f);
	rotation.setColumn(1, l);
	rotation.setColumn(2, u);
	const Vector3 centre = (mesh.boundsMin + mesh.boundsMax) * 0.5f;
	const Vector3 origin = centreWorld - rotation * (centre * scale);
	DrawModelTextured(mesh, rotation, origin, ColourFor(0), alpha, scale);
	if (bHighlight)
	{
		// A slightly bigger see-through shell around it
		const float outline = scale * 1.12f;
		DrawModel(mesh, rotation, centreWorld - rotation * (centre * outline), highlightColour ? highlightColour : HighlightColour, 90, outline);
	}
}

void WeaponVisuals::DrawSkinned(const Mesh& mesh, const std::vector<Matrix4>& nodeMatrices, const std::vector<bool>& nodeShown, unsigned long fallbackColour, int alpha)
{
	const bool bTranslucent = alpha < 255;
	const bool bTextured = c_Textured && c_Textured->Value();
	const int nodeCount = static_cast<int>(nodeMatrices.size());

	auto skin = [&](const Vertex& v, Vector3& p, Vector3& n) -> bool
	{
		if (v.node < 0 || v.node >= nodeCount)
		{
			return false;
		}
		const Matrix4& m0 = nodeMatrices[v.node];
		p = m0 * v.position;
		Vector3 tip = m0 * (v.position + v.normal);
		// (A second node that isn't drawn - e.g. the other hand's branch - would drag the vertex to it: use the first only)
		if (v.node1 >= 0 && v.node1 < nodeCount && v.node1 < static_cast<int>(nodeShown.size()) && nodeShown[v.node1] && v.weight < 0.999f)
		{
			const Matrix4& m1 = nodeMatrices[v.node1];
			p = p * v.weight + (m1 * v.position) * (1.0f - v.weight);
			tip = tip * v.weight + (m1 * (v.position + v.normal)) * (1.0f - v.weight);
		}
		n = tip - p;
		if (n.lengthSqr() > 1e-12f)
		{
			n.normalize();
		}
		return true;
	};
	auto shown = [&](const Vertex& v) { return v.node >= 0 && v.node < nodeCount && v.node < static_cast<int>(nodeShown.size()) && nodeShown[v.node]; };

	std::vector<InGameRenderer::MeshVertex> flat;
	std::vector<InGameRenderer::MeshVertex> glass;
	auto drawRange = [&](uint32_t first, uint32_t end, const Section* section)
	{
		IDirect3DTexture9* texture = (bTextured && section) ? section->texture : nullptr;
		const Blend blend = section ? section->blend : Blend::Opaque;
		std::vector<InGameRenderer::TexturedMeshVertex> textured;
		for (uint32_t i = first; i + 3 <= end && i + 2 < mesh.indices.size(); i += 3)
		{
			const Vertex* tri[3] = { &mesh.vertices[mesh.indices[i]], &mesh.vertices[mesh.indices[i + 1]], &mesh.vertices[mesh.indices[i + 2]] };
			if (!shown(*tri[0]) || !shown(*tri[1]) || !shown(*tri[2]))
			{
				continue;
			}
			Vector3 p[3], n[3];
			if (!skin(*tri[0], p[0], n[0]) || !skin(*tri[1], p[1], n[1]) || !skin(*tri[2], p[2], n[2]))
			{
				continue;
			}
			for (int k = 0; k < 3; k++)
			{
				if (blend == Blend::Glass && bTextured)
				{
					const int glassAlpha = (static_cast<int>(section->tint >> 24) * alpha) / 255;
					glass.push_back({ p[k].x, p[k].y, p[k].z, Shade(section->tint, glassAlpha, n[k]) });
				}
				else if (texture && (blend == Blend::Additive || blend == Blend::Meter))
				{
					const unsigned long level = static_cast<unsigned long>(alpha & 255);
					textured.push_back({ p[k].x, p[k].y, p[k].z, 0xFF000000UL | (level << 16) | (level << 8) | level, tri[k]->u, tri[k]->v });
				}
				else if (texture)
				{
					textured.push_back({ p[k].x, p[k].y, p[k].z, ShadeTextured(alpha, n[k]), tri[k]->u, tri[k]->v });
				}
				else
				{
					flat.push_back({ p[k].x, p[k].y, p[k].z, Shade(fallbackColour, alpha, n[k]) });
				}
			}
		}
		if (!textured.empty() && blend == Blend::Meter)
		{
			// Lit where the map's alpha is below the value (gradient colour), the rest in the background colour
			const MeterInfo& meter = section->meter;
			float value = 0.0f;
			if (meter.source >= 1 && meter.source <= 4 && drawOutputs)
			{
				value = (std::max)(0.0f, (std::min)(drawOutputs[meter.source - 1], 1.0f));
			}
			const float fade = (alpha & 255) / 255.0f;
			auto colour = [&](const float rgb[3], float scale)
			{
				auto c = [&](float v) { return static_cast<unsigned long>((std::max)(0.0f, (std::min)(v * scale * fade, 1.0f)) * 255.0f); };
				return 0xFF000000UL | (c(rgb[0]) << 16) | (c(rgb[1]) << 8) | c(rgb[2]);
			};
			const unsigned char level = static_cast<unsigned char>(value * 255.0f + 0.5f);
			if (meter.backgroundOpacity > 0.01f)
			{
				std::vector<InGameRenderer::TexturedMeshVertex> background = textured;
				const unsigned long c = colour(meter.backgroundColour, meter.backgroundOpacity);
				for (auto& v : background)
				{
					v.color = c;
				}
				Game::instance.inGameRenderer.DrawMeterMesh(std::move(background), texture, level, false);
			}
			if (meter.meterOpacity > 0.01f && level > 0)
			{
				float gradient[3];
				for (int c = 0; c < 3; c++)
				{
					gradient[c] = meter.minColour[c] + (meter.maxColour[c] - meter.minColour[c]) * value;
				}
				const unsigned long c = colour(gradient, meter.meterOpacity);
				for (auto& v : textured)
				{
					v.color = c;
				}
				Game::instance.inGameRenderer.DrawMeterMesh(std::move(textured), texture, level, true);
			}
		}
		else if (!textured.empty())
		{
			if (blend == Blend::Additive)
			{
				Game::instance.inGameRenderer.DrawAdditiveMesh(std::move(textured), texture);
			}
			else
			{
				Game::instance.inGameRenderer.DrawTexturedMesh(std::move(textured), texture, bTranslucent);
			}
		}
	};

	if (mesh.sections.empty())
	{
		drawRange(0, static_cast<uint32_t>(mesh.indices.size()), nullptr);
	}
	for (const Section& section : mesh.sections)
	{
		drawRange(section.firstIndex, section.firstIndex + section.indexCount, &section);
	}
	if (!flat.empty())
	{
		Game::instance.inGameRenderer.DrawMesh(std::move(flat), bTranslucent);
	}
	if (!glass.empty())
	{
		Game::instance.inGameRenderer.DrawMesh(std::move(glass), true);
	}
}

bool WeaponVisuals::DrawFirstPerson(const HaloID& weaponTag, const std::vector<std::string>& boneNames, const std::vector<Transform>& boneWorld,
	const PoseTweaks* tweaks, int anchor, const Matrix4& anchorTransform, int alpha, const float* functionOutputs)
{
	if (!IsEnabled() || boneNames.empty() || boneNames.size() != boneWorld.size())
	{
		return false;
	}
	const Mesh* gun = GetWeaponFirstPersonModel(weaponTag);
	const Mesh* hands = GetHandsModel();
	if (!gun)
	{
		return false;
	}

	// Each model node's matrix: the bone with the same name, times the inverse of the node's default pose
	// (the same thing Halo does to draw its own first person gun)
	auto matricesFor = [&](const Mesh& mesh, std::vector<Matrix4>& out, std::vector<bool>& shown) -> int
	{
		out.assign(mesh.nodes.size(), Matrix4());
		shown.assign(mesh.nodes.size(), false);
		int found = 0;
		for (size_t n = 0; n < mesh.nodes.size(); n++)
		{
			size_t bone = boneNames.size();
			for (size_t b = 0; b < boneNames.size(); b++)
			{
				if (boneNames[b] == mesh.nodes[n].name)
				{
					bone = b;
					break;
				}
			}
			if (bone >= boneNames.size())
			{
				continue;
			}
			Matrix4 inverseDefault = ToMatrix4(mesh.nodes[n].rotation, mesh.nodes[n].position);
			inverseDefault.invertAffine();
			out[n] = ToMatrix4(boneWorld[bone]) * inverseDefault;
			shown[n] = true;
			found++;
		}
		return found;
	};

	std::vector<Matrix4> gunMatrices, handMatrices;
	std::vector<bool> gunShown, handShown;
	if (matricesFor(*gun, gunMatrices, gunShown) == 0)
	{
		return false; // these bones don't belong to this gun
	}

	// Reload tweaks: magazine out (hidden), slide pulled back (moved), magazine carried in the other hand
	std::vector<bool> heldShown;
	Matrix4 heldShift;
	bool bDrawHeld = false;
	if (tweaks)
	{
		Matrix4 move;
		move.setColumn(3, tweaks->moveWorld);
		heldShown.assign(gun->nodes.size(), false);
		bool bHeldOrigin = false;
		for (size_t n = 0; n < gun->nodes.size(); n++)
		{
			const char* name = gun->nodes[n].name.c_str();
			const bool bHeldPart = tweaks->bDrawHeld && !tweaks->heldBones.empty() && ManualReloadHandler::BoneNameMatches(name, tweaks->heldBones);
			if (bHeldPart && gunShown[n])
			{
				heldShown[n] = true;
				if (!bHeldOrigin)
				{
					// Shift so this part's origin lands in the other hand
					const Vector3 origin = gunMatrices[n] * gun->nodes[n].position;
					heldShift.setColumn(3, tweaks->heldAtWorld - origin);
					bHeldOrigin = true;
				}
			}
			if (!tweaks->hiddenBones.empty() && ManualReloadHandler::BoneNameMatches(name, tweaks->hiddenBones))
			{
				gunShown[n] = false;
			}
			else if (!tweaks->movedBones.empty() && ManualReloadHandler::BoneNameMatches(name, tweaks->movedBones))
			{
				gunMatrices[n] = move * gunMatrices[n];
			}
		}
		bDrawHeld = bHeldOrigin;
	}

	if (anchor != AnchorNone)
	{
		Game::instance.inGameRenderer.BeginMeshAnchor(anchor, anchorTransform);
	}
	drawOutputs = functionOutputs; // the gauges (only on the gun in the hand, not the held magazine)
	DrawSkinned(*gun, gunMatrices, gunShown, ColourFor(0), alpha);
	drawOutputs = nullptr;
	if (hands && matricesFor(*hands, handMatrices, handShown) > 0)
	{
		DrawSkinned(*hands, handMatrices, handShown, 0xFF6E7060, alpha);
	}
	Game::instance.inGameRenderer.EndMeshAnchor();

	if (bDrawHeld)
	{
		std::vector<Matrix4> heldMatrices(gunMatrices.size());
		for (size_t n = 0; n < gunMatrices.size(); n++)
		{
			heldMatrices[n] = heldShift * gunMatrices[n];
		}
		Matrix4 heldAnchorTransform;
		if (tweaks->heldAnchor != AnchorNone && GetAnchorTransform(tweaks->heldAnchor, heldAnchorTransform))
		{
			Game::instance.inGameRenderer.BeginMeshAnchor(tweaks->heldAnchor, heldAnchorTransform);
		}
		DrawSkinned(*gun, heldMatrices, heldShown, ColourFor(0), alpha);
		Game::instance.inGameRenderer.EndMeshAnchor();
	}
	return true;
}

bool WeaponVisuals::HighlightViewModelPart(int partBone, int poseBone)
{
	if (!bViewValid || !IsEnabled() || partBone < 0 || poseBone < 0
		|| partBone >= static_cast<int>(viewTransforms.size()) || poseBone >= static_cast<int>(viewTransforms.size()))
	{
		return false;
	}

	const Mesh* mesh = GetWeaponFirstPersonModel(viewWeaponTag);
	if (!mesh)
	{
		return false;
	}
	const int partNode = mesh->FindNode(viewBoneNames[partBone].c_str());
	const int poseNode = mesh->FindNode(viewBoneNames[poseBone].c_str());
	if (partNode < 0 || poseNode < 0)
	{
		return false;
	}

	// Where the pose bone is now, relative to where it sits in the model's default pose
	const Transform& t = viewTransforms[poseBone];
	if (partBone == poseBone && t.scale <= 0.01f)
	{
		return false; // outlining a part where it is, but it's hidden right now (an empty needler's needles)
	}
	Matrix3 current;
	for (int i = 0; i < 9; i++)
	{
		const_cast<float*>(current.get())[i] = t.rotation[i];
	}
	const float scale = (t.scale > 0.01f && t.scale < 100.0f) ? t.scale : 1.0f;
	Matrix3 inverseDefault = mesh->nodes[poseNode].rotation;
	inverseDefault.transpose();
	const Vector3 defaultPos = mesh->nodes[poseNode].position;

	std::vector<InGameRenderer::MeshVertex> out;
	for (size_t i = 0; i + 2 < mesh->indices.size(); i += 3)
	{
		const Vertex& a = mesh->vertices[mesh->indices[i]];
		if (a.node != partNode)
		{
			continue;
		}
		for (int k = 0; k < 3; k++)
		{
			const Vertex& v = mesh->vertices[mesh->indices[i + k]];
			const Vector3 p = t.translation + current * (inverseDefault * (v.position - defaultPos)) * scale;
			const Vector3 n = current * (inverseDefault * v.normal);
			out.push_back({ p.x, p.y, p.z, Shade(HighlightColour, 120, n) });
		}
	}
	if (out.empty())
	{
		return false;
	}
	if (viewAnchor != AnchorNone)
	{
		Game::instance.inGameRenderer.BeginMeshAnchor(viewAnchor, viewAnchorTransform);
	}
	Game::instance.inGameRenderer.DrawMesh(std::move(out), true);
	Game::instance.inGameRenderer.EndMeshAnchor();
	return true;
}

void WeaponVisuals::SetZone(Zone zone, const Vector3& offset, float radius)
{
	ZoneInfo& z = zones[zone];
	if (!z.bSet || (z.offset - offset).lengthSqr() > 1e-10f || z.radius != radius)
	{
		z.offset = offset;
		z.radius = radius;
		z.bSet = true;
		bResolvedDirty = true;
	}
}

float WeaponVisuals::ZoneRadius(Zone zone) const
{
	if (bResolvedDirty)
	{
		bResolvedDirty = false;
		for (int i = 0; i < NumZones; i++)
		{
			resolved[i] = zones[i].radius;
		}

		auto isPouch = [](int z) { return z == PouchLeft || z == PouchRight; };
		auto isHolster = [](int z) { return z >= HipLeft && z <= BackRight; };
		auto isGrenade = [](int z) { return z == GrenadeFrag || z == GrenadePlasma; };
		const float gap = 0.01f;     // metres of clear space between zones
		const float minPouch = 0.05f;

		bool bLogged = false;
		for (int p = 0; p < NumZones; p++)
		{
			if (!isPouch(p) || !zones[p].bSet)
			{
				continue;
			}
			for (int o = 0; o < NumZones; o++)
			{
				if (!(isHolster(o) || isGrenade(o)) || !zones[o].bSet)
				{
					continue;
				}
				const float d = (zones[p].offset - zones[o].offset).length();
				if (resolved[p] + resolved[o] + gap <= d)
				{
					continue;
				}
				// The pouch gives way first, down to a sensible size; then the other zone
				resolved[p] = (std::min)(resolved[p], (std::max)(minPouch, d - resolved[o] - gap));
				if (resolved[p] + resolved[o] + gap > d)
				{
					resolved[o] = (std::max)(0.02f, d - resolved[p] - gap);
					resolved[p] = (std::max)(0.0f, (std::min)(resolved[p], d - resolved[o] - gap));
				}
				if (!bLogged)
				{
					Logger::log << "[WeaponModels] Body zones overlapped; shrunk them so a grab is never ambiguous (move them apart in config.txt to keep their full size)" << std::endl;
					bLogged = true;
				}
			}
		}
	}
	return resolved[zone];
}
