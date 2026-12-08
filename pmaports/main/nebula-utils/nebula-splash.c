// SPDX-License-Identifier: MIT
/*
 * nebula-splash: the projector's boot animation, a liquid light show seen
 * through a kaleidoscope (oil and coloured water between glass plates, as
 * projected at 1960s concerts, folded into six mirrored wedges).
 *
 * Started by an initramfs hook as soon as the display driver is up, it keeps
 * running across switch_root (nothing in the initramfs stays open) until
 * greetd stops it right before the user session starts (SIGTERM: it fades to
 * black and gives the display back).  It talks to the kernel's DRM interface
 * directly (dumb buffers, page flips), with no library but libc, so it fits in
 * the initramfs as one static binary.
 *
 * The picture is computed at half resolution by two threads at a low
 * priority (boot comes first) and doubled with bilinear filtering; the field
 * is smooth, so nothing is lost.  Every pixel's kaleidoscope coordinates are
 * computed once.
 *
 *   nebula-splash                 run on /dev/dri/card0
 *   nebula-splash --png-test DIR  write a few frames as PPM files (no display)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

#define THREADS		2
#define FPS		30
#define MAX_SECONDS	180	/* nobody stopped us: give the display back */
#define FADE_IN		1.2
#define FADE_OUT	0.45
#define WEDGES		6

/* ---- the light show --------------------------------------------------- */

#define LUT 2048
static float sin_lut[LUT];
static uint32_t palette[1024];

static inline float S(float x)
{
	return sin_lut[(int)(x * (LUT / 6.2831853f)) & (LUT - 1)];
}

/* A vivid cosine palette, cycling through the hues of oil-show dyes. */
static void make_palette(void)
{
	for (int i = 0; i < 1024; i++) {
		float t = i / 1024.0f;
		float r = 0.55f + 0.45f * cosf(6.2831853f * (t + 0.00f));
		float g = 0.50f + 0.50f * cosf(6.2831853f * (t + 0.33f));
		float b = 0.55f + 0.45f * cosf(6.2831853f * (t + 0.67f));
		/* push saturation: a little gamma toward the extremes */
		r = powf(r, 1.6f), g = powf(g, 1.6f), b = powf(b, 1.4f);
		palette[i] = (uint32_t)(r * 255) << 16 | (uint32_t)(g * 255) << 8 | (uint32_t)(b * 255);
	}
	for (int i = 0; i < LUT; i++)
		sin_lut[i] = sinf(i * 6.2831853f / LUT);
}

static int iw, ih;		/* internal (half) resolution */
static float *kx, *ky, *kr;	/* kaleidoscope coordinates per pixel */
static uint32_t *field;		/* rendered internal frame */

static void make_kaleidoscope(void)
{
	float wedge = 3.14159265f / WEDGES;
	float scale = 2.0f / ih;

	kx = malloc(sizeof(float) * iw * ih);
	ky = malloc(sizeof(float) * iw * ih);
	kr = malloc(sizeof(float) * iw * ih);
	for (int y = 0; y < ih; y++)
		for (int x = 0; x < iw; x++) {
			float px = (x - iw / 2.0f) * scale, py = (y - ih / 2.0f) * scale;
			float r = sqrtf(px * px + py * py);
			float a = fmodf(atan2f(py, px) + 6.2831853f, 2 * wedge);

			if (a > wedge)
				a = 2 * wedge - a;	/* mirror: the glass's reflection */
			kx[y * iw + x] = r * cosf(a);
			ky[y * iw + x] = r * sinf(a);
			kr[y * iw + x] = r;
		}
}

static float now_t, fade = 0;

