#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include "ReloadSounds.h"
#include "Logger.h"
#include <fstream>
#include <string>
#include <unordered_map>
#include <algorithm>
#include <cstring>

#pragma comment(lib, "winmm.lib")

// Halo PC keeps sound data in MAPS\sounds.map:
//   header:  uint32 type, uint32 pathsOffset, uint32 indexOffset, uint32 count
//   index:   count x { uint32 pathOffset (into paths block), uint32 size, uint32 dataOffset }
// Weapon animation sounds are mono Xbox ADPCM (36 byte blocks) at 22050Hz.

static const int SampleRate = 22050;

struct ClipSource
{
	WeaponType weapon;
	ReloadSound sound;
	const char* path;
	float start; // seconds into the original reload sound
	float end;   // < 0 = to the end
};

// Where each step lives inside Halo's full reload sounds (found by looking at the waveforms)
static const ClipSource ClipSources[] =
{
	{ WeaponType::AssaultRifle,   ReloadSound::MagOut,  "sound\\sfx\\weapons\\weapon_anims\\ar_reload__0__0",            0.22f, 0.58f },
	{ WeaponType::AssaultRifle,   ReloadSound::MagGrab, "sound\\sfx\\weapons\\weapon_anims\\ar_reload__0__0",            1.00f, 1.28f },
	{ WeaponType::AssaultRifle,   ReloadSound::MagIn,   "sound\\sfx\\weapons\\weapon_anims\\ar_reload__0__0",            1.76f, 1.98f },
	{ WeaponType::AssaultRifle,   ReloadSound::Rack,    "sound\\sfx\\weapons\\weapon_anims\\ar_reload__0__0",            2.26f, 2.62f },
	{ WeaponType::AssaultRifle,   ReloadSound::DryFire, "sound\\sfx\\weapons\\assault rifle\\dryfire__0__0",             0.0f, -1.0f },

	{ WeaponType::Pistol,         ReloadSound::MagOut,  "sound\\sfx\\weapons\\weapon_anims\\pistol_reload__0__0",        0.50f, 0.70f },
	{ WeaponType::Pistol,         ReloadSound::MagGrab, "sound\\sfx\\weapons\\weapon_anims\\pistol_reload__0__0",        0.72f, 0.95f },
	{ WeaponType::Pistol,         ReloadSound::MagIn,   "sound\\sfx\\weapons\\weapon_anims\\pistol_reload__0__0",        1.28f, 1.47f },
	{ WeaponType::Pistol,         ReloadSound::Rack,    "sound\\sfx\\weapons\\weapon_anims\\pistol_reload__0__0",        1.47f, 1.64f },
	{ WeaponType::Pistol,         ReloadSound::DryFire, "sound\\sfx\\weapons\\pistol\\dryfire__0__0",                    0.0f, -1.0f },

	{ WeaponType::Sniper,         ReloadSound::MagOut,  "sound\\sfx\\weapons\\weapon_anims\\sniper_reload_empty__0__0",  0.82f, 1.06f },
	{ WeaponType::Sniper,         ReloadSound::MagIn,   "sound\\sfx\\weapons\\weapon_anims\\sniper_reload_empty__0__0",  1.48f, 1.70f },
	{ WeaponType::Sniper,         ReloadSound::Rack,    "sound\\sfx\\weapons\\weapon_anims\\sniper_reload_empty__0__0",  1.74f, 2.02f },

	{ WeaponType::Shotgun,        ReloadSound::MagGrab, "sound\\sfx\\weapons\\weapon_anims\\shotgun_reload1_1__0__0",    0.00f, 0.20f },
	{ WeaponType::Shotgun,        ReloadSound::ShellIn, "sound\\sfx\\weapons\\weapon_anims\\shotgun_reload1_1__0__0",    0.36f, 0.52f },
	{ WeaponType::Shotgun,        ReloadSound::Rack,    "sound\\sfx\\weapons\\weapon_anims\\shotgun_reload4__0__0",      0.55f, 1.00f },

	{ WeaponType::RocketLauncher, ReloadSound::MagOut,  "sound\\sfx\\weapons\\weapon_anims\\rocket_reload_e__0__0",      1.20f, 1.45f },
	{ WeaponType::RocketLauncher, ReloadSound::MagIn,   "sound\\sfx\\weapons\\weapon_anims\\rocket_reload_e__0__0",      2.78f, 3.05f },

	{ WeaponType::Needler,        ReloadSound::MagOut,  "sound\\sfx\\weapons\\weapon_anims\\needle_reload__0__0",        0.36f, 0.54f },
	{ WeaponType::Needler,        ReloadSound::MagGrab, "sound\\sfx\\weapons\\weapon_pickup_ammo\\needle_ammo__0__0",     0.0f, -1.0f },
	{ WeaponType::Needler,        ReloadSound::MagIn,   "sound\\sfx\\weapons\\weapon_anims\\needle_reload__0__0",        1.05f, 1.90f },
	{ WeaponType::Needler,        ReloadSound::DryFire, "sound\\sfx\\weapons\\needler\\dryfire__0__0",                   0.0f, -1.0f },
};

