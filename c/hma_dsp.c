#include "hma_dsp.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#define HMA_PI 3.14159265358979323846f

float hma_occlusion_cutoff_hz(float thickness)
{
    if (!(thickness > 0.0f)) {
        return HMA_OCCLUSION_MAX_CUTOFF_HZ;
    }
    float hz = HMA_OCCLUSION_MAX_CUTOFF_HZ * expf(-HMA_OCCLUSION_DECAY_RATE * thickness);
    if (hz < HMA_OCCLUSION_MIN_CUTOFF_HZ) {
        hz = HMA_OCCLUSION_MIN_CUTOFF_HZ;
    }
    if (hz > HMA_OCCLUSION_MAX_CUTOFF_HZ) {
        hz = HMA_OCCLUSION_MAX_CUTOFF_HZ;
    }
    return hz;
}

void hma_lpf_init(HmaBiquadLpf *lpf)
{
    if (!lpf) return;
    memset(lpf, 0, sizeof(*lpf));
    lpf->b0 = 1.0f;
    lpf->cutoff_hz = HMA_OCCLUSION_MAX_CUTOFF_HZ;
    lpf->bypass = 1;
}

void hma_lpf_set_cutoff(HmaBiquadLpf *lpf, float cutoff_hz)
{
    if (!lpf) return;
    if (cutoff_hz >= HMA_OCCLUSION_MAX_CUTOFF_HZ - 1.0f) {
        lpf->b0 = 1.0f;
        lpf->b1 = 0.0f;
        lpf->b2 = 0.0f;
        lpf->a1 = 0.0f;
        lpf->a2 = 0.0f;
        lpf->cutoff_hz = HMA_OCCLUSION_MAX_CUTOFF_HZ;
        lpf->bypass = 1;
        return;
    }

    if (cutoff_hz < HMA_OCCLUSION_MIN_CUTOFF_HZ) {
        cutoff_hz = HMA_OCCLUSION_MIN_CUTOFF_HZ;
    }

    /* RBJ 2nd-order Butterworth low-pass (Q = 1/sqrt(2)) at 48 kHz. */
    float w0 = 2.0f * HMA_PI * cutoff_hz / HMA_SAMPLE_RATE;
    float c = cosf(w0);
    float s = sinf(w0);
    float alpha = s * 0.7071067811865475244f; /* sin(w0) / (2 * Q) with Q = 0.7071 */
    float a0 = 1.0f + alpha;
    float inv_a0 = 1.0f / a0;

    lpf->b0 = ((1.0f - c) * 0.5f) * inv_a0;
    lpf->b1 = (1.0f - c) * inv_a0;
    lpf->b2 = lpf->b0;
    lpf->a1 = (-2.0f * c) * inv_a0;
    lpf->a2 = (1.0f - alpha) * inv_a0;
    lpf->cutoff_hz = cutoff_hz;
    lpf->bypass = 0;
}

void hma_lpf_process_mono(HmaBiquadLpf *lpf, const float *in, float *out, uint32_t frames)
{
    if (!lpf || !in || !out || frames == 0u) return;
    if (lpf->bypass) {
        if (in != out) {
            memcpy(out, in, (size_t)frames * sizeof(float));
        }
        return;
    }

    float b0 = lpf->b0;
    float b1 = lpf->b1;
    float b2 = lpf->b2;
    float a1 = lpf->a1;
    float a2 = lpf->a2;
    float z1 = lpf->z1;
    float z2 = lpf->z2;

    for (uint32_t i = 0u; i < frames; ++i) {
        float x = in[i];
        float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        out[i] = y;
    }

    lpf->z1 = z1;
    lpf->z2 = z2;
}

static const uint32_t HMA_COMB_LENS_L[HMA_REVERB_NUM_COMBS] = { 1116u, 1188u, 1277u, 1356u };
static const uint32_t HMA_COMB_LENS_R[HMA_REVERB_NUM_COMBS] = { 1139u, 1211u, 1300u, 1379u };
static const uint32_t HMA_AP_LENS_L[HMA_REVERB_NUM_ALLPASS] = { 556u, 441u };
static const uint32_t HMA_AP_LENS_R[HMA_REVERB_NUM_ALLPASS] = { 579u, 464u };