static void render_rows(int y0, int y1)
{
	float t = now_t;
	float rot = t * 0.06f, zoom = 2.1f + 0.5f * S(t * 0.11f);
	float ca = cosf(rot) * zoom, sa = sinf(rot) * zoom;
	float drift_x = 0.6f * S(t * 0.05f), drift_y = 0.6f * S(t * 0.037f + 1);

	for (int y = y0; y < y1; y++) {
		uint32_t *out = field + y * iw;
		const float *ux = kx + y * iw, *uy = ky + y * iw, *ur = kr + y * iw;

		for (int x = 0; x < iw; x++) {
			float px = ux[x] * ca - uy[x] * sa + drift_x;
			float py = ux[x] * sa + uy[x] * ca + drift_y;
			/* two rounds of domain warping: liquid pushing liquid */
			float wx = px + 0.55f * S(1.9f * py + 0.71f * t) + 0.22f * S(3.7f * px - 1.13f * t + 2);
			float wy = py + 0.55f * S(1.7f * px - 0.63f * t + 1) + 0.22f * S(3.1f * py + 0.91f * t + 4);
			float qx = wx + 0.38f * S(2.3f * wy + 0.37f * t);
			float qy = wy + 0.38f * S(2.9f * wx - 0.41f * t + 3);
			float f = S(3.0f * qx + 0.5f * t) + S(3.3f * qy - 0.45f * t) +
				  S(2.1f * (qx + qy) + 0.3f * t);
			/* the dye: hue from the field, slowly cycling outward */
			int h = (int)(f * 230.0f + t * 45.0f - ur[x] * 170.0f +
				      190.0f * S(0.9f * qy - 0.7f * qx + 0.13f * t)) & 1023;
			/* oil: dark veins where a second field crosses zero */
			float e = S(f * 2.3f + 0.8f * t + 1.7f * S(qx * 1.3f - t * 0.2f));
			float br = fabsf(e) * 4.5f;

			if (br > 1)
				br = 1;
			br = br * (1.0f - 0.16f * ur[x] * ur[x]) * fade;	/* vignette, fades */
			if (br < 0)
				br = 0;
			uint32_t c = palette[h];
			int ib = (int)(br * 256);
			out[x] = ((((c >> 16) & 255) * ib >> 8) << 16) | ((((c >> 8) & 255) * ib >> 8) << 8) |
				 ((c & 255) * ib >> 8);
		}
	}
}

/* ---- threads ---------------------------------------------------------- */

static pthread_barrier_t go, done;
static volatile int quit_threads;

static void *worker(void *arg)
{
	long n = (long)arg;

	for (;;) {
		pthread_barrier_wait(&go);
		if (quit_threads)
			return NULL;
		render_rows(ih * n / THREADS, ih * (n + 1) / THREADS);
		pthread_barrier_wait(&done);
	}
}

/* Doubles the internal frame into dst (pitch in bytes), bilinear. */
static void upscale(uint8_t *dst, int pitch, int W, int H)
{
#define AVG(a, b) ((((a) & 0xfefefe) >> 1) + (((b) & 0xfefefe) >> 1))
	for (int y = 0; y < ih; y++) {
		const uint32_t *s = field + y * iw, *sn = field + (y + 1 < ih ? y + 1 : y) * iw;
		uint32_t *d0 = (uint32_t *)(dst + (size_t)(2 * y) * pitch);
		uint32_t *d1 = (uint32_t *)(dst + (size_t)(2 * y + 1) * pitch);
		int last = 2 * y + 1 >= H;

		for (int x = 0; x < iw; x++) {
			uint32_t a = s[x], b = s[x + 1 < iw ? x + 1 : x];
			uint32_t c = sn[x], d = sn[x + 1 < iw ? x + 1 : x];
			uint32_t ab = AVG(a, b), ac = AVG(a, c);

			if (2 * x + 1 < W) {
				d0[2 * x] = a;
				d0[2 * x + 1] = ab;
				if (!last) {
					d1[2 * x] = ac;
					d1[2 * x + 1] = AVG(ab, AVG(c, d));
				}
			}
		}
	}
}

/* ---- DRM -------------------------------------------------------------- */

struct fb {
	uint32_t handle, id, pitch;
	uint64_t size;
	uint8_t *map;
};

