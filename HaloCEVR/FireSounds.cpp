#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include "FireSounds.h"
#include "ReloadSounds.h"
#include "Logger.h"
#include <fstream>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <array>

#pragma comment(lib, "winmm.lib")

static const uint32_t TagBase = 0x40440000;
static const uint32_t TagSpace = 0x1800000;
static const uint32_t FourCC_Weapon = 0x77656170; // 'weap'
static const uint32_t FourCC_Effect = 0x65666665; // 'effe'
static const uint32_t FourCC_Sound = 0x736E6421;  // 'snd!'
static const int SampleRate = 22050;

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

// Tag entry for an ID: its group, name and data (0 if anything doesn't check out)
static bool TagEntry(uint32_t id, uint32_t& group, std::string& name, uint32_t& data)
{
	if ((id & 0xffff) == 0xffff)
	{
		return false;
	}
	const uint32_t tagArray = Read<uint32_t>(TagBase);
	const uint32_t count = Read<uint32_t>(TagBase + 0x0C);
	if ((id & 0xffff) >= count || count > 65535)
	{
		return false;
	}
	const uint32_t entry = tagArray + (id & 0xffff) * 32;
	if (Read<uint32_t>(entry + 0x0C) != id)
	{
		return false;
	}
	group = Read<uint32_t>(entry);
	data = Read<uint32_t>(entry + 0x14);
	char text[257] = {};
	SafeCopy(text, Read<uint32_t>(entry + 0x10), 256);
	name = text;
	return InTagSpace(data, 0x40) && !name.empty();
}

// Only mono 22kHz Xbox ADPCM sounds are decoded/played right (all four dual wieldable guns' are); anything else
// would come out as noise, so it's skipped. snd!: sample rate int16 at +0x06 (0 = 22kHz), encoding int16 at +0x6C
// (0 = mono), compression int16 at +0x6E (1 = Xbox ADPCM)
static bool PlayableFormat(uint32_t sound, const std::string& name)
{
	const int16_t rate = Read<int16_t>(sound + 0x06);
	const int16_t encoding = Read<int16_t>(sound + 0x6C);
	const int16_t compression = Read<int16_t>(sound + 0x6E);
	if (rate == 0 && encoding == 0 && compression == 1)
	{
		return true;
	}
	Logger::log << "[FireSounds] Skipping " << name << ": format " << rate << "/" << encoding << "/" << compression << " isn't mono 22kHz ADPCM" << std::endl;
	return false;
}

// How many permutations can start a sound: pitch range 0's "actual permutation count" (int16 at +0x2C; pitch ranges
// at snd! +0x98 count / +0x9C address, 72 bytes each). Ones after that are the later pieces of long split sounds.
static int PermutationLimitFor(uint32_t sound)
{
	const uint32_t rangeCount = Read<uint32_t>(sound + 0x98);
	const uint32_t ranges = Read<uint32_t>(sound + 0x9C);
	if (rangeCount >= 1 && rangeCount < 64 && InTagSpace(ranges, 72))
	{
		const int16_t actual = Read<int16_t>(ranges + 0x2C);
		if (actual >= 1 && actual <= 16)
		{
			return actual;
		}
	}
	return 16;
}

int FireSounds::PermutationLimit(const std::string& tagName)
{
	// Find the snd! tag by name (only done once per sound)
	const uint32_t tagArray = Read<uint32_t>(TagBase);
	const uint32_t count = Read<uint32_t>(TagBase + 0x0C);
	for (uint32_t i = 0; i < count && i < 65535; i++)
	{
		const uint32_t entry = tagArray + i * 32;
		if (Read<uint32_t>(entry) != FourCC_Sound)
		{
			continue;
		}
		uint32_t group, data;
		std::string name;
		if (TagEntry(Read<uint32_t>(entry + 0x0C), group, name, data) && name == tagName)
		{
			return PermutationLimitFor(data);
		}
	}
	return 16;
}

