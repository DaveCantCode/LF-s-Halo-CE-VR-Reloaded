#pragma once
#include <vector>
#include <string>
#include <cstdint>
#include <unordered_map>
#include <array>
#include "Helpers/Objects.h"

// The off-hand gun's firing sounds. Halo creates the off-hand gun's firing effect on Chief's body (he has no
// "primary trigger" marker) and you can't hear it, so the mod plays the same sounds itself: the weapon's trigger ->
// firing effect -> its sound parts (e.g. pistol fire + shell eject), read from MAPS\sounds.map like the reload
// sounds. Several can play at once (a pool of voices), so fast weapons don't cut themselves off.
//
// Tag layout (checked on bloodgulch): weapon triggers +0x4FC/+0x500 (0x114 each); trigger firing effects +0x108
// count / +0x10C address (0x84 each), firing effect reference at +0x24 (ID at +0x30), 'effe' or 'snd!'.
// effe: events +0x34 (0x44 each) -> parts +0x2C (0x68 each) -> type reference at +0x18 (ID at +0x24).
// snd!: pitch ranges +0x98 (72 bytes each), permutation count at +0x3C. All four dual wieldable guns' fire sounds
// are mono 22050Hz Xbox ADPCM; sounds.map names them "<tag name>__<pitch range>__<permutation>".
class FireSounds
{
public:
	// Finds and decodes the weapon's firing sounds (cached per weapon tag until the map changes)
	void SetWeapon(const HaloID& weaponTag);
	// trigger: which of the weapon's triggers fired (the plasma pistol's overcharged shot is trigger 1)
	void Play(float volume, int trigger = 0);
	void OnMapLoaded();

protected:
	struct Sound
	{
		std::vector<std::vector<int16_t>> permutations; // one picked at random each shot
	};
	bool LoadIndex();
	bool LoadSound(const std::string& tagName, int permutationLimit, Sound& out);
	void OpenVoices();
	static int PermutationLimit(const std::string& tagName);

	bool bTriedIndex = false;
	bool bIndexLoaded = false;
	std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> index; // name -> data offset, size

	uint32_t currentWeapon = 0xffffffff;
	static const uint32_t TriggerCount = 2;
	std::vector<const Sound*> current[TriggerCount];        // what one shot of each trigger plays
	std::unordered_map<uint32_t, std::array<std::vector<std::string>, TriggerCount>> soundsByWeapon;
	std::unordered_map<std::string, Sound> sounds;          // by sound tag name
	uint32_t mapCrc = 0;                                    // tag IDs only mean something on the map they came from

	// Voices
	static const int VoiceCount = 12; // enough for the fastest guns (pistol: fire + shell eject per shot) without stealing
	struct Voice
	{
		void* device = nullptr; // HWAVEOUT
		void* header = nullptr; // WAVEHDR
		std::vector<int16_t> buffer;
		bool bPrepared = false;
		uint64_t started = 0;
	};
	Voice voices[VoiceCount];
	uint64_t playCounter = 0;
	bool bTriedOpening = false; // the outputs are opened once and kept for the session
};