void ReloadSounds::Preload()
{
	if (bTriedLoading)
	{
		return;
	}
	bTriedLoading = true;

	std::ifstream file("MAPS\\sounds.map", std::ios::binary);
	if (!file)
	{
		Logger::log << "[ReloadSounds] Couldn't open MAPS\\sounds.map, reload sounds disabled" << std::endl;
		return;
	}

	uint32_t header[4]{};
	file.read(reinterpret_cast<char*>(header), sizeof(header));
	const uint32_t pathsOffset = header[1];
	const uint32_t indexOffset = header[2];
	const uint32_t count = header[3];

	if (!file || count == 0 || count > 100000 || indexOffset <= pathsOffset || indexOffset - pathsOffset > 16 * 1024 * 1024)
	{
		Logger::log << "[ReloadSounds] sounds.map header doesn't look right, reload sounds disabled" << std::endl;
		return;
	}

	std::vector<char> paths(indexOffset - pathsOffset);
	file.seekg(pathsOffset);
	file.read(paths.data(), paths.size());

	std::vector<uint32_t> index(count * 3);
	file.seekg(indexOffset);
	file.read(reinterpret_cast<char*>(index.data()), index.size() * sizeof(uint32_t));
	if (!file)
	{
		Logger::log << "[ReloadSounds] Couldn't read sounds.map index, reload sounds disabled" << std::endl;
		return;
	}

	// Only remember the handful of resources we actually want
	std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> wanted;
	for (const ClipSource& src : ClipSources)
	{
		wanted[src.path] = { 0, 0 };
	}

	for (uint32_t i = 0; i < count; i++)
	{
		const uint32_t pathOffset = index[i * 3];
		if (pathOffset >= paths.size())
		{
			continue;
		}
		const size_t maxLen = paths.size() - pathOffset;
		const std::string name(&paths[pathOffset], strnlen(&paths[pathOffset], maxLen));

		auto it = wanted.find(name);
		if (it != wanted.end())
		{
			it->second = { index[i * 3 + 2], index[i * 3 + 1] }; // data offset, size
		}
	}

	// Decode each source sound once, then cut the clips out of it
	std::unordered_map<std::string, std::vector<int16_t>> decoded;
	int numClips = 0;

	for (const ClipSource& src : ClipSources)
	{
		auto found = decoded.find(src.path);
		if (found == decoded.end())
		{
			const auto& location = wanted[src.path];
			if (location.second == 0 || location.second > 8 * 1024 * 1024)
			{
				Logger::log << "[ReloadSounds] Missing " << src.path << std::endl;
				decoded[src.path] = {};
				continue;
			}

			std::vector<uint8_t> raw(location.second);
			file.seekg(location.first);
			file.read(reinterpret_cast<char*>(raw.data()), raw.size());
			if (!file)
			{
				file.clear();
				decoded[src.path] = {};
				continue;
			}

			found = decoded.emplace(src.path, DecodeXboxAdpcm(raw)).first;
		}

		const std::vector<int16_t>& all = found->second;
		if (all.empty())
		{
			continue;
		}

		const size_t first = std::min(all.size(), static_cast<size_t>(src.start * SampleRate));
		const size_t last = src.end < 0.0f ? all.size() : std::min(all.size(), static_cast<size_t>(src.end * SampleRate));
		if (last <= first)
		{
			continue;
		}

		Clip& clip = clips[static_cast<int>(src.weapon)][static_cast<int>(src.sound)];
		clip.samples.assign(all.begin() + first, all.begin() + last);
		numClips++;
	}

	bLoaded = numClips > 0;
	Logger::log << "[ReloadSounds] Loaded " << numClips << " reload sound clips from sounds.map" << std::endl;
}

