#include "native.h"
#include "hma_dsp.h"
#include "hma_hrtf.h"

#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_NO_RUNTIME_LINKING
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_ENGINE
#define MA_ENABLE_NULL
#ifdef HMA_ENABLE_DEVICE_BACKENDS
#if defined(__APPLE__)
#define MA_ENABLE_COREAUDIO
#elif defined(__linux__)
#define MA_ENABLE_PULSEAUDIO
#endif
#endif
#include "miniaudio.h"

#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

HIRSEL_ABI_TEXT

#define HMA_SAMPLE_RATE_U32 48000u
#define HMA_RAD_TO_DEG 57.2957795130823208768f

enum {
    HMA_OK             =  0,
    HMA_ERR_BAD_ARG    = -1,
    HMA_ERR_ALLOC      = -2,
    HMA_ERR_BACKEND    = -3,
    HMA_ERR_STATE      = -4,
    HMA_ERR_RANGE      = -5
};

enum {
    HMA_MODE_PLAYBACK = 0u,
    HMA_MODE_CAPTURE  = 1u,
    HMA_MODE_DUPLEX   = 2u
};

enum {
    HMA_ATTEN_NONE        = 0u,
    HMA_ATTEN_INVERSE     = 1u,
    HMA_ATTEN_LINEAR      = 2u,
    HMA_ATTEN_EXPONENTIAL = 3u
};

static void write_i32_le(uint8_t *out, uint64_t len, int32_t value)
{
    if (!out || len < 4u) return;
    uint32_t bits = (uint32_t)value;
    out[0] = (uint8_t)(bits & 0xffu);
    out[1] = (uint8_t)((bits >> 8) & 0xffu);
    out[2] = (uint8_t)((bits >> 16) & 0xffu);
    out[3] = (uint8_t)((bits >> 24) & 0xffu);
}

static void write_u64_le(uint8_t *out, uint64_t offset, uint64_t value)
{
    out[offset + 0u] = (uint8_t)(value & 0xffu);
    out[offset + 1u] = (uint8_t)((value >> 8) & 0xffu);
    out[offset + 2u] = (uint8_t)((value >> 16) & 0xffu);
    out[offset + 3u] = (uint8_t)((value >> 24) & 0xffu);
    out[offset + 4u] = (uint8_t)((value >> 32) & 0xffu);
    out[offset + 5u] = (uint8_t)((value >> 40) & 0xffu);
    out[offset + 6u] = (uint8_t)((value >> 48) & 0xffu);
    out[offset + 7u] = (uint8_t)((value >> 56) & 0xffu);
}

typedef struct {
    ma_context context;
    ma_device device;
    ma_pcm_rb playback_rb;
    ma_pcm_rb capture_rb;
    ma_pcm_rb null_consumed_rb;
    uint32_t mode;
    uint32_t channels;
    uint32_t use_null_backend;
    int has_playback_rb;
    int has_capture_rb;
    int has_null_consumed_rb;
    int device_started;
    _Atomic uint64_t playback_overruns;
    _Atomic uint64_t playback_underruns;
    _Atomic uint64_t capture_overruns;
    _Atomic uint64_t capture_underruns;
    _Atomic uint64_t callback_frames_total;
} HmaDevice;

static void hma_rb_write_all(ma_pcm_rb *rb, const float *src, uint32_t channels, uint32_t frames, _Atomic uint64_t *overruns)
{
    uint32_t remaining = frames;
    const float *cursor = src;
    while (remaining > 0u) {
        ma_uint32 to_write = remaining;
        void *dst = NULL;
        if (ma_pcm_rb_acquire_write(rb, &to_write, &dst) != MA_SUCCESS || to_write == 0u) {
            if (overruns) {
                atomic_fetch_add_explicit(overruns, (uint64_t)remaining, memory_order_relaxed);
            }
            break;
        }
        memcpy(dst, cursor, (size_t)to_write * (size_t)channels * sizeof(float));
        ma_pcm_rb_commit_write(rb, to_write);
        cursor += (size_t)to_write * (size_t)channels;
        remaining -= to_write;
    }
}

static uint32_t hma_rb_read_all(ma_pcm_rb *rb, float *dst, uint32_t channels, uint32_t max_frames)
{
    uint32_t read_total = 0u;
    uint32_t remaining = max_frames;
    float *cursor = dst;
    while (remaining > 0u) {
        ma_uint32 to_read = remaining;
        void *src = NULL;
        if (ma_pcm_rb_acquire_read(rb, &to_read, &src) != MA_SUCCESS || to_read == 0u) {
            break;
        }
        memcpy(cursor, src, (size_t)to_read * (size_t)channels * sizeof(float));
        ma_pcm_rb_commit_read(rb, to_read);
        cursor += (size_t)to_read * (size_t)channels;
        remaining -= to_read;
        read_total += to_read;
    }
    return read_total;
}

