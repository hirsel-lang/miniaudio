#ifndef HMA_DSP_H
#define HMA_DSP_H

#include <stdint.h>

#define HMA_SAMPLE_RATE 48000.0f
#define HMA_OCCLUSION_MAX_CUTOFF_HZ 20000.0f
#define HMA_OCCLUSION_MIN_CUTOFF_HZ 300.0f
#define HMA_OCCLUSION_DECAY_RATE 0.85f

/* Second-order Butterworth low-pass filter (Direct Form II Transposed). */
typedef struct {
    float b0;
    float b1;
    float b2;
    float a1;
    float a2;
    float z1;
    float z2;
    float cutoff_hz;
    int bypass;
} HmaBiquadLpf;

/* Monotonically non-increasing mapping from occlusion thickness (>= 0) to
 * low-pass cutoff frequency in Hz.
 */
float hma_occlusion_cutoff_hz(float thickness);

void hma_lpf_init(HmaBiquadLpf *lpf);
void hma_lpf_set_cutoff(HmaBiquadLpf *lpf, float cutoff_hz);
void hma_lpf_process_mono(HmaBiquadLpf *lpf, const float *in, float *out, uint32_t frames);

/* Lightweight stereo Schroeder reverb (4 combs + 2 allpasses per channel)
 * driven by A8 listener reverb send and RT60 decay time in seconds.
 */
#define HMA_REVERB_NUM_COMBS 4u
#define HMA_REVERB_NUM_ALLPASS 2u
#define HMA_REVERB_MAX_COMB_LEN 1800u
#define HMA_REVERB_MAX_AP_LEN 640u

typedef struct {
    float buf[HMA_REVERB_MAX_COMB_LEN];
    uint32_t len;
    uint32_t idx;
    float feedback;
    float damp_store;
} HmaComb;

typedef struct {
    float buf[HMA_REVERB_MAX_AP_LEN];
    uint32_t len;
    uint32_t idx;
} HmaAllpass;

typedef struct {
    HmaComb combs_l[HMA_REVERB_NUM_COMBS];
    HmaComb combs_r[HMA_REVERB_NUM_COMBS];
    HmaAllpass ap_l[HMA_REVERB_NUM_ALLPASS];
    HmaAllpass ap_r[HMA_REVERB_NUM_ALLPASS];
    float send;
    float decay_sec;
} HmaReverb;

void hma_reverb_init(HmaReverb *rev);
void hma_reverb_set_params(HmaReverb *rev, float send, float decay_sec);
void hma_reverb_process_stereo_inplace(HmaReverb *rev, float *stereo, uint32_t frames);

#endif /* HMA_DSP_H */
