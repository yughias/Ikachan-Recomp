// Sound.cpp - SDL2_mixer implementation replacing DirectSound
#include "Sound.h"
#include "System.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stdint.h>

#define SE_MAX 512
#define NUM_CHANNELS 48

// SDL2_mixer channel assignments:
// Each sound object slot gets its own Mix_Chunk stored here.
// Playback channels are allocated dynamically from a pool of NUM_CHANNELS.
static Mix_Chunk* gSoundChunk[SE_MAX];
static Mix_Chunk* gSoundOrigChunk[SE_MAX]; // original before any frequency resampling
static int        gSoundChannel[SE_MAX];   // mixer channel currently playing this slot (-1 = none)
static int        gChannelSlot[NUM_CHANNELS]; // which sound slot is assigned to each mixer channel (-1 = none)

// Volume and pan state
static int  gSoundVolume[SE_MAX];  // 0..MIX_MAX_VOLUME
static long gSoundPan[SE_MAX];     // 0..512 (256 = center)
static unsigned gSoundRate[SE_MAX]; // rate passed to ChangeSoundFrequency (2195 = normal)

static void OnChannelFinished(int channel)
{
    if (channel >= 0 && channel < NUM_CHANNELS)
    {
        int slot = gChannelSlot[channel];
        if (slot >= 0 && slot < SE_MAX)
        {
            if (gSoundChannel[slot] == channel)
                gSoundChannel[slot] = -1;
        }
        gChannelSlot[channel] = -1;
    }
}

// -----------------------------------------------------------------------
// Helper: Calculate SDL panning from DirectSound pan (0..512, 256 = center)
// In SDL_mixer:
//   left  = 255, right = 255  -> Center (both channels at 100%)
//   left  = 255, right = 0    -> Hard Left
//   left  = 0,   right = 255  -> Hard Right
// -----------------------------------------------------------------------
static void CalcPan(long pan, Uint8* left, Uint8* right)
{
    if (pan < 0)   pan = 0;
    if (pan > 512) pan = 512;

    // DirectSound: SetPan((pan - 256) * 10) in 1/100 dB, attenuating the far side only
    long mB = (pan - 256) * 10;
    float att = powf(10.0f, -(float)(mB < 0 ? -mB : mB) / 2000.0f);
    Uint8 far_side = (Uint8)(255.0f * att + 0.5f);

    if (pan <= 256)
    {
        *left  = 255;
        *right = far_side;
    }
    else
    {
        *left  = far_side;
        *right = 255;
    }
}

// -----------------------------------------------------------------------
// Helper: Calculate SDL volume from DirectSound volume (0..300)
// DirectSound SetVolume formula: mB = (volume - 300) * 8
// Linear amplitude: 10^(mB / 2000)
// -----------------------------------------------------------------------
static int CalcVolume(long volume)
{
    if (volume <= 0)
        return 0;
    if (volume >= 300)
        return MIX_MAX_VOLUME;

    float mB = (float)(volume - 300) * 8.0f;
    float amp = powf(10.0f, mB / 2000.0f);
    int v = (int)(amp * (float)MIX_MAX_VOLUME + 0.5f);
    if (v < 0) v = 0;
    if (v > MIX_MAX_VOLUME) v = MIX_MAX_VOLUME;
    return v;
}

