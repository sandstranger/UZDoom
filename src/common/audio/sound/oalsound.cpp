/*
** oalsound.cpp
**
** System interface for sound; uses OpenAL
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

#include <functional>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>

#include "c_cvars.h"
#include "cmdlib.h"
#include "i_module.h"
#include "oalsound.h"
#include "printf.h"
#include "stats.h"
#include "selaco.h"
#include "memstats.h"

#include "g_levellocals.h"

const char *GetSampleTypeName(SampleType type);
const char *GetChannelConfigName(ChannelConfig chan);

FModule OpenALModule{"OpenAL"};

#include "oalload.h"

#ifdef __linux
// SteamDeck exposes a broken JACK device, which takes precedence over the
// working pulseaudio backend. JACK is likely to not be wanted, so disabling
// it by default shouldn't cause any issues. If someone wants to use JACK,
// they can change `snd_aldriver` to reflect that (or set ALSOFT_DRIVERS)
// https://github.com/kcat/openal-soft/blob/993b8c8/alsoftrc.sample#L46-L53
#define DEFAULT_DRIVER "-jack,"
#else
#define DEFAULT_DRIVER ""
#endif

CUSTOM_CVAR(Int, snd_channels, 128, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)	// number of channels available
{
	if (self < 8) self = 8;
}
CVARD(String, snd_aldriver, DEFAULT_DRIVER, CVAR_ARCHIVE|CVAR_GLOBALCONFIG, "See alsoftrc.sample for details")
CVAR(Bool, snd_waterreverb, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR (String, snd_aldevice, "Default", CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
CVAR (Bool, snd_efx, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
CVAR (String, snd_alresampler, "Default", CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
CVAR (Int, snd_musicmode, 0, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
CUSTOM_CVAR (Float, snd_superstereowidth, 0.45f, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)
{
	if (self > 1.0f)
		self = 1.0f;
	else if (!(self >= 0.0f))
		self = 0.0f;
	else if(GSnd)
		GSnd->UpdateMusicParams();
}

// @Cockatrice - time in seconds to interpolate between environments
// set to 0 to instantly switch environments like classic GZDoom
CVAR (Float, snd_interpeax, 1.65f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

// @Cockatrice - Distance in map units, covering this distance from where an environment has changed will increase interpolation speed between two environments
// Hitting maxdistance will guarantee a full transition. Distance measured in 2D.
CVAR (Float, snd_interpeax_maxdistance, 256.0f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)


#ifdef _WIN32
#define OPENALLIB "soft_oal.dll"
#elif defined(__OpenBSD__) || defined(ANDROID)
#define OPENALLIB "libopenal.so"
#else
#define OPENALLIB "libopenal.so.1"
#endif

#ifdef __APPLE__
// User's library (like OpenAL Soft installed manually or via Homebrew) has precedence
// over Apple's OpenAL framework which lacks several important features
#define OPENALLIB1 "libopenal.1.dylib"
#define OPENALLIB2 "OpenAL.framework/OpenAL"
#else // !__APPLE__
#define OPENALLIB1 NicePath("$PROGDIR/" OPENALLIB).GetChars()
#define OPENALLIB2 OPENALLIB
#endif

bool IsOpenALPresent()
{
#ifdef NO_OPENAL
	return false;
#elif !defined DYN_OPENAL
	return true;
#else
	static bool cached_result = false;
	static bool done = false;

	if (!done)
	{
		done = true;
		cached_result = OpenALModule.Load({OPENALLIB1, OPENALLIB2});
	}
	return cached_result;
#endif
}

ReverbContainer *ForcedEnvironment;

#ifndef NO_OPENAL

EXTERN_CVAR (Int, snd_channels)
EXTERN_CVAR (Int, snd_samplerate)
EXTERN_CVAR (Bool, snd_waterreverb)
//EXTERN_CVAR (Bool, snd_pitched)
EXTERN_CVAR (Int, snd_hrtf)

#define MAKE_PTRID(x)  ((void*)(uintptr_t)(x))
#define GET_PTRID(x)  ((uint32_t)(uintptr_t)(x))

namespace {

/* Values used by snd_musicmode. */
enum MusicMode : int {
	Normal = 0,
	DirectMix = 1,
	SuperStereo = 2,
};


static constexpr uint8_t SampleTypeSize(SampleType stype)
{
	switch(stype)
	{
	case SampleType_UInt8: return sizeof(uint8_t);
	case SampleType_Int16: return sizeof(int16_t);
	case SampleType_Float32: return sizeof(float);
	}
	return 0;
}

static constexpr uint8_t ChannelCount(ChannelConfig chans)
{
	switch(chans)
	{
	case ChannelConfig_Mono: return 1;
	case ChannelConfig_Stereo: return 2;
	}
	return 0;
}

static constexpr ALenum GetFormat(SampleType stype, ChannelConfig chans)
{
	if(stype == SampleType_UInt8)
	{
		if(chans == ChannelConfig_Mono) return AL_FORMAT_MONO8;
		if(chans == ChannelConfig_Stereo) return AL_FORMAT_STEREO8;
	}
	if(stype == SampleType_Int16)
	{
		if(chans == ChannelConfig_Mono) return AL_FORMAT_MONO16;
		if(chans == ChannelConfig_Stereo) return AL_FORMAT_STEREO16;
	}
	if(stype == SampleType_Float32)
	{
		if(chans == ChannelConfig_Mono) return AL_FORMAT_MONO_FLOAT32;
		if(chans == ChannelConfig_Stereo) return AL_FORMAT_STEREO_FLOAT32;
	}
	return AL_NONE;
}

//==========================================================================
//
// The memory of the sounds
//
// A decoded sound is PCM in OpenAL's buffer for as long as it stays loaded (Selaco: 3.2 GB of PCM16 for its 418 MB
// of Ogg Vorbis). Two things make it smaller:
// - the sounds above the device's rate (Selaco: ~440 at 96 and 192 kHz) at an integer fraction of their rate, not
//   below the device's: OpenAL resamples them to the device's rate anyway;
// - snd_adpcm (32-bit builds, where the 4 GB address space is shared with the textures and the GPU driver): the
//   long sounds stored as IMA4 ADPCM, a quarter of PCM16 (OpenAL Soft keeps them as they are and decodes them while
//   mixing), with a little hiss on quiet sounds.
//
//==========================================================================

// (the sounds of at least this much PCM16: 256 KB, ~1.4 s of 48 kHz stereo; the short ones keep their quality)
static const unsigned AdpcmMinBytes = 256 * 1024;
CVARD(Bool, snd_adpcm, sizeof(void *) == 4, CVAR_GLOBALCONFIG,
	"long sounds stored as IMA4 ADPCM (a quarter of the memory, a little hiss) - for the sounds loaded afterwards")

static void CountSoundBuffer(ALuint buffer, int sign)
{
	ALint size = 0;
	alGetBufferi(buffer, AL_SIZE, &size);
	if (size > 0)
		StatSoundBytes.fetch_add(sign * (int64_t)size, std::memory_order_relaxed);	// (memstats)
}

// The sample frames of an Ogg stream (Vorbis, Opus): the granule position of its last page, 0 if not an Ogg stream
// or not plausible (the decoded size is then found by reading)
static size_t OggStreamFrames(const uint8_t *data, size_t length)
{
	if (length < 27 || memcmp(data, "OggS", 4) != 0)
		return 0;
	const size_t lowest = length > 65536 ? length - 65536 : 0;
	for (size_t pos = length - 27 + 1; pos-- > lowest;)
	{
		if (memcmp(data + pos, "OggS", 4) != 0 || data[pos + 4] != 0)
			continue;
		int64_t granule = 0;
		for (int i = 7; i >= 0; i--)
			granule = (granule << 8) | data[pos + 6 + i];
		// (at most 64 frames per byte of the stream: far above any Vorbis ratio, below a bogus value)
		return granule > 0 && (uint64_t)granule <= (uint64_t)length * 64 ? (size_t)granule : 0;
	}
	return 0;
}

// Interleaved PCM16 at 1/factor of its rate: a Hann windowed sinc low-pass at the new Nyquist frequency (the
// transition band ends above it; what aliases lands above 20 kHz at the usual rates), the edges repeated
static void DecimatePCM16(const int16_t *in, size_t frames, int channels, int factor, TArray<uint8_t> &out)
{
	const int half = 16 * factor, taps = 2 * half + 1;
	TArray<float> h(taps, true);
	const double fc = 0.5 / factor;
	double sum = 0;
	for (int k = 0; k < taps; k++)
	{
		const double n = k - half;
		const double sinc = n == 0 ? 2 * fc : sin(2 * M_PI * fc * n) / (M_PI * n);
		const double w = 0.5 - 0.5 * cos(2 * M_PI * k / (taps - 1));
		h[k] = (float)(sinc * w);
		sum += h[k];
	}
	for (auto &c : h)
		c = (float)(c / sum);

	const size_t outFrames = frames / factor;
	out.Resize(unsigned(outFrames * channels * sizeof(int16_t)));
	int16_t *o = (int16_t *)out.Data();
	for (size_t i = 0; i < outFrames; i++)
	{
		const ptrdiff_t first = (ptrdiff_t)(i * factor) - half;
		const bool inside = first >= 0 && first + taps <= (ptrdiff_t)frames;
		for (int c = 0; c < channels; c++)
		{
			float acc = 0;
			if (inside)
			{
				const int16_t *p = in + first * channels + c;
				for (int k = 0; k < taps; k++)
					acc += h[k] * p[k * channels];
			}
			else
			{
				for (int k = 0; k < taps; k++)
				{
					const ptrdiff_t j = std::clamp<ptrdiff_t>(first + k, 0, (ptrdiff_t)frames - 1);
					acc += h[k] * in[j * channels + c];
				}
			}
			o[i * channels + c] = (int16_t)std::clamp((int)lrintf(acc), -32768, 32767);
		}
	}
}

// IMA4 ADPCM as OpenAL Soft decodes it (core/voice.cpp, LoadSamples<IMA4Data>): blocks of ImaBlockFrames sample
// frames (its default block alignment), per channel a header (the first sample, int16, and the step index, int16)
// then the other samples as nibbles, low one first, in words of 4 bytes per channel (8 samples) interleaved
static const unsigned ImaBlockFrames = 65;

static const int ImaStepSize[89] = {
	7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107,
	118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
	1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894,
	6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22358, 24633, 27086, 29794,
	32767
};
static const int ImaIndexAdjust[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

// The code for target, with the decoder's state (sample, index) advanced as the decoder does: the sample moves by
// (2m+1) * step / 8 (integer division) for the magnitude m, then is clamped to 16 bits
static int ImaEncodeSample(int &sample, int &index, int target)
{
	const int step = ImaStepSize[index];
	const int delta = target - sample;
	const int sign = delta < 0 ? 8 : 0;
	const int estimate = std::clamp((8 * std::abs(delta) / step - 1) / 2, 0, 7);
	int best = estimate, bestErr = INT_MAX;
	for (int m = std::max(0, estimate - 1); m <= std::min(7, estimate + 1); m++)
	{
		const int diff = (2 * m + 1) * step / 8;
		const int err = std::abs(target - std::clamp(sign ? sample - diff : sample + diff, -32768, 32767));
		if (err < bestErr)
		{
			bestErr = err;
			best = m;
		}
	}
	const int diff = (2 * best + 1) * step / 8;
	sample = std::clamp(sign ? sample - diff : sample + diff, -32768, 32767);
	index = std::clamp(index + ImaIndexAdjust[best], 0, 88);
	return best | sign;
}

// Interleaved PCM16 (1 or 2 channels) to IMA4: whole blocks, the last one padded with the last sample
static void EncodeIMA4(const int16_t *in, size_t frames, int channels, TArray<uint8_t> &out)
{
	const size_t blocks = (frames + ImaBlockFrames - 1) / ImaBlockFrames;
	const size_t blockBytes = ((ImaBlockFrames - 1) / 2 + 4) * channels;
	out.Resize(unsigned(blocks * blockBytes));
	memset(out.Data(), 0, out.Size());
	int sample[2] = { 0, 0 }, index[2] = { 0, 0 };
	auto at = [&](size_t frame, int c) -> int { return in[std::min(frame, frames - 1) * channels + c]; };

	for (size_t b = 0; b < blocks; b++)
	{
		uint8_t *block = out.Data() + b * blockBytes;
		const size_t first = b * ImaBlockFrames;
		for (int c = 0; c < channels; c++)
		{
			sample[c] = at(first, c);
			block[c * 4 + 0] = uint8_t(sample[c] & 0xff);
			block[c * 4 + 1] = uint8_t((sample[c] >> 8) & 0xff);
			block[c * 4 + 2] = uint8_t(index[c]);
			block[c * 4 + 3] = 0;
		}
		uint8_t *nibbles = block + 4 * channels;
		for (unsigned n = 0; n < ImaBlockFrames - 1; n++)
		{
			for (int c = 0; c < channels; c++)
			{
				const int code = ImaEncodeSample(sample[c], index[c], at(first + 1 + n, c));
				nibbles[(n / 8) * 4 * channels + c * 4 + ((n >> 1) & 3)] |= uint8_t(code << ((n & 1) * 4));
			}
		}
	}
}

static ALenum checkALError(const char *fn, unsigned int ln)
{
	ALenum err = alGetError();
	if(err != AL_NO_ERROR)
	{
		if(strchr(fn, '/'))
			fn = strrchr(fn, '/')+1;
		else if(strchr(fn, '\\'))
			fn = strrchr(fn, '\\')+1;
		const char* errStr = alGetString(err);
 		Printf(">>>>>>>>>>>> Received AL error %s (%#x), %s:%u\n", errStr, err, fn, ln);
	}
	return err;
}
#define getALError() checkALError(__FILE__, __LINE__)

static ALCenum checkALCError(ALCdevice *device, const char *fn, unsigned int ln)
{
	ALCenum err = alcGetError(device);
	if(err != ALC_NO_ERROR)
	{
		if(strchr(fn, '/'))
			fn = strrchr(fn, '/')+1;
		else if(strchr(fn, '\\'))
			fn = strrchr(fn, '\\')+1;
		Printf(">>>>>>>>>>>> Received ALC error %s (%#x), %s:%u\n", alcGetString(device, err), err, fn, ln);
	}
	return err;
}
#define getALCError(d) checkALCError((d), __FILE__, __LINE__)


// Fallback methods for when AL_SOFT_deferred_updates isn't available. In most
// cases these don't actually do anything, except on some Creative drivers
// where they act as appropriate fallbacks.
static ALvoid AL_APIENTRY _wrap_DeferUpdatesSOFT(void)
{
	alcSuspendContext(alcGetCurrentContext());
}

static ALvoid AL_APIENTRY _wrap_ProcessUpdatesSOFT(void)
{
	alcProcessContext(alcGetCurrentContext());
}

} // namespace


class OpenALSoundStream : public SoundStream
{
	OpenALSoundRenderer *Renderer;

	SoundStreamCallback Callback;
	void *UserData;

	TArray<ALubyte> Data;

	ALsizei SampleRate;
	ALenum Format;
	ALsizei FrameSize;

	static const int BufferCount = 4;
	ALuint Buffers[BufferCount];
	ALuint Source;

	std::atomic<bool> Playing;
	//bool Looping;
	ALfloat Volume;
	uint64_t Offset = 0;
	std::mutex Mutex;

	FFloatCVarRef* VolumeCVAR = nullptr;

