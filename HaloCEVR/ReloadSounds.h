#pragma once
#include <vector>
#include <cstdint>
#include "WeaponHandler.h"

// Little bits of Halo's own reload animation audio, cut out and played when you do each step by hand.
// Everything is read straight out of the game's own MAPS\sounds.map when first needed: nothing is copied to disk.
enum class ReloadSound
{
	MagOut,   // magazine leaves the gun
	MagGrab,  // fresh magazine/shell pulled from the pouch
	MagIn,    // magazine seated
	Rack,     // slide/charging handle/bolt/pump completed
	ShellIn,  // shotgun shell pushed into the tube
	DryFire,  // trigger pulled with nothing chambered
	Count
};

class ReloadSounds
{
public:
	// Reads and decodes everything up front so the first reload doesn't hitch. Safe to call repeatedly.
	void Preload();
	void Play(ReloadSound sound, WeaponType weapon, float volume);

protected:
	struct Clip
	{
		std::vector<int16_t> samples;  // mono 22050Hz
		std::vector<uint8_t> wav;      // ready to hand to PlaySound, rebuilt when the volume changes
		float builtVolume = -1.0f;
	};

public:
	// Halo's sound data format (mono Xbox ADPCM, 36 byte blocks) -> 16 bit samples. Also used by FireSounds.
	static std::vector<int16_t> DecodeXboxAdpcm(const std::vector<uint8_t>& data);

protected:
	const Clip* Find(ReloadSound sound, WeaponType weapon) const;
	static void BuildWav(Clip& clip, float volume);

	bool bTriedLoading = false;
	bool bLoaded = false;
	Clip clips[12][static_cast<int>(ReloadSound::Count)];
};
