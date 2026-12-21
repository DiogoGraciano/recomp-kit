#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Generic FFmpeg-backed On2 VP6 decoder and fast YUV420p -> BGRA converter.
// All decoder state stays on the host keyed by a small integer handle (1..N).
uint32_t recomp_vp6_open(int width, int height);
int recomp_vp6_decode(uint32_t handle, const uint8_t *data, int size);
int recomp_vp6_copy_padded_yuv(uint32_t handle, uint8_t *dst, int dst_size, int expected_w,
                               int expected_h, int pad);
void recomp_vp6_close(uint32_t handle);

void recomp_yuv420_to_bgra(const uint8_t *y, int y_stride, const uint8_t *u, const uint8_t *v,
                           int uv_stride, int w, int h, uint8_t *dst_bgra, int dst_pitch);

#ifdef __cplusplus
}
#endif