// -----------------------------------------------------------------------
// Helper: Resample 16-bit stereo Mix_Chunk to a new target playback rate
// -----------------------------------------------------------------------
static Mix_Chunk* ResampleChunk(const Mix_Chunk* src, int orig_hz, int target_hz)
{
    if (!src || target_hz <= 0 || orig_hz <= 0)
        return NULL;

    if (orig_hz == target_hz)
    {
        Mix_Chunk* c = (Mix_Chunk*)SDL_malloc(sizeof(Mix_Chunk));
        if (!c) return NULL;
        c->allocated = 1;
        c->alen = src->alen;
        c->abuf = (Uint8*)SDL_malloc(src->alen);
        if (!c->abuf) { SDL_free(c); return NULL; }
        memcpy(c->abuf, src->abuf, src->alen);
        c->volume = src->volume;
        return c;
    }

    // Assuming S16 stereo (4 bytes per audio frame: 2 bytes L, 2 bytes R)
    int old_frames = src->alen / 4;
    int new_frames = (int)(((int64_t)old_frames * target_hz) / orig_hz);
    if (new_frames <= 0) return NULL;
    int new_len = new_frames * 4;

    Uint8* new_buf = (Uint8*)SDL_malloc(new_len);
    if (!new_buf) return NULL;

    const Sint16* src_samples = (const Sint16*)src->abuf;
    Sint16* dst_samples = (Sint16*)new_buf;

    int64_t step_fp = ((int64_t)orig_hz << 16) / target_hz;
    int64_t src_fp = 0;

    for (int i = 0; i < new_frames; i++)
    {
        int idx0 = (int)(src_fp >> 16);
        int idx1 = idx0 + 1;
        if (idx0 >= old_frames) idx0 = old_frames - 1;
        if (idx1 >= old_frames) idx1 = old_frames - 1;
        int frac = (int)(src_fp & 0xFFFF);

        // Left channel
        int l0 = src_samples[idx0 * 2];
        int l1 = src_samples[idx1 * 2];
        dst_samples[i * 2] = (Sint16)(l0 + (((l1 - l0) * frac) >> 16));

        // Right channel
        int r0 = src_samples[idx0 * 2 + 1];
        int r1 = src_samples[idx1 * 2 + 1];
        dst_samples[i * 2 + 1] = (Sint16)(r0 + (((r1 - r0) * frac) >> 16));

        src_fp += step_fp;
    }

    Mix_Chunk* dst = (Mix_Chunk*)SDL_malloc(sizeof(Mix_Chunk));
    if (!dst) { SDL_free(new_buf); return NULL; }
    dst->allocated = 1;
    dst->abuf = new_buf;
    dst->alen = new_len;
    dst->volume = src->volume;
    return dst;
}

// -----------------------------------------------------------------------
// Helper: Convert 8-bit mono PCM to a chunk in the mixer's native format.
// All the game's sounds are 8-bit mono, and SDL's own floating point sinc
// resampler took most of the loading time. This is a 4-tap cubic one in
// integer math. Returns NULL if the mixer isn't running in 16-bit stereo.
// -----------------------------------------------------------------------
#define CUBIC_PHASES 256

static Mix_Chunk* ConvertPcm8Mono(const Uint8* pcm, int frames, int src_hz)
{
    int device_hz, device_channels;
    Uint16 device_format;
    if (!pcm || frames <= 0 || src_hz <= 0)
        return NULL;
    if (!Mix_QuerySpec(&device_hz, &device_format, &device_channels) ||
        device_format != AUDIO_S16SYS || device_channels != 2)
        return NULL;

    // Catmull-Rom weights, scaled so that they always add up to 256:
    // an 8-bit sample times 256 is a 16-bit one
    static Sint16 weights[CUBIC_PHASES][4];
    static bool weights_ready = false;
    if (!weights_ready)
    {
        for (int i = 0; i < CUBIC_PHASES; i++)
        {
            float t = (float)i / CUBIC_PHASES;
            int w0 = (int)floorf(128.0f * (-t + 2.0f * t * t - t * t * t) + 0.5f);
            int w2 = (int)floorf(128.0f * (t + 4.0f * t * t - 3.0f * t * t * t) + 0.5f);
            int w3 = (int)floorf(128.0f * (-t * t + t * t * t) + 0.5f);
            weights[i][0] = (Sint16)w0;
            weights[i][1] = (Sint16)(256 - w0 - w2 - w3);
            weights[i][2] = (Sint16)w2;
            weights[i][3] = (Sint16)w3;
        }
        weights_ready = true;
    }

    int new_frames = (int)(((int64_t)frames * device_hz) / src_hz);
    if (new_frames <= 0)
        return NULL;

    Mix_Chunk* chunk = (Mix_Chunk*)SDL_malloc(sizeof(Mix_Chunk));
    if (!chunk)
        return NULL;
    chunk->allocated = 1;
    chunk->volume = MIX_MAX_VOLUME;
    chunk->alen = (Uint32)new_frames * 4;
    chunk->abuf = (Uint8*)SDL_malloc(chunk->alen);
    if (!chunk->abuf)
    {
        SDL_free(chunk);
        return NULL;
    }

    Sint16* dst = (Sint16*)chunk->abuf;
    const Uint32 step = (Uint32)(((int64_t)src_hz << 16) / device_hz);
    const int step_int = (int)(step >> 16);
    const Uint32 step_frac = step & 0xFFFF;
    int idx = 0;
    Uint32 frac = 0;

    for (int i = 0; i < new_frames; i++)
    {
        const Sint16* w = weights[frac >> 8];
        int s0, s1, s2, s3;
        if (idx >= 1 && idx + 2 < frames)
        {
            s0 = pcm[idx - 1];
            s1 = pcm[idx];
            s2 = pcm[idx + 1];
            s3 = pcm[idx + 2];
        }
        else
        {
            // Silence outside of the sound
            s0 = (idx >= 1 && idx - 1 < frames) ? pcm[idx - 1] : 128;
            s1 = (idx < frames) ? pcm[idx] : 128;
            s2 = (idx + 1 < frames) ? pcm[idx + 1] : 128;
            s3 = (idx + 2 < frames) ? pcm[idx + 2] : 128;
        }

        int sample = s0 * w[0] + s1 * w[1] + s2 * w[2] + s3 * w[3] - 32768;
        if (sample < -32768) sample = -32768;
        if (sample > 32767)  sample = 32767;
        dst[0] = (Sint16)sample;
        dst[1] = (Sint16)sample;
        dst += 2;

        frac += step_frac;
        idx += step_int + (int)(frac >> 16);
        frac &= 0xFFFF;
    }

    return chunk;
}