/* Real-time OS audio callback: runs 100% inside the C archive, touching only
 * archive-owned lock-free ma_pcm_rb SPSC rings and atomics. Zero Hirsel calls.
 */
static void hma_audio_callback(ma_device *pDevice, void *pOutput, const void *pInput, ma_uint32 frameCount)
{
    HmaDevice *dev = (HmaDevice *)pDevice->pUserData;
    if (!dev || frameCount == 0u) return;

    atomic_fetch_add_explicit(&dev->callback_frames_total, (uint64_t)frameCount, memory_order_relaxed);

    if (dev->has_playback_rb && pOutput != NULL) {
        float *out = (float *)pOutput;
        uint32_t got = hma_rb_read_all(&dev->playback_rb, out, dev->channels, frameCount);
        if (got < frameCount) {
            uint32_t missing = frameCount - got;
            memset(out + (size_t)got * (size_t)dev->channels, 0,
                   (size_t)missing * (size_t)dev->channels * sizeof(float));
            atomic_fetch_add_explicit(&dev->playback_underruns, (uint64_t)missing, memory_order_relaxed);
        }
        if (dev->has_null_consumed_rb && got > 0u) {
            hma_rb_write_all(&dev->null_consumed_rb, out, dev->channels, got, NULL);
        }
    }

    if (dev->has_capture_rb && pInput != NULL) {
        const float *in = (const float *)pInput;
        hma_rb_write_all(&dev->capture_rb, in, dev->channels, frameCount, &dev->capture_overruns);
    }
}

void *hma_device_create(uint32_t mode, uint32_t channels, uint32_t ring_frames,
                        uint32_t use_null_backend, uint8_t *err_ptr, uint64_t err_len)
{
    if (mode > HMA_MODE_DUPLEX || (channels != 1u && channels != 2u) || ring_frames < 64u) {
        write_i32_le(err_ptr, err_len, HMA_ERR_BAD_ARG);
        return NULL;
    }

    HmaDevice *dev = (HmaDevice *)calloc(1u, sizeof(HmaDevice));
    if (!dev) {
        write_i32_le(err_ptr, err_len, HMA_ERR_ALLOC);
        return NULL;
    }
    dev->mode = mode;
    dev->channels = channels;
    dev->use_null_backend = use_null_backend ? 1u : 0u;

    ma_backend backends[2];
    ma_uint32 backend_count = 0u;
    if (use_null_backend) {
        backends[backend_count++] = ma_backend_null;
    } else {
#ifdef HMA_ENABLE_DEVICE_BACKENDS
#if defined(__APPLE__)
        backends[backend_count++] = ma_backend_coreaudio;
#elif defined(__linux__)
        backends[backend_count++] = ma_backend_pulseaudio;
#endif
#endif
        backends[backend_count++] = ma_backend_null;
    }

    ma_context_config ctx_cfg = ma_context_config_init();
    if (ma_context_init(backends, backend_count, &ctx_cfg, &dev->context) != MA_SUCCESS) {
        free(dev);
        write_i32_le(err_ptr, err_len, HMA_ERR_BACKEND);
        return NULL;
    }

    if (mode == HMA_MODE_PLAYBACK || mode == HMA_MODE_DUPLEX) {
        if (ma_pcm_rb_init(ma_format_f32, channels, ring_frames, NULL, NULL, &dev->playback_rb) != MA_SUCCESS) {
            ma_context_uninit(&dev->context);
            free(dev);
            write_i32_le(err_ptr, err_len, HMA_ERR_ALLOC);
            return NULL;
        }
        dev->has_playback_rb = 1;
        if (use_null_backend) {
            if (ma_pcm_rb_init(ma_format_f32, channels, ring_frames * 2u, NULL, NULL, &dev->null_consumed_rb) != MA_SUCCESS) {
                ma_pcm_rb_uninit(&dev->playback_rb);
                ma_context_uninit(&dev->context);
                free(dev);
                write_i32_le(err_ptr, err_len, HMA_ERR_ALLOC);
                return NULL;
            }
            dev->has_null_consumed_rb = 1;
        }
    }

    if (mode == HMA_MODE_CAPTURE || mode == HMA_MODE_DUPLEX) {
        if (ma_pcm_rb_init(ma_format_f32, channels, ring_frames, NULL, NULL, &dev->capture_rb) != MA_SUCCESS) {
            if (dev->has_null_consumed_rb) ma_pcm_rb_uninit(&dev->null_consumed_rb);
            if (dev->has_playback_rb) ma_pcm_rb_uninit(&dev->playback_rb);
            ma_context_uninit(&dev->context);
            free(dev);
            write_i32_le(err_ptr, err_len, HMA_ERR_ALLOC);
            return NULL;
        }
        dev->has_capture_rb = 1;
    }

    ma_device_type dtype = ma_device_type_playback;
    if (mode == HMA_MODE_CAPTURE) dtype = ma_device_type_capture;
    else if (mode == HMA_MODE_DUPLEX) dtype = ma_device_type_duplex;

    ma_device_config dev_cfg = ma_device_config_init(dtype);
    dev_cfg.sampleRate = HMA_SAMPLE_RATE_U32;
    dev_cfg.periodSizeInFrames = 256u;
    dev_cfg.dataCallback = hma_audio_callback;
    dev_cfg.pUserData = dev;
    if (mode == HMA_MODE_PLAYBACK || mode == HMA_MODE_DUPLEX) {
        dev_cfg.playback.format = ma_format_f32;
        dev_cfg.playback.channels = channels;
    }
    if (mode == HMA_MODE_CAPTURE || mode == HMA_MODE_DUPLEX) {
        dev_cfg.capture.format = ma_format_f32;
        dev_cfg.capture.channels = channels;
    }

    if (ma_device_init(&dev->context, &dev_cfg, &dev->device) != MA_SUCCESS) {
        if (dev->has_capture_rb) ma_pcm_rb_uninit(&dev->capture_rb);
        if (dev->has_null_consumed_rb) ma_pcm_rb_uninit(&dev->null_consumed_rb);
        if (dev->has_playback_rb) ma_pcm_rb_uninit(&dev->playback_rb);
        ma_context_uninit(&dev->context);
        free(dev);
        write_i32_le(err_ptr, err_len, HMA_ERR_BACKEND);
        return NULL;
    }

    write_i32_le(err_ptr, err_len, HMA_OK);
    return dev;
}