static int drm_fd = -1;
static uint32_t crtc_id, conn_id;
static struct drm_mode_modeinfo mode;
static struct fb fbs[2];
static struct drm_mode_crtc saved_crtc;

static int find_display(void)
{
	struct drm_mode_card_res res = { 0 };
	uint32_t conns[16], crtcs[16], encs[16];

	if (ioctl(drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res))
		return -1;
	if (res.count_connectors > 16 || res.count_crtcs > 16 || res.count_encoders > 16)
		return -1;
	res.connector_id_ptr = (uintptr_t)conns;
	res.crtc_id_ptr = (uintptr_t)crtcs;
	res.encoder_id_ptr = (uintptr_t)encs;
	res.count_fbs = 0;
	if (ioctl(drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res))
		return -1;

	for (uint32_t i = 0; i < res.count_connectors; i++) {
		struct drm_mode_get_connector c = { .connector_id = conns[i] };
		struct drm_mode_modeinfo modes[64];
		uint32_t cencs[8];

		if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c))
			continue;
		if (c.connection != 1 || !c.count_modes || c.count_modes > 64 || c.count_encoders > 8)
			continue;
		c.modes_ptr = (uintptr_t)modes;
		c.encoders_ptr = (uintptr_t)cencs;
		c.count_props = 0;
		if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || !c.count_modes)
			continue;
		mode = modes[0];
		for (uint32_t m = 0; m < c.count_modes; m++)
			if (modes[m].type & DRM_MODE_TYPE_PREFERRED) {
				mode = modes[m];
				break;
			}
		conn_id = c.connector_id;
		/* a CRTC the connector's encoder can drive */
		for (uint32_t e = 0; e < c.count_encoders; e++) {
			struct drm_mode_get_encoder enc = { .encoder_id = cencs[e] };

			if (ioctl(drm_fd, DRM_IOCTL_MODE_GETENCODER, &enc))
				continue;
			if (enc.crtc_id) {
				crtc_id = enc.crtc_id;
				return 0;
			}
			for (uint32_t k = 0; k < res.count_crtcs; k++)
				if (enc.possible_crtcs & (1u << k)) {
					crtc_id = crtcs[k];
					return 0;
				}
		}
	}
	return -1;
}

static int make_fb(struct fb *f)
{
	struct drm_mode_create_dumb cd = { .width = mode.hdisplay, .height = mode.vdisplay, .bpp = 32 };
	struct drm_mode_fb_cmd2 fc = { 0 };
	struct drm_mode_map_dumb md = { 0 };

	if (ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd))
		return -1;
	f->handle = cd.handle, f->pitch = cd.pitch, f->size = cd.size;
	fc.width = mode.hdisplay, fc.height = mode.vdisplay;
	fc.pixel_format = 0x34325258;	/* XR24 */
	fc.handles[0] = cd.handle, fc.pitches[0] = cd.pitch;
	if (ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB2, &fc))
		return -1;
	f->id = fc.fb_id;
	md.handle = cd.handle;
	if (ioctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &md))
		return -1;
	f->map = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, md.offset);
	if (f->map == MAP_FAILED)
		return -1;
	memset(f->map, 0, cd.size);
	return 0;
}

static int set_crtc(uint32_t fb_id)
{
	struct drm_mode_crtc c = { .crtc_id = crtc_id, .fb_id = fb_id, .mode_valid = 1,
				   .count_connectors = 1, .set_connectors_ptr = (uintptr_t)&conn_id };

	c.mode = mode;
	return ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &c);
}

/* Waits for the flip's vblank event, at most 100 ms. */
static void wait_flip(void)
{
	struct pollfd p = { .fd = drm_fd, .events = POLLIN };
	char buf[256];

	if (poll(&p, 1, 100) > 0)
		(void)!read(drm_fd, buf, sizeof(buf));
}

/* ---- main ------------------------------------------------------------- */

static volatile sig_atomic_t stop;

static void on_signal(int s)
{
	(void)s;
	stop = 1;
}