	bool SetupSource()
	{
		/* Get a source, killing the farthest, lowest-priority sound if needed */
		if(Renderer->FreeSfx.Size() == 0)
		{
			FSoundChan *lowest = Renderer->FindLowestChannel();
			if(lowest) Renderer->StopChannel(lowest);

			if(Renderer->FreeSfx.Size() == 0)
				return false;
		}
		Renderer->FreeSfx.Pop(Source);

		alGetError();

		/* Set the default properties for localized playback */
		alSource3f(Source, AL_DIRECTION, 0.f, 0.f, 0.f);
		alSource3f(Source, AL_VELOCITY, 0.f, 0.f, 0.f);
		alSource3f(Source, AL_POSITION, 0.f, 0.f, 0.f);
		alSourcef(Source, AL_MAX_GAIN, 1.f);
		alSourcef(Source, AL_GAIN, 1.f);
		alSourcef(Source, AL_PITCH, 1.f);
		//alSourcef(Source, AL_DOPPLER_FACTOR, 0.f);	// @Cockatrice - This is not a valid enum, did I do this?
		alSourcef(Source, AL_ROLLOFF_FACTOR, 0.f);
		alSourcef(Source, AL_SEC_OFFSET, 0.f);
		alSourcei(Source, AL_SOURCE_RELATIVE, AL_TRUE);
		alSourcei(Source, AL_LOOPING, AL_FALSE);
		if(Renderer->EnvSlot)
		{
			alSourcef(Source, AL_ROOM_ROLLOFF_FACTOR, 0.f);
			alSourcef(Source, AL_AIR_ABSORPTION_FACTOR, 0.f);
			alSourcei(Source, AL_DIRECT_FILTER, AL_FILTER_NULL);
			alSource3i(Source, AL_AUXILIARY_SEND_FILTER, 0, 0, AL_FILTER_NULL);
		}
		if(Renderer->AL.EXT_SOURCE_RADIUS)
			alSourcef(Source, AL_SOURCE_RADIUS, 0.f);
		if(Renderer->AL.SOFT_source_spatialize)
			alSourcei(Source, AL_SOURCE_SPATIALIZE_SOFT, AL_AUTO_SOFT);
		if(Renderer->AL.SOFT_UHJ)
		{
			const ALenum mode{(*snd_musicmode == MusicMode::SuperStereo)
				? AL_SUPER_STEREO_SOFT : AL_NORMAL_SOFT};
			alSourcei(Source, AL_STEREO_MODE_SOFT, mode);
			alSourcef(Source, AL_SUPER_STEREO_WIDTH_SOFT, *snd_superstereowidth);
		}
		if(Renderer->AL.SOFT_direct_channels_remix)
		{
			const ALenum mode{(*snd_musicmode == MusicMode::DirectMix)
				? AL_REMIX_UNMATCHED_SOFT : AL_FALSE};
			alSourcei(Source, AL_DIRECT_CHANNELS_SOFT, mode);
		}

		alGenBuffers(BufferCount, Buffers);
		return (getALError() == AL_NO_ERROR);
	}

public:
	OpenALSoundStream(OpenALSoundRenderer *renderer)
	  : Renderer(renderer), Source(0), Playing(false), Volume(1.0f)
	{
		memset(Buffers, 0, sizeof(Buffers));
		Renderer->AddStream(this);
	}

	virtual ~OpenALSoundStream()
	{
		Renderer->RemoveStream(this);
		alGetError();

		if(Source)
		{
			alSourceRewind(Source);
			alSourcei(Source, AL_BUFFER, 0);

			Renderer->FreeSfx.Push(Source);
			Source = 0;
		}

		if(Buffers[0])
		{
			alDeleteBuffers(BufferCount, &Buffers[0]);
			memset(Buffers, 0, sizeof(Buffers));
		}
		getALError();
	}


	virtual bool Play(bool loop, float vol)
	{
		SetVolume(vol);

		if(Playing.load())
			return true;

		alGetError();

		/* Clear the buffer queue, then fill and queue each buffer */
		Offset = 0;
		alSourcei(Source, AL_BUFFER, 0);
		for(int i = 0;i < BufferCount;i++)
		{
			if(!Callback(this, &Data[0], Data.Size(), UserData))
			{
				if(i == 0)
					return false;
				break;
			}

			alBufferData(Buffers[i], Format, &Data[0], Data.Size(), SampleRate);
			alSourceQueueBuffers(Source, 1, &Buffers[i]);
		}
		if(getALError() != AL_NO_ERROR)
			return false;

		alSourcePlay(Source);
		if(getALError() != AL_NO_ERROR)
			return false;

		Playing.store(true);
		return true;
	}

	virtual void Stop()
	{
		if(!Playing.load())
			return;

		alGetError();

		std::unique_lock<std::mutex> lock(Renderer->StreamLock);
		alSourceStop(Source);
		alSourcei(Source, AL_BUFFER, 0);
		getALError();

		Offset = 0;
		Playing.store(false);
	}

	virtual void SetVolume(float vol)
	{
		Volume = vol;
		UpdateParams();
	}

	void UpdateParams()
	{
		if (VolumeCVAR != nullptr) {
			alSourcef(Source, AL_GAIN, (float)*VolumeCVAR * Volume);
		}
		else {
			alSourcef(Source, AL_GAIN, Renderer->MusicVolume * Volume);
		}
		if(Renderer->AL.SOFT_UHJ)
			alSourcef(Source, AL_SUPER_STEREO_WIDTH_SOFT, *snd_superstereowidth);
		getALError();
	}

	virtual bool SetPaused(bool pause)
	{
		alGetError();

		if(pause)
			alSourcePause(Source);
		else
			alSourcePlay(Source);
		return (getALError()==AL_NO_ERROR);
	}

	virtual bool IsEnded()
	{
		return !Playing.load();
	}

	Position GetPlayPosition() override
	{
		using namespace std::chrono;

		std::lock_guard _{Mutex};
		ALint64SOFT offset[2]{};
		ALint state{}, queued{};
		alGetSourcei(Source, AL_BUFFERS_QUEUED, &queued);
		if(Renderer->AL.SOFT_source_latency)
		{
			// AL_SAMPLE_OFFSET_LATENCY_SOFT fills offset[0] with the source sample
			// offset in 32.32 fixed-point (which we chop off the sub-sample position
			// since it's not crucial), and offset[1] with the playback latency in
			// nanoseconds (how many nanoseconds until the sample point in offset[0]
			// reaches the DAC).
			Renderer->alGetSourcei64vSOFT(Source, AL_SAMPLE_OFFSET_LATENCY_SOFT, offset);
			offset[0] >>= 32;
		}
		else
		{
			// Without AL_SOFT_source_latency, we can only get the sample offset, no
			// latency info.
			ALint ioffset{};
			alGetSourcei(Source, AL_SAMPLE_OFFSET, &ioffset);
			offset[0] = ioffset;
			offset[1] = 0;
		}
		alGetSourcei(Source, AL_SOURCE_STATE, &state);
		// If the source is stopped, there was an underrun, so the play position is
		// the end of the queue.
		if(state == AL_STOPPED)
			return Position{Offset + queued*(Data.Size()/FrameSize), nanoseconds{offset[1]}};
		// The offset is otherwise valid as long as the source has been started.
		if(state != AL_INITIAL)
			return Position{Offset + offset[0], nanoseconds{offset[1]}};
		return Position{0, nanoseconds{0}};
	}

	virtual FString GetStats()
		{
		FString stats;
		ALfloat volume;
		ALint offset;
		ALint processed;
		ALint queued;
		ALint state;
		ALenum err;
		
		alGetError();

		std::unique_lock<std::mutex> lock(Renderer->StreamLock);
		alGetSourcef(Source, AL_GAIN, &volume);
		alGetSourcei(Source, AL_SAMPLE_OFFSET, &offset);
		alGetSourcei(Source, AL_BUFFERS_PROCESSED, &processed);
		alGetSourcei(Source, AL_BUFFERS_QUEUED, &queued);
		alGetSourcei(Source, AL_SOURCE_STATE, &state);
		if((err=alGetError()) != AL_NO_ERROR)
		{
			lock.unlock();
			stats = "Error getting stats: ";
			stats += alGetString(err);
			return stats;
		}

		lock.unlock();

		stats = (state == AL_INITIAL) ? "Buffering" : (state == AL_STOPPED) ? "Underrun" :
				(state == AL_PLAYING || state == AL_PAUSED) ? "Ready" : "Unknown state";

		if(state == AL_PAUSED)
			stats += ", paused";
		if(state == AL_PLAYING)
			stats += ", playing";
		stats.AppendFormat(", %uHz", SampleRate);
		if(!Playing)
			stats += " XX";
		return stats;
	}

	bool Process()
	{
		if(!Playing.load())
			return false;

		ALint state, processed;
		
		alGetError();

		alGetSourcei(Source, AL_SOURCE_STATE, &state);
		alGetSourcei(Source, AL_BUFFERS_PROCESSED, &processed);
		if(getALError() != AL_NO_ERROR)
		{
			Playing.store(false);
			return false;
		}

		// For each processed buffer in the queue...
		while(processed > 0)
		{
			ALuint bufid;

			// Unqueue the oldest buffer, fill it with more data, and queue it
			// on the end
			{
				std::lock_guard _{Mutex};
				alSourceUnqueueBuffers(Source, 1, &bufid);
				Offset += Data.Size() / FrameSize;
				processed--;
			}

			if(Callback(this, &Data[0], Data.Size(), UserData))
			{
				alBufferData(bufid, Format, &Data[0], Data.Size(), SampleRate);
				alSourceQueueBuffers(Source, 1, &bufid);
			}
		}

		// If the source is not playing or paused, and there are buffers queued,
		// then there was an underrun. Restart the source.
		bool ok = (getALError()==AL_NO_ERROR);
		if(ok && state != AL_PLAYING && state != AL_PAUSED)
		{
			ALint queued = 0;
			alGetSourcei(Source, AL_BUFFERS_QUEUED, &queued);

			ok = (getALError() == AL_NO_ERROR) && (queued > 0);
			if(ok)
			{
				alSourcePlay(Source);
				ok = (getALError()==AL_NO_ERROR);
			}
		}

		Playing.store(ok);
		return ok;
	}

	bool Init(SoundStreamCallback callback, int buffbytes, SampleType stype, ChannelConfig chans, int samplerate, void *userdata, FFloatCVarRef* volumeCVAR = nullptr)
	{
		if(!SetupSource())
			return false;

		Callback = callback;
		UserData = userdata;
		SampleRate = samplerate;
		VolumeCVAR = volumeCVAR;

		Format = GetFormat(stype, chans);
		if(Format == AL_NONE)
		{
			Printf("Unhandled audio format: %s, %s\n", GetChannelConfigName(chans),
				GetSampleTypeName(stype));
			return false;
		}

		FrameSize = SampleTypeSize(stype) * ChannelCount(chans);

		buffbytes += FrameSize-1;
		buffbytes -= buffbytes%FrameSize;
		Data.Resize(buffbytes);

		return true;
	}

};


#define AREA_SOUND_RADIUS  (32.f)

#define PITCH_MULT (0.7937005f) /* Approx. 4 semitones lower; what Nash suggested */

static float GetRolloff(const FRolloffInfo *rolloff, float distance)
{
	return soundEngine->GetRolloff(rolloff, distance);
}

void trysetenv(const char *k, const char *v)
{
#ifdef _WIN32
	size_t size;
	getenv_s(&size, nullptr, 0, k);
	if (size == 0) _putenv_s(k, v);
#else
	setenv(k, v, 0);
#endif
}

ALCdevice *OpenALSoundRenderer::InitDevice()
{
	// allow setting this from game
	trysetenv("ALSOFT_DRIVERS", snd_aldriver);

	ALCdevice *device = NULL;
	if (IsOpenALPresent())
	{
		if(strcmp(snd_aldevice, "Default") != 0)
		{
			device = alcOpenDevice(*snd_aldevice);
			if(!device)
				Printf(TEXTCOLOR_BLUE" Failed to open device " TEXTCOLOR_BOLD"%s" TEXTCOLOR_BLUE". Trying default.\n", *snd_aldevice);
		}

		if(!device)
		{
			device = alcOpenDevice(NULL);
			if(!device)
			{
				Printf(TEXTCOLOR_RED" Could not open audio device\n");
			}
		}
	}
	else
	{
		Printf(TEXTCOLOR_ORANGE"Failed to load soft_oal.dll\n");
	}
	return device;
}