void hma_reverb_init(HmaReverb *rev)
{
    if (!rev) return;
    memset(rev, 0, sizeof(*rev));
    for (uint32_t i = 0u; i < HMA_REVERB_NUM_COMBS; ++i) {
        rev->combs_l[i].len = HMA_COMB_LENS_L[i];
        rev->combs_r[i].len = HMA_COMB_LENS_R[i];
    }
    for (uint32_t i = 0u; i < HMA_REVERB_NUM_ALLPASS; ++i) {
        rev->ap_l[i].len = HMA_AP_LENS_L[i];
        rev->ap_r[i].len = HMA_AP_LENS_R[i];
    }
    rev->send = 0.0f;
    rev->decay_sec = 0.5f;
    hma_reverb_set_params(rev, 0.0f, 0.5f);
}

void hma_reverb_set_params(HmaReverb *rev, float send, float decay_sec)
{
    if (!rev) return;
    if (!(send >= 0.0f)) send = 0.0f;
    if (send > 1.0f) send = 1.0f;
    if (!(decay_sec >= 0.05f)) decay_sec = 0.05f;
    if (decay_sec > 8.0f) decay_sec = 8.0f;

    rev->send = send;
    rev->decay_sec = decay_sec;

    /* RT60 feedback: g = 10^(-3 * delay_sec / decay_sec) = exp(-6.907755 * delay_sec / decay_sec). */
    const float ln_1000 = 6.907755278982137f;
    for (uint32_t i = 0u; i < HMA_REVERB_NUM_COMBS; ++i) {
        float dl = (float)rev->combs_l[i].len / HMA_SAMPLE_RATE;
        float dr = (float)rev->combs_r[i].len / HMA_SAMPLE_RATE;
        float gl = expf(-ln_1000 * dl / decay_sec);
        float gr = expf(-ln_1000 * dr / decay_sec);
        if (gl > 0.96f) gl = 0.96f;
        if (gr > 0.96f) gr = 0.96f;
        rev->combs_l[i].feedback = gl;
        rev->combs_r[i].feedback = gr;
    }
}

static float hma_comb_tick(HmaComb *c, float input)
{
    float out = c->buf[c->idx];
    c->damp_store = out * 0.8f + c->damp_store * 0.2f;
    c->buf[c->idx] = input + c->damp_store * c->feedback;
    c->idx += 1u;
    if (c->idx >= c->len) c->idx = 0u;
    return out;
}

static float hma_allpass_tick(HmaAllpass *ap, float input)
{
    float buf_out = ap->buf[ap->idx];
    float out = -input + buf_out;
    ap->buf[ap->idx] = input + buf_out * 0.5f;
    ap->idx += 1u;
    if (ap->idx >= ap->len) ap->idx = 0u;
    return out;
}

void hma_reverb_process_stereo_inplace(HmaReverb *rev, float *stereo, uint32_t frames)
{
    if (!rev || !stereo || frames == 0u) return;
    if (rev->send <= 0.0f) return;

    float send = rev->send;
    for (uint32_t n = 0u; n < frames; ++n) {
        float in_l = stereo[2u * n];
        float in_r = stereo[2u * n + 1u];
        float mono = (in_l + in_r) * 0.25f;

        float wet_l = 0.0f;
        float wet_r = 0.0f;
        for (uint32_t i = 0u; i < HMA_REVERB_NUM_COMBS; ++i) {
            wet_l += hma_comb_tick(&rev->combs_l[i], mono);
            wet_r += hma_comb_tick(&rev->combs_r[i], mono);
        }
        for (uint32_t i = 0u; i < HMA_REVERB_NUM_ALLPASS; ++i) {
            wet_l = hma_allpass_tick(&rev->ap_l[i], wet_l);
            wet_r = hma_allpass_tick(&rev->ap_r[i], wet_r);
        }

        stereo[2u * n] = in_l + wet_l * send;
        stereo[2u * n + 1u] = in_r + wet_r * send;
    }
}