static double seconds(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void setup(int W, int H)
{
	pthread_t th[THREADS];

	iw = (W + 1) / 2, ih = (H + 1) / 2;
	make_palette();
	make_kaleidoscope();
	field = calloc((size_t)iw * ih, 4);
	pthread_barrier_init(&go, NULL, THREADS + 1);
	pthread_barrier_init(&done, NULL, THREADS + 1);
	for (long i = 0; i < THREADS; i++)
		pthread_create(&th[i], NULL, worker, (void *)i);
}

static void render(double t)
{
	now_t = (float)t;
	pthread_barrier_wait(&go);
	pthread_barrier_wait(&done);
}

static int png_test(const char *dir)
{
	int W = 1280, H = 720;
	uint8_t *img = malloc((size_t)W * H * 4);

	setup(W, H);
	fade = 1;
	for (int k = 0; k < 6; k++) {
		char path[512];
		FILE *f;

		render(3.0 + k * 7.0);
		upscale(img, W * 4, W, H);
		snprintf(path, sizeof(path), "%s/frame%d.ppm", dir, k);
		f = fopen(path, "wb");
		if (!f)
			return 1;
		fprintf(f, "P6\n%d %d\n255\n", W, H);
		for (int i = 0; i < W * H; i++) {
			uint32_t p = ((uint32_t *)img)[i];
			uint8_t rgb[3] = { p >> 16, p >> 8, p };

			fwrite(rgb, 1, 3, f);
		}
		fclose(f);
	}
	/* how long a frame takes here, for the record */
	double t0 = seconds();
	for (int k = 0; k < 30; k++)
		render(k / 30.0);
	printf("%.1f ms per frame (%d threads, %dx%d internal)\n", (seconds() - t0) / 30 * 1000, THREADS, iw, ih);
	return 0;
}

int main(int argc, char **argv)
{
	int cur = 0;
	double start, stop_at = 0, next;

	if (argc == 3 && !strcmp(argv[1], "--png-test"))
		return png_test(argv[2]);

	/* in the background, out of the way of the boot */
	if (chdir("/"))
		return 1;
	setpriority(PRIO_PROCESS, 0, 10);
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGHUP, SIG_IGN);

	drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (drm_fd < 0 || find_display())
		return 0;	/* no display: nothing to show */
	saved_crtc.crtc_id = crtc_id;
	ioctl(drm_fd, DRM_IOCTL_MODE_GETCRTC, &saved_crtc);
	if (make_fb(&fbs[0]) || make_fb(&fbs[1]) || set_crtc(fbs[0].id))
		return 0;
	setup(mode.hdisplay, mode.vdisplay);

	start = seconds();
	next = start;
	while (1) {
		double t = seconds() - start;

		if (stop && !stop_at)
			stop_at = t;
		if (t > MAX_SECONDS && !stop_at)
			stop_at = t;
		fade = t < FADE_IN ? (float)(t / FADE_IN) : 1.0f;
		if (stop_at) {
			float out = 1.0f - (float)((t - stop_at) / FADE_OUT);

			if (out <= 0)
				break;
			fade *= out;
		}
		render(t);
		cur ^= 1;
		upscale(fbs[cur].map, fbs[cur].pitch, mode.hdisplay, mode.vdisplay);
		struct drm_mode_crtc_page_flip pf = { .crtc_id = crtc_id, .fb_id = fbs[cur].id,
						      .flags = DRM_MODE_PAGE_FLIP_EVENT };
		if (ioctl(drm_fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0)
			wait_flip();
		else
			set_crtc(fbs[cur].id);
		next += 1.0 / FPS;
		double wait = next - seconds();
		if (wait > 0) {
			struct timespec ts = { 0, (long)(wait * 1e9) };

			nanosleep(&ts, NULL);
		} else {
			next = seconds();
		}
	}
	/* black, then hand the display back to whoever comes next */
	memset(fbs[cur].map, 0, fbs[cur].size);
	quit_threads = 1;
	pthread_barrier_wait(&go);
	close(drm_fd);
	return 0;
}