void OpenALSoundRenderer::InitAudioFX()
{
	// The EFX functions are only loaded (and EnvSlot only exists) when EFX is available and enabled
	if (!EnvSlot)
		return;

	// Run by the constructor (the device reopened: the definitions are parsed already) and by D_DoomMain after
	// parsing them at startup: once. Only D_DoomMain's call made them, so a sound reset (changing the output
	// device) left the device without them.
	if (EffectDefs.Size() > 0)
		return;

	for (auto def : AudioFXChannelDefs)
	{
		OpenALEffectDef effectDef;

		ALint prevEffectSlot = -1;
		ALint prevEnvEffectSlot = -1;

		for (auto effect : def.effects)
		{
			ALuint cid;
			alGenAuxiliaryEffectSlots(1, &cid);
			getALError();

			EffectSlots.Push(cid);
			effectDef.effectSlots.Push(cid);

			ALuint eid;
			alGenEffects(1, &eid);
			getALError();

			Effects.Push(eid);

			alEffecti(eid, AL_EFFECT_TYPE, effect.type);
			getALError();

			for (auto intVal : effect.intValues)
			{
				alEffecti(eid, intVal.type, intVal.value);
				getALError();
			}

			for (auto floatVal : effect.floatValues)
			{
				alEffectf(eid, floatVal.type, floatVal.value);
				getALError();
			}

			// (the effect is loaded into the slot when a sound uses it: SetAudioFXAttached)
			effectDef.effects.Push(eid);
			alAuxiliaryEffectSlotf(cid, AL_EFFECTSLOT_GAIN, effect.gain);

			// Create an 'environment' version of the EffectSlot for reverb
			ALuint cidEnv;
			alGenAuxiliaryEffectSlots(1, &cidEnv);
			alAuxiliaryEffectSlotf(cidEnv, AL_EFFECTSLOT_GAIN, effect.gain);

			EffectSlots.Push(cidEnv);
			effectDef.envEffectSlots.Push(cidEnv);

			if (prevEffectSlot != -1)
			{
				alAuxiliaryEffectSloti(prevEffectSlot, AL_EFFECTSLOT_TARGET_SOFT, cid);
				alAuxiliaryEffectSloti(prevEnvEffectSlot, AL_EFFECTSLOT_TARGET_SOFT, cidEnv);
			}

			prevEffectSlot = cid;
			prevEnvEffectSlot = cidEnv;

			getALError();
		}

		if (prevEnvEffectSlot != -1 && EnvSlot)
		{
			alAuxiliaryEffectSloti(prevEnvEffectSlot, AL_EFFECTSLOT_TARGET_SOFT, EnvSlot);
		}

		EffectDefs.Push(effectDef);
	}

	if (!DryFilter)
	{
		alGenFilters(1, &DryFilter);
		alFilteri(DryFilter, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
		alFilterf(DryFilter, AL_LOWPASS_GAIN, 0.0f);
		alFilterf(DryFilter, AL_LOWPASS_GAINHF, 0.0f);
	}
	getALError();
}

// Selaco's AUDIOFX effects (pitch shifters, reverbs, distortions, equalizers: 9 effects in 18 slots) were loaded
// into their slots from the start, and OpenAL runs every slot's effect at every update, whether a sound feeds it
// or not. On a phone, with a level's sounds on top, the mix no longer fit in an update: the output underran all the
// time and the sound crackled, until the device was opened again (without the effects: only D_DoomMain made them).
// A definition's effects are now loaded only while sounds use it, and unloaded a while after the last one stopped
// (its tail: the longest reverb decay is under a second).
static constexpr auto AudioFXTailTime = std::chrono::seconds(2);
// A source tracked but not playing yet (its play is queued) is kept for this long
static constexpr auto AudioFXStartTime = std::chrono::seconds(1);

// (AudioFXLock held)
void OpenALSoundRenderer::SetAudioFXAttached(OpenALEffectDef &def, bool attach)
{
	for (unsigned i = 0; i < def.effects.Size(); i++)
	{
		// effect 0: none, the slot passes nothing and costs (next to) nothing
		const ALint effect = attach ? (ALint)def.effects[i] : 0;
		alAuxiliaryEffectSloti(def.effectSlots[i], AL_EFFECTSLOT_EFFECT, effect);
		alAuxiliaryEffectSloti(def.envEffectSlots[i], AL_EFFECTSLOT_EFFECT, effect);
	}
	getALError();
	def.attached = attach;
	def.idleSince = std::chrono::steady_clock::now();
}

// A sound starts on the source, with the effect definition effectID (-1: none). Before it plays: the effect has to
// be in its slots then.
void OpenALSoundRenderer::TrackAudioFXSource(int effectID, ALuint source)
{
	if (EffectDefs.Size() == 0)
		return;

	std::lock_guard<std::mutex> lock(AudioFXLock);
	const auto now = std::chrono::steady_clock::now();
	for (unsigned i = 0; i < EffectDefs.Size(); i++)
	{
		auto &def = EffectDefs[i];
		auto it = std::find_if(def.sources.begin(), def.sources.end(),
			[source](const auto &entry) { return entry.first == source; });

		if ((int)i == effectID)
		{
			if (it != def.sources.end())
				it->second = now;
			else
				def.sources.emplace_back(source, now);
			if (!def.attached)
				SetAudioFXAttached(def, true);
		}
		else if (it != def.sources.end())
		{
			// the source plays something else now
			def.sources.erase(it);
		}
	}
}

// Each update (the main thread): unloads the effects no sound used for a while
void OpenALSoundRenderer::UpdateAudioFX()
{
	if (EffectDefs.Size() == 0)
		return;

	std::lock_guard<std::mutex> lock(AudioFXLock);
	const auto now = std::chrono::steady_clock::now();
	for (auto &def : EffectDefs)
	{
		if (!def.attached)
			continue;

		def.sources.erase(std::remove_if(def.sources.begin(), def.sources.end(), [&](const auto &entry) {
			ALint state = AL_STOPPED;
			alGetSourcei(entry.first, AL_SOURCE_STATE, &state);
			if (state == AL_PLAYING || state == AL_PAUSED)
				return false;
			// not started yet (queued), or stopped (rewound: AL_INITIAL too)
			return state != AL_INITIAL || now - entry.second >= AudioFXStartTime;
		}), def.sources.end());

		if (!def.sources.empty())
			def.idleSince = now;
		else if (now - def.idleSince >= AudioFXTailTime)
			SetAudioFXAttached(def, false);
	}
	getALError();
}

template<typename T>
static void LoadALFunc(const char *name, T *x)
{
	*x = reinterpret_cast<T>(alGetProcAddress(name));
}

template<typename T>
static void LoadALCFunc(ALCdevice *device, const char *name, T *x)
{
	*x = reinterpret_cast<T>(alcGetProcAddress(device, name));
}

#define LOAD_FUNC(x)  (LoadALFunc(#x, &x))
#define LOAD_DEV_FUNC(d, x)  (LoadALCFunc(d, #x, &x))
OpenALSoundRenderer::OpenALSoundRenderer()
	: QuitThread(false), QuitQueueThread(false), Device(NULL), Context(NULL), SFXPaused(0), PrevEnvironment(NULL), EnvSlot(0)
{
	EnvFilters[0] = EnvFilters[1] = 0;

	Printf("I_InitSound: Initializing OpenAL\n");

	Device = InitDevice();
	if (Device == NULL) return;

	ALC.EXT_EFX = !!alcIsExtensionPresent(Device, "ALC_EXT_EFX");
	ALC.EXT_disconnect = !!alcIsExtensionPresent(Device, "ALC_EXT_disconnect");
	ALC.SOFT_HRTF = !!alcIsExtensionPresent(Device, "ALC_SOFT_HRTF");
	ALC.SOFT_pause_device = !!alcIsExtensionPresent(Device, "ALC_SOFT_pause_device");
	ALC.SOFT_output_limiter = !!alcIsExtensionPresent(Device, "ALC_SOFT_output_limiter");

	const ALCchar *current = NULL;
	if(alcIsExtensionPresent(Device, "ALC_ENUMERATE_ALL_EXT"))
		current = alcGetString(Device, ALC_ALL_DEVICES_SPECIFIER);
	if(alcGetError(Device) != ALC_NO_ERROR || !current)
		current = alcGetString(Device, ALC_DEVICE_SPECIFIER);
	Printf("  Opened device " TEXTCOLOR_ORANGE"%s\n", current);

	ALCint major=0, minor=0;
	alcGetIntegerv(Device, ALC_MAJOR_VERSION, 1, &major);
	alcGetIntegerv(Device, ALC_MINOR_VERSION, 1, &minor);
	DPrintf(DMSG_SPAMMY, "  ALC Version: " TEXTCOLOR_BLUE"%d.%d\n", major, minor);
	DPrintf(DMSG_SPAMMY, "  ALC Extensions: " TEXTCOLOR_ORANGE"%s\n", alcGetString(Device, ALC_EXTENSIONS));

	TArray<ALCint> attribs;
	if(*snd_samplerate > 0)
	{
		attribs.Push(ALC_FREQUENCY);
		attribs.Push(*snd_samplerate);
	}
	// Make sure one source is capable of stereo output with the rest doing
	// mono, without running out of voices
	attribs.Push(ALC_MONO_SOURCES);
	attribs.Push(max<ALCint>(snd_channels, 2) - 1);
	attribs.Push(ALC_STEREO_SOURCES);
	attribs.Push(1);
	if(ALC.SOFT_HRTF)
	{
		attribs.Push(ALC_HRTF_SOFT);
		if(*snd_hrtf == 0)
			attribs.Push(ALC_FALSE);
		else if(*snd_hrtf > 0)
			attribs.Push(ALC_TRUE);
		else
			attribs.Push(ALC_DONT_CARE_SOFT);
	}
	if(ALC.SOFT_output_limiter)
	{
		attribs.Push(ALC_OUTPUT_LIMITER_SOFT);
		attribs.Push(ALC_TRUE);
	}
	if(ALC.EXT_EFX)
	{
		attribs.Push(ALC_MAX_AUXILIARY_SENDS);
		attribs.Push(4);
	}
	// Other attribs..?
	attribs.Push(0);

	Context = alcCreateContext(Device, &attribs[0]);
	if(!Context || alcMakeContextCurrent(Context) == ALC_FALSE)
	{
		Printf(TEXTCOLOR_RED"  Failed to setup context: %s\n", alcGetString(Device, alcGetError(Device)));
		if(Context)
			alcDestroyContext(Context);
		Context = NULL;
		alcCloseDevice(Device);
		Device = NULL;
		return;
	}
	attribs.Clear();

	const ALchar *const version = alGetString(AL_VERSION);

	if (strstr(version, "ALSOFT") == nullptr)
	{
		Printf(TEXTCOLOR_RED "  You are using an unsupported OpenAL implementation\n"
			"  Install OpenAL Soft library for a better experience\n");
	}

	DPrintf(DMSG_SPAMMY, "  Vendor: " TEXTCOLOR_ORANGE"%s\n", alGetString(AL_VENDOR));
	DPrintf(DMSG_SPAMMY, "  Renderer: " TEXTCOLOR_ORANGE"%s\n", alGetString(AL_RENDERER));
	DPrintf(DMSG_SPAMMY, "  Version: " TEXTCOLOR_ORANGE"%s\n", version);
	DPrintf(DMSG_SPAMMY, "  Extensions: " TEXTCOLOR_ORANGE"%s\n", alGetString(AL_EXTENSIONS));

	AL.EXT_source_distance_model = !!alIsExtensionPresent("AL_EXT_source_distance_model");
	AL.EXT_SOURCE_RADIUS = !!alIsExtensionPresent("AL_EXT_SOURCE_RADIUS");
	AL.SOFT_deferred_updates = !!alIsExtensionPresent("AL_SOFT_deferred_updates");
	AL.SOFT_direct_channels_remix = !!alIsExtensionPresent("AL_SOFT_direct_channels_remix");
	AL.SOFT_loop_points = !!alIsExtensionPresent("AL_SOFT_loop_points");
	AL.SOFT_source_latency = !!alIsExtensionPresent("AL_SOFT_source_latency");
	AL.SOFT_source_resampler = !!alIsExtensionPresent("AL_SOFT_source_resampler");
	AL.SOFT_source_spatialize = !!alIsExtensionPresent("AL_SOFT_source_spatialize");
	AL.SOFT_UHJ = !!alIsExtensionPresent("AL_SOFT_UHJ");
	AL.EXT_IMA4 = !!alIsExtensionPresent("AL_EXT_IMA4");

	// Speed of sound is in units per second. Presuming we want to simulate a
	// typical speed of sound of 343.3 meters per second, multiply it by the
	// units per meter scale (1), and set the meters per unit to the scale's
	// reciprocal. It's important to set these correctly for both doppler
	// effects and reverb.
	alSpeedOfSound(343.3f);
	if(ALC.EXT_EFX)
		alListenerf(AL_METERS_PER_UNIT, 1.0f);
	alDopplerFactor(0);

	alDistanceModel(AL_INVERSE_DISTANCE);
	if(AL.EXT_source_distance_model)
		alEnable(AL_SOURCE_DISTANCE_MODEL);

	if(AL.SOFT_deferred_updates)
	{
		LOAD_FUNC(alDeferUpdatesSOFT);
		LOAD_FUNC(alProcessUpdatesSOFT);
	}
	else
	{
		alDeferUpdatesSOFT = _wrap_DeferUpdatesSOFT;
		alProcessUpdatesSOFT = _wrap_ProcessUpdatesSOFT;
	}

	if(AL.SOFT_source_latency)
		LOAD_FUNC(alGetSourcei64vSOFT);
	if(AL.SOFT_source_resampler)
		LOAD_FUNC(alGetStringiSOFT);

	if(ALC.SOFT_pause_device)
	{
		LOAD_DEV_FUNC(Device, alcDevicePauseSOFT);
		LOAD_DEV_FUNC(Device, alcDeviceResumeSOFT);
	}

	ALenum err = getALError();
	if(err != AL_NO_ERROR)
	{
		alcMakeContextCurrent(NULL);
		alcDestroyContext(Context);
		Context = NULL;
		alcCloseDevice(Device);
		Device = NULL;
		return;
	}

	ALCint numMono=0, numStereo=0;
	alcGetIntegerv(Device, ALC_MONO_SOURCES, 1, &numMono);
	alcGetIntegerv(Device, ALC_STEREO_SOURCES, 1, &numStereo);
	alcGetIntegerv(Device, ALC_MAX_AUXILIARY_SENDS, 1, &MaxAuxSends);

	// OpenAL specification doesn't require alcGetIntegerv() to return
	// meaningful values for ALC_MONO_SOURCES and ALC_MONO_SOURCES.
	// At least Apple's OpenAL implementation returns zeroes,
	// although it can generate reasonable number of sources.

	const int numChannels = max<int>(snd_channels, 2);
	int numSources = numMono + numStereo;

	if (0 == numSources)
	{
		numSources = numChannels;
	}

	Sources.Resize(min<int>(numChannels, numSources));
	for(unsigned i = 0;i < Sources.Size();i++)
	{
		alGenSources(1, &Sources[i]);
		if(getALError() != AL_NO_ERROR)
		{
			Sources.Resize(i);
			Sources.ShrinkToFit();
			break;
		}
	}
	if(Sources.Size() == 0)
	{
		Printf(TEXTCOLOR_RED" Error: could not generate any sound sources!\n");
		alcMakeContextCurrent(NULL);
		alcDestroyContext(Context);
		Context = NULL;
		alcCloseDevice(Device);
		Device = NULL;
		return;
	}
	FreeSfx = Sources;
	DPrintf(DMSG_NOTIFY, "  Allocated " TEXTCOLOR_BLUE"%u" TEXTCOLOR_NORMAL" sources\n", Sources.Size());

	WasInWater = false;
	if(*snd_efx && ALC.EXT_EFX)
	{
		// EFX function pointers
		LOAD_FUNC(alGenEffects);
		LOAD_FUNC(alDeleteEffects);
		LOAD_FUNC(alIsEffect);
		LOAD_FUNC(alEffecti);
		LOAD_FUNC(alEffectiv);
		LOAD_FUNC(alEffectf);
		LOAD_FUNC(alEffectfv);
		LOAD_FUNC(alGetEffecti);
		LOAD_FUNC(alGetEffectiv);
		LOAD_FUNC(alGetEffectf);
		LOAD_FUNC(alGetEffectfv);

		LOAD_FUNC(alGenFilters);
		LOAD_FUNC(alDeleteFilters);
		LOAD_FUNC(alIsFilter);
		LOAD_FUNC(alFilteri);
		LOAD_FUNC(alFilteriv);
		LOAD_FUNC(alFilterf);
		LOAD_FUNC(alFilterfv);
		LOAD_FUNC(alGetFilteri);
		LOAD_FUNC(alGetFilteriv);
		LOAD_FUNC(alGetFilterf);
		LOAD_FUNC(alGetFilterfv);

		LOAD_FUNC(alGenAuxiliaryEffectSlots);
		LOAD_FUNC(alDeleteAuxiliaryEffectSlots);
		LOAD_FUNC(alIsAuxiliaryEffectSlot);
		LOAD_FUNC(alAuxiliaryEffectSloti);
		LOAD_FUNC(alAuxiliaryEffectSlotiv);
		LOAD_FUNC(alAuxiliaryEffectSlotf);
		LOAD_FUNC(alAuxiliaryEffectSlotfv);
		LOAD_FUNC(alGetAuxiliaryEffectSloti);
		LOAD_FUNC(alGetAuxiliaryEffectSlotiv);
		LOAD_FUNC(alGetAuxiliaryEffectSlotf);
		LOAD_FUNC(alGetAuxiliaryEffectSlotfv);
		if(getALError() == AL_NO_ERROR)
		{
			ALuint envReverb;
			alGenEffects(1, &envReverb);
			if(getALError() == AL_NO_ERROR)
			{
				alEffecti(envReverb, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
				if(alGetError() == AL_NO_ERROR)
					DPrintf(DMSG_SPAMMY, "  EAX Reverb found\n");
				alEffecti(envReverb, AL_EFFECT_TYPE, AL_EFFECT_REVERB);
				if(alGetError() == AL_NO_ERROR)
					DPrintf(DMSG_SPAMMY, "  Standard Reverb found\n");

				alDeleteEffects(1, &envReverb);
				getALError();
			}

			alGenAuxiliaryEffectSlots(1, &EnvSlot);
			alGenFilters(2, EnvFilters);
			if(getALError() == AL_NO_ERROR)
			{
				alFilteri(EnvFilters[0], AL_FILTER_TYPE, AL_FILTER_LOWPASS);
				alFilteri(EnvFilters[1], AL_FILTER_TYPE, AL_FILTER_LOWPASS);
				if(getALError() == AL_NO_ERROR)
					DPrintf(DMSG_SPAMMY, "  Lowpass found\n");
				else
				{
					alDeleteFilters(2, EnvFilters);
					EnvFilters[0] = EnvFilters[1] = 0;
					alDeleteAuxiliaryEffectSlots(1, &EnvSlot);
					EnvSlot = 0;
					getALError();
				}
			}
			else
			{
				alDeleteFilters(2, EnvFilters);
				alDeleteAuxiliaryEffectSlots(1, &EnvSlot);
				EnvFilters[0] = EnvFilters[1] = 0;
				EnvSlot = 0;
				getALError();
			}
		}
	}

	if(EnvSlot)
		Printf("  EFX enabled\n");

	if(AL.SOFT_source_resampler && strcmp(*snd_alresampler, "Default") != 0)
	{
		const ALint num_resamplers = alGetInteger(AL_NUM_RESAMPLERS_SOFT);
		ALint ridx = alGetInteger(AL_DEFAULT_RESAMPLER_SOFT);
		ALint i;

		for(i = 0;i < num_resamplers;i++)
		{
			if(strcmp(alGetStringiSOFT(AL_RESAMPLER_NAME_SOFT, i), *snd_alresampler) == 0)
			{
				ridx = i;
				break;
			}
		}
		if(i == num_resamplers)
			Printf(TEXTCOLOR_RED" Failed to find resampler " TEXTCOLOR_ORANGE"%s\n", *snd_alresampler);
		else for(ALint src : Sources)
			alSourcei(src, AL_SOURCE_RESAMPLER_SOFT, ridx);
	}

	// the AUDIOFX effects again when the device is opened again (a sound reset): parsed at startup, they were made
	// by D_DoomMain only, for the first device
	InitAudioFX();

	StreamThread = std::thread(std::mem_fn(&OpenALSoundRenderer::BackgroundProc), this);
	QueueThread = std::thread(std::mem_fn(&OpenALSoundRenderer::BackgroundQueueProc), this);

	InitTime = std::chrono::steady_clock::now();
	LastReverb.Instance = -1;	// No previous reverb to interpolate from
}
#undef LOAD_DEV_FUNC
#undef LOAD_FUNC

OpenALSoundRenderer::~OpenALSoundRenderer()
{
	if(!Device)
		return;

	if(StreamThread.joinable())
	{
		std::unique_lock<std::mutex> lock(StreamLock);
		QuitThread.store(true);
		lock.unlock();
		StreamWake.notify_all();
		StreamThread.join();
	}

	if (QueueThread.joinable())
	{
		std::unique_lock<std::mutex> lock(QueueThreadLock);
		QuitQueueThread.store(true);
		lock.unlock();
		QueueWake.notify_all();
		QueueThread.join();
	}

	while(Streams.Size() > 0)
		delete Streams[0];

	alDeleteSources(Sources.Size(), &Sources[0]);
	Sources.Clear();
	FreeSfx.Clear();
	SfxGroup.clear();
	//PausableSfx.Clear();
	//ReverbSfx.Clear();

	if(EnvEffects.CountUsed() > 0)
	{
		EffectMapIter iter(EnvEffects);
		EffectMap::Pair *pair;
		while(iter.NextPair(pair))
			alDeleteEffects(1, &(pair->Value));
	}
	EnvEffects.Clear();

	if (ReverbSlot) {
		alDeleteEffects(1, &ReverbSlot);
	}

	if(EnvSlot)
	{
		alDeleteAuxiliaryEffectSlots(1, &EnvSlot);
		alDeleteFilters(2, EnvFilters);
	}
	EnvSlot = 0;
	EnvFilters[0] = EnvFilters[1] = 0;

	for (ALuint effectSlot : EffectSlots)
	{
		alDeleteAuxiliaryEffectSlots(1, &effectSlot);
	}

	for (ALuint effect : Effects)
	{
		alDeleteEffects(1, &effect);
	}

	EffectSlots.clear();
	Effects.clear();
	EffectDefs.clear();
	if (DryFilter)
		alDeleteFilters(1, &DryFilter);
	DryFilter = 0;
	ReverbSlot = 0;
	LastReverb.Instance = -1;

	alcMakeContextCurrent(NULL);
	alcDestroyContext(Context);
	Context = NULL;
	alcCloseDevice(Device);
	Device = NULL;
}


void OpenALSoundRenderer::BackgroundProc()
{
	std::unique_lock<std::mutex> lock(StreamLock);

	while (!QuitThread.load())
	{
		// Process streams
		if (Streams.Size() == 0)
		{
			// If there's nothing to play, wait indefinitely.
			StreamWake.wait(lock);
		}
		else
		{

			for (size_t i = 0; i < Streams.Size(); i++)
				Streams[i]->Process();

			StreamWake.wait_for(lock, std::chrono::milliseconds(100));
		}
	}
}


void OpenALSoundRenderer::BackgroundQueueProc()
{
	alcMakeContextCurrent(Context);

	while (!QuitQueueThread)
	{
		OpenALQueueItem playInfo;
		for (;;) {
			// From taking the play until it is reported: FlushPlayQueue waits on PlayLock for a play taken already
			std::lock_guard<std::mutex> playLock(PlayLock);
			if (!PlayQueue.dequeue(playInfo))
				break;

			if (playInfo.rolloff.RolloffType >= 0) StartSound3D(playInfo); else StartSound(playInfo);

			OpenALPlayedItem pl = {
				playInfo.source,
				AL_INITIAL,
				playInfo.channum
			};

			// Get playing status, should be AL_PLAYING but not 100% of the time
			alGetSourcei(playInfo.source, AL_SOURCE_STATE, &pl.state);
			alGetError();	// Clear error status

			PlayedQueue.queue(pl);
		}

		// Sleep until a play is queued (QueuePlay) or the renderer goes. It used to look every 5 ms, 200 times a second
		// all game long, and only Selaco ever queues a play: everything else starts its sounds at once.
		std::unique_lock<std::mutex> threadLocker(QueueThreadLock);
		QueueWake.wait(threadLocker, [this] { return QuitQueueThread.load() || PlayQueue.size() > 0; });
	}
}

void OpenALSoundRenderer::WakeQueueThread()
{
	// (the thread looks at the queue under QueueThreadLock and sleeps on it: taking it here, the wake-up comes either
	// before it looks or once it sleeps)
	{
		std::lock_guard<std::mutex> lock(QueueThreadLock);
	}
	QueueWake.notify_all();
}

void OpenALSoundRenderer::QueuePlay(OpenALQueueItem &playInfo)
{
	PlayQueue.queue(playInfo);
	WakeQueueThread();
}


void OpenALSoundRenderer::AddStream(OpenALSoundStream *stream)
{
	std::unique_lock<std::mutex> lock(StreamLock);
	Streams.Push(stream);
	lock.unlock();
	// There's a stream to play, make sure the background thread is aware
	StreamWake.notify_all();
}

void OpenALSoundRenderer::RemoveStream(OpenALSoundStream *stream)
{
	std::unique_lock<std::mutex> lock(StreamLock);
	unsigned int idx = Streams.Find(stream);
	if(idx < Streams.Size())
		Streams.Delete(idx);
}

void OpenALSoundRenderer::SetSfxVolume(float volume)
{
	SfxVolume = volume;

	if (!soundEngine) return;
	FSoundChan *schan = soundEngine->GetChannels();
	while(schan)
	{
		if(schan->SysChannel != NULL)
		{
			ALuint source = GET_PTRID(schan->SysChannel);
			SFXStatus *status = statusForSource(source);

			volume = SfxVolume;

			// Deferred updates are only used when the background play queue is not (Selaco uses it)
			if (!g_SelacoMode) alDeferUpdatesSOFT();

			if (!status || status->state != AL_INITIAL) {
				alSourcef(source, AL_MAX_GAIN, volume);
				alSourcef(source, AL_GAIN, volume * schan->Volume);
			}
			else {
				//alProcessUpdatesSOFT();

				// The sound is most likely being played right now
				// Flush the queue and wait to see if it plays so we can stop it immediately
				FlushPlayQueue();
				UpdatePlayedSounds();

				// Now the state may have changed, change volume
				if (status->state != AL_INITIAL) {
					//alDeferUpdatesSOFT();

					alSourcef(source, AL_MAX_GAIN, volume);
					alSourcef(source, AL_GAIN, volume * schan->Volume);
				}
			}
		}
		schan = schan->NextChan;
	}

	if (!g_SelacoMode) alProcessUpdatesSOFT();

	getALError();
}

void OpenALSoundRenderer::SetMusicVolume(float volume)
{
	MusicVolume = volume;
	UpdateMusicParams();
}

void OpenALSoundRenderer::UpdateMusicParams()
{
	for(uint32_t i = 0;i < Streams.Size();++i)
		Streams[i]->UpdateParams();
}

unsigned int OpenALSoundRenderer::GetMSLength(SoundHandle sfx)
{
	if(sfx.data)
	{
		ALuint buffer = GET_PTRID(sfx.data);
		if(alIsBuffer(buffer))
		{
			ALint bits, channels, freq, size;
			alGetBufferi(buffer, AL_BITS, &bits);
			alGetBufferi(buffer, AL_CHANNELS, &channels);
			alGetBufferi(buffer, AL_FREQUENCY, &freq);
			alGetBufferi(buffer, AL_SIZE, &size);
			if(getALError() == AL_NO_ERROR)
				return (unsigned int)(size / (channels*bits/8) * 1000. / freq);
		}
	}
	return 0;
}

unsigned int OpenALSoundRenderer::GetSampleLength(SoundHandle sfx)
{
	if(sfx.data)
	{
		ALuint buffer = GET_PTRID(sfx.data);
		ALint bits, channels, size;
		alGetBufferi(buffer, AL_BITS, &bits);
		alGetBufferi(buffer, AL_CHANNELS, &channels);
		alGetBufferi(buffer, AL_SIZE, &size);
		if(getALError() == AL_NO_ERROR)
			return (ALsizei)(size / (channels * bits / 8));
	}
	return 0;
}

float OpenALSoundRenderer::GetOutputRate()
{
	ALCint rate = 44100; // Default, just in case
	alcGetIntegerv(Device, ALC_FREQUENCY, 1, &rate);
	return (float)rate;
}


SoundHandle OpenALSoundRenderer::LoadSoundRaw(uint8_t *sfxdata, int length, int frequency, int channels, int bits, int loopstart, int loopend)
{
	SoundHandle retval = { NULL };

	if(length == 0) return retval;

	if(bits == -8)
	{
		// Simple signed->unsigned conversion
		for(int i = 0;i < length;i++)
			sfxdata[i] ^= 0x80;
		bits = -bits;
	}

	ALenum format = AL_NONE;
	if(bits == 16)
	{
		if(channels == 1) format = AL_FORMAT_MONO16;
		if(channels == 2) format = AL_FORMAT_STEREO16;
	}
	else if(bits == 8)
	{
		if(channels == 1) format = AL_FORMAT_MONO8;
		if(channels == 2) format = AL_FORMAT_STEREO8;
	}

	if(format == AL_NONE || frequency <= 0)
	{
		Printf("Unhandled format: %d bit, %d channel, %d hz\n", bits, channels, frequency);
		return retval;
	}
	length -= length%(channels*bits/8);

	ALenum err;
	ALuint buffer = 0;
	alGenBuffers(1, &buffer);
	alBufferData(buffer, format, sfxdata, length, frequency);
	if((err=getALError()) != AL_NO_ERROR)
	{
		Printf("Failed to buffer data: %s\n", alGetString(err));
		alDeleteBuffers(1, &buffer);
		getALError();
		return retval;
	}
	CountSoundBuffer(buffer, 1);

	if((loopstart > 0 || loopend > 0) && AL.SOFT_loop_points)
	{
		if(loopstart < 0)
			loopstart = 0;
		if(loopend < loopstart)
			loopend = length / (channels*bits/8);

		ALint loops[2] = { loopstart, loopend };
		DPrintf(DMSG_NOTIFY, "Setting loop points %d -> %d\n", loops[0], loops[1]);
		alBufferiv(buffer, AL_LOOP_POINTS_SOFT, loops);
		getALError();
	}
	else if(loopstart > 0 || loopend > 0)
	{
		static bool warned = false;
		if(!warned)
			DPrintf(DMSG_WARNING, "Loop points not supported!\n");
		warned = true;
	}

	retval.data = MAKE_PTRID(buffer);
	return retval;
}

SoundHandle OpenALSoundRenderer::LoadSound(uint8_t *sfxdata, int length, int def_loop_start, int def_loop_end)
{
	PreparedSound prepared;
	PrepareSound(sfxdata, length, def_loop_start, def_loop_end, prepared);
	return LoadPreparedSound(prepared);
}

// Decoded, at its rate, as IMA4 or PCM, with its loop points: everything but the buffer (no AL buffer is made and
// nothing printed, so the sound precache runs it on worker threads)
void OpenALSoundRenderer::PrepareSound(const uint8_t *sfxdata, int length, int def_loop_start, int def_loop_end, PreparedSound &out)
{
	out = PreparedSound();
	uint32_t loop_start = 0, loop_end = ~0u;
	zmusic_bool startass = false, endass = false;

	if (def_loop_start < 0)
	{
		FindLoopTags(sfxdata, length, &loop_start, &startass, &loop_end, &endass);
	}
	else
	{
		loop_start = def_loop_start;
		loop_end = def_loop_end;
		startass = endass = true;
	}
	auto decoder = CreateDecoder(sfxdata, length, true);
	if (!decoder)
		return;

	ChannelConfig chans;
	SampleType type;
	int srate;
	SoundDecoder_GetInfo(decoder, &srate, &chans, &type);

	ALenum format = GetFormat(type, chans);
	if (format == AL_NONE)
	{
		SoundDecoder_Close(decoder);
		out.error.Format("Unsupported audio format: %s, %s\n", GetChannelConfigName(chans),
			GetSampleTypeName(type));
		return;
	}
	int samplesize = SampleTypeSize(type) * ChannelCount(chans);

	TArray<uint8_t> data;
	unsigned total = 0;
	unsigned got;

	// One allocation of the decoded size where it is known (Ogg), instead of a buffer that doubles (twice a long
	// sound's PCM, tens of MB, at once)
	const size_t knownFrames = OggStreamFrames(sfxdata, length);
	data.Resize(knownFrames > 0 && knownFrames < 0x40000000u / 8 ? unsigned(knownFrames * samplesize + 32768) : 32768);
	for (;;)
	{
		if (data.Size() - total < 16384)
			data.Resize(total + std::max(total / 2, 65536u));
		got = (unsigned)SoundDecoder_Read(decoder, (char*)&data[total], data.Size() - total);
		if (got == 0)
			break;
		total += got;
	}
	data.Resize(total);
	SoundDecoder_Close(decoder);
	if (total == 0)
	{
		return;
	}

	const int channels = ChannelCount(chans);
	if (type == SampleType_Int16)
	{
		// Above the device's rate: at an integer fraction of it, not below the device's (sample loop points follow)
		ALCint deviceRate = 0;
		alcGetIntegerv(Device, ALC_FREQUENCY, 1, &deviceRate);
		int factor = deviceRate > 0 ? srate / deviceRate : 1;
		while (factor > 1 && srate % factor != 0)
			factor--;
		if (factor > 1)
		{
			TArray<uint8_t> low;
			DecimatePCM16((const int16_t *)data.Data(), total / samplesize, channels, factor, low);
			data = std::move(low);
			srate /= factor;
			if (startass) loop_start /= factor;
			if (endass && loop_end != ~0u) loop_end /= factor;
		}
	}

	if (!startass) loop_start = Scale(loop_start, srate, 1000);
	if (!endass && loop_end != ~0u) loop_end = Scale(loop_end, srate, 1000);
	const uint32_t samples = (uint32_t)data.size() / samplesize;
	if (loop_start > samples) loop_start = 0;
	if (loop_end > samples) loop_end = samples;

	out.rate = srate;
	out.pcmFormat = format;
	out.loopStart = loop_start;
	out.loopEnd = loop_end;
	if (type == SampleType_Int16 && snd_adpcm && AL.EXT_IMA4 && data.Size() >= AdpcmMinBytes)
	{
		EncodeIMA4((const int16_t *)data.Data(), data.Size() / samplesize, channels, out.data);
		out.format = channels == 1 ? AL_FORMAT_MONO_IMA4 : AL_FORMAT_STEREO_IMA4;
		out.pcm = std::move(data);	// (if the device refuses the IMA4)
	}
	else
	{
		out.data = std::move(data);
		out.format = format;
	}
	out.valid = true;
}

SoundHandle OpenALSoundRenderer::LoadPreparedSound(PreparedSound &prepared)
{
	SoundHandle retval = { NULL };
	if (!prepared.valid)
	{
		if (prepared.error.IsNotEmpty())
			Printf("%s", prepared.error.GetChars());
		return retval;
	}

	ALenum err;
	ALuint buffer = 0;
	alGenBuffers(1, &buffer);
	bool buffered = false;
	if (prepared.pcm.Size() > 0)
	{
		alBufferData(buffer, prepared.format, prepared.data.Data(), (ALsizei)prepared.data.Size(), prepared.rate);
		buffered = getALError() == AL_NO_ERROR;	// (else as PCM)
	}
	if (!buffered)
	{
		const TArray<uint8_t> &pcm = prepared.pcm.Size() > 0 ? prepared.pcm : prepared.data;
		alBufferData(buffer, prepared.pcmFormat, pcm.Data(), (ALsizei)pcm.Size(), prepared.rate);
		if((err=getALError()) != AL_NO_ERROR)
		{
			Printf("Failed to buffer data: %s\n", alGetString(err));
			alDeleteBuffers(1, &buffer);
			getALError();
			return retval;
		}
	}
	CountSoundBuffer(buffer, 1);

	const uint32_t loop_start = prepared.loopStart, loop_end = prepared.loopEnd;
	if ((loop_start > 0 || loop_end > 0) && loop_end > loop_start && AL.SOFT_loop_points)
	{
		ALint loops[2] = { static_cast<ALint>(loop_start), static_cast<ALint>(loop_end) };
		DPrintf(DMSG_NOTIFY, "Setting loop points %d -> %d\n", loops[0], loops[1]);
		alBufferiv(buffer, AL_LOOP_POINTS_SOFT, loops);
		// no console messages here, please!
	}

	retval.data = MAKE_PTRID(buffer);
	return retval;
}

void OpenALSoundRenderer::UnloadSound(SoundHandle sfx)
{
	if(!sfx.data)
		return;

	ALuint buffer = GET_PTRID(sfx.data);
	FSoundChan *schan = soundEngine->GetChannels();
	while(schan)
	{
		if(schan->SysChannel)
		{
			ALint bufID = 0;
			alGetSourcei(GET_PTRID(schan->SysChannel), AL_BUFFER, &bufID);
			if((ALuint)bufID == buffer)
			{
				FSoundChan *next = schan->NextChan;
				StopChannel(schan);
				schan = next;
				continue;
			}
		}
		schan = schan->NextChan;
	}

	CountSoundBuffer(buffer, -1);
	alDeleteBuffers(1, &buffer);
	getALError();
}


SoundStream *OpenALSoundRenderer::CreateStream(SoundStreamCallback callback, int buffbytes, SampleType stype, ChannelConfig chans, int samplerate, void *userdata, FFloatCVarRef* volumeCVAR)
{
	/*if(StreamThread.get_id() == std::thread::id())
		StreamThread = std::thread(std::mem_fn(&OpenALSoundRenderer::BackgroundProc), this);*/
	OpenALSoundStream *stream = new OpenALSoundStream(this);
	if (!stream->Init(callback, buffbytes, stype, chans, samplerate, userdata, volumeCVAR))
	{
		delete stream;
		return NULL;
	}
	return stream;
}


FISoundChannel *OpenALSoundRenderer::StartSound(SoundHandle sfx, float vol, float pitch, int chanflags, FISoundChannel *reuse_chan, float startTime, int effectID)
{
	ALuint source = 0;
	bool usingReserved = reuse_chan && (reuse_chan->ChanFlags & CHANF_RESERVED);

	// If we are reusing a channel that was reserved, use the reserved source
	if (usingReserved) {
		assert(reuse_chan->SysChannel != NULL);
		source = GET_PTRID(reuse_chan->SysChannel);
	}
	else {
		if (FreeSfx.Size() == 0)
		{
			FSoundChan* lowest = FindLowestChannel();
			if (lowest) StopChannel(lowest);

			if (FreeSfx.Size() == 0)
				return NULL;
		}

		assert(SfxGroup.find(FreeSfx.Last()) == SfxGroup.end());	// Source should be unique!!

		source = FreeSfx.Last();
		FreeSfx.Pop();
	}

	OpenALQueueItem playInfo;

	playInfo.sfx = sfx;
	playInfo.vol = vol;
	playInfo.priority = 0;
	playInfo.startTime = startTime;
	playInfo.chanflags = chanflags;
	playInfo.buffer = GET_PTRID(sfx.data);
	playInfo.source = source;
	playInfo.reuseChan = !usingReserved && reuse_chan != nullptr && reuse_chan->StartTime != 0;
	playInfo.chanStartTime = !usingReserved && reuse_chan ? reuse_chan->StartTime : 0;
	playInfo.envSlot = EnvSlot;
	if (!(chanflags & SNDF_NOREVERB))
		NoteEnvSlotInput();
	playInfo.rolloff.RolloffType = -1;
	playInfo.pitch = pitch;
	playInfo.effectID = effectID;
	playInfo.inWater = WasInWater;

	SFXStatus status = {
		playInfo.source, 
		AL_INITIAL, 
		!(chanflags&SNDF_NOREVERB), 
		!(chanflags&SNDF_NOPAUSE), WasInWater
	};

	SfxGroup[playInfo.source] = status;

	if (!g_SelacoMode)
	{
		// Start the sound right away (Selaco plays its sounds from a background thread instead)
		if (!StartSound(playInfo))
		{
			SfxGroup.erase(source);
			if (!usingReserved) FreeSfx.Push(source);
			return NULL;
		}
		SfxGroup[source].state = AL_PLAYING;	// Not waiting for the play queue
	}

	FISoundChannel *chan = reuse_chan;
	if (!chan) chan = soundEngine->GetChannel(MAKE_PTRID(playInfo.source));
	else chan->SysChannel = MAKE_PTRID(playInfo.source);

	chan->Rolloff.RolloffType = ROLLOFF_Log;
	chan->Rolloff.RolloffFactor = 0.f;
	chan->Rolloff.MinDistance = 1.f;
	chan->DistanceSqr = 0.f;
	chan->ManualRolloff = false;
	chan->ChanFlags &= ~CHANF_RESERVED;

	// Queue the play OP
	if (g_SelacoMode) QueuePlay(playInfo);

	return chan;
}


FISoundChannel *OpenALSoundRenderer::ReserveChannel(int priority) {
	if (FreeSfx.Size() == 0) {
		FSoundChan* lowest = FindLowestChannel();
		if (lowest)
		{
			if (lowest->Priority <= priority)
				StopChannel(lowest);
		}
		if (FreeSfx.Size() == 0)
			return NULL;
	}

	ALuint source = FreeSfx.Last();
	assert(SfxGroup.find(source) == SfxGroup.end());	// Source should be unique!!
	
	SFXStatus status = {
		source,
		AL_INITIAL,
		false, false, false
	};

	SfxGroup[source] = status;
	FreeSfx.Pop();

	FISoundChannel* chan = soundEngine->GetChannel(MAKE_PTRID(source));
	return chan;
}


FISoundChannel *OpenALSoundRenderer::StartSound3D(SoundHandle sfx, SoundListener *listener, float vol,
	FRolloffInfo *rolloff, float distscale, float pitch, int priority, const FVector3 &pos, const FVector3 &vel,
	int channum, int chanflags, FISoundChannel *reuse_chan, float startTime, int effectID)
{
	float dist_sqr = (float)(pos - listener->position).LengthSquared();

	ALuint source = 0;
	bool usingReserved = reuse_chan && (reuse_chan->ChanFlags & CHANF_RESERVED);

	// If we are reusing a channel that was reserved, use the reserved source
	if (usingReserved) {
		assert(reuse_chan->SysChannel != NULL);
		source = GET_PTRID(reuse_chan->SysChannel);
	}
	else {
		if (FreeSfx.Size() == 0)
		{
			FSoundChan* lowest = FindLowestChannel();
			if (lowest)
			{
				if (lowest->Priority < priority || (lowest->Priority == priority &&
					lowest->DistanceSqr > dist_sqr))
					StopChannel(lowest);
			}
			if (FreeSfx.Size() == 0)
				return NULL;
		}

		source = FreeSfx.Last();
		assert(SfxGroup.find(source) == SfxGroup.end());	// Source should be unique!!
		FreeSfx.Pop();
	}

	// Same rule as StartSound3D(OpenALQueueItem&): only Log, and Linear with AL_EXT_source_distance_model, are done by OpenAL itself
	bool manualRolloff = !(rolloff->RolloffType == ROLLOFF_Log || (rolloff->RolloffType == ROLLOFF_Linear && AL.EXT_source_distance_model));

	OpenALQueueItem playInfo;

	ALuint buffer = GET_PTRID(sfx.data);

	playInfo.sfx = sfx;
	playInfo.pos = pos;
	playInfo.vel = vel;
	playInfo.dist_sqr = dist_sqr;
	playInfo.vol = vol;
	playInfo.priority = 0;
	playInfo.startTime = startTime;
	playInfo.chanflags = chanflags;
	playInfo.buffer = buffer;
	playInfo.source = source;
	playInfo.reuseChan = !usingReserved && reuse_chan != nullptr && reuse_chan->StartTime != 0;
	playInfo.chanStartTime = !usingReserved && reuse_chan ? reuse_chan->StartTime : 0;
	playInfo.distscale = distscale;
	playInfo.channum = channum;
	playInfo.pitch = pitch;
	playInfo.rolloff = *rolloff;
	playInfo.inWater = WasInWater;
	playInfo.envSlot = EnvSlot;
	if (!(chanflags & SNDF_NOREVERB))
		NoteEnvSlotInput();
	playInfo.priority = priority;
	playInfo.effectID = effectID;

	SFXStatus status = {
		source,
		AL_INITIAL,
		!(chanflags&SNDF_NOREVERB),
		!(chanflags&SNDF_NOPAUSE), WasInWater
	};

	SfxGroup[source] = status;

	if (!g_SelacoMode)
	{
		// Start the sound right away (Selaco plays its sounds from a background thread instead)
		if (!StartSound3D(playInfo))
		{
			SfxGroup.erase(source);
			if (!usingReserved) FreeSfx.Push(source);
			return NULL;
		}
		SfxGroup[source].state = AL_PLAYING;	// Not waiting for the play queue
	}

	FISoundChannel *chan = reuse_chan;
	if (!chan) chan = soundEngine->GetChannel(MAKE_PTRID(source));
	else chan->SysChannel = MAKE_PTRID(source);

	chan->Rolloff = *rolloff;
	chan->DistanceSqr = dist_sqr;
	chan->ManualRolloff = manualRolloff;
	chan->ChanFlags &= ~CHANF_RESERVED;

	// Queue the sound on the bg thread
	if (g_SelacoMode) QueuePlay(playInfo);

	return chan;
}


bool OpenALSoundRenderer::StartSound(OpenALQueueItem &playInfo)
{
	ALuint buffer = playInfo.buffer;
	ALuint source = playInfo.source;

	alGetError();

	alSource3f(source, AL_POSITION, 0.f, 0.f, 0.f);
	alSource3f(source, AL_VELOCITY, 0.f, 0.f, 0.f);
	alSource3f(source, AL_DIRECTION, 0.f, 0.f, 0.f);
	alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);

	alSourcei(source, AL_LOOPING, (playInfo.chanflags&SNDF_LOOP) ? AL_TRUE : AL_FALSE);

	alSourcef(source, AL_REFERENCE_DISTANCE, 1.f);
	alSourcef(source, AL_MAX_DISTANCE, 1000.f);
	//alSourcef(source, AL_DOPPLER_FACTOR, 0.f);
	alSourcef(source, AL_ROLLOFF_FACTOR, 0.f);
	alSourcef(source, AL_MAX_GAIN, SfxVolume);
	alSourcef(source, AL_GAIN, SfxVolume*playInfo.vol);
	if (AL.EXT_SOURCE_RADIUS)
		alSourcef(source, AL_SOURCE_RADIUS, 0.f);
	if (AL.SOFT_source_spatialize)
		alSourcei(source, AL_SOURCE_SPATIALIZE_SOFT, AL_AUTO_SOFT);

	ALuint envFilterDirect = AL_FILTER_NULL;
	ALuint envFilterAux = AL_FILTER_NULL;

	// Set environment
	if (playInfo.envSlot)
	{
		if (!(playInfo.chanflags&SNDF_NOREVERB))
		{
			alSourcei(source, AL_DIRECT_FILTER, EnvFilters[0]);
			alSource3i(source, AL_AUXILIARY_SEND_FILTER, playInfo.envSlot, 0, EnvFilters[1]);

			envFilterDirect = EnvFilters[0];
			envFilterAux = EnvFilters[1];
		}
		else
		{
			alSourcei(source, AL_DIRECT_FILTER, AL_FILTER_NULL);
			alSource3i(source, AL_AUXILIARY_SEND_FILTER, 0, 0, AL_FILTER_NULL);
		}
		alSourcef(source, AL_ROOM_ROLLOFF_FACTOR, 0.f);
	}

	// Set effects
	const bool useEffectDef = playInfo.effectID >= 0 && playInfo.effectID < (int)EffectDefs.Size() && EffectDefs[playInfo.effectID].effectSlots.Size() > 0 && MaxAuxSends > 1;
	// the definition's effects into their slots before the sound plays (and the source off any other's)
	TrackAudioFXSource(useEffectDef ? playInfo.effectID : -1, source);
	if (useEffectDef)
	{
		const OpenALEffectDef& effectDef = EffectDefs[playInfo.effectID];
		alSourcei(source, AL_DIRECT_FILTER, DryFilter);
		alSource3i(source, AL_AUXILIARY_SEND_FILTER, effectDef.effectSlots[0], 0, envFilterDirect);

		// @Cockatrice - Only route to the env effect slot (which is the reverb slot) if reverb isn't cancelled
		if (!(playInfo.chanflags&SNDF_NOREVERB))
			alSource3i(source, AL_AUXILIARY_SEND_FILTER, effectDef.envEffectSlots[0], 1, envFilterAux);
		else
			alSource3i(source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 1, AL_FILTER_NULL);
	}
	else if (EnvSlot && MaxAuxSends > 1)
	{
		alSource3i(source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 1, AL_FILTER_NULL);
	}

	// Adjust pitch
	if (playInfo.inWater && !(playInfo.chanflags&SNDF_NOREVERB))
		alSourcef(source, AL_PITCH, playInfo.pitch*PITCH_MULT);
	else
		alSourcef(source, AL_PITCH, playInfo.pitch);
	if(AL.SOFT_UHJ)
		alSourcei(source, AL_STEREO_MODE_SOFT, AL_NORMAL_SOFT);
	if(AL.SOFT_direct_channels_remix)
		alSourcei(source, AL_DIRECT_CHANNELS_SOFT, AL_FALSE);

	if (!playInfo.reuseChan)
	{
		float st = (playInfo.chanflags&SNDF_LOOP) ? fmod(playInfo.startTime, (float)GetMSLength(playInfo.sfx) / 1000.f) : clamp<float>(playInfo.startTime, 0.f, (float)GetMSLength(playInfo.sfx) / 1000.f);
		alSourcef(source, AL_SEC_OFFSET, st);
	}
	else
	{
		if ((playInfo.chanflags&SNDF_ABSTIME))
			alSourcei(source, AL_SAMPLE_OFFSET, ALint(playInfo.chanStartTime));
		else
		{
			float offset = std::chrono::duration_cast<std::chrono::duration<float>>(
				std::chrono::steady_clock::now().time_since_epoch() -
				std::chrono::steady_clock::time_point::duration(playInfo.chanStartTime)
				).count();
			if (offset > 0.f) alSourcef(source, AL_SEC_OFFSET, offset);
		}
	}
	if (getALError() != AL_NO_ERROR)
		return NULL;

	alSourcei(source, AL_BUFFER, buffer);

	if((playInfo.chanflags&SNDF_NOPAUSE) || !SFXPaused)
		alSourcePlay(source);

	if(getALError() != AL_NO_ERROR)
	{
		alSourcei(source, AL_BUFFER, 0);
		getALError();
		return false;
	}

	return true;
}


bool OpenALSoundRenderer::StartSound3D(OpenALQueueItem &playInfo)
{
	alGetError();	// Clear any uncaught errors

	bool manualRolloff = true;
	ALuint buffer = playInfo.buffer;
	ALuint source = playInfo.source;

	if (playInfo.rolloff.RolloffType == ROLLOFF_Log)
	{
		if (AL.EXT_source_distance_model)
			alSourcei(source, AL_DISTANCE_MODEL, AL_INVERSE_DISTANCE);
		alSourcef(source, AL_REFERENCE_DISTANCE, playInfo.rolloff.MinDistance / playInfo.distscale);
		alSourcef(source, AL_MAX_DISTANCE, std::numeric_limits<float>::max());
		alSourcef(source, AL_ROLLOFF_FACTOR, playInfo.rolloff.RolloffFactor);
		manualRolloff = false;
	}
	else if (playInfo.rolloff.RolloffType == ROLLOFF_Linear && AL.EXT_source_distance_model)
	{
		alSourcei(source, AL_DISTANCE_MODEL, AL_LINEAR_DISTANCE);
		alSourcef(source, AL_REFERENCE_DISTANCE, playInfo.rolloff.MinDistance / playInfo.distscale);
		alSourcef(source, AL_MAX_DISTANCE, playInfo.rolloff.MaxDistance / playInfo.distscale);
		alSourcef(source, AL_ROLLOFF_FACTOR, 1.f);
		manualRolloff = false;
	}

	if (manualRolloff)
	{
		// How manual rolloff works:
		//
		// If a sound is using Custom or Doom style rolloff, or Linear style
		// when AL_EXT_source_distance_model is not supported, we have to play
		// around a bit to get appropriate distance attenation. What we do is
		// calculate the attenuation that should be applied, then given an
		// Inverse Distance rolloff model with OpenAL, calculate the reference
		// distance that will achieve that much attenuation with the current
		// distance. The Inverse Distance calculation is:
		//
		// Gain = MinDist / (MinDist + RolloffFactor*(Distance - MinDist))
		//
		// Simplifying for RolloffFactor=1, it can be broken down by:
		//
		// Gain = MinDist / (MinDist + (Distance - MinDist))
		// Gain = MinDist / Distance
		// Gain * Distance = MinDist
		//
		// The source's reference distance is then set according to the desired
		// gain and effective distance from the listener, and OpenAL takes care
		// of the rest.
		if (AL.EXT_source_distance_model)
			alSourcei(source, AL_DISTANCE_MODEL, AL_INVERSE_DISTANCE);

		float dist = sqrtf(playInfo.dist_sqr);
		float gain = GetRolloff(&playInfo.rolloff, dist * playInfo.distscale);
		// Don't let the ref distance go to 0, or else distance attenuation is
		// lost with the inverse distance model.
		alSourcef(source, AL_REFERENCE_DISTANCE, max<float>(gain*dist, 0.0004f));
		alSourcef(source, AL_MAX_DISTANCE, std::numeric_limits<float>::max());
		alSourcef(source, AL_ROLLOFF_FACTOR, 1.f);
	}

	getALError();

	if (playInfo.dist_sqr < (0.0004f*0.0004f))
	{
		// Head relative
		alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);
		alSource3f(source, AL_POSITION, 0.f, 0.f, 0.f);
	}
	else
	{
		alSourcei(source, AL_SOURCE_RELATIVE, AL_FALSE);
		alSource3f(source, AL_POSITION, playInfo.pos[0], playInfo.pos[1], -playInfo.pos[2]);
	}
	alSource3f(source, AL_VELOCITY, playInfo.vel[0], playInfo.vel[1], -playInfo.vel[2]);
	alSource3f(source, AL_DIRECTION, 0.f, 0.f, 0.f);
	//alSourcef(source, AL_DOPPLER_FACTOR, 0.f);
	if (AL.EXT_SOURCE_RADIUS)
		alSourcef(source, AL_SOURCE_RADIUS, (playInfo.chanflags&SNDF_AREA) ? AREA_SOUND_RADIUS : 0.f);

	alSourcei(source, AL_LOOPING, (playInfo.chanflags&SNDF_LOOP) ? AL_TRUE : AL_FALSE);

	alSourcef(source, AL_MAX_GAIN, SfxVolume);
	alSourcef(source, AL_GAIN, SfxVolume * playInfo.vol);
	if (AL.SOFT_source_spatialize)
		alSourcei(source, AL_SOURCE_SPATIALIZE_SOFT, AL_TRUE);

	getALError();

	ALuint envFilterDirect = AL_FILTER_NULL;
	ALuint envFilterAux = AL_FILTER_NULL;

	if (EnvSlot)
	{
		if (!(playInfo.chanflags & SNDF_NOREVERB))
		{
			alSourcei(source, AL_DIRECT_FILTER, EnvFilters[0]);
			alSource3i(source, AL_AUXILIARY_SEND_FILTER, EnvSlot, 0, EnvFilters[1]);

			envFilterDirect = EnvFilters[0];
			envFilterAux = EnvFilters[1];
		}
		else
		{
			alSourcei(source, AL_DIRECT_FILTER, AL_FILTER_NULL);
			alSource3i(source, AL_AUXILIARY_SEND_FILTER, 0, 0, AL_FILTER_NULL);
		}
		alSourcef(source, AL_ROOM_ROLLOFF_FACTOR, 0.f);
	}

	if (playInfo.inWater && !(playInfo.chanflags&SNDF_NOREVERB))
		alSourcef(source, AL_PITCH, playInfo.pitch*PITCH_MULT);
	else
		alSourcef(source, AL_PITCH, playInfo.pitch);
	if(AL.SOFT_UHJ)
		alSourcei(source, AL_STEREO_MODE_SOFT, AL_NORMAL_SOFT);
	if(AL.SOFT_direct_channels_remix)
		alSourcei(source, AL_DIRECT_CHANNELS_SOFT, AL_FALSE);

	// Set effects
	const bool useEffectDef = playInfo.effectID >= 0 && playInfo.effectID < (int)EffectDefs.Size() && EffectDefs[playInfo.effectID].effectSlots.Size() > 0 && MaxAuxSends > 1;
	// the definition's effects into their slots before the sound plays (and the source off any other's)
	TrackAudioFXSource(useEffectDef ? playInfo.effectID : -1, source);
	if (useEffectDef)
	{
		const OpenALEffectDef& effectDef = EffectDefs[playInfo.effectID];
		alSourcei(source, AL_DIRECT_FILTER, DryFilter);
		alSourcef(source, AL_ROOM_ROLLOFF_FACTOR, 1.f);
		alSource3i(source, AL_AUXILIARY_SEND_FILTER, effectDef.effectSlots[0], 0, envFilterDirect);
		
		// @Cockatrice - Only route to the env effect slot (which is the reverb slot) if reverb isn't cancelled
		if (!(playInfo.chanflags&SNDF_NOREVERB))
			alSource3i(source, AL_AUXILIARY_SEND_FILTER, effectDef.envEffectSlots[0], 1, envFilterAux);
		else
			alSource3i(source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 1, AL_FILTER_NULL);

		getALError();
	}
	else if (EnvSlot && MaxAuxSends > 1)
	{
		alSource3i(source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 1, AL_FILTER_NULL);
	}

	getALError();

	if (!playInfo.reuseChan)
	{
		float sfxlength = (float)GetMSLength(playInfo.sfx) / 1000.f;
		float st = (playInfo.chanflags & SNDF_LOOP)
			? (sfxlength > 0 ? fmod(playInfo.startTime, sfxlength) : 0)
			: clamp<float>(playInfo.startTime, 0.f, sfxlength);
		alSourcef(source, AL_SEC_OFFSET, st);
	}
	else
	{
		if ((playInfo.chanflags&SNDF_ABSTIME))
			alSourcei(source, AL_SAMPLE_OFFSET, ALint(playInfo.chanStartTime));
		else
		{
			float offset = std::chrono::duration_cast<std::chrono::duration<float>>(
				std::chrono::steady_clock::now().time_since_epoch() -
				std::chrono::steady_clock::time_point::duration(playInfo.chanStartTime)
				).count();
			if (offset > 0.f) alSourcef(source, AL_SEC_OFFSET, offset);
		}
	}
	if (getALError() != AL_NO_ERROR) {
		// Temporary: Print more details about the error
		Printf("AL Error, source: %d  pitch: %f  manual rolloff: %s", source, playInfo.pitch, manualRolloff ? "yes" : "no");
		return NULL;
	}

	alSourcei(source, AL_BUFFER, buffer);
	getALError();

	if((playInfo.chanflags&SNDF_NOPAUSE) || !SFXPaused)
		alSourcePlay(source);
	if(getALError() != AL_NO_ERROR)
	{
		alSourcei(source, AL_BUFFER, 0);
		getALError();
		return NULL;
	}

	return true;
}