void hma_device_destroy(void *dev_ptr)
{
    HmaDevice *dev = (HmaDevice *)dev_ptr;
    if (!dev) return;
    if (dev->device_started) {
        ma_device_stop(&dev->device);
        dev->device_started = 0;
    }
    /* ma_device_uninit stops and joins the backend audio thread before returning (FFI-1). */
    ma_device_uninit(&dev->device);
    if (dev->has_capture_rb) ma_pcm_rb_uninit(&dev->capture_rb);
    if (dev->has_null_consumed_rb) ma_pcm_rb_uninit(&dev->null_consumed_rb);
    if (dev->has_playback_rb) ma_pcm_rb_uninit(&dev->playback_rb);
    ma_context_uninit(&dev->context);
    free(dev);
}

int32_t hma_device_start(void *dev_ptr)
{
    HmaDevice *dev = (HmaDevice *)dev_ptr;
    if (!dev) return HMA_ERR_BAD_ARG;
    if (dev->device_started) return HMA_OK;
    if (ma_device_start(&dev->device) != MA_SUCCESS) {
        return HMA_ERR_BACKEND;
    }
    dev->device_started = 1;
    return HMA_OK;
}

int32_t hma_device_stop(void *dev_ptr)
{
    HmaDevice *dev = (HmaDevice *)dev_ptr;
    if (!dev) return HMA_ERR_BAD_ARG;
    if (!dev->device_started) return HMA_OK;
    if (ma_device_stop(&dev->device) != MA_SUCCESS) {
        return HMA_ERR_BACKEND;
    }
    dev->device_started = 0;
    return HMA_OK;
}

int32_t hma_device_push_playback(void *dev_ptr, const uint8_t *pcm_ptr, uint64_t pcm_len)
{
    HmaDevice *dev = (HmaDevice *)dev_ptr;
    if (!dev || !dev->has_playback_rb) return HMA_ERR_STATE;
    uint64_t frame_bytes = (uint64_t)dev->channels * sizeof(float);
    if (pcm_len == 0u) return 0;
    if ((pcm_len % frame_bytes) != 0u) return HMA_ERR_BAD_ARG;

    uint32_t frames = (uint32_t)(pcm_len / frame_bytes);
    uint64_t overruns_before = atomic_load_explicit(&dev->playback_overruns, memory_order_relaxed);
    if (((uintptr_t)pcm_ptr % _Alignof(float)) == 0u) {
        hma_rb_write_all(&dev->playback_rb, (const float *)pcm_ptr, dev->channels, frames, &dev->playback_overruns);
    } else {
        float *tmp = (float *)malloc((size_t)pcm_len);
        if (!tmp) return HMA_ERR_ALLOC;
        memcpy(tmp, pcm_ptr, (size_t)pcm_len);
        hma_rb_write_all(&dev->playback_rb, tmp, dev->channels, frames, &dev->playback_overruns);
        free(tmp);
    }
    uint64_t overruns_after = atomic_load_explicit(&dev->playback_overruns, memory_order_relaxed);
    uint64_t dropped = overruns_after - overruns_before;
    uint32_t written = (dropped >= (uint64_t)frames) ? 0u : (frames - (uint32_t)dropped);
    return (int32_t)written;
}