// Load a WAV file, falling back to SDL_mixer for anything that isn't 8-bit mono
static Mix_Chunk* LoadWavFile(const char* path)
{
    SDL_AudioSpec spec;
    Uint8* pcm = NULL;
    Uint32 len = 0;
    Mix_Chunk* chunk = NULL;
    if (SDL_LoadWAV(path, &spec, &pcm, &len) != NULL)
    {
        if (spec.format == AUDIO_U8 && spec.channels == 1)
            chunk = ConvertPcm8Mono(pcm, (int)len, spec.freq);
        SDL_FreeWAV(pcm);
    }
    return chunk ? chunk : Mix_LoadWAV(path);
}

// -----------------------------------------------------------------------
// Mapping from resource name to WAV file path inside Resource/
// -----------------------------------------------------------------------
static const char* ResNameToPath(const char* resname)
{
    static char buf[256];
    snprintf(buf, sizeof(buf), "Resource/%s.wav", resname);
    return buf;
}

// -----------------------------------------------------------------------
// WAV Cache: avoids re-reading & re-converting identical WAVs from disk
// (e.g. SYMBAL1 loaded 12 times, SNARE1 4 times, BASS1 2 times, etc.)
// -----------------------------------------------------------------------
#define MAX_CACHED_WAVS 64

typedef struct {
    char name[64];
    Mix_Chunk* chunk;
} CachedWav;

static CachedWav gWavCache[MAX_CACHED_WAVS];
static int gNumCachedWavs = 0;

static Mix_Chunk* GetOrLoadWav(const char* resname)
{
    for (int i = 0; i < gNumCachedWavs; i++)
    {
        if (strcmp(gWavCache[i].name, resname) == 0)
            return gWavCache[i].chunk;
    }

    const char* path = ResNameToPath(resname);
    Mix_Chunk* chunk = LoadWavFile(path);
    if (chunk == NULL)
    {
        fprintf(stderr, "Mix_LoadWAV(\"%s\") failed: %s\n", path, Mix_GetError());
        return NULL;
    }

    if (gNumCachedWavs < MAX_CACHED_WAVS)
    {
        snprintf(gWavCache[gNumCachedWavs].name, sizeof(gWavCache[gNumCachedWavs].name), "%s", resname);
        gWavCache[gNumCachedWavs].chunk = chunk;
        gNumCachedWavs++;
    }

    Mix_VolumeChunk(chunk, MIX_MAX_VOLUME);
    return chunk;
}

static SDL_bool IsCachedWav(const Mix_Chunk* chunk)
{
    if (!chunk) return SDL_FALSE;
    for (int i = 0; i < gNumCachedWavs; i++)
    {
        if (gWavCache[i].chunk == chunk)
            return SDL_TRUE;
    }
    return SDL_FALSE;
}

