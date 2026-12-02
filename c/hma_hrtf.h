#ifndef HMA_HRTF_H
#define HMA_HRTF_H

#include <stdint.h>

#define HMA_HRTF_TAPS 128u

typedef struct {
    float history[HMA_HRTF_TAPS];
    uint32_t write_pos;
} HmaHrtfState;

void hma_hrtf_state_reset(HmaHrtfState *state);

/* Lookup the MIT KEMAR stereo impulse response (128 interleaved L, R float
 * frames, normalized by 1/32768) for a source at (azimuth_deg, elevation_deg).
 * Azimuth 0 = straight ahead, +90 = right, 180 = behind, 270 / -90 = left.
 * Elevation in [-40, +90] degrees.
 */
void hma_hrtf_get_ir(float azimuth_deg, float elevation_deg, float *stereo_ir_out);

/* Convolve `frame_count` mono samples into interleaved stereo `stereo_out`
 * using the MIT KEMAR IR for `(azimuth_deg, elevation_deg)`, scaled by `gain`.
 */
void hma_hrtf_convolve(
    HmaHrtfState *state,
    float azimuth_deg,
    float elevation_deg,
    float gain,
    const float *mono_in,
    float *stereo_out,
    uint32_t frame_count);

#endif /* HMA_HRTF_H */