int32_t hma_device_pull_capture(void *dev_ptr, uint8_t *pcm_ptr, uint64_t pcm_len)
{
    HmaDevice *dev = (HmaDevice *)dev_ptr;
    if (!dev || !dev->has_capture_rb) return HMA_ERR_STATE;
    uint64_t frame_bytes = (uint64_t)dev->channels * sizeof(float);
    if (pcm_len == 0u) return 0;
    if ((pcm_len % frame_bytes) != 0u) return HMA_ERR_BAD_ARG;

    uint32_t max_frames = (uint32_t)(pcm_len / frame_bytes);
    uint32_t got = 0u;
    if (((uintptr_t)pcm_ptr % _Alignof(float)) == 0u) {
        got = hma_rb_read_all(&dev->capture_rb, (float *)pcm_ptr, dev->channels, max_frames);
    } else {
        float *tmp = (float *)malloc((size_t)pcm_len);
        if (!tmp) return HMA_ERR_ALLOC;
        got = hma_rb_read_all(&dev->capture_rb, tmp, dev->channels, max_frames);
        if (got > 0u) {
            memcpy(pcm_ptr, tmp, (size_t)got * (size_t)frame_bytes);
        }
        free(tmp);
    }
    if (got < max_frames) {
        atomic_fetch_add_explicit(&dev->capture_underruns, (uint64_t)(max_frames - got), memory_order_relaxed);
    }
    return (int32_t)got;
}

int32_t hma_device_pull_null_consumed(void *dev_ptr, uint8_t *pcm_ptr, uint64_t pcm_len)
{
    HmaDevice *dev = (HmaDevice *)dev_ptr;
    if (!dev || !dev->has_null_consumed_rb) return HMA_ERR_STATE;
    uint64_t frame_bytes = (uint64_t)dev->channels * sizeof(float);
    if (pcm_len == 0u) return 0;
    if ((pcm_len % frame_bytes) != 0u) return HMA_ERR_BAD_ARG;

    uint32_t max_frames = (uint32_t)(pcm_len / frame_bytes);
    uint32_t got = 0u;
    if (((uintptr_t)pcm_ptr % _Alignof(float)) == 0u) {
        got = hma_rb_read_all(&dev->null_consumed_rb, (float *)pcm_ptr, dev->channels, max_frames);
    } else {
        float *tmp = (float *)malloc((size_t)pcm_len);
        if (!tmp) return HMA_ERR_ALLOC;
        got = hma_rb_read_all(&dev->null_consumed_rb, tmp, dev->channels, max_frames);
        if (got > 0u) {
            memcpy(pcm_ptr, tmp, (size_t)got * (size_t)frame_bytes);
        }
        free(tmp);
    }
    return (int32_t)got;
}

int32_t hma_device_stats(void *dev_ptr, uint8_t *out_ptr, uint64_t out_len)
{
    HmaDevice *dev = (HmaDevice *)dev_ptr;
    if (!dev || !out_ptr || out_len < 40u) return HMA_ERR_BAD_ARG;

    write_u64_le(out_ptr, 0u,  atomic_load_explicit(&dev->playback_overruns, memory_order_relaxed));
    write_u64_le(out_ptr, 8u,  atomic_load_explicit(&dev->playback_underruns, memory_order_relaxed));
    write_u64_le(out_ptr, 16u, atomic_load_explicit(&dev->capture_overruns, memory_order_relaxed));
    write_u64_le(out_ptr, 24u, atomic_load_explicit(&dev->capture_underruns, memory_order_relaxed));
    write_u64_le(out_ptr, 32u, atomic_load_explicit(&dev->callback_frames_total, memory_order_relaxed));
    return HMA_OK;
}

/* ============================================================================
 * Spatial Mixer + KEMAR HRTF + A8 Occlusion / Reverb
 * ============================================================================ */

typedef struct {
    ma_spatializer spatializer;
    HmaHrtfState hrtf;
    HmaBiquadLpf lpf;
    float pos[3];
    float vel[3];
    float min_dist;
    float max_dist;
    float rolloff;
    float doppler_factor;
    float gain;
    float occlusion_thickness;
    uint32_t attenuation_model;
    uint32_t gain_smooth_frames;
    int active;
    int use_hrtf;
    int spatializer_inited;
} HmaVoice;

typedef struct {
    ma_spatializer_listener listener;
    HmaReverb reverb;
    HmaVoice *voices;
    uint32_t max_voices;
    float listener_pos[3];
    float listener_dir[3];
    float listener_vel[3];
    float *scratch_mono;
    float *scratch_stereo;
    uint32_t scratch_frames;
} HmaMixer;

static ma_attenuation_model hma_to_ma_atten(uint32_t model)
{
    switch (model) {
        case HMA_ATTEN_NONE:        return ma_attenuation_model_none;
        case HMA_ATTEN_LINEAR:      return ma_attenuation_model_linear;
        case HMA_ATTEN_EXPONENTIAL: return ma_attenuation_model_exponential;
        case HMA_ATTEN_INVERSE:
        default:                    return ma_attenuation_model_inverse;
    }
}