void OpenALSoundRenderer::ChannelVolume(FISoundChannel *chan, float volume)
{
	if(chan == NULL || chan->SysChannel == NULL)
		return;

	if (!g_SelacoMode) alDeferUpdatesSOFT();	// Selaco: not with its background play queue

	ALuint source = GET_PTRID(chan->SysChannel);
	SFXStatus *status = statusForSource(source);

	if (!status || status->state == AL_INITIAL) { return; }		// Sound is not yet playing on this source

	alSourcef(source, AL_GAIN, SfxVolume * volume);
}

void OpenALSoundRenderer::ChannelPitch(FISoundChannel *chan, float pitch)
{
	if (chan == NULL || chan->SysChannel == NULL)
		return;

	if (!g_SelacoMode) alDeferUpdatesSOFT();	// Selaco: not with its background play queue

	ALuint source = GET_PTRID(chan->SysChannel);
	SFXStatus *s = statusForSource(source);

	if (s && s->state != AL_INITIAL) {
		if (s->wasInWater && !(chan->ChanFlags & CHANF_UI))
			alSourcef(source, AL_PITCH, max(pitch, 0.0001f)*PITCH_MULT);
		else
			alSourcef(source, AL_PITCH, max(pitch, 0.0001f));
	}
}

void OpenALSoundRenderer::FlushPlayQueue() {
	WakeQueueThread();
	while (!QuitQueueThread && PlayQueue.size()) {
		std::this_thread::sleep_for(std::chrono::microseconds(10));
	}
	// An empty queue is not enough: the play the thread took last may still be starting. StopChannel then found
	// it neither queued nor reported, left the source playing and handed it out again (OpenAL: "Setting buffer on
	// playing or paused source", and the next sound restarted the old one there, a looping one for good).
	// The thread holds PlayLock until the play is reported.
	std::lock_guard<std::mutex> playLock(PlayLock);
}

