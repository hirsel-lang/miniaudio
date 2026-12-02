#include "hma_hrtf.h"
#include "kemar_hrtf_table.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

static uint32_t hma_kemar_find_entry(float azimuth_deg, float elevation_deg, int *swap_ears)
{
    /* Normalize azimuth into [0, 360). */
    float az = fmodf(azimuth_deg, 360.0f);
    if (az < 0.0f) {
        az += 360.0f;
    }

    int swap = 0;
    if (az > 180.0f) {
        az = 360.0f - az;
        swap = 1;
    }
    *swap_ears = swap;

    /* Clamp elevation to measured KEMAR range [-40, +90] and pick nearest row. */
    float el = elevation_deg;
    if (el < -40.0f) el = -40.0f;
    if (el > 90.0f) el = 90.0f;

    uint32_t best_elev_idx = 0u;
    float best_elev_dist = fabsf(el - (float)hma_kemar_elevs[0].elevation);
    for (uint32_t i = 1u; i < HMA_KEMAR_NUM_ELEVATIONS; ++i) {
        float d = fabsf(el - (float)hma_kemar_elevs[i].elevation);
        if (d < best_elev_dist) {
            best_elev_dist = d;
            best_elev_idx = i;
        }
    }

    uint32_t offset = (uint32_t)hma_kemar_elevs[best_elev_idx].offset;
    uint32_t count = (uint32_t)hma_kemar_elevs[best_elev_idx].count;
    uint32_t best_idx = offset;
    float best_az_dist = fabsf(az - (float)hma_kemar_azimuths[offset]);
    for (uint32_t i = 1u; i < count; ++i) {
        uint32_t idx = offset + i;
        float d = fabsf(az - (float)hma_kemar_azimuths[idx]);
        if (d < best_az_dist) {
            best_az_dist = d;
            best_idx = idx;
        }
    }

    return best_idx;
}

void hma_hrtf_state_reset(HmaHrtfState *state)
{
    if (!state) return;
    memset(state->history, 0, sizeof(state->history));
    state->write_pos = 0u;
}

void hma_hrtf_get_ir(float azimuth_deg, float elevation_deg, float *stereo_ir_out)
{
    if (!stereo_ir_out) return;
    int swap = 0;
    uint32_t idx = hma_kemar_find_entry(azimuth_deg, elevation_deg, &swap);
    const int16_t *ir = hma_kemar_irs[idx];
    const float scale = 1.0f / 32768.0f;

    for (uint32_t k = 0u; k < HMA_HRTF_TAPS; ++k) {
        float l = (float)ir[2u * k] * scale;
        float r = (float)ir[2u * k + 1u] * scale;
        if (swap) {
            stereo_ir_out[2u * k] = r;
            stereo_ir_out[2u * k + 1u] = l;
        } else {
            stereo_ir_out[2u * k] = l;
            stereo_ir_out[2u * k + 1u] = r;
        }
    }
}

void hma_hrtf_convolve(
    HmaHrtfState *state,
    float azimuth_deg,
    float elevation_deg,
    float gain,
    const float *mono_in,
    float *stereo_out,
    uint32_t frame_count)
{
    if (!state || !mono_in || !stereo_out || frame_count == 0u) return;

    float ir[HMA_HRTF_TAPS * 2u];
    hma_hrtf_get_ir(azimuth_deg, elevation_deg, ir);

    uint32_t wp = state->write_pos;
    for (uint32_t n = 0u; n < frame_count; ++n) {
        state->history[wp] = mono_in[n];

        float acc_l = 0.0f;
        float acc_r = 0.0f;
        uint32_t rp = wp;
        for (uint32_t k = 0u; k < HMA_HRTF_TAPS; ++k) {
            float x = state->history[rp];
            acc_l += x * ir[2u * k];
            acc_r += x * ir[2u * k + 1u];
            rp = (rp == 0u) ? (HMA_HRTF_TAPS - 1u) : (rp - 1u);
        }

        stereo_out[2u * n] = acc_l * gain;
        stereo_out[2u * n + 1u] = acc_r * gain;

        wp = (wp + 1u) & (HMA_HRTF_TAPS - 1u);
    }
    state->write_pos = wp;
}