// -----------------------------------------------------------------------
// Init / End
// -----------------------------------------------------------------------
SDL_bool InitDirectSound(SDL_Window* /*hwnd*/)
{
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0)
    {
        fprintf(stderr, "SDL_InitSubSystem(AUDIO) failed: %s\n", SDL_GetError());
        return SDL_FALSE;
    }

    // Open audio device: 44100 Hz stereo with 2048 sample buffer works across all platforms (PSP, PC, Web)
    if (Mix_OpenAudio(44100, MIX_DEFAULT_FORMAT, 2, 2048) < 0)
    {
        if (Mix_OpenAudio(22050, MIX_DEFAULT_FORMAT, 2, 2048) < 0)
        {
            fprintf(stderr, "Mix_OpenAudio failed: %s\n", Mix_GetError());
            return SDL_TRUE; // Don't abort game if audio device fails
        }
    }

    // Allocate mixer channels from the pool
    Mix_AllocateChannels(NUM_CHANNELS);
    Mix_ChannelFinished(OnChannelFinished);

    for (int i = 0; i < NUM_CHANNELS; i++)
        gChannelSlot[i] = -1;

    for (int i = 0; i < SE_MAX; i++)
    {
        gSoundChunk[i]     = NULL;
        gSoundOrigChunk[i] = NULL;
        gSoundChannel[i]   = -1;
        gSoundVolume[i]    = MIX_MAX_VOLUME;
        gSoundPan[i]       = 256; // centre
        gSoundRate[i]      = 2195; // normal frequency
    }

    return SDL_TRUE;
}