void OpenALSoundRenderer::StopChannel(FISoundChannel *chan)
{
	if(chan == NULL || chan->SysChannel == NULL)
		return;

	ALuint source = GET_PTRID(chan->SysChannel);
	// Release first, so it can be properly marked as evicted if it's being killed
	soundEngine->ChannelEnded(chan);

	// In the event that there is a queued play of this source, remove it
	bool removedFromQueue = false;
	PlayQueue.deleteSearch([&](OpenALQueueItem &item) {
		if (item.source == source) {
			removedFromQueue = true;
			return true;
		}
		return false;
	});

	// Make sure we actually have a sound playing with this source
	SFXStatus *status = statusForSource(source);
	if (status) {
		if (status->state != AL_INITIAL) {
			alSourceRewind(source);
			alSourcei(source, AL_BUFFER, 0);
			getALError();
		}
		else if(!removedFromQueue) {
			// The sound is most likely being played right now
			// Flush the queue and wait to see if it plays so we can stop it immediately
			FlushPlayQueue();
			UpdatePlayedSounds();

			alGetError();	// Clear errors

			// Now the state may have changed, stop the sound if necessary
			if (status->state != AL_INITIAL) {
				alSourceRewind(source);
				alSourcei(source, AL_BUFFER, 0);
				getALError();
			}
		}
	}

	SfxGroup.erase(source);

	if (!(chan->ChanFlags & CHANF_EVICTED))
		soundEngine->SoundDone(chan);

	FreeSfx.Push(source);
}