static int hma_voice_init_spatializer(HmaVoice *v)
{
    if (v->spatializer_inited) {
        ma_spatializer_uninit(&v->spatializer, NULL);
        v->spatializer_inited = 0;
    }
    ma_spatializer_config cfg = ma_spatializer_config_init(1u, 2u);
    cfg.attenuationModel = hma_to_ma_atten(v->attenuation_model);
    cfg.positioning = ma_positioning_absolute;
    cfg.handedness = ma_handedness_right;
    cfg.minGain = 0.0f;
    cfg.maxGain = 1.0f;
    cfg.minDistance = v->min_dist;
    cfg.maxDistance = v->max_dist;
    cfg.rolloff = v->rolloff;
    cfg.dopplerFactor = v->doppler_factor;
    cfg.directionalAttenuationFactor = 1.0f;
    cfg.minSpatializationChannelGain = 0.0f;
    cfg.gainSmoothTimeInFrames = v->gain_smooth_frames;

    if (ma_spatializer_init(&cfg, NULL, &v->spatializer) != MA_SUCCESS) {
        return 0;
    }
    v->spatializer_inited = 1;
    ma_spatializer_set_position(&v->spatializer, v->pos[0], v->pos[1], v->pos[2]);
    ma_spatializer_set_velocity(&v->spatializer, v->vel[0], v->vel[1], v->vel[2]);
    return 1;
}

static int hma_mixer_ensure_scratch(HmaMixer *m, uint32_t frames)
{
    if (frames <= m->scratch_frames) return 1;
    float *new_mono = (float *)realloc(m->scratch_mono, (size_t)frames * sizeof(float));
    if (!new_mono) return 0;
    m->scratch_mono = new_mono;
    float *new_stereo = (float *)realloc(m->scratch_stereo, (size_t)frames * 2u * sizeof(float));
    if (!new_stereo) return 0;
    m->scratch_stereo = new_stereo;
    m->scratch_frames = frames;
    return 1;
}

void *hma_mixer_create(uint32_t max_voices, uint8_t *err_ptr, uint64_t err_len)
{
    if (max_voices == 0u || max_voices > 4096u) {
        write_i32_le(err_ptr, err_len, HMA_ERR_BAD_ARG);
        return NULL;
    }

    HmaMixer *m = (HmaMixer *)calloc(1u, sizeof(HmaMixer));
    if (!m) {
        write_i32_le(err_ptr, err_len, HMA_ERR_ALLOC);
        return NULL;
    }

    ma_spatializer_listener_config lcfg = ma_spatializer_listener_config_init(2u);
    lcfg.handedness = ma_handedness_right;
    lcfg.worldUp.x = 0.0f;
    lcfg.worldUp.y = 1.0f;
    lcfg.worldUp.z = 0.0f;
    if (ma_spatializer_listener_init(&lcfg, NULL, &m->listener) != MA_SUCCESS) {
        free(m);
        write_i32_le(err_ptr, err_len, HMA_ERR_ALLOC);
        return NULL;
    }
    m->listener_dir[2] = -1.0f;
    ma_spatializer_listener_set_position(&m->listener, 0.0f, 0.0f, 0.0f);
    ma_spatializer_listener_set_direction(&m->listener, 0.0f, 0.0f, -1.0f);
    ma_spatializer_listener_set_velocity(&m->listener, 0.0f, 0.0f, 0.0f);

    hma_reverb_init(&m->reverb);

    m->voices = (HmaVoice *)calloc(max_voices, sizeof(HmaVoice));
    if (!m->voices) {
        ma_spatializer_listener_uninit(&m->listener, NULL);
        free(m);
        write_i32_le(err_ptr, err_len, HMA_ERR_ALLOC);
        return NULL;
    }
    m->max_voices = max_voices;

    for (uint32_t i = 0u; i < max_voices; ++i) {
        HmaVoice *v = &m->voices[i];
        v->min_dist = 1.0f;
        v->max_dist = 100.0f;
        v->rolloff = 1.0f;
        v->doppler_factor = 1.0f;
        v->gain = 1.0f;
        v->attenuation_model = HMA_ATTEN_INVERSE;
        v->gain_smooth_frames = 0u;
        hma_hrtf_state_reset(&v->hrtf);
        hma_lpf_init(&v->lpf);
        if (!hma_voice_init_spatializer(v)) {
            for (uint32_t j = 0u; j < i; ++j) {
                if (m->voices[j].spatializer_inited) {
                    ma_spatializer_uninit(&m->voices[j].spatializer, NULL);
                }
            }
            free(m->voices);
            ma_spatializer_listener_uninit(&m->listener, NULL);
            free(m);
            write_i32_le(err_ptr, err_len, HMA_ERR_ALLOC);
            return NULL;
        }
    }

    write_i32_le(err_ptr, err_len, HMA_OK);
    return m;
}

void hma_mixer_destroy(void *mixer_ptr)
{
    HmaMixer *m = (HmaMixer *)mixer_ptr;
    if (!m) return;
    if (m->voices) {
        for (uint32_t i = 0u; i < m->max_voices; ++i) {
            if (m->voices[i].spatializer_inited) {
                ma_spatializer_uninit(&m->voices[i].spatializer, NULL);
            }
        }
        free(m->voices);
    }
    free(m->scratch_mono);
    free(m->scratch_stereo);
    ma_spatializer_listener_uninit(&m->listener, NULL);
    free(m);
}

