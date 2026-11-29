/*
 * Video output for the Powkiddy X39 / X39 Pro (Actions ATM7051 / ATS3605):
 * the panel is a portrait framebuffer (480x854 on the X39) with no GPU.
 *
 * The PSX picture (RGB565, native resolution) is rotated by the CPU into a
 * page of the framebuffer memory, and the display engine (DE) video layer
 * scales that page to the panel (4:3, centered). Two pages are used, the DE
 * source address is switched on each frame. The same code works for other
 * panel sizes (X45 / X51 / X70): the DE reads the panel size itself.
 *
 * SDL stays in charge of the input and the sound; with
 * SDL_VIDEO_FBCON_ROTATION set, SDL 1.2 only draws into the framebuffer on
 * SDL_Flip, which is never called while this output is on. The first page
 * of the framebuffer (SDL's) is left alone.
 *
 * Environment:
 *   X39_DE=0            do not use this output (plain SDL)
 *   X39_ROTATE=0..270   rotation, clockwise (default: SDL_VIDEO_FBCON_ROTATION,
 *                       else 270 for a portrait panel)
 *   X39_DE_FILTER=0..5  nearest, bilinear, sharp bilinear, bicubic,
 *                       catmull-rom, lanczos (default: 2,
 *                       0 when the scale is an integer)
 *   X39_STRETCH=1       use the whole panel (no 4:3)
 *   X39_INTEGER=1       integer scale only
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>

#include "plat_x39.h"

#define DE_BASE         0xB02F0000
#define DE_MAP_SIZE     0x5000
#define DE_PATH_SIZE    0x0150  /* panel size (r/o): (w-1) | (h-1) << 16 */
#define DE_PATH_E_COOR  0x0154  /* output position: x | y << 16 */
#define DE_OVL_ISIZE    0x02A4  /* source size: (w-1) | (h-1) << 16 */
#define DE_OVL_OSIZE    0x02A8  /* output size: (w-1) | (h-1) << 16 */
#define DE_OVL_SR       0x02AC  /* scale ratio src/dst, 0x2000 = 1.0 */
#define DE_OVL_SCOEF0   0x02B0  /* 8 filter coefficient registers */
#define DE_OVL_BA0      0x02D0  /* source physical address */
#define DE_OVL_STR      0x02E8  /* source stride in 8-byte units */
#define DE_SR_ONE       0x2000
#define DE_APPLY        "/sys/kernel/debug/de/path1/apply"
#define DE_REG(off)     x.reg[(off) >> 2]

#define LOG(...) fprintf(stderr, "[x39] " __VA_ARGS__)

static const uint32_t de_coef[6][8] = {
	/* 0: nearest */
	{ 0x00400000, 0x00400000, 0x00400000, 0x00400000,
	  0x00400000, 0x00400000, 0x00400000, 0x00400000 },
	/* 1: bilinear */
	{ 0x00400000, 0x013A0500, 0x02340A00, 0x032E0F00,
	  0x041C1C04, 0x0F2E0300, 0x0A340200, 0x053A0100 },
	/* 2: sharp bilinear */
	{ 0x00400000, 0x023C0200, 0x04380400, 0x06340600,
	  0x08300800, 0x06340600, 0x04380400, 0x023C0200 },
	/* 3: bicubic */
	{ 0x00400000, 0x04380400, 0x08300800, 0x0C280C00,
	  0x10201000, 0x0C280C00, 0x08300800, 0x04380400 },
	/* 4: Catmull-Rom */
	{ 0x00400000, 0x02380600, 0x04320A00, 0x062A0E02,
	  0x08181808, 0x0E2A0602, 0x0A320400, 0x06380200 },
	/* 5: Lanczos */
	{ 0x00400000, 0x013E0100, 0x023C0200, 0x033A0300,
	  0x04380400, 0x033A0300, 0x023C0200, 0x013E0100 },
};

static struct {
	int on;
	int fb_fd, mem_fd, apply_fd;
	volatile uint32_t *reg;
	uint8_t *mem;
	size_t mem_len;
	int lcd_w, lcd_h;
	int rot;                /* clockwise, x90 */
	int pages, cur;
	size_t page_len;        /* bytes available per page */
	uint32_t phys[2];
	uint8_t *virt[2];
	int stride;             /* bytes per line of a page */
	int sw, sh;             /* current source size (not rotated) */
	int xs, ys;             /* decimation when the source is too big for a page */
	int ew, eh;             /* source size after decimation */
	int aw, ah;             /* aspect of the picture */
	uint32_t saved[6], saved_coef[8];
} x = { .fb_fd = -1, .mem_fd = -1, .apply_fd = -1 };

