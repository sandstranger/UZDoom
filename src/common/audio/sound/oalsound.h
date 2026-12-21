/*
** oalsound.h
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2008-2010 Chris Robinson
** Copyright 2010-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Code written prior to 2026 is also licensed under:
**
** SPDX-License-Identifier: BSD-3-Clause
**
**---------------------------------------------------------------------------
**
*/

#ifndef OALSOUND_H
#define OALSOUND_H

#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <unordered_map>
#include <vector>
#include <chrono>
#include <utility>

#include "i_sound.h"
#include "s_soundinternal.h"

#include "TSQueue.h"

#ifndef NO_OPENAL

#ifdef DYN_OPENAL
#define AL_NO_PROTOTYPES
#include "thirdparty/al.h"
#include "thirdparty/alc.h"
#else
#include "al.h"
#include "alc.h"
#endif

#include "thirdparty/alext.h"


struct OpenALQueueItem {
	SoundHandle sfx;
	//SoundListener *listener;
	float vol = 0, dist_sqr = 0, distscale = 0, startTime = 0, pitch = 0;
	FVector3 pos = { 0.,0.,0.}, vel = { 0.,0.,0.};
	FRolloffInfo rolloff;
	int channum = -1, chanflags = 0, priority = 0;
	uint64_t chanStartTime = 0;
	ALuint source = 0;
	ALuint buffer = 0;
	ALuint envSlot = 0;
	ALint effectID = -1;
	bool reuseChan = false;		// Only used to signal what type of offset startTime is
	bool inWater = false;		// Play as if in water
};

struct OpenALEffectDef
{
	// EffectSlots for the main effect
	TArray<ALuint> effectSlots;

	// EffectSlots for the 'environment', that gets passed into the reverb effect.
	// We need this because we need one version to play without reverb, and another to go
	// through the EnvSlot EffectSlot so the reverb gets applied.
	TArray<ALuint> envEffectSlots;

	// The effect of each slot (the same in both chains). Loaded into the slots only while sounds use them
	// (OpenALSoundRenderer::TrackAudioFXSource / UpdateAudioFX): OpenAL runs a slot's effect at every update.
	TArray<ALuint> effects;
	bool attached = false;

	// Sources started with this effect (and when), that may still be playing; when the last one stopped
	std::vector<std::pair<ALuint, std::chrono::steady_clock::time_point>> sources;
	std::chrono::steady_clock::time_point idleSince;
};

struct OpenALPlayedItem {
	ALuint source	= 0;
	ALint state		= -1;
	int channum		= -1;
};


class OpenALSoundStream;

class OpenALSoundRenderer final : public SoundRenderer
{
public:
	OpenALSoundRenderer();
	virtual ~OpenALSoundRenderer();

	virtual void InitAudioFX() override;
	virtual void SetSfxVolume(float volume) override;
	virtual void SetMusicVolume(float volume) override;
	virtual void UpdateMusicParams() override;
	virtual SoundHandle LoadSound(uint8_t *sfxdata, int length, int def_loop_start, int def_loop_end) override;
	void PrepareSound(const uint8_t *sfxdata, int length, int def_loop_start, int def_loop_end, PreparedSound &out) override;
	SoundHandle LoadPreparedSound(PreparedSound &prepared) override;
	virtual SoundHandle LoadSoundRaw(uint8_t *sfxdata, int length, int frequency, int channels, int bits, int loopstart, int loopend = -1) override;
	virtual void UnloadSound(SoundHandle sfx) override;
	virtual unsigned int GetMSLength(SoundHandle sfx) override;
	virtual unsigned int GetSampleLength(SoundHandle sfx) override;
	virtual float GetOutputRate() override;

	// Streaming sounds.
	SoundStream *CreateStream(SoundStreamCallback callback, int buffbytes, SampleType stype, ChannelConfig chans, int samplerate, void *userdata, FFloatCVarRef* volumeCVAR = nullptr) override;

	// Starts a sound.
	FISoundChannel *StartSound(SoundHandle sfx, float vol, float pitch, int chanflags, FISoundChannel *reuse_chan, float startTime, int effectID) override;
	FISoundChannel *StartSound3D(SoundHandle sfx, SoundListener *listener, float vol, FRolloffInfo *rolloff, float distscale, float pitch, int priority, const FVector3 &pos, const FVector3 &vel, int channum, int chanflags, FISoundChannel *reuse_chan, float startTime, int effectID) override;
	virtual FISoundChannel *ReserveChannel(int priority);

	// Changes a channel's volume.
	virtual void ChannelVolume(FISoundChannel *chan, float volume) override;

	// Changes a channel's pitch.
	virtual void ChannelPitch(FISoundChannel *chan, float pitch) override;

	// Stops a sound channel.
	virtual void StopChannel(FISoundChannel *chan) override;

	// Returns position of sound on this channel, in samples.
	virtual unsigned int GetPosition(FISoundChannel *chan) override;

	// Synchronizes following sound startups.
	virtual void Sync(bool sync) override;