unsigned int OpenALSoundRenderer::GetPosition(FISoundChannel *chan)
{
	if(chan == NULL || chan->SysChannel == NULL)
		return 0;

	ALuint source = GET_PTRID(chan->SysChannel);
	SFXStatus *status = statusForSource(source);

	if (!status || status->state == AL_INITIAL) { return 0; }		// Sound is not yet playing on this source

	ALint pos;
	alGetSourcei(source, AL_SAMPLE_OFFSET, &pos);
	if(getALError() == AL_NO_ERROR)
		return pos;
	return 0;
}


void OpenALSoundRenderer::SetSfxPaused(bool paused, int slot)
{
	int oldslots = SFXPaused;

	/*if(paused)
	{
		SFXPaused |= 1 << slot;
		if(oldslots == 0 && PausableSfx.Size() > 0)
		{
			alSourcePausev(PausableSfx.Size(), &PausableSfx[0]);
			getALError();
			PurgeStoppedSources();
		}
	}
	else
	{
		SFXPaused &= ~(1 << slot);
		if(SFXPaused == 0 && oldslots != 0 && PausableSfx.Size() > 0)
		{
			alSourcePlayv(PausableSfx.Size(), &PausableSfx[0]);
			getALError();
		}
	}*/
	if (paused)
	{
		SFXPaused |= 1 << slot;
		if (oldslots == 0 && SfxGroup.size() > 0)
		{
			for (const auto &p : SfxGroup) {
				if (p.second.canPause) alSourcePause(p.second.source);
			}
			
			getALError();

			PurgeStoppedSources();
		}
	}
	else
	{
		SFXPaused &= ~(1 << slot);
		if (SFXPaused == 0 && oldslots != 0 && SfxGroup.size() > 0)
		{
			for (const auto &p : SfxGroup) {
				if (p.second.canPause) alSourcePlay(p.second.source);
			}

			getALError();
		}
	}
}

void OpenALSoundRenderer::SetInactive(SoundRenderer::EInactiveState state)
{
	switch(state)
	{
		case SoundRenderer::INACTIVE_Active:
			alListenerf(AL_GAIN, 1.0f);
			if(ALC.SOFT_pause_device)
			{
				alcDeviceResumeSOFT(Device);
				getALCError(Device);
			}
			break;

		case SoundRenderer::INACTIVE_Complete:
			if(ALC.SOFT_pause_device)
			{
				alcDevicePauseSOFT(Device);
				getALCError(Device);
			}
			/* fall-through */
		case SoundRenderer::INACTIVE_Mute:
			alListenerf(AL_GAIN, 0.0f);
			break;
	}
}

void OpenALSoundRenderer::Sync(bool sync)
{
	if(sync)
	{
		if(SfxGroup.size() > 0)
		{
			//alSourcePausev(SfxGroup.Size(), &SfxGroup[0]);
			for (const auto &sfx : SfxGroup) {
				if(sfx.second.state != AL_INITIAL) alSourcePause(sfx.second.source);
			}
			getALError();
			PurgeStoppedSources();
		}
	}
	else
	{

		TArray<ALuint> toplay(SfxGroup.size());
		if(SFXPaused) {
			for (const auto &sfx : SfxGroup) {
				if (!sfx.second.canPause && sfx.second.state != AL_INITIAL) {
					toplay.Push(sfx.second.source);
				}
			}
		}
		else {
			for (const auto &sfx : SfxGroup) {
				if(sfx.second.state != AL_INITIAL) toplay.Push(sfx.second.source);
			}
		}

		if(toplay.Size() > 0)
		{
			alSourcePlayv(toplay.Size(), &toplay[0]);
			getALError();
		}
	}
}

void OpenALSoundRenderer::UpdateSoundParams3D(SoundListener *listener, FISoundChannel *chan, bool areasound, const FVector3 &pos, const FVector3 &vel)
{
	if(chan == NULL || chan->SysChannel == NULL)
		return;

	float dist_sqr = (float)(pos - listener->position).LengthSquared();
	chan->DistanceSqr = dist_sqr;

	ALuint source = GET_PTRID(chan->SysChannel);
	SFXStatus *status = statusForSource(source);

	if (!status || status->state == AL_INITIAL) { return; }		// Sound is not yet playing on this source

	if (!g_SelacoMode) alDeferUpdatesSOFT();	// Selaco: not with its background play queue

	if(dist_sqr < (0.0004f*0.0004f))
	{
		alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);
		alSource3f(source, AL_POSITION, 0.f, 0.f, 0.f);
	}
	else
	{
		if(chan->ManualRolloff)
		{
			float dist = sqrtf(dist_sqr);
			float gain = GetRolloff(&chan->Rolloff, dist * chan->DistanceScale);
			alSourcef(source, AL_REFERENCE_DISTANCE, max<float>(gain*dist, 0.0004f));
		}

		alSourcei(source, AL_SOURCE_RELATIVE, AL_FALSE);
		alSource3f(source, AL_POSITION, pos[0], pos[1], -pos[2]);
	}
	alSource3f(source, AL_VELOCITY, vel[0], vel[1], -vel[2]);
	getALError();
}


void OpenALSoundRenderer::UpdateListener(SoundListener *listener)
{
	if(!listener->valid)
		return;

	if (!g_SelacoMode) alDeferUpdatesSOFT();	// Selaco: not with its background play queue

	float angle = listener->angle == NAN || listener->angle == -INFINITY ? 0 : listener->angle;
	ALfloat orient[6];
	// forward
	orient[0] = cosf(angle);
	orient[1] = 0.f;
	orient[2] = -sinf(angle);
	// up
	orient[3] = 0.f;
	orient[4] = 1.f;
	orient[5] = 0.f;

	alListenerfv(AL_ORIENTATION, orient);
	alListener3f(AL_POSITION, listener->position.X,
							  listener->position.Y,
							 -listener->position.Z);
	alListener3f(AL_VELOCITY, listener->velocity.X,
							  listener->velocity.Y,
							 -listener->velocity.Z);
	getALError();

	UpdateReverb(listener);
}



