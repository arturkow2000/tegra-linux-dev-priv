// SPDX-License-Identifier: GPL-2.0-only
/*
 * Scans out an nvmap buffer: allocates it in /dev/nvmap, fills it with colour
 * bars over a gradient, exports it with NVMAP_IOC_SHARE, imports it into the
 * DRM device and shows it on the first connected connector for a few
 * seconds. Needs to be DRM master, so run it in a session of its own.
 *
 * scanout_test [/dev/dri/cardN] [seconds]. Built with nolibc, see the
 * nvhost-scanout recipe in the justfile.
 */

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#include "../nvmap_abi.h"

#define MAX_IDS 16

static __u64 ptr(void *p)
{
	return (unsigned long)p;
}

static int fail(const char *what)
{
	printf("FAIL %s: %d\n", what, errno);
	return 1;
}

/* Finds a connected connector, its preferred mode and a CRTC for it. */
static int find_output(int drm, __u32 *conn_id, __u32 *crtc_id,
		       struct drm_mode_modeinfo *mode)
{
	__u32 conns[MAX_IDS], crtcs[MAX_IDS], encs[MAX_IDS];
	struct drm_mode_modeinfo modes[32];
	struct drm_mode_card_res res = { 0 };
	unsigned int i, j;

	if (ioctl(drm, DRM_IOCTL_MODE_GETRESOURCES, &res))
		return fail("GETRESOURCES");
	if (res.count_connectors > MAX_IDS || res.count_crtcs > MAX_IDS)
		return fail("too many connectors or CRTCs");
	res.connector_id_ptr = ptr(conns);
	res.crtc_id_ptr = ptr(crtcs);
	res.count_fbs = 0;
	res.count_encoders = 0;
	if (ioctl(drm, DRM_IOCTL_MODE_GETRESOURCES, &res))
		return fail("GETRESOURCES");

	for (i = 0; i < res.count_connectors; i++) {
		struct drm_mode_get_connector conn = { .connector_id = conns[i] };
		struct drm_mode_get_encoder enc = { 0 };

		if (ioctl(drm, DRM_IOCTL_MODE_GETCONNECTOR, &conn))
			return fail("GETCONNECTOR");
		if (conn.connection != 1 || !conn.count_modes)
			continue;
		if (conn.count_modes > 32)
			conn.count_modes = 32;
		if (conn.count_encoders > MAX_IDS)
			conn.count_encoders = MAX_IDS;
		conn.modes_ptr = ptr(modes);
		conn.encoders_ptr = ptr(encs);
		conn.count_props = 0;
		if (ioctl(drm, DRM_IOCTL_MODE_GETCONNECTOR, &conn))
			return fail("GETCONNECTOR");

		*mode = modes[0];
		for (j = 0; j < conn.count_modes; j++)
			if (modes[j].type & DRM_MODE_TYPE_PREFERRED)
				*mode = modes[j];

		/* the current CRTC, or the first the encoder can use */
		enc.encoder_id = conn.encoder_id ? conn.encoder_id : encs[0];
		if (ioctl(drm, DRM_IOCTL_MODE_GETENCODER, &enc))
			return fail("GETENCODER");
		*crtc_id = enc.crtc_id;
		for (j = 0; !*crtc_id && j < res.count_crtcs; j++)
			if (enc.possible_crtcs & (1u << j))
				*crtc_id = crtcs[j];

		*conn_id = conns[i];
		return *crtc_id ? 0 : fail("no CRTC");
	}

	errno = ENODEV;
	return fail("no connected connector");
}

/* ARMv7-A has no divide instruction and nolibc no libgcc helper for it */
static __u32 udiv(__u32 n, __u32 d)
{
	__u32 q = 0;
	int i;

	for (i = 31; i >= 0; i--) {
		if ((n >> i) >= d) {
			n -= d << i;
			q |= 1u << i;
		}
	}
	return q;
}