int32_t hma_mixer_set_listener(void *mixer_ptr,
                               float px, float py, float pz,
                               float dx, float dy, float dz,
                               float vx, float vy, float vz)
{
    HmaMixer *m = (HmaMixer *)mixer_ptr;
    if (!m) return HMA_ERR_BAD_ARG;
    m->listener_pos[0] = px; m->listener_pos[1] = py; m->listener_pos[2] = pz;
    m->listener_dir[0] = dx; m->listener_dir[1] = dy; m->listener_dir[2] = dz;
    m->listener_vel[0] = vx; m->listener_vel[1] = vy; m->listener_vel[2] = vz;
    ma_spatializer_listener_set_position(&m->listener, px, py, pz);
    ma_spatializer_listener_set_direction(&m->listener, dx, dy, dz);
    ma_spatializer_listener_set_velocity(&m->listener, vx, vy, vz);
    return HMA_OK;
}

int32_t hma_mixer_set_reverb(void *mixer_ptr, float send, float decay_sec)
{
    HmaMixer *m = (HmaMixer *)mixer_ptr;
    if (!m) return HMA_ERR_BAD_ARG;
    hma_reverb_set_params(&m->reverb, send, decay_sec);
    return HMA_OK;
}

int32_t hma_mixer_set_voice_spatial(void *mixer_ptr, uint32_t voice_id,
                                    float px, float py, float pz,
                                    float vx, float vy, float vz,
                                    float min_dist, float max_dist,
                                    float rolloff, float doppler_factor,
                                    uint32_t attenuation_model,
                                    uint32_t gain_smooth_frames)
{
    HmaMixer *m = (HmaMixer *)mixer_ptr;
    if (!m || voice_id >= m->max_voices) return HMA_ERR_RANGE;
    if (attenuation_model > HMA_ATTEN_EXPONENTIAL) return HMA_ERR_BAD_ARG;

    HmaVoice *v = &m->voices[voice_id];
    int need_reinit = (v->gain_smooth_frames != gain_smooth_frames);

    v->pos[0] = px; v->pos[1] = py; v->pos[2] = pz;
    v->vel[0] = vx; v->vel[1] = vy; v->vel[2] = vz;
    v->min_dist = min_dist;
    v->max_dist = max_dist;
    v->rolloff = rolloff;
    v->doppler_factor = doppler_factor;
    v->attenuation_model = attenuation_model;
    v->gain_smooth_frames = gain_smooth_frames;

    if (need_reinit) {
        if (!hma_voice_init_spatializer(v)) {
            return HMA_ERR_ALLOC;
        }
    } else {
        ma_spatializer_set_position(&v->spatializer, px, py, pz);
        ma_spatializer_set_velocity(&v->spatializer, vx, vy, vz);
        ma_spatializer_set_min_distance(&v->spatializer, min_dist);
        ma_spatializer_set_max_distance(&v->spatializer, max_dist);
        ma_spatializer_set_rolloff(&v->spatializer, rolloff);
        ma_spatializer_set_doppler_factor(&v->spatializer, doppler_factor);
        ma_spatializer_set_attenuation_model(&v->spatializer, hma_to_ma_atten(attenuation_model));
    }
    return HMA_OK;
}

int32_t hma_mixer_set_voice_flags(void *mixer_ptr, uint32_t voice_id,
                                  uint32_t active, uint32_t use_hrtf, float gain)
{
    HmaMixer *m = (HmaMixer *)mixer_ptr;
    if (!m || voice_id >= m->max_voices) return HMA_ERR_RANGE;
    HmaVoice *v = &m->voices[voice_id];
    if (!v->use_hrtf && use_hrtf) {
        hma_hrtf_state_reset(&v->hrtf);
    }
    v->active = active ? 1 : 0;
    v->use_hrtf = use_hrtf ? 1 : 0;
    v->gain = gain;
    return HMA_OK;
}

float hma_mixer_set_voice_occlusion(void *mixer_ptr, uint32_t voice_id, float thickness)
{
    HmaMixer *m = (HmaMixer *)mixer_ptr;
    if (!m || voice_id >= m->max_voices) return 0.0f;
    HmaVoice *v = &m->voices[voice_id];
    v->occlusion_thickness = thickness;
    float cutoff = hma_occlusion_cutoff_hz(thickness);
    hma_lpf_set_cutoff(&v->lpf, cutoff);
    return cutoff;
}