void OpenALSoundRenderer::UpdateReverb(SoundListener* listener) {
	const ReverbContainer* env = ForcedEnvironment;
	auto now = std::chrono::steady_clock::now();

	if (!env)
	{
		env = listener->Environment;
		if (!env)
			env = DefaultEnvironments[0];
	}
	if (env != PrevEnvironment || env->Modified)
	{
		PrevEnvironment = env;
		
		// Reverb environment interpolation is a Selaco feature; other games keep switching environments instantly
		if (!g_SelacoMode || EnvSlot == 0 || *snd_interpeax <= 0 || LastReverb.Instance < 0 || level.time < 5) {
			// Just replace the current environment
			if (EnvSlot != 0) {
				LoadReverb(env);
			}
			DPrintf(DMSG_NOTIFY, "Reverb Environment %s\n", env->Name);

			LastReverb = env->Properties;
			LastReverb.Instance = 0;		// Using the unused Instance field as flag
			CurrentReverb = env->Properties;
			CurrentReverb.Instance = 1;
			ReverbTransition = 1.0;
		}
		else {
			DPrintf(DMSG_NOTIFY, "Starting transition to Reverb Environment %s (over %.2f seconds)\n", env->Name, (float)snd_interpeax);
			TransitionTime = now;
			ReverbTransition = 0;
			LastReverb = CurrentReverb;
			LastReverb.Instance = 0;
			CurrentReverb = env->Properties;
			CurrentReverb.Instance = 1;
			reverbPosition = listener->position;
		}

		const_cast<ReverbContainer*>(env)->Modified = false;
	}

	// NOTE: Moving into and out of water will undo pitch variations on sounds.
	// It will also kill any transitions currently being done
	if (listener->underwater || env->SoftwareWater)
	{
		if (!WasInWater)
		{
			WasInWater = true;

			if (EnvSlot != 0 && *snd_waterreverb)
			{
				// Find the "Underwater" reverb environment
				env = S_FindEnvironment(0x1600);
				LoadReverb(env ? env : DefaultEnvironments[0]);

				alFilterf(EnvFilters[0], AL_LOWPASS_GAIN, 1.f);
				alFilterf(EnvFilters[0], AL_LOWPASS_GAINHF, 0.125f);
				alFilterf(EnvFilters[1], AL_LOWPASS_GAIN, 1.f);
				alFilterf(EnvFilters[1], AL_LOWPASS_GAINHF, 1.f);

				// Apply the updated filters on the sources
				FSoundChan* schan = soundEngine->GetChannels();
				while (schan)
				{
					ALuint source = GET_PTRID(schan->SysChannel);
					if (source && !(schan->ChanFlags & CHANF_UI))
					{
						SFXStatus* status = statusForSource(source);
						if (status) {
							status->wasInWater = true;

							if (status->state != AL_INITIAL) {
								alSourcei(source, AL_DIRECT_FILTER, EnvFilters[0]);
								alSource3i(source, AL_AUXILIARY_SEND_FILTER, EnvSlot, 0, EnvFilters[1]);
							}
						}
					}
					schan = schan->NextChan;
				}
			}

			FSoundChan* schan = soundEngine->GetChannels();
			while (schan)
			{
				ALuint source = GET_PTRID(schan->SysChannel);
				if (source && !(schan->ChanFlags & CHANF_UI)) {
					SFXStatus* status = statusForSource(source);
					if (status) {
						status->wasInWater = true;

						if (status->state != AL_INITIAL) {
							alSourcef(source, AL_PITCH, schan->Pitch * PITCH_MULT);
						}
					}
				}

				schan = schan->NextChan;
			}
			getALError();
		}
	}
	else if (WasInWater)
	{

		WasInWater = false;

		if (EnvSlot != 0)
		{
			LoadReverb(env);

			alFilterf(EnvFilters[0], AL_LOWPASS_GAIN, 1.f);
			alFilterf(EnvFilters[0], AL_LOWPASS_GAINHF, 1.f);
			alFilterf(EnvFilters[1], AL_LOWPASS_GAIN, 1.f);
			alFilterf(EnvFilters[1], AL_LOWPASS_GAINHF, 1.f);

			FSoundChan* schan = soundEngine->GetChannels();
			while (schan)
			{
				ALuint source = GET_PTRID(schan->SysChannel);
				if (source && !(schan->ChanFlags & CHANF_UI))
				{
					SFXStatus* status = statusForSource(source);
					if (status) {
						status->wasInWater = false;

						if (status->state != AL_INITIAL) {
							alSourcei(source, AL_DIRECT_FILTER, EnvFilters[0]);
							alSource3i(source, AL_AUXILIARY_SEND_FILTER, EnvSlot, 0, EnvFilters[1]);
						}
					}
				}
				schan = schan->NextChan;
			}
		}


		FSoundChan* schan = soundEngine->GetChannels();
		while (schan)
		{
			ALuint source = GET_PTRID(schan->SysChannel);
			if (source && !(schan->ChanFlags & CHANF_UI)) {
				SFXStatus* status = statusForSource(source);
				if (status) {
					status->wasInWater = false;

					if (status->state != AL_INITIAL) {
						alSourcef(source, AL_PITCH, schan->Pitch);
					}
				}
			}

			schan = schan->NextChan;
		}
		getALError();
	}

	// Run the reverb transition if we can
	if (ReverbTransition < 1.0) {
		// Add time and distance to the transition
		float elapsedTime = static_cast<float>(std::chrono::duration_cast<std::chrono::milliseconds>(now - TransitionTime).count()) / 1000.0f;
		FVector2 rp(reverbPosition.X, reverbPosition.Z), lp(listener->position.X, listener->position.Z);
		float distance = (rp - lp).Length();

		ReverbTransition = std::clamp(
			std::max(elapsedTime / (float)snd_interpeax, distance / (float)snd_interpeax_maxdistance),
			0.0f,
			1.0f
		);

		// Interpolate the two environments and apply
		InterpolateReverb(ReverbTransition);
	}

	UpdateEnvSlot(now);
}


namespace
{
	// A reverb whose output is at -100 dB or less ("Off" is the room gain at -10000 mB)
	bool IsSilentReverb(const REVERB_PROPERTIES& props)
	{
		return props.Room <= -10000 || (props.Reflections <= -10000 && props.Reverb <= -10000);
	}

	// How long a reverb rings after its last input: the reflections and late delays, 1.5 times the slowest band's
	// decay time (90 dB down) and a quarter second
	std::chrono::milliseconds ReverbTail(const REVERB_PROPERTIES& props)
	{
		const float slowest = props.DecayTime * std::max({ 1.f, props.DecayHFRatio, props.DecayLFRatio });
		const float seconds = props.ReflectionsDelay + props.ReverbDelay + 1.5f * slowest + 0.25f;
		return std::chrono::milliseconds(static_cast<long long>(std::max(seconds, 0.f) * 1000.f));
	}

	// The longest crossfade OpenAL Soft runs from one reverb to the next (100000 samples: 2.1 s at 48 kHz, 2.3 s at
	// 44.1 kHz), and a margin
	constexpr std::chrono::milliseconds ReverbCrossfade{2500};
}

void OpenALSoundRenderer::BindEnvSlot(ALuint effect)
{
	if (EnvSlot == 0 || EnvSlotBound == effect)
		return;
	alAuxiliaryEffectSloti(EnvSlot, AL_EFFECTSLOT_EFFECT, effect ? effect : AL_EFFECT_NULL);
	getALError();
	EnvSlotBound = effect;
}

void OpenALSoundRenderer::SetEnvSlotEffect(ALuint effect, const REVERB_PROPERTIES& props)
{
	EnvSlotWanted = effect;
	EnvSlotProps = props;
	if (EnvSlotBound == 0)
		return;	// (idle: UpdateEnvSlot binds it when it is audible and fed)

	// The slot runs: the new reverb goes in at once, and OpenAL crossfades the old one out. A silent one is held for
	// that crossfade, so the old room's tail rings out as before, then the slot takes the null effect.
	if (IsSilentReverb(props))
		EnvSlotFadeUntil = std::chrono::steady_clock::now() + ReverbCrossfade;
	// (bound again even when it is the same effect: LoadReverbProps changed its properties)
	alAuxiliaryEffectSloti(EnvSlot, AL_EFFECTSLOT_EFFECT, effect ? effect : AL_EFFECT_NULL);
	getALError();
	EnvSlotBound = effect;
}

void OpenALSoundRenderer::NoteEnvSlotInput()
{
	if (EnvSlot == 0)
		return;
	EnvSlotLastFed = std::chrono::steady_clock::now();
	if (EnvSlotWanted != 0 && EnvSlotBound != EnvSlotWanted && !IsSilentReverb(EnvSlotProps))
		BindEnvSlot(EnvSlotWanted);
}

void OpenALSoundRenderer::UpdateEnvSlot(std::chrono::steady_clock::time_point now)
{
	if (EnvSlot == 0)
		return;

	// Fed: a playing sound that sends to EnvSlot (UI sounds do not; paused ones feed nothing)
	for (FSoundChan* schan = soundEngine->GetChannels(); schan != nullptr; schan = schan->NextChan)
	{
		if (schan->SysChannel != nullptr && !(schan->ChanFlags & CHANF_UI) &&
			(!SFXPaused || (schan->ChanFlags & CHANF_NOPAUSE)))
		{
			EnvSlotLastFed = now;
			break;
		}
	}

	bool active = false;
	if (EnvSlotWanted != 0)
	{
		if (IsSilentReverb(EnvSlotProps))
			active = EnvSlotBound != 0 && now < EnvSlotFadeUntil;
		else
			active = now - EnvSlotLastFed <= ReverbTail(EnvSlotProps);
	}
	BindEnvSlot(active ? EnvSlotWanted : 0);
}


// Called with StopAllSounds or whatever
void OpenALSoundRenderer::ResetReverb() {
	ReverbTransition = 1;
	LastReverb = CurrentReverb;
	LastReverb.Instance = -1;
	CurrentReverb.Instance = 1;
	PrevEnvironment = nullptr;
}


void OpenALSoundRenderer::UpdateSounds()
{
	alProcessUpdatesSOFT();

	UpdateAudioFX();

	if(ALC.EXT_disconnect)
	{
		ALCint connected = ALC_TRUE;
		alcGetIntegerv(Device, ALC_CONNECTED, 1, &connected);
		if(connected == ALC_FALSE)
		{
			Printf("Sound device disconnected; restarting...\n");
			S_SoundReset();
			return;
		}
	}

	PurgeStoppedSources();
}

bool OpenALSoundRenderer::IsValid()
{
	return Device != NULL;
}

void OpenALSoundRenderer::MarkStartTime(FISoundChannel *chan, float startTime)
{
	// FIXME: Get current time (preferably from the audio clock, but the system
	// time will have to do)
	using namespace std::chrono;
	auto startTimeDuration = duration<double>(startTime);
	auto diff = steady_clock::now().time_since_epoch() - startTimeDuration;
	chan->StartTime = static_cast<uint64_t>(duration_cast<nanoseconds>(diff).count());
}

float OpenALSoundRenderer::GetAudibility(FISoundChannel *chan)
{
	if(chan == NULL || chan->SysChannel == NULL)
		return 0.f;

	ALuint source = GET_PTRID(chan->SysChannel);
	ALfloat volume = 0.f;

	alGetSourcef(source, AL_GAIN, &volume);
	getALError();

	volume *= GetRolloff(&chan->Rolloff, sqrtf(chan->DistanceSqr) * chan->DistanceScale);
	return volume;
}


// PICKUPDBG (temporary): pickup sounds went almost silent at random from one engine start to the next
void OpenALSoundRenderer::DebugChannel(FISoundChannel *chan, const char *where)
{
	if (chan == NULL || chan->SysChannel == NULL)
	{
		Printf("PICKUPDBG %s: no source\n", where);
		return;
	}
	const ALuint source = GET_PTRID(chan->SysChannel);
	ALint state = 0, relative = 0, buffer = 0, offset = 0, freq = 0, size = 0, bits = 0, chans = 0, directFilter = 0;
	ALfloat gain = 0, maxGain = 0, pitch = 0, refDist = 0, rolloff = 0, listenerGain = 0, pos[3] = {}, lpGain = -1, lpGainHF = -1;
	alGetSourcei(source, AL_SOURCE_STATE, &state);
	alGetSourcei(source, AL_SOURCE_RELATIVE, &relative);
	alGetSourcei(source, AL_BUFFER, &buffer);
	alGetSourcei(source, AL_SAMPLE_OFFSET, &offset);
	alGetSourcef(source, AL_GAIN, &gain);
	alGetSourcef(source, AL_MAX_GAIN, &maxGain);
	alGetSourcef(source, AL_PITCH, &pitch);
	alGetSourcef(source, AL_REFERENCE_DISTANCE, &refDist);
	alGetSourcef(source, AL_ROLLOFF_FACTOR, &rolloff);
	alGetSourcefv(source, AL_POSITION, pos);
	if (EnvSlot)
	{
		alGetSourcei(source, AL_DIRECT_FILTER, &directFilter);
		if (directFilter != 0)
		{
			alGetFilterf((ALuint)directFilter, AL_LOWPASS_GAIN, &lpGain);
			alGetFilterf((ALuint)directFilter, AL_LOWPASS_GAINHF, &lpGainHF);
		}
	}
	if (buffer != 0)
	{
		alGetBufferi((ALuint)buffer, AL_FREQUENCY, &freq);
		alGetBufferi((ALuint)buffer, AL_SIZE, &size);
		alGetBufferi((ALuint)buffer, AL_BITS, &bits);
		alGetBufferi((ALuint)buffer, AL_CHANNELS, &chans);
	}
	alGetListenerf(AL_GAIN, &listenerGain);
	getALError();
	Printf("PICKUPDBG %s: src %u state 0x%x rel %d pos %.1f %.1f %.1f gain %.3f max %.3f pitch %.3f ref %.4f rolloff %.3f "
		"offset %d buf %d (%d Hz %d bytes %d bit %d ch) direct filter %d lp %.3f hf %.4f listener %.3f sfxvol %.3f "
		"water %d paused %d envslot %u bound %u chanflags 0x%x distsqr %.1f distscale %.3f manual %d aud %.4f\n",
		where, source, state, relative, pos[0], pos[1], pos[2], gain, maxGain, pitch, refDist, rolloff, offset, buffer, freq,
		size, bits, chans, directFilter, lpGain, lpGainHF, listenerGain, SfxVolume.load(), (int)WasInWater, (int)SFXPaused, EnvSlot,
		EnvSlotBound, chan->ChanFlags, chan->DistanceSqr, chan->DistanceScale, (int)chan->ManualRolloff, GetAudibility(chan));
}