/* Eight colour bars on the top half, a grey gradient on the bottom one. */
static void fill(__u32 *px, unsigned int width, unsigned int height)
{
	static const __u32 bars[8] = {
		0xffffff, 0xffff00, 0x00ffff, 0x00ff00,
		0xff00ff, 0xff0000, 0x0000ff, 0x000000,
	};
	unsigned int x, y;

	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			__u32 grey = udiv(x * 255, width - 1);

			px[y * width + x] = y < height / 2 ?
				bars[udiv(x * 8, width)] :
				grey << 16 | grey << 8 | grey;
		}
	}
}

int main(int argc, char **argv)
{
	const char *card = argc > 1 ? argv[1] : "/dev/dri/card0";
	unsigned int seconds = argc > 2 ? atoi(argv[2]) : 5;
	struct drm_mode_modeinfo mode;
	struct drm_prime_handle prime = { 0 };
	struct drm_mode_fb_cmd2 fb = { 0 };
	struct drm_mode_crtc crtc = { 0 };
	struct nvmap_create_handle create = { 0 }, share = { 0 };
	struct nvmap_alloc_handle alloc = {
		.heap_mask = NVMAP_HEAP_CARVEOUT_GENERIC,
		.flags = NVMAP_HANDLE_WRITE_COMBINE,
	};
	struct nvmap_map_caller map;
	__u32 conn_id = 0, crtc_id = 0, size, pitch;
	int nvmap, drm;
	void *px;

	drm = open(card, O_RDWR | O_CLOEXEC);
	if (drm < 0)
		return fail(card);
	if (find_output(drm, &conn_id, &crtc_id, &mode))
		return 1;
	printf("connector %u, CRTC %u, mode %s %ux%u\n", conn_id, crtc_id,
	       mode.name, mode.hdisplay, mode.vdisplay);

	pitch = mode.hdisplay * 4;
	size = pitch * mode.vdisplay;

	nvmap = open("/dev/nvmap", O_RDWR | O_CLOEXEC);
	if (nvmap < 0)
		return fail("/dev/nvmap");
	create.size = size;
	if (ioctl(nvmap, NVMAP_IOC_CREATE, &create))
		return fail("NVMAP_IOC_CREATE");
	alloc.handle = create.handle;
	if (ioctl(nvmap, NVMAP_IOC_ALLOC, &alloc))
		return fail("NVMAP_IOC_ALLOC");

	px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, nvmap, 0);
	if (px == MAP_FAILED)
		return fail("mmap");
	map = (struct nvmap_map_caller){
		.handle = create.handle, .length = size,
		.addr = (__u32)(unsigned long)px,
	};
	if (ioctl(nvmap, NVMAP_IOC_MMAP, &map))
		return fail("NVMAP_IOC_MMAP");
	fill(px, mode.hdisplay, mode.vdisplay);

	share.handle = create.handle;
	if (ioctl(nvmap, NVMAP_IOC_SHARE, &share))
		return fail("NVMAP_IOC_SHARE");

	prime.fd = share.fd;
	if (ioctl(drm, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime))
		return fail("PRIME_FD_TO_HANDLE");

	fb.width = mode.hdisplay;
	fb.height = mode.vdisplay;
	fb.pixel_format = DRM_FORMAT_XRGB8888;
	fb.handles[0] = prime.handle;
	fb.pitches[0] = pitch;
	if (ioctl(drm, DRM_IOCTL_MODE_ADDFB2, &fb))
		return fail("ADDFB2");

	crtc.crtc_id = crtc_id;
	crtc.fb_id = fb.fb_id;
	crtc.set_connectors_ptr = ptr(&conn_id);
	crtc.count_connectors = 1;
	crtc.mode = mode;
	crtc.mode_valid = 1;
	if (ioctl(drm, DRM_IOCTL_MODE_SETCRTC, &crtc))
		return fail("SETCRTC");

	printf("showing nvmap handle %u (dma-buf fd %d, GEM handle %u, FB %u) for %u s\n",
	       create.handle, share.fd, prime.handle, fb.fb_id, seconds);
	sleep(seconds);
	printf("PASS\n");

	/* closing the DRM fd removes the FB and turns the CRTC off */
	return 0;
}