const ReloadSounds::Clip* ReloadSounds::Find(ReloadSound sound, WeaponType weapon) const
{
	const int w = static_cast<int>(weapon);
	const int s = static_cast<int>(sound);

	if (w >= 0 && w < 12 && !clips[w][s].samples.empty())
	{
		return &clips[w][s];
	}

	// Anything without its own sound borrows the assault rifle's
	const Clip& fallback = clips[static_cast<int>(WeaponType::AssaultRifle)][s];
	return fallback.samples.empty() ? nullptr : &fallback;
}

void ReloadSounds::Play(ReloadSound sound, WeaponType weapon, float volume)
{
	Preload();
	if (!bLoaded)
	{
		return;
	}

	Clip* clip = const_cast<Clip*>(Find(sound, weapon));
	if (!clip)
	{
		return;
	}

	volume = std::clamp(volume, 0.0f, 1.0f);
	if (clip->wav.empty() || clip->builtVolume != volume)
	{
		BuildWav(*clip, volume);
	}

	// Async + memory: returns immediately, the buffer stays alive in the clip
	PlaySoundA(reinterpret_cast<LPCSTR>(clip->wav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

void ReloadSounds::BuildWav(Clip& clip, float volume)
{
	const uint32_t numSamples = static_cast<uint32_t>(clip.samples.size());
	const uint32_t dataSize = numSamples * 2;

	clip.wav.resize(44 + dataSize);
	uint8_t* p = clip.wav.data();

	auto u32 = [&p](uint32_t v) { memcpy(p, &v, 4); p += 4; };
	auto u16 = [&p](uint16_t v) { memcpy(p, &v, 2); p += 2; };
	auto tag = [&p](const char* t) { memcpy(p, t, 4); p += 4; };

	tag("RIFF"); u32(36 + dataSize); tag("WAVE");
	tag("fmt "); u32(16); u16(1); u16(1); u32(SampleRate); u32(SampleRate * 2); u16(2); u16(16);
	tag("data"); u32(dataSize);

	// Short fades so the cuts don't click
	const uint32_t fade = std::min<uint32_t>(110, numSamples / 4);
	int16_t* out = reinterpret_cast<int16_t*>(p);
	for (uint32_t i = 0; i < numSamples; i++)
	{
		float gain = volume;
		if (fade > 0 && i < fade) gain *= static_cast<float>(i) / fade;
		if (fade > 0 && numSamples - 1 - i < fade) gain *= static_cast<float>(numSamples - 1 - i) / fade;
		out[i] = static_cast<int16_t>(std::clamp(clip.samples[i] * gain, -32768.0f, 32767.0f));
	}

	clip.builtVolume = volume;
}

std::vector<int16_t> ReloadSounds::DecodeXboxAdpcm(const std::vector<uint8_t>& data)
{
	static const int indexTable[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
	static const int stepTable[89] =
	{
		7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
		50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
		337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
		2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
		15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
	};

	std::vector<int16_t> out;
	const size_t numBlocks = data.size() / 36;
	out.reserve(numBlocks * 65);

	for (size_t b = 0; b < numBlocks; b++)
	{
		const uint8_t* block = &data[b * 36];
		int predictor = static_cast<int16_t>(block[0] | (block[1] << 8));
		int stepIndex = std::clamp<int>(block[2], 0, 88);
		out.push_back(static_cast<int16_t>(predictor));

		for (int i = 4; i < 36; i++)
		{
			for (int shift = 0; shift <= 4; shift += 4)
			{
				const int nibble = (block[i] >> shift) & 0xF;
				const int step = stepTable[stepIndex];
				int diff = step >> 3;
				if (nibble & 4) diff += step;
				if (nibble & 2) diff += step >> 1;
				if (nibble & 1) diff += step >> 2;
				predictor += (nibble & 8) ? -diff : diff;
				predictor = std::clamp(predictor, -32768, 32767);
				stepIndex = std::clamp(stepIndex + indexTable[nibble], 0, 88);
				out.push_back(static_cast<int16_t>(predictor));
			}
		}
	}

	return out;
}