static int env_int(const char *name, int def)
{
	const char *v = getenv(name);
	return (v && *v) ? atoi(v) : def;
}

static void de_apply(void)
{
	if (x.apply_fd >= 0 && pwrite(x.apply_fd, "1\n", 2, 0) < 0) {
		lseek(x.apply_fd, 0, SEEK_SET);
		if (write(x.apply_fd, "1\n", 2) < 0) {
			/* nothing else to try */
		}
	}
}

static int detect_rotation(int w, int h)
{
	const char *v = getenv("X39_ROTATE");

	if (v && *v)
		return (atoi(v) / 90) & 3;
	v = getenv("SDL_VIDEO_FBCON_ROTATION");
	if (v && *v) {
		if (!strcmp(v, "CW"))
			return 1;
		if (!strcmp(v, "CCW"))
			return 3;
		if (!strcmp(v, "UD"))
			return 2;
		return 0;
	}
	return (h > w) ? 3 : 0;
}

/* Rotated copy of an RGB565 picture into dst (stride dstride bytes), by
 * 32x32 tiles so that the reads and the writes stay in the cache; the pixels
 * are written two by two. sw x sh is the size after decimation: every xs-th
 * pixel of every ys-th line of s (stride ss pixels) is taken. rot is
 * clockwise: 1 = 90, 2 = 180, 3 = 270. */
#define TILE 32
void x39_rotate565_dec(const uint16_t *s, int sw, int sh, int ss, int xs, int ys,
		       int rot, void *dst, int dstride)
{
	const int px = xs, py = ss * ys;
	const int dw = (rot & 1) ? sh : sw;
	const int dh = (rot & 1) ? sw : sh;
	int tx, ty, i, y;

	for (ty = 0; ty < dh; ty += TILE) {
		const int ye = (ty + TILE < dh) ? (ty + TILE) : dh;

		for (tx = 0; tx < dw; tx += TILE) {
			const int n = ((tx + TILE < dw) ? (tx + TILE) : dw) - tx;

			for (y = ty; y < ye; y++) {
				uint16_t *o = (uint16_t *)((uint8_t *)dst + y * dstride) + tx;
				const uint16_t *p;
				int dp;

				switch (rot & 3) {
				default:
				case 0: p = s + y * py + tx * px;                       dp = px;  break;
				case 1: p = s + (sh - 1 - tx) * py + y * px;            dp = -py; break;
				case 2: p = s + (sh - 1 - y) * py + (sw - 1 - tx) * px; dp = -px; break;
				case 3: p = s + tx * py + (sw - 1 - y) * px;            dp = py;  break;
				}
				if (dp == 1) {
					memcpy(o, p, n * 2);
				}
				else if (!(n & 1) && !((uintptr_t)o & 3)) {
					uint32_t *o32 = (uint32_t *)o;
					for (i = 0; i < n; i += 2) {
						*o32++ = p[0] | ((uint32_t)p[dp] << 16);
						p += dp * 2;
					}
				}
				else {
					for (i = 0; i < n; i++) {
						o[i] = *p;
						p += dp;
					}
				}
			}
		}
	}
}

void x39_rotate565(const uint16_t *s, int sw, int sh, int ss, int rot,
		   void *dst, int dstride)
{
	x39_rotate565_dec(s, sw, sh, ss, 1, 1, rot, dst, dstride);
}

static void x39_close_de(void)
{
	int i;

	if (x.on && x.reg) {
		DE_REG(DE_OVL_BA0) = x.saved[0];
		DE_REG(DE_OVL_STR) = x.saved[1];
		DE_REG(DE_OVL_ISIZE) = x.saved[2];
		DE_REG(DE_OVL_OSIZE) = x.saved[3];
		DE_REG(DE_OVL_SR) = x.saved[4];
		DE_REG(DE_PATH_E_COOR) = x.saved[5];
		for (i = 0; i < 8; i++)
			DE_REG(DE_OVL_SCOEF0 + i * 4) = x.saved_coef[i];
		de_apply();
	}
	x.on = 0;
	if (x.reg)
		munmap((void *)x.reg, DE_MAP_SIZE);
	x.reg = NULL;
	if (x.mem) {
		memset(x.mem + x.page_len, 0, x.mem_len - x.page_len);
		munmap(x.mem, x.mem_len);
	}
	x.mem = NULL;
	if (x.apply_fd >= 0)
		close(x.apply_fd);
	if (x.mem_fd >= 0)
		close(x.mem_fd);
	if (x.fb_fd >= 0)
		close(x.fb_fd);
	x.apply_fd = x.mem_fd = x.fb_fd = -1;
}

