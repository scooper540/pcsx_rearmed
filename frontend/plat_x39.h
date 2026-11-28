#ifndef PLAT_X39_H
#define PLAT_X39_H

#include <stdint.h>

/* Powkiddy X39 video output: CPU rotation + display engine scaler */
int  x39_video_init(void);
void x39_video_finish(void);
int  x39_video_active(void);
void x39_video_set_mode(int w, int h, int aspect_w, int aspect_h);
void x39_video_present(const void *rgb565, int stride_pixels);
void x39_rotate565(const uint16_t *s, int sw, int sh, int ss, int rot,
		   void *dst, int dstride);
void x39_rotate565_dec(const uint16_t *s, int sw, int sh, int ss, int xs, int ys,
		       int rot, void *dst, int dstride);

#endif