void OpenALSoundRenderer::PrintStatus()
{
	Printf("Output device: " TEXTCOLOR_ORANGE"%s\n", alcGetString(Device, ALC_DEVICE_SPECIFIER));
	getALCError(Device);

	ALCint frequency, major, minor, mono, stereo;
	alcGetIntegerv(Device, ALC_FREQUENCY, 1, &frequency);
	alcGetIntegerv(Device, ALC_MAJOR_VERSION, 1, &major);
	alcGetIntegerv(Device, ALC_MINOR_VERSION, 1, &minor);
	alcGetIntegerv(Device, ALC_MONO_SOURCES, 1, &mono);
	alcGetIntegerv(Device, ALC_STEREO_SOURCES, 1, &stereo);
	if(getALCError(Device) == AL_NO_ERROR)
	{
		Printf("Device sample rate: " TEXTCOLOR_BLUE"%d" TEXTCOLOR_NORMAL"hz\n", frequency);
		Printf("ALC Version: " TEXTCOLOR_BLUE"%d.%d\n", major, minor);
		Printf("ALC Extensions: " TEXTCOLOR_ORANGE"%s\n", alcGetString(Device, ALC_EXTENSIONS));
		Printf("Available sources: " TEXTCOLOR_BLUE"%d" TEXTCOLOR_NORMAL" (" TEXTCOLOR_BLUE"%d" TEXTCOLOR_NORMAL" mono, " TEXTCOLOR_BLUE"%d" TEXTCOLOR_NORMAL" stereo)\n", mono+stereo, mono, stereo);
	}
	if(!alcIsExtensionPresent(Device, "ALC_EXT_EFX"))
		Printf("EFX not found\n");
	else
	{
		ALCint sends;
		alcGetIntegerv(Device, ALC_EFX_MAJOR_VERSION, 1, &major);
		alcGetIntegerv(Device, ALC_EFX_MINOR_VERSION, 1, &minor);
		alcGetIntegerv(Device, ALC_MAX_AUXILIARY_SENDS, 1, &sends);
		if(getALCError(Device) == AL_NO_ERROR)
		{
			Printf("EFX Version: " TEXTCOLOR_BLUE"%d.%d\n", major, minor);
			Printf("Auxiliary sends: " TEXTCOLOR_BLUE"%d\n", sends);
		}
	}
	Printf("Vendor: " TEXTCOLOR_ORANGE"%s\n", alGetString(AL_VENDOR));
	Printf("Renderer: " TEXTCOLOR_ORANGE"%s\n", alGetString(AL_RENDERER));
	Printf("Version: " TEXTCOLOR_ORANGE"%s\n", alGetString(AL_VERSION));
	Printf("Extensions: " TEXTCOLOR_ORANGE"%s\n", alGetString(AL_EXTENSIONS));
	getALError();
}

FString OpenALSoundRenderer::GatherStats()
{
	FString out;

	ALCint refresh = 1;
	alcGetIntegerv(Device, ALC_REFRESH, 1, &refresh);
	getALCError(Device);

	uint32_t total = Sources.Size();
	uint32_t used = ((uint32_t)SfxGroup.size()) + Streams.Size();
	uint32_t unused = FreeSfx.Size();

	out.Format("%u sources (" TEXTCOLOR_YELLOW"%u" TEXTCOLOR_NORMAL" active, " TEXTCOLOR_YELLOW"%u" TEXTCOLOR_NORMAL" free), Update interval: " TEXTCOLOR_YELLOW"%.1f" TEXTCOLOR_NORMAL"ms",
			   total, used, unused, 1000.f/static_cast<float>(refresh));
	return out;
}

void OpenALSoundRenderer::PrintDriversList()
{
	const ALCchar *drivers = (alcIsExtensionPresent(NULL, "ALC_ENUMERATE_ALL_EXT") ?
							  alcGetString(NULL, ALC_ALL_DEVICES_SPECIFIER) :
							  alcGetString(NULL, ALC_DEVICE_SPECIFIER));
	if(drivers == NULL)
	{
		Printf(TEXTCOLOR_YELLOW"Failed to retrieve device list: %s\n", alcGetString(NULL, alcGetError(NULL)));
		return;
	}

	const ALCchar *current = NULL;
	if(alcIsExtensionPresent(Device, "ALC_ENUMERATE_ALL_EXT"))
		current = alcGetString(Device, ALC_ALL_DEVICES_SPECIFIER);
	if(alcGetError(Device) != ALC_NO_ERROR || !current)
		current = alcGetString(Device, ALC_DEVICE_SPECIFIER);
	if(current == NULL)
	{
		Printf(TEXTCOLOR_YELLOW"Failed to retrieve device name: %s\n", alcGetString(Device, alcGetError(Device)));
		return;
	}

	Printf("%c%s%2d. %s\n", ' ', ((strcmp(snd_aldevice, "Default") == 0) ? TEXTCOLOR_BOLD : ""), 0,
		   "Default");
	for(int i = 1;*drivers;i++)
	{
		Printf("%c%s%2d. %s\n", ((strcmp(current, drivers)==0) ? '*' : ' '),
			   ((strcmp(*snd_aldevice, drivers)==0) ? TEXTCOLOR_BOLD : ""), i,
			   drivers);
		drivers += strlen(drivers)+1;
	}
}

// Dequeue any finished sounds and set states accordingly
void OpenALSoundRenderer::UpdatePlayedSounds() {
	OpenALPlayedItem played;
	while (PlayedQueue.dequeue(played)) {
		SFXStatus *ss = statusForSource(played.source);
		if (ss) {
			ss->state = played.state;
		}
	}
}

void OpenALSoundRenderer::PurgeStoppedSources()
{
	// Update played state for sounds that have played and not been checked
	UpdatePlayedSounds();

	// Gather channels that are stopped
	// Since stopping a channel alters the map, we need to use a deferred list
	TArray<FSoundChan *> stopChans;
	for(auto &pp : SfxGroup)
	{
		SFXStatus &ss = pp.second;
		ALuint &src = ss.source;
		ALint &state = ss.state;

		if (state == AL_INITIAL) continue;	 // We are currently waiting for the sound to play from the BG thread

		ALint curstate = AL_INITIAL;
		alGetSourcei(src, AL_SOURCE_STATE, &curstate);
		if(curstate == AL_INITIAL || curstate == AL_PLAYING || curstate == AL_PAUSED)
		{
			if (curstate != AL_INITIAL) state = curstate;	// started while paused: not queued, keep it out of AL_INITIAL
			continue;
		}
		state = curstate;

		FSoundChan *schan = soundEngine->GetChannels();
		while(schan)
		{
			ALuint chan;
			if(schan->SysChannel != NULL && src == (chan = GET_PTRID(schan->SysChannel)))
			{
				stopChans.Push(schan);
				break;
			}
			schan = schan->NextChan;
		}
	}

	getALError();

	// Stop all the channels
	for (auto sc : stopChans) {
		StopChannel(sc);
	}
}


// @Cockatrice - Configures the sound environment in ReverbSlot between LastReverb and CurrentReverb
void OpenALSoundRenderer::InterpolateReverb(float tm) {
	REVERB_PROPERTIES newProps;

	if (tm >= 1.0) {
		newProps = CurrentReverb;
	}
	else {
		REVERB_PROPERTIES::Interpolate(LastReverb, CurrentReverb, tm, newProps);
	}


	bool loadOK = false;

	if (!ReverbSlot && ReverbSlotEnabled) {
		bool ok = false;

		alGenEffects(1, &ReverbSlot);
		if (getALError() == AL_NO_ERROR)
		{
			alEffecti(ReverbSlot, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
			ok = (alGetError() == AL_NO_ERROR);
			if (!ok)
			{
				alEffecti(ReverbSlot, AL_EFFECT_TYPE, AL_EFFECT_REVERB);
				ok = (alGetError() == AL_NO_ERROR);
			}
			if (!ok)
			{
				alEffecti(ReverbSlot, AL_EFFECT_TYPE, AL_EFFECT_NULL);
				ok = (alGetError() == AL_NO_ERROR);
			}
			
			if (!ok) {
				alDeleteEffects(1, &ReverbSlot);
				getALError();
			}
		}

		if (!ok) {
			// mark ReverbSlot as invalid so we don't keep trying to create it over and over
			ReverbSlotEnabled = false;
			DPrintf(DMSG_ERROR, "Reverb failed to initialize!\n");
		} 

		loadOK = ok;
	}
	else if (ReverbSlot) {
		// Effect was already created on a previous call
		loadOK = true;
	}


	if (loadOK) {
		// We can proceed to set values
		LoadReverbProps(ReverbSlot, newProps);
	}
}


void OpenALSoundRenderer::LoadReverbProps(ALuint slot, const REVERB_PROPERTIES& props, bool apply) {
	ALint type = AL_EFFECT_NULL;

	alGetEffecti(slot, AL_EFFECT_TYPE, &type);
#define mB2Gain(x) ((float)pow(10., (x)/2000.))
	if (type == AL_EFFECT_EAXREVERB)
	{
		ALfloat reflectpan[3] = { props.ReflectionsPan0,
								  props.ReflectionsPan1,
								  props.ReflectionsPan2 };
		ALfloat latepan[3] = { props.ReverbPan0, props.ReverbPan1,
							   props.ReverbPan2 };
#undef SETPARAM
#define SETPARAM(e,t,v) alEffectf((e), AL_EAXREVERB_##t, clamp((v), AL_EAXREVERB_MIN_##t, AL_EAXREVERB_MAX_##t))
		SETPARAM(slot, DIFFUSION, props.EnvDiffusion);
		SETPARAM(slot, DENSITY, powf(props.EnvSize, 3.0f) * 0.0625f);
		SETPARAM(slot, GAIN, mB2Gain(props.Room));
		SETPARAM(slot, GAINHF, mB2Gain(props.RoomHF));
		SETPARAM(slot, GAINLF, mB2Gain(props.RoomLF));
		SETPARAM(slot, DECAY_TIME, props.DecayTime);
		SETPARAM(slot, DECAY_HFRATIO, props.DecayHFRatio);
		SETPARAM(slot, DECAY_LFRATIO, props.DecayLFRatio);
		SETPARAM(slot, REFLECTIONS_GAIN, mB2Gain(props.Reflections));
		SETPARAM(slot, REFLECTIONS_DELAY, props.ReflectionsDelay);
		alEffectfv(slot, AL_EAXREVERB_REFLECTIONS_PAN, reflectpan);
		SETPARAM(slot, LATE_REVERB_GAIN, mB2Gain(props.Reverb));
		SETPARAM(slot, LATE_REVERB_DELAY, props.ReverbDelay);
		alEffectfv(slot, AL_EAXREVERB_LATE_REVERB_PAN, latepan);
		SETPARAM(slot, ECHO_TIME, props.EchoTime);
		SETPARAM(slot, ECHO_DEPTH, props.EchoDepth);
		SETPARAM(slot, MODULATION_TIME, props.ModulationTime);
		SETPARAM(slot, MODULATION_DEPTH, props.ModulationDepth);
		SETPARAM(slot, AIR_ABSORPTION_GAINHF, mB2Gain(props.AirAbsorptionHF));
		SETPARAM(slot, HFREFERENCE, props.HFReference);
		SETPARAM(slot, LFREFERENCE, props.LFReference);
		SETPARAM(slot, ROOM_ROLLOFF_FACTOR, props.RoomRolloffFactor);
		alEffecti(slot, AL_EAXREVERB_DECAY_HFLIMIT,
			(props.Flags & REVERB_FLAGS_DECAYHFLIMIT) ? AL_TRUE : AL_FALSE);
#undef SETPARAM
	}
	else if (type == AL_EFFECT_REVERB)
	{
#define SETPARAM(e,t,v) alEffectf((e), AL_REVERB_##t, clamp((v), AL_REVERB_MIN_##t, AL_REVERB_MAX_##t))
		SETPARAM(slot, DIFFUSION, props.EnvDiffusion);
		SETPARAM(slot, DENSITY, powf(props.EnvSize, 3.0f) * 0.0625f);
		SETPARAM(slot, GAIN, mB2Gain(props.Room));
		SETPARAM(slot, GAINHF, mB2Gain(props.RoomHF));
		SETPARAM(slot, DECAY_TIME, props.DecayTime);
		SETPARAM(slot, DECAY_HFRATIO, props.DecayHFRatio);
		SETPARAM(slot, REFLECTIONS_GAIN, mB2Gain(props.Reflections));
		SETPARAM(slot, REFLECTIONS_DELAY, props.ReflectionsDelay);
		SETPARAM(slot, LATE_REVERB_GAIN, mB2Gain(props.Reverb));
		SETPARAM(slot, LATE_REVERB_DELAY, props.ReverbDelay);
		SETPARAM(slot, AIR_ABSORPTION_GAINHF, mB2Gain(props.AirAbsorptionHF));
		SETPARAM(slot, ROOM_ROLLOFF_FACTOR, props.RoomRolloffFactor);
		alEffecti(slot, AL_REVERB_DECAY_HFLIMIT,
			(props.Flags & REVERB_FLAGS_DECAYHFLIMIT) ? AL_TRUE : AL_FALSE);
#undef SETPARAM
	}
#undef mB2Gain
	else {
		Printf(TEXTCOLOR_RED"No effect type!\n");
	}

	if (apply) {
		SetEnvSlotEffect(slot, props);
	}
}



void OpenALSoundRenderer::LoadReverb(const ReverbContainer *env)
{
	ALuint *envReverb = EnvEffects.CheckKey(env->ID);
	bool doLoad = (env->Modified || !envReverb);

	if(!envReverb)
	{
		bool ok = false;

		envReverb = &EnvEffects.Insert(env->ID, 0);
		alGenEffects(1, envReverb);
		if(getALError() == AL_NO_ERROR)
		{
			alEffecti(*envReverb, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
			ok = (alGetError() == AL_NO_ERROR);
			if(!ok)
			{
				alEffecti(*envReverb, AL_EFFECT_TYPE, AL_EFFECT_REVERB);
				ok = (alGetError() == AL_NO_ERROR);
			}
			if(!ok)
			{
				alEffecti(*envReverb, AL_EFFECT_TYPE, AL_EFFECT_NULL);
				ok = (alGetError() == AL_NO_ERROR);
			}
			if(!ok)
			{
				alDeleteEffects(1, envReverb);
				getALError();
			}
		}
		if(!ok)
		{
			*envReverb = 0;
			doLoad = false;
		}
	}

	if (doLoad)
	{
		LoadReverbProps(*envReverb, env->Properties, true);
	}
	else {
		SetEnvSlotEffect(*envReverb, env->Properties);
	}

	// Since we forced reverb here, clear out any transition info
	LastReverb = env->Properties;
	LastReverb.Instance = 0;		// Using the unused Instance field as flag
	CurrentReverb = env->Properties;
	CurrentReverb.Instance = 1;
	ReverbTransition = 1.0;
}

FSoundChan *OpenALSoundRenderer::FindLowestChannel()
{
	FSoundChan *schan = soundEngine->GetChannels();
	FSoundChan *lowest = NULL;
	while(schan)
	{
		if(schan->SysChannel != NULL && (schan->ChanFlags & CHANF_RESERVED) == 0)
		{
			if(!lowest || schan->Priority < lowest->Priority ||
			   (schan->Priority == lowest->Priority &&
				schan->DistanceSqr > lowest->DistanceSqr))
				lowest = schan;
		}
		schan = schan->NextChan;
	}
	return lowest;
}

#endif // NO_OPENAL

#include "menu.h"

void I_BuildALDeviceList(FOptionValues* opt)
{
	opt->mValues.Resize(1);
	opt->mValues[0].TextValue = "Default";
	opt->mValues[0].Text = "Default";

#ifndef NO_OPENAL
	if (IsOpenALPresent())
	{
		const ALCchar* names = (alcIsExtensionPresent(NULL, "ALC_ENUMERATE_ALL_EXT") ?
			alcGetString(NULL, ALC_ALL_DEVICES_SPECIFIER) :
			alcGetString(NULL, ALC_DEVICE_SPECIFIER));
		if (!names)
			Printf("Failed to get device list: %s\n", alcGetString(NULL, alcGetError(NULL)));
		else while (*names)
		{
			unsigned int i = opt->mValues.Reserve(1);
			opt->mValues[i].TextValue = names;
			opt->mValues[i].Text = names;

			names += strlen(names) + 1;
		}
	}
#endif
}

void I_BuildALResamplersList(FOptionValues* opt)
{
	opt->mValues.Resize(1);
	opt->mValues[0].TextValue = "Default";
	opt->mValues[0].Text = "Default";

#ifndef NO_OPENAL
	if (!IsOpenALPresent())
		return;
	if (!alcGetCurrentContext() || !alIsExtensionPresent("AL_SOFT_source_resampler"))
		return;

	LPALGETSTRINGISOFT alGetStringiSOFT = reinterpret_cast<LPALGETSTRINGISOFT>(alGetProcAddress("alGetStringiSOFT"));
	ALint num_resamplers = alGetInteger(AL_NUM_RESAMPLERS_SOFT);

	unsigned int idx = opt->mValues.Reserve(num_resamplers);
	for (ALint i = 0; i < num_resamplers; ++i)
	{
		const ALchar* name = alGetStringiSOFT(AL_RESAMPLER_NAME_SOFT, i);
		opt->mValues[idx].TextValue = name;
		opt->mValues[idx].Text = name;
		++idx;
	}
#endif
}