	// Pauses or resumes all sound effect channels.
	virtual void SetSfxPaused(bool paused, int slot) override;

	// Pauses or resumes *every* channel, including environmental reverb.
	virtual void SetInactive(SoundRenderer::EInactiveState inactive) override;

	// Updates the volume, separation, and pitch of a sound channel.
	virtual void UpdateSoundParams3D(SoundListener *listener, FISoundChannel *chan, bool areasound, const FVector3 &pos, const FVector3 &vel) override;

	virtual void UpdateListener(SoundListener *) override;
	virtual void UpdateSounds() override;
	virtual void ResetReverb() override;

	virtual void MarkStartTime(FISoundChannel*, float startTime) override;
	virtual float GetAudibility(FISoundChannel*) override;


	virtual bool IsValid() override;
	virtual void PrintStatus() override;
	virtual void PrintDriversList() override;
	virtual FString GatherStats() override;

private:
	struct {
		bool EXT_EFX : 1;
		bool EXT_disconnect : 1;
		bool SOFT_HRTF : 1;
		bool SOFT_pause_device : 1;
		bool SOFT_output_limiter : 1;
	} ALC;
	struct {
		bool EXT_source_distance_model : 1;
		bool EXT_SOURCE_RADIUS : 1;
		bool SOFT_deferred_updates : 1;
		bool SOFT_direct_channels_remix : 1;
		bool SOFT_loop_points : 1;
		bool SOFT_source_latency : 1;
		bool SOFT_source_resampler : 1;
		bool SOFT_source_spatialize : 1;
		bool SOFT_UHJ : 1;
		bool EXT_IMA4 : 1;
	} AL;

	// EFX Extension function pointer variables. Loaded after context creation
	// if EFX is supported. These pointers may be context- or device-dependant,
	// thus can't be static
	// Effect objects
	LPALGENEFFECTS alGenEffects;
	LPALDELETEEFFECTS alDeleteEffects;
	LPALISEFFECT alIsEffect;
	LPALEFFECTI alEffecti;
	LPALEFFECTIV alEffectiv;
	LPALEFFECTF alEffectf;
	LPALEFFECTFV alEffectfv;
	LPALGETEFFECTI alGetEffecti;
	LPALGETEFFECTIV alGetEffectiv;
	LPALGETEFFECTF alGetEffectf;
	LPALGETEFFECTFV alGetEffectfv;
	// Filter objects
	LPALGENFILTERS alGenFilters;
	LPALDELETEFILTERS alDeleteFilters;
	LPALISFILTER alIsFilter;
	LPALFILTERI alFilteri;
	LPALFILTERIV alFilteriv;
	LPALFILTERF alFilterf;
	LPALFILTERFV alFilterfv;
	LPALGETFILTERI alGetFilteri;
	LPALGETFILTERIV alGetFilteriv;
	LPALGETFILTERF alGetFilterf;
	LPALGETFILTERFV alGetFilterfv;
	// Auxiliary slot objects
	LPALGENAUXILIARYEFFECTSLOTS alGenAuxiliaryEffectSlots;
	LPALDELETEAUXILIARYEFFECTSLOTS alDeleteAuxiliaryEffectSlots;
	LPALISAUXILIARYEFFECTSLOT alIsAuxiliaryEffectSlot;
	LPALAUXILIARYEFFECTSLOTI alAuxiliaryEffectSloti;
	LPALAUXILIARYEFFECTSLOTIV alAuxiliaryEffectSlotiv;
	LPALAUXILIARYEFFECTSLOTF alAuxiliaryEffectSlotf;
	LPALAUXILIARYEFFECTSLOTFV alAuxiliaryEffectSlotfv;
	LPALGETAUXILIARYEFFECTSLOTI alGetAuxiliaryEffectSloti;
	LPALGETAUXILIARYEFFECTSLOTIV alGetAuxiliaryEffectSlotiv;
	LPALGETAUXILIARYEFFECTSLOTF alGetAuxiliaryEffectSlotf;
	LPALGETAUXILIARYEFFECTSLOTFV alGetAuxiliaryEffectSlotfv;

	ALvoid (AL_APIENTRY*alDeferUpdatesSOFT)(void);
	ALvoid (AL_APIENTRY*alProcessUpdatesSOFT)(void);

	LPALGETSTRINGISOFT alGetStringiSOFT;

	LPALGETSOURCEI64VSOFT alGetSourcei64vSOFT;

	void (ALC_APIENTRY*alcDevicePauseSOFT)(ALCdevice *device);
	void (ALC_APIENTRY*alcDeviceResumeSOFT)(ALCdevice *device);

	void BackgroundProc();
	void BackgroundQueueProc();
	void FlushPlayQueue();
	void UpdatePlayedSounds();
	void UpdateReverb(SoundListener* listener);
	void AddStream(OpenALSoundStream *stream);
	void RemoveStream(OpenALSoundStream *stream);

	void LoadReverb(const ReverbContainer *env);
	void LoadReverbProps(ALuint slot, const REVERB_PROPERTIES& props, bool apply = true);