void EndDirectSound()
{
    Mix_ChannelFinished(NULL);
    for (int i = 0; i < SE_MAX; i++)
        ReleaseSoundObject(i);

    // Free cached disk WAV chunks
    for (int i = 0; i < gNumCachedWavs; i++)
    {
        if (gWavCache[i].chunk != NULL)
            Mix_FreeChunk(gWavCache[i].chunk);
        gWavCache[i].chunk = NULL;
    }
    gNumCachedWavs = 0;

    Mix_CloseAudio();
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

// -----------------------------------------------------------------------
// Sound object management
// -----------------------------------------------------------------------
void ReleaseSoundObject(int no)
{
    if (no < 0 || no >= SE_MAX)
        return;

    if (gSoundChannel[no] >= 0)
    {
        int ch = gSoundChannel[no];
        gSoundChannel[no] = -1;
        if (ch >= 0 && ch < NUM_CHANNELS)
            gChannelSlot[ch] = -1;
        Mix_HaltChannel(ch);
    }

    if (gSoundChunk[no] != NULL)
    {
        if (gSoundChunk[no] != gSoundOrigChunk[no])
            Mix_FreeChunk(gSoundChunk[no]);
        gSoundChunk[no] = NULL;
    }

    if (gSoundOrigChunk[no] != NULL)
    {
        // Only free if it wasn't provided by the shared WAV cache
        if (!IsCachedWav(gSoundOrigChunk[no]))
            Mix_FreeChunk(gSoundOrigChunk[no]);
        gSoundOrigChunk[no] = NULL;
    }
}

// Load a named WAV resource from disk (Resource/<resname>.wav)
SDL_bool InitSoundObject(const char* resname, int no)
{
    if (no < 0 || no >= SE_MAX)
        return SDL_FALSE;

    ReleaseSoundObject(no);

    Mix_Chunk* chunk = GetOrLoadWav(resname);
    if (chunk == NULL)
        return SDL_FALSE;

    gSoundOrigChunk[no] = chunk;
    gSoundChunk[no]     = chunk;
    gSoundVolume[no]    = MIX_MAX_VOLUME;
    gSoundPan[no]       = 256;
    gSoundRate[no]      = 2195;

    return SDL_TRUE;
}

// -----------------------------------------------------------------------
// Playback
// -----------------------------------------------------------------------
void PlaySoundObject(int no, int mode)
{
    if (no < 0 || no >= SE_MAX || gSoundChunk[no] == NULL)
        return;

    switch (mode)
    {
        case SOUND_MODE_STOP:
            if (gSoundChannel[no] >= 0)
            {
                int ch = gSoundChannel[no];
                gSoundChannel[no] = -1;
                if (ch >= 0 && ch < NUM_CHANNELS)
                    gChannelSlot[ch] = -1;
                Mix_HaltChannel(ch);
            }
            break;

        case SOUND_MODE_PLAY:
        {
            if (gSoundChannel[no] >= 0)
            {
                int oldCh = gSoundChannel[no];
                gSoundChannel[no] = -1;
                if (oldCh >= 0 && oldCh < NUM_CHANNELS)
                    gChannelSlot[oldCh] = -1;
                Mix_HaltChannel(oldCh);
            }

            int ch = Mix_PlayChannel(-1, gSoundChunk[no], 0);
            if (ch >= 0 && ch < NUM_CHANNELS)
            {
                int prevSlot = gChannelSlot[ch];
                if (prevSlot >= 0 && prevSlot < SE_MAX)
                    gSoundChannel[prevSlot] = -1;

                gChannelSlot[ch] = no;
                gSoundChannel[no] = ch;

                Mix_Volume(ch, gSoundVolume[no]);
                Uint8 left, right;
                CalcPan(gSoundPan[no], &left, &right);
                Mix_SetPanning(ch, left, right);
            }
            break;
        }

        case SOUND_MODE_PLAY_LOOP:
        {
            if (gSoundChannel[no] >= 0)
            {
                int oldCh = gSoundChannel[no];
                gSoundChannel[no] = -1;
                if (oldCh >= 0 && oldCh < NUM_CHANNELS)
                    gChannelSlot[oldCh] = -1;
                Mix_HaltChannel(oldCh);
            }

            int ch = Mix_PlayChannel(-1, gSoundChunk[no], -1); // -1 = loop forever
            if (ch >= 0 && ch < NUM_CHANNELS)
            {
                int prevSlot = gChannelSlot[ch];
                if (prevSlot >= 0 && prevSlot < SE_MAX)
                    gSoundChannel[prevSlot] = -1;

                gChannelSlot[ch] = no;
                gSoundChannel[no] = ch;

                Mix_Volume(ch, gSoundVolume[no]);
                Uint8 left, right;
                CalcPan(gSoundPan[no], &left, &right);
                Mix_SetPanning(ch, left, right);
            }
            break;
        }
    }
}

// -----------------------------------------------------------------------
// Volume / Pan / Frequency
// -----------------------------------------------------------------------

// 100 is MIN, 9999 is MAX, and 2195 is normal (22050 Hz).
// DirectSound uses (rate * 10) + 100 Hz as playback frequency.
void ChangeSoundFrequency(int no, unsigned rate)
{
    if (no < 0 || no >= SE_MAX || gSoundOrigChunk[no] == NULL)
        return;

    if (gSoundRate[no] == rate)
        return;
    gSoundRate[no] = rate;

    int target_hz = (int)(rate * 10 + 100);

    // Free any previous resampled chunk
    if (gSoundChunk[no] != gSoundOrigChunk[no])
    {
        if (gSoundChannel[no] >= 0)
        {
            int ch = gSoundChannel[no];
            gSoundChannel[no] = -1;
            if (ch >= 0 && ch < NUM_CHANNELS)
                gChannelSlot[ch] = -1;
            Mix_HaltChannel(ch);
        }
        Mix_FreeChunk(gSoundChunk[no]);
        gSoundChunk[no] = NULL;
    }

    if (target_hz == 22050)
    {
        gSoundChunk[no] = gSoundOrigChunk[no];
    }
    else
    {
        int device_hz = 22050;
        Mix_QuerySpec(&device_hz, NULL, NULL);
        int scaled_target = (int)((double)device_hz * ((double)target_hz / 22050.0));
        Mix_Chunk* resampled = ResampleChunk(gSoundOrigChunk[no], device_hz, scaled_target);
        if (resampled != NULL)
        {
            Mix_VolumeChunk(resampled, MIX_MAX_VOLUME);
            gSoundChunk[no] = resampled;
        }
        else
        {
            gSoundChunk[no] = gSoundOrigChunk[no];
        }
    }
}

// 0..300, 300 is MAX / normal.
void ChangeSoundVolume(int no, long volume)
{
    if (no < 0 || no >= SE_MAX)
        return;

    int sdlVol = CalcVolume(volume);
    gSoundVolume[no] = sdlVol;

    int ch = gSoundChannel[no];
    if (ch >= 0 && ch < NUM_CHANNELS && Mix_Playing(ch) && gChannelSlot[ch] == no)
    {
        Mix_Volume(ch, sdlVol);
    }
}

// 0..512, 256 is center.
void ChangeSoundPan(int no, long pan)
{
    if (no < 0 || no >= SE_MAX)
        return;

    gSoundPan[no] = pan;

    int ch = gSoundChannel[no];
    if (ch >= 0 && ch < NUM_CHANNELS && Mix_Playing(ch) && gChannelSlot[ch] == no)
    {
        Uint8 left, right;
        CalcPan(pan, &left, &right);
        Mix_SetPanning(ch, left, right);
    }
}

// -----------------------------------------------------------------------
// PiyoPiyo synthesised sound object creation
// -----------------------------------------------------------------------

static int freq_tbl[12] = { 1551, 1652, 1747, 1848, 1955, 2074, 2205, 2324, 2461, 2616, 2770, 2938 };

SDL_bool MakePiyoPiyoSoundObject(char *wave, unsigned char *envelope, int octave, int data_size, int no, unsigned note_mask)
{
    if (no < 0 || no + 24 > SE_MAX || data_size <= 0)
        return SDL_FALSE;

    // Allocate synthesis scratch buffer (44-byte standard WAV header + PCM data)
    Uint32 total_wav_len = 44 + (Uint32)data_size;
    unsigned char* wav = (unsigned char*)malloc(total_wav_len);
    if (wav == NULL)
        return SDL_FALSE;

    // Build standard 44-byte WAV header: 22050 Hz, 1 channel, 8-bit PCM
    memcpy(wav + 0, "RIFF", 4);
    Uint32 riff_size = 36 + (Uint32)data_size;
    memcpy(wav + 4, &riff_size, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    Uint32 fmt_size = 16;
    memcpy(wav + 16, &fmt_size, 4);
    Uint16 format = 1; // PCM
    memcpy(wav + 20, &format, 2);
    Uint16 channels = 1; // Mono
    memcpy(wav + 22, &channels, 2);
    Uint32 rate = 22050;
    memcpy(wav + 24, &rate, 4);
    memcpy(wav + 28, &rate, 4); // ByteRate = rate * channels * bits/8
    Uint16 align = 1;
    memcpy(wav + 32, &align, 2);
    Uint16 bits = 8;
    memcpy(wav + 34, &bits, 2);
    memcpy(wav + 36, "data", 4);
    Uint32 ds = (Uint32)data_size;
    memcpy(wav + 40, &ds, 4);

    unsigned char* wp = wav + 44;
    const signed char* swave = (const signed char*)wave; // Ensure signed interpretation across all platforms
    SDL_bool result = SDL_TRUE;

    for (int i = 0; i < 24; i++)
    {
        // Release previous chunk at this slot
        ReleaseSoundObject(no + i);

        // If a mask of used notes was provided and this note is never used in the song,
        // skip synthesizing and loading it to save significant RAM and CPU on embedded devices (PSP).
        if (note_mask != 0 && !(note_mask & (1u << i)))
        {
            continue;
        }

        // Synthesise waveform for note i
        int wp_sub = 0;
        int freq;
        if (i < 12)
            freq = octave * freq_tbl[i] / 16;
        else
            freq = octave * freq_tbl[i - 12] / 8;

        int env_step = (64 << 16) / data_size;
        int env_pos = 0;

        for (int j = 0; j < data_size; j++)
        {
            int sample = swave[(unsigned char)(wp_sub >> 8)];
            int envelope_i = env_pos >> 16;
            if (envelope_i > 63) envelope_i = 63;
            env_pos += env_step;

            sample = (sample * envelope[envelope_i]) / 128;

            int s = sample + 128;

            // Smooth 32-sample tail fade to 128 to eliminate any end-of-buffer click
            if (j >= data_size - 32)
            {
                s = 128 + (((s - 128) * (data_size - 1 - j)) >> 5);
            }

            if (s < 0)   s = 0;
            if (s > 255) s = 255;
            wp[j] = (unsigned char)s;

            wp_sub += freq;
        }

        Mix_Chunk* chunk = ConvertPcm8Mono(wp, data_size, 22050);
        if (chunk == NULL)
        {
            // Load into SDL_mixer safely via RWops (auto-converts to mixer native format)
            SDL_RWops* rw = SDL_RWFromMem(wav, total_wav_len);
            chunk = Mix_LoadWAV_RW(rw, 1);
        }
        if (chunk == NULL)
        {
            fprintf(stderr, "MakePiyoPiyoSoundObject: Mix_LoadWAV_RW failed for note %d: %s\n", i, Mix_GetError());
            result = SDL_FALSE;
            break;
        }

        Mix_VolumeChunk(chunk, MIX_MAX_VOLUME);
        gSoundOrigChunk[no + i] = chunk;
        gSoundChunk[no + i]     = chunk;
        gSoundChannel[no + i]   = -1;
        gSoundVolume[no + i]    = MIX_MAX_VOLUME;
        gSoundPan[no + i]       = 256;
        gSoundRate[no + i]      = 2195;
    }

    free(wav);
    return result;
}