static float hma_compute_hrtf_attenuation(const HmaVoice *v, float dist)
{
    float min_d = v->min_dist;
    float max_d = v->max_dist;
    float rolloff = v->rolloff;
    if (dist < min_d) dist = min_d;
    if (max_d > min_d && dist > max_d) dist = max_d;

    switch (v->attenuation_model) {
        case HMA_ATTEN_NONE:
            return 1.0f;
        case HMA_ATTEN_LINEAR:
            if (max_d <= min_d) return 1.0f;
            return 1.0f - rolloff * (dist - min_d) / (max_d - min_d);
        case HMA_ATTEN_EXPONENTIAL:
            if (min_d <= 0.0f) return 1.0f;
            return powf(dist / min_d, -rolloff);
        case HMA_ATTEN_INVERSE:
        default: {
            float denom = min_d + rolloff * (dist - min_d);
            return (denom > 0.0f) ? (min_d / denom) : 1.0f;
        }
    }
}

static void hma_relative_angles(const HmaMixer *m, const HmaVoice *v,
                                float *out_az_deg, float *out_el_deg, float *out_dist)
{
    float rx = v->pos[0] - m->listener_pos[0];
    float ry = v->pos[1] - m->listener_pos[1];
    float rz = v->pos[2] - m->listener_pos[2];
    float dist = sqrtf(rx * rx + ry * ry + rz * rz);
    *out_dist = dist;

    if (dist <= 1e-6f) {
        *out_az_deg = 0.0f;
        *out_el_deg = 0.0f;
        return;
    }

    /* Forward vector */
    float fx = m->listener_dir[0];
    float fy = m->listener_dir[1];
    float fz = m->listener_dir[2];
    float flen = sqrtf(fx * fx + fy * fy + fz * fz);
    if (flen <= 1e-6f) {
        fx = 0.0f; fy = 0.0f; fz = -1.0f;
    } else {
        fx /= flen; fy /= flen; fz /= flen;
    }

    /* right = normalize(cross(forward, worldUp=(0,1,0))) = (-fz, 0, fx) */
    float rgx = -fz;
    float rgy = 0.0f;
    float rgz = fx;
    float rlen = sqrtf(rgx * rgx + rgz * rgz);
    if (rlen <= 1e-6f) {
        rgx = 1.0f; rgy = 0.0f; rgz = 0.0f;
    } else {
        rgx /= rlen; rgz /= rlen;
    }

    /* up = cross(right, forward) */
    float ux = rgy * fz - rgz * fy;
    float uy = rgz * fx - rgx * fz;
    float uz = rgx * fy - rgy * fx;

    float lx = rx * rgx + ry * rgy + rz * rgz;
    float ly = rx * ux  + ry * uy  + rz * uz;
    float lz = rx * fx  + ry * fy  + rz * fz;

    float horiz = sqrtf(lx * lx + lz * lz);
    *out_az_deg = atan2f(lx, lz) * HMA_RAD_TO_DEG;
    *out_el_deg = atan2f(ly, horiz) * HMA_RAD_TO_DEG;
}

static int32_t hma_process_voice_internal(HmaMixer *m, HmaVoice *v,
                                          const float *mono_in, float *stereo_out,
                                          uint32_t frames)
{
    if (!hma_mixer_ensure_scratch(m, frames)) {
        return HMA_ERR_ALLOC;
    }

    if (!v->active) {
        memset(stereo_out, 0, (size_t)frames * 2u * sizeof(float));
        return (int32_t)frames;
    }

    /* 1. Per-voice A8 occlusion low-pass filter */
    hma_lpf_process_mono(&v->lpf, mono_in, m->scratch_mono, frames);

    if (v->use_hrtf) {
        /* 2a. Near-source MIT KEMAR HRTF convolution */
        float az_deg = 0.0f;
        float el_deg = 0.0f;
        float dist = 0.0f;
        hma_relative_angles(m, v, &az_deg, &el_deg, &dist);
        float atten = hma_compute_hrtf_attenuation(v, dist);
        float total_gain = atten * v->gain;
        hma_hrtf_convolve(&v->hrtf, az_deg, el_deg, total_gain, m->scratch_mono, stereo_out, frames);
    } else {
        /* 2b. Standard miniaudio 3D spatializer */
        if (ma_spatializer_process_pcm_frames(&v->spatializer, &m->listener,
                                              stereo_out, m->scratch_mono, frames) != MA_SUCCESS) {
            return HMA_ERR_BACKEND;
        }
        if (v->gain != 1.0f) {
            float g = v->gain;
            for (uint32_t i = 0u; i < frames * 2u; ++i) {
                stereo_out[i] *= g;
            }
        }
    }
    return (int32_t)frames;
}