int x39_video_init(void)
{
	struct fb_fix_screeninfo fix;
	struct fb_var_screeninfo var;
	size_t sdl_page;
	uint32_t ps;
	void *m;
	int i;

	if (!env_int("X39_DE", 1))
		return -1;

	x.fb_fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (x.fb_fd < 0 || ioctl(x.fb_fd, FBIOGET_FSCREENINFO, &fix) < 0 ||
	    ioctl(x.fb_fd, FBIOGET_VSCREENINFO, &var) < 0) {
		LOG("no framebuffer\n");
		goto fail;
	}
	if (var.bits_per_pixel != 16 || !fix.smem_start) {
		LOG("framebuffer is %dbpp, need 16\n", var.bits_per_pixel);
		goto fail;
	}

	x.mem_fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
	if (x.mem_fd < 0) {
		LOG("DE: cannot open /dev/mem\n");
		goto fail;
	}
	m = mmap(NULL, DE_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, x.mem_fd, DE_BASE);
	if (m == MAP_FAILED) {
		LOG("DE: cannot map the registers\n");
		goto fail;
	}
	x.reg = m;
	x.apply_fd = open(DE_APPLY, O_WRONLY | O_CLOEXEC);
	if (x.apply_fd < 0) {
		LOG("DE: cannot open %s (debugfs not mounted?)\n", DE_APPLY);
		goto fail;
	}
	ps = DE_REG(DE_PATH_SIZE);
	x.lcd_w = (int)(ps & 0xffff) + 1;
	x.lcd_h = (int)(ps >> 16) + 1;
	if (x.lcd_w < 64 || x.lcd_h < 64 || x.lcd_w > 4096 || x.lcd_h > 4096) {
		LOG("DE: unexpected panel size %dx%d\n", x.lcd_w, x.lcd_h);
		goto fail;
	}

	x.mem_len = fix.smem_len;
	x.mem = mmap(NULL, x.mem_len, PROT_READ | PROT_WRITE, MAP_SHARED, x.fb_fd, 0);
	if (x.mem == MAP_FAILED) {
		x.mem = NULL;
		LOG("cannot map the framebuffer\n");
		goto fail;
	}

	/* page 0 is SDL's; ours follow, each as large as a whole screen */
	sdl_page = ((size_t)fix.line_length * var.yres + 4095) & ~(size_t)4095;
	x.page_len = sdl_page;
	x.pages = (x.mem_len >= 3 * sdl_page) ? 2 : 1;
	if (x.mem_len < (size_t)(1 + x.pages) * sdl_page) {
		LOG("framebuffer too small (%u bytes)\n", (unsigned)x.mem_len);
		goto fail;
	}
	for (i = 0; i < x.pages; i++) {
		x.phys[i] = (uint32_t)fix.smem_start + (uint32_t)(sdl_page * (i + 1));
		x.virt[i] = x.mem + sdl_page * (i + 1);
		memset(x.virt[i], 0, sdl_page);
	}
	x.cur = 0;
	x.rot = detect_rotation(var.xres, var.yres);

	x.saved[0] = DE_REG(DE_OVL_BA0);
	x.saved[1] = DE_REG(DE_OVL_STR);
	x.saved[2] = DE_REG(DE_OVL_ISIZE);
	x.saved[3] = DE_REG(DE_OVL_OSIZE);
	x.saved[4] = DE_REG(DE_OVL_SR);
	x.saved[5] = DE_REG(DE_PATH_E_COOR);
	for (i = 0; i < 8; i++)
		x.saved_coef[i] = DE_REG(DE_OVL_SCOEF0 + i * 4);
	x.on = 1;

	LOG("fb %dx%d line %d, panel %dx%d, rotation %d, %d pages of %u bytes\n",
	    var.xres, var.yres, fix.line_length, x.lcd_w, x.lcd_h, x.rot * 90,
	    x.pages, (unsigned)x.page_len);
	return 0;

fail:
	x39_close_de();
	return -1;
}

void x39_video_finish(void)
{
	x39_close_de();
}

int x39_video_active(void)
{
	return x.on;
}