	// EnvSlot holds the environment's reverb only while the reverb is audible and sounds feed it, plus its tail;
	// the null effect otherwise. OpenAL Soft runs a slot that holds a reverb on every update, fed or not, and every
	// sound mixes into it: the default environment "Off" (every map without sound zones) is an EAX reverb turned
	// down to -100 dB, which used to run all game long.
	void SetEnvSlotEffect(ALuint effect, const REVERB_PROPERTIES& props);	// the environment's reverb, from LoadReverb*
	void NoteEnvSlotInput();	// a sound that sends to EnvSlot starts
	void UpdateEnvSlot(std::chrono::steady_clock::time_point now);	// every listener update
	void BindEnvSlot(ALuint effect);
	void InterpolateReverb(float tm);
	void PurgeStoppedSources();
	static FSoundChan *FindLowestChannel();

	// AUDIOFX effects loaded into their slots only while used (AudioFXLock: sounds start on the play queue's thread)
	std::mutex AudioFXLock;
	void SetAudioFXAttached(OpenALEffectDef &def, bool attach);
	void TrackAudioFXSource(int effectID, ALuint source);
	void UpdateAudioFX();

	std::thread StreamThread, QueueThread;
	std::mutex StreamLock, QueueThreadLock;
	std::condition_variable StreamWake, QueueWake;
	std::atomic<bool> QuitThread, QuitQueueThread;

	ALCdevice *Device;
	ALCcontext *Context;

	TArray<ALuint> Sources;

	std::atomic<ALfloat> SfxVolume;
	std::atomic<ALfloat> MusicVolume;

	struct SFXStatus {
		ALuint source = 0;
		ALint state = AL_INITIAL;
		bool canReverb, canPause, wasInWater;
	};

	std::atomic<int> SFXPaused;
	TArray<ALuint> FreeSfx;
	//TArray<ALuint> PausableSfx;
	//TArray<ALuint> ReverbSfx;
	// TODO: Change this to a map with SOURCE as the key instead of an array
	std::unordered_map<ALuint, SFXStatus> SfxGroup;

	inline SFXStatus *statusForSource(ALuint src) {
		auto r = SfxGroup.find(src);
		return r == SfxGroup.end() ? nullptr : &r->second;
	}

	const ReverbContainer *PrevEnvironment;

	typedef TMap<uint16_t,ALuint> EffectMap;
	typedef TMapIterator<uint16_t,ALuint> EffectMapIter;
	ALuint EnvSlot;
	ALuint EnvFilters[2];
	EffectMap EnvEffects;

	ALuint EnvSlotWanted = 0;		// the environment's effect
	ALuint EnvSlotBound = 0;		// what EnvSlot holds (0: the null effect)
	REVERB_PROPERTIES EnvSlotProps{};
	std::chrono::steady_clock::time_point EnvSlotLastFed{};		// a sound that sends to EnvSlot played
	std::chrono::steady_clock::time_point EnvSlotFadeUntil{};	// a silent environment's predecessor fades out

	bool WasInWater;

	TArray<OpenALSoundStream*> Streams;
	TSQueue<OpenALQueueItem> PlayQueue;			// Fill PlayQueue to play, once played appears in PlayedQueue
	TSQueue<OpenALPlayedItem> PlayedQueue;
	std::mutex PlayLock;	// held by the play queue's thread from taking a play to reporting it in PlayedQueue

	friend class OpenALSoundStream;

	ALCdevice *InitDevice();

	// @Cockatrice: Thread safe(ish) - start sound from queue item
	// Unfortunately makes a lot of assumptions about the safe nature of other funcs
	// For instance GetRolloff should be safe for now, but if the sound curve is ever changed
	// at runtime, it's no longer safe. Same goes for AL extensions, if they are changed at 
	// at runtime this is no longer thread safe
	bool StartSound3D(OpenALQueueItem &playInfo);
	bool StartSound(OpenALQueueItem &playInfo);

	// Puts a play on the queue and wakes the play queue's thread (Selaco)
	void QueuePlay(OpenALQueueItem &playInfo);
	// Wakes the play queue's thread: it cannot miss this between finding the queue empty and going to sleep
	void WakeQueueThread();

	ALCint MaxAuxSends = 0;
	TArray<OpenALEffectDef> EffectDefs;
	TArray<ALuint> EffectSlots;
	TArray<ALuint> Effects;
	
	// @Cockatrice - Reverb transition info
	std::chrono::steady_clock::time_point InitTime, TransitionTime;		// Ref time for transitions
	ALuint ReverbSlot = 0;						// Slot used by reverb when interpolating
	bool ReverbSlotEnabled = true;				// Flag when failed to create reverb effect slot
	FVector3 reverbPosition;					// Last reverb position, distance from previous pos will increase speed of interpolation between environments
	REVERB_PROPERTIES LastReverb, CurrentReverb;
	float ReverbTransition = 1.0;				// Current transition between reverbs

	// So we can change the volume of 'dry' sounds, so we don't hear both the dry and wet at the same time
	ALuint DryFilter = 0;
};

#endif // NO_OPENAL

#endif