int32_t hma_mixer_render_voice(void *mixer_ptr, uint32_t voice_id,
                               const uint8_t *mono_in_ptr, uint64_t mono_in_len,
                               uint8_t *stereo_out_ptr, uint64_t stereo_out_len)
{
    HmaMixer *m = (HmaMixer *)mixer_ptr;
    if (!m || voice_id >= m->max_voices) return HMA_ERR_RANGE;
    if ((mono_in_len % sizeof(float)) != 0u) return HMA_ERR_BAD_ARG;
    uint32_t frames = (uint32_t)(mono_in_len / sizeof(float));
    if (frames == 0u) return 0;
    if (stereo_out_len < (uint64_t)frames * 2u * sizeof(float)) return HMA_ERR_BAD_ARG;
    if (!hma_mixer_ensure_scratch(m, frames)) return HMA_ERR_ALLOC;

    const float *in_f = NULL;
    float *tmp_in = NULL;
    if (((uintptr_t)mono_in_ptr % _Alignof(float)) == 0u) {
        in_f = (const float *)mono_in_ptr;
    } else {
        tmp_in = (float *)malloc((size_t)mono_in_len);
        if (!tmp_in) return HMA_ERR_ALLOC;
        memcpy(tmp_in, mono_in_ptr, (size_t)mono_in_len);
        in_f = tmp_in;
    }

    int32_t rc = hma_process_voice_internal(m, &m->voices[voice_id], in_f, m->scratch_stereo, frames);
    free(tmp_in);
    if (rc < 0) return rc;

    memcpy(stereo_out_ptr, m->scratch_stereo, (size_t)frames * 2u * sizeof(float));
    return rc;
}

int32_t hma_mixer_mix_add(void *mixer_ptr, uint32_t voice_id,
                          const uint8_t *mono_in_ptr, uint64_t mono_in_len,
                          uint8_t *stereo_accum_ptr, uint64_t stereo_accum_len)
{
    HmaMixer *m = (HmaMixer *)mixer_ptr;
    if (!m || voice_id >= m->max_voices) return HMA_ERR_RANGE;
    if ((mono_in_len % sizeof(float)) != 0u) return HMA_ERR_BAD_ARG;
    uint32_t frames = (uint32_t)(mono_in_len / sizeof(float));
    if (frames == 0u) return 0;
    if (stereo_accum_len < (uint64_t)frames * 2u * sizeof(float)) return HMA_ERR_BAD_ARG;
    if (!hma_mixer_ensure_scratch(m, frames)) return HMA_ERR_ALLOC;

    const float *in_f = NULL;
    float *tmp_in = NULL;
    if (((uintptr_t)mono_in_ptr % _Alignof(float)) == 0u) {
        in_f = (const float *)mono_in_ptr;
    } else {
        tmp_in = (float *)malloc((size_t)mono_in_len);
        if (!tmp_in) return HMA_ERR_ALLOC;
        memcpy(tmp_in, mono_in_ptr, (size_t)mono_in_len);
        in_f = tmp_in;
    }

    int32_t rc = hma_process_voice_internal(m, &m->voices[voice_id], in_f, m->scratch_stereo, frames);
    free(tmp_in);
    if (rc < 0) return rc;

    for (uint32_t i = 0u; i < frames * 2u; ++i) {
        float acc = 0.0f;
        memcpy(&acc, stereo_accum_ptr + (size_t)i * sizeof(float), sizeof(float));
        acc += m->scratch_stereo[i];
        memcpy(stereo_accum_ptr + (size_t)i * sizeof(float), &acc, sizeof(float));
    }
    return rc;
}

int32_t hma_mixer_apply_reverb(void *mixer_ptr, uint8_t *stereo_io_ptr, uint64_t stereo_io_len)
{
    HmaMixer *m = (HmaMixer *)mixer_ptr;
    if (!m) return HMA_ERR_BAD_ARG;
    uint64_t frame_bytes = 2u * sizeof(float);
    if ((stereo_io_len % frame_bytes) != 0u) return HMA_ERR_BAD_ARG;
    uint32_t frames = (uint32_t)(stereo_io_len / frame_bytes);
    if (frames == 0u) return 0;

    if (((uintptr_t)stereo_io_ptr % _Alignof(float)) == 0u) {
        hma_reverb_process_stereo_inplace(&m->reverb, (float *)stereo_io_ptr, frames);
    } else {
        if (!hma_mixer_ensure_scratch(m, frames)) return HMA_ERR_ALLOC;
        memcpy(m->scratch_stereo, stereo_io_ptr, (size_t)stereo_io_len);
        hma_reverb_process_stereo_inplace(&m->reverb, m->scratch_stereo, frames);
        memcpy(stereo_io_ptr, m->scratch_stereo, (size_t)stereo_io_len);
    }
    return (int32_t)frames;
}

int32_t hma_hrtf_lookup_ir(float azimuth_deg, float elevation_deg,
                           uint8_t *stereo_ir_ptr, uint64_t stereo_ir_len)
{
    uint64_t needed = (uint64_t)HMA_HRTF_TAPS * 2u * sizeof(float);
    if (!stereo_ir_ptr || stereo_ir_len < needed) return HMA_ERR_BAD_ARG;
    float ir[HMA_HRTF_TAPS * 2u];
    hma_hrtf_get_ir(azimuth_deg, elevation_deg, ir);
    memcpy(stereo_ir_ptr, ir, (size_t)needed);
    return (int32_t)HMA_HRTF_TAPS;
}