/* source of sw x sh pixels, shown with the aspect aw:ah */
void x39_video_set_mode(int sw, int sh, int aw, int ah)
{
	int iw, ih, ow, oh, ox, oy, filter, i;
	int lw, lh; /* panel size as seen by the picture (before rotation) */

	if (!x.on || sw <= 0 || sh <= 0)
		return;
	if (sw == x.sw && sh == x.sh && aw == x.aw && ah == x.ah)
		return;

	/* enhanced resolution (1024x480, 1024x512...) may not fit in a page:
	 * then take every other column, then every other line as well. The
	 * panel shows less than that anyway (640 for 4:3 on 854x480). */
	x.xs = x.ys = 1;
	for (;;) {
		int ew = sw / x.xs, eh = sh / x.ys;

		iw = (x.rot & 1) ? eh : ew;
		ih = (x.rot & 1) ? ew : eh;
		x.stride = (iw * 2 + 63) & ~63;
		if ((size_t)x.stride * ih <= x.page_len)
			break;
		if (x.xs == 1)
			x.xs = 2;
		else if (x.ys == 1)
			x.ys = 2;
		else {
			LOG("mode %dx%d does not fit in a page\n", sw, sh);
			x.sw = 0;
			return;
		}
	}
	x.sw = sw;
	x.sh = sh;
	x.ew = sw / x.xs;
	x.eh = sh / x.ys;
	x.aw = aw;
	x.ah = ah;

	lw = (x.rot & 1) ? x.lcd_h : x.lcd_w;
	lh = (x.rot & 1) ? x.lcd_w : x.lcd_h;
	if (env_int("X39_STRETCH", 0)) {
		ow = lw;
		oh = lh;
	}
	else if (env_int("X39_INTEGER", 0) && lw >= sw && lh >= sh) {
		int k = (lw / sw < lh / sh) ? lw / sw : lh / sh;
		ow = sw * k;
		oh = sh * k;
	}
	else if (lw * ah > lh * aw) {
		oh = lh;
		ow = lh * aw / ah;
	}
	else {
		ow = lw;
		oh = lw * ah / aw;
	}
	if (x.rot & 1) {
		int t = ow;
		ow = oh;
		oh = t;
	}
	ox = (x.lcd_w - ow) / 2;
	oy = (x.lcd_h - oh) / 2;

	filter = env_int("X39_DE_FILTER", (ow % iw == 0 && oh % ih == 0) ? 0 : 2);
	if (filter < 0 || filter > 5)
		filter = 0;

	for (i = 0; i < x.pages; i++)
		memset(x.virt[i], 0, x.page_len);
	for (i = 0; i < 8; i++)
		DE_REG(DE_OVL_SCOEF0 + i * 4) = de_coef[filter][i];
	DE_REG(DE_OVL_BA0) = x.phys[x.cur];
	DE_REG(DE_OVL_STR) = (uint32_t)(x.stride / 8);
	DE_REG(DE_OVL_ISIZE) = ((uint32_t)(iw - 1) & 0xffff) | ((uint32_t)(ih - 1) << 16);
	DE_REG(DE_OVL_OSIZE) = ((uint32_t)(ow - 1) & 0xffff) | ((uint32_t)(oh - 1) << 16);
	DE_REG(DE_OVL_SR) = (((uint32_t)DE_SR_ONE * iw / ow) & 0xffff) |
			    ((((uint32_t)DE_SR_ONE * ih / oh) & 0xffff) << 16);
	DE_REG(DE_PATH_E_COOR) = ((uint32_t)ox & 0xffff) | ((uint32_t)oy << 16);
	de_apply();

	LOG("mode %dx%d (%d:%d) -> source %dx%d%s, output %dx%d at %d,%d, filter %d\n",
	    sw, sh, aw, ah, iw, ih, (x.xs > 1 || x.ys > 1) ? " (decimated)" : "",
	    ow, oh, ox, oy, filter);
}

/* src: RGB565, x.sw x x.sh, stride in pixels */
void x39_video_present(const void *src, int stride)
{
	int target;

	if (!x.on || !src || !x.sw)
		return;
	target = (x.pages > 1) ? (x.cur ^ 1) : x.cur;
	x39_rotate565_dec(src, x.ew, x.eh, stride, x.xs, x.ys, x.rot,
			  x.virt[target], x.stride);
	if (target != x.cur) {
		DE_REG(DE_OVL_BA0) = x.phys[target];
		de_apply();
		x.cur = target;
	}
}