void FireSounds::OpenVoices()
{
	if (bTriedOpening)
	{
		return;
	}
	bTriedOpening = true;
	WAVEFORMATEX format{};
	format.wFormatTag = WAVE_FORMAT_PCM;
	format.nChannels = 1;
	format.nSamplesPerSec = SampleRate;
	format.wBitsPerSample = 16;
	format.nBlockAlign = 2;
	format.nAvgBytesPerSec = SampleRate * 2;
	int opened = 0;
	for (Voice& voice : voices)
	{
		HWAVEOUT device = nullptr;
		if (waveOutOpen(&device, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR && device)
		{
			voice.device = device;
			voice.header = new WAVEHDR{};
			opened++;
		}
	}
	if (opened == 0)
	{
		Logger::log << "[FireSounds] Couldn't open a sound output, no off-hand firing sounds" << std::endl;
	}
	else if (opened < VoiceCount)
	{
		Logger::log << "[FireSounds] Only " << opened << " of " << VoiceCount << " sound outputs opened (fast guns may cut each other off)" << std::endl;
	}
}

void FireSounds::OnMapLoaded()
{
	// Tag IDs mean something else on the next map; decoded sounds (by name) can stay
	soundsByWeapon.clear();
	for (auto& list : current)
	{
		list.clear();
	}
	currentWeapon = 0xffffffff;
}

bool FireSounds::LoadIndex()
{
	if (bTriedIndex)
	{
		return bIndexLoaded;
	}
	bTriedIndex = true;

	std::ifstream file("MAPS\\sounds.map", std::ios::binary);
	uint32_t header[4]{};
	if (!file || !file.read(reinterpret_cast<char*>(header), sizeof(header)))
	{
		Logger::log << "[FireSounds] Couldn't open MAPS\\sounds.map, no off-hand firing sounds" << std::endl;
		return false;
	}
	const uint32_t pathsOffset = header[1], indexOffset = header[2], count = header[3];
	if (count == 0 || count > 100000 || indexOffset <= pathsOffset || indexOffset - pathsOffset > 16 * 1024 * 1024)
	{
		Logger::log << "[FireSounds] sounds.map header doesn't look right, no off-hand firing sounds" << std::endl;
		return false;
	}
	std::vector<char> paths(indexOffset - pathsOffset);
	std::vector<uint32_t> entries(count * 3);
	file.seekg(pathsOffset);
	file.read(paths.data(), paths.size());
	file.seekg(indexOffset);
	file.read(reinterpret_cast<char*>(entries.data()), entries.size() * sizeof(uint32_t));
	if (!file)
	{
		Logger::log << "[FireSounds] Couldn't read the sounds.map index" << std::endl;
		return false;
	}
	for (uint32_t i = 0; i < count; i++)
	{
		const uint32_t pathOffset = entries[i * 3];
		if (pathOffset < paths.size())
		{
			const std::string name(&paths[pathOffset], strnlen(&paths[pathOffset], paths.size() - pathOffset));
			index[name] = { entries[i * 3 + 2], entries[i * 3 + 1] };
		}
	}
	bIndexLoaded = true;
	return true;
}

bool FireSounds::LoadSound(const std::string& tagName, int permutationLimit, Sound& out)
{
	if (!LoadIndex())
	{
		return false;
	}
	std::ifstream file("MAPS\\sounds.map", std::ios::binary);
	for (int permutation = 0; permutation < permutationLimit; permutation++)
	{
		auto it = index.find(tagName + "__0__" + std::to_string(permutation));
		if (it == index.end())
		{
			break;
		}
		const uint32_t offset = it->second.first, size = it->second.second;
		if (size == 0 || size > 4 * 1024 * 1024)
		{
			continue;
		}
		std::vector<uint8_t> raw(size);
		file.clear();
		file.seekg(offset);
		if (!file.read(reinterpret_cast<char*>(raw.data()), raw.size()))
		{
			continue;
		}
		std::vector<int16_t> samples = ReloadSounds::DecodeXboxAdpcm(raw);
		if (!samples.empty())
		{
			out.permutations.push_back(std::move(samples));
		}
	}
	return !out.permutations.empty();
}

// A trigger's firing sounds: trigger -> firing effect 0 -> its sound parts (or the firing effect is itself a sound)
static std::vector<std::string> TriggerSounds(uint32_t weapon, uint32_t trigger)
{
	std::vector<std::string> names;
	const uint32_t triggers = Read<uint32_t>(weapon + 0x500);
	const uint32_t triggerCount = Read<uint32_t>(weapon + 0x4FC);
	if (trigger >= triggerCount || triggerCount > 8 || !InTagSpace(triggers + trigger * 0x114, 0x114))
	{
		return names;
	}
	const uint32_t t = triggers + trigger * 0x114;
	const uint32_t effectCount = Read<uint32_t>(t + 0x108);
	const uint32_t effects = Read<uint32_t>(t + 0x10C);
	if (effectCount < 1 || effectCount >= 16 || !InTagSpace(effects, 0x84))
	{
		return names;
	}
	uint32_t effectGroup, effect;
	std::string effectName;
	if (!TagEntry(Read<uint32_t>(effects + 0x24 + 0x0C), effectGroup, effectName, effect))
	{
		return names;
	}
	if (effectGroup == FourCC_Sound)
	{
		if (PlayableFormat(effect, effectName))
		{
			names.push_back(effectName);
		}
		return names;
	}
	if (effectGroup != FourCC_Effect)
	{
		return names;
	}
	const uint32_t eventCount = Read<uint32_t>(effect + 0x34);
	const uint32_t events = Read<uint32_t>(effect + 0x38);
	for (uint32_t e = 0; e < eventCount && e < 8 && InTagSpace(events + e * 0x44, 0x44); e++)
	{
		const uint32_t partCount = Read<uint32_t>(events + e * 0x44 + 0x2C);
		const uint32_t parts = Read<uint32_t>(events + e * 0x44 + 0x30);
		for (uint32_t p = 0; p < partCount && p < 16 && InTagSpace(parts + p * 0x68, 0x68); p++)
		{
			uint32_t partGroup, part;
			std::string partName;
			if (Read<uint32_t>(parts + p * 0x68 + 0x18) == FourCC_Sound
				&& TagEntry(Read<uint32_t>(parts + p * 0x68 + 0x24), partGroup, partName, part) && partGroup == FourCC_Sound
				&& PlayableFormat(part, partName)
				&& std::find(names.begin(), names.end(), partName) == names.end())
			{
				names.push_back(partName);
			}
		}
	}
	return names;
}

void FireSounds::SetWeapon(const HaloID& weaponTag)
{
	uint32_t key;
	memcpy(&key, &weaponTag, sizeof(key));
	const uint32_t crc = Read<uint32_t>(TagBase + 0x08);
	if (crc != mapCrc)
	{
		// A different map (or the same map reloaded): the same tag ID can be a different gun now
		mapCrc = crc;
		soundsByWeapon.clear();
		for (auto& list : current)
		{
			list.clear();
		}
		currentWeapon = 0xffffffff;
	}
	if (key == currentWeapon)
	{
		return;
	}
	OpenVoices(); // now (picking the gun up) rather than mid-fight, where it could drop a frame
	currentWeapon = key;

	auto cached = soundsByWeapon.find(key);
	if (cached == soundsByWeapon.end())
	{
		std::array<std::vector<std::string>, TriggerCount> names;
		uint32_t group, weapon;
		std::string weaponName;
		if (TagEntry(key, group, weaponName, weapon) && group == FourCC_Weapon)
		{
			for (uint32_t t = 0; t < TriggerCount; t++)
			{
				names[t] = TriggerSounds(weapon, t);
			}
		}
		for (uint32_t t = 0; t < TriggerCount; t++)
		{
			if (t > 0 && names[t].empty())
			{
				continue;
			}
			Logger::log << "[FireSounds] " << weaponName << " trigger " << t << ":";
			for (const std::string& n : names[t])
			{
				Logger::log << " " << n;
			}
			Logger::log << (names[t].empty() ? " no firing sounds found" : "") << std::endl;
		}
		cached = soundsByWeapon.emplace(key, names).first;
	}

	for (uint32_t t = 0; t < TriggerCount; t++)
	{
		current[t].clear();
		for (const std::string& name : cached->second[t])
		{
			auto it = sounds.find(name);
			if (it == sounds.end())
			{
				Sound sound;
				if (!LoadSound(name, PermutationLimit(name), sound))
				{
					Logger::log << "[FireSounds] Couldn't load " << name << " from sounds.map" << std::endl;
				}
				it = sounds.emplace(name, std::move(sound)).first;
			}
			if (!it->second.permutations.empty())
			{
				current[t].push_back(&it->second);
			}
		}
	}
}

void FireSounds::Play(float volume, int trigger)
{
	if (trigger < 0 || trigger >= static_cast<int>(TriggerCount) || current[trigger].empty())
	{
		return;
	}
	volume = (std::max)(0.0f, (std::min)(volume, 1.0f));

	for (const Sound* sound : current[trigger])
	{
		const std::vector<int16_t>& samples = sound->permutations[rand() % sound->permutations.size()];

		// A free voice, else the one that started longest ago (only voices whose output opened)
		int pick = -1;
		uint64_t oldest = UINT64_MAX;
		for (int v = 0; v < VoiceCount; v++)
		{
			Voice& voice = voices[v];
			if (!voice.device)
			{
				continue;
			}
			const WAVEHDR* header = static_cast<const WAVEHDR*>(voice.header);
			if (!voice.bPrepared || (header->dwFlags & WHDR_DONE))
			{
				pick = v;
				break;
			}
			if (voice.started < oldest)
			{
				oldest = voice.started;
				pick = v;
			}
		}
		if (pick < 0)
		{
			return; // no sound outputs
		}
		Voice& voice = voices[pick];
		HWAVEOUT device = static_cast<HWAVEOUT>(voice.device);
		WAVEHDR* header = static_cast<WAVEHDR*>(voice.header);
		if (voice.bPrepared)
		{
			if (!(header->dwFlags & WHDR_DONE))
			{
				waveOutReset(device); // stealing a voice that's still playing (each voice has its own output)
			}
			waveOutUnprepareHeader(device, header, sizeof(WAVEHDR));
			voice.bPrepared = false;
		}

		// Copy at this volume, with a few samples of fade at each end so it doesn't click
		voice.buffer.resize(samples.size());
		const size_t fade = (std::min<size_t>)(64, samples.size() / 4);
		for (size_t i = 0; i < samples.size(); i++)
		{
			float gain = volume;
			if (fade > 0 && i < fade) gain *= static_cast<float>(i) / fade;
			if (fade > 0 && samples.size() - 1 - i < fade) gain *= static_cast<float>(samples.size() - 1 - i) / fade;
			voice.buffer[i] = static_cast<int16_t>((std::max)(-32768.0f, (std::min)(32767.0f, samples[i] * gain)));
		}

		memset(header, 0, sizeof(WAVEHDR));
		header->lpData = reinterpret_cast<LPSTR>(voice.buffer.data());
		header->dwBufferLength = static_cast<DWORD>(voice.buffer.size() * sizeof(int16_t));
		if (waveOutPrepareHeader(device, header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR)
		{
			continue;
		}
		voice.bPrepared = true;
		voice.started = ++playCounter;
		waveOutWrite(device, header, sizeof(WAVEHDR));
	}
}
