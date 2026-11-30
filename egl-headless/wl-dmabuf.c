// SPDX-License-Identifier: GPL-2.0-only
/*
 * A Wayland client showing CPU-drawn dma-bufs through zwp_linux_dmabuf_v1,
 * to test the compositor's import: a moving gradient in a 256x256 XRGB8888
 * window, double buffered, redrawn on frame callbacks. The buffers are Tegra
 * DRM dumb buffers, or nvmap ones with --nvmap. Ends when the window is
 * closed, printing the frame rate every few seconds.
 *
 * wl-dmabuf [--nvmap] [/dev/dri/cardN], by default the first card there is
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm.h>
#include <drm_mode.h>
#include <wayland-client.h>

#include "linux-dmabuf-v1-client.h"
#include "nvmap_abi.h"
#include "xdg-shell-client.h"

#define W 256
#define H 256
#define DRM_FORMAT_XRGB8888	0x34325258	/* XR24 */

struct buffer {
	struct wl_buffer *wl;
	uint32_t *px;
	uint32_t stride;
	int busy;		/* attached and not released yet */
};

static struct {
	struct wl_compositor *compositor;
	struct xdg_wm_base *wm_base;
	struct zwp_linux_dmabuf_v1 *dmabuf;
	struct wl_surface *surface;
	struct buffer buffers[2];
	int configured, closed;
	int pending;		/* a frame waits for a released buffer */
	unsigned int frame, frames;
	struct timespec since;
} app;

static void registry_global(void *data, struct wl_registry *registry,
			    uint32_t name, const char *interface,
			    uint32_t version)
{
	(void)data;
	if (!strcmp(interface, wl_compositor_interface.name))
		app.compositor = wl_registry_bind(registry, name,
						  &wl_compositor_interface, 1);
	else if (!strcmp(interface, xdg_wm_base_interface.name))
		app.wm_base = wl_registry_bind(registry, name,
					       &xdg_wm_base_interface, 1);
	else if (!strcmp(interface, zwp_linux_dmabuf_v1_interface.name) &&
		 version >= 3)
		app.dmabuf = wl_registry_bind(registry, name,
					      &zwp_linux_dmabuf_v1_interface, 3);
}

static void registry_global_remove(void *data, struct wl_registry *registry,
				   uint32_t name)
{
	(void)data, (void)registry, (void)name;
}

static const struct wl_registry_listener registry_listener = {
	registry_global, registry_global_remove,
};

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base,
			 uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { wm_base_ping };

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface,
				  uint32_t serial)
{
	(void)data;
	xdg_surface_ack_configure(xdg_surface, serial);
	app.configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
	xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel,
			       int32_t width, int32_t height,
			       struct wl_array *states)
{
	(void)data, (void)toplevel, (void)width, (void)height, (void)states;
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
	(void)data, (void)toplevel;
	app.closed = 1;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close,
};

static void redraw(void);

static void buffer_release(void *data, struct wl_buffer *wl)
{
	(void)wl;
	((struct buffer *)data)->busy = 0;
	if (app.pending)
		redraw();
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

/* A Tegra DRM dumb buffer: its dma-buf fd, mapping and stride. */
static int dumb_buffer(int drm, struct buffer *buf)
{
	struct drm_mode_create_dumb dumb = { .width = W, .height = H, .bpp = 32 };
	struct drm_mode_map_dumb map = { 0 };
	struct drm_prime_handle prime = { 0 };

	if (ioctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &dumb))
		return -1;
	map.handle = dumb.handle;
	if (ioctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &map))
		return -1;
	buf->px = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		       drm, map.offset);
	if (buf->px == MAP_FAILED)
		return -1;
	prime.handle = dumb.handle;
	prime.flags = DRM_CLOEXEC | DRM_RDWR;
	if (ioctl(drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime))
		return -1;
	buf->stride = dumb.pitch;
	return prime.fd;
}

/* An nvmap buffer: its dma-buf fd (NVMAP_IOC_SHARE), mapping and stride. */
static int nvmap_buffer(int nvmap, struct buffer *buf)
{
	struct nvmap_create_handle create = { .size = W * 4 * H }, share;
	struct nvmap_alloc_handle alloc = {
		.heap_mask = NVMAP_HEAP_CARVEOUT_GENERIC,
		.flags = NVMAP_HANDLE_WRITE_COMBINE,
	};

	if (ioctl(nvmap, NVMAP_IOC_CREATE, &create))
		return -1;
	alloc.handle = create.handle;
	if (ioctl(nvmap, NVMAP_IOC_ALLOC, &alloc))
		return -1;
	share = (struct nvmap_create_handle){ .handle = create.handle };
	if (ioctl(nvmap, NVMAP_IOC_SHARE, &share))
		return -1;
	/* the dma-buf keeps the memory */
	ioctl(nvmap, NVMAP_IOC_FREE, create.handle);
	buf->px = mmap(NULL, W * 4 * H, PROT_READ | PROT_WRITE, MAP_SHARED,
		       share.fd, 0);
	if (buf->px == MAP_FAILED)
		return -1;
	buf->stride = W * 4;
	return share.fd;
}

static int make_buffer(int drm, int nvmap, struct buffer *buf)
{
	struct zwp_linux_buffer_params_v1 *params;
	int fd = nvmap >= 0 ? nvmap_buffer(nvmap, buf) : dumb_buffer(drm, buf);

	if (fd < 0) {
		perror(nvmap >= 0 ? "nvmap buffer" : "dumb buffer");
		return -1;
	}
	params = zwp_linux_dmabuf_v1_create_params(app.dmabuf);
	/* linear, the modifier's high and low halves */
	zwp_linux_buffer_params_v1_add(params, fd, 0, 0, buf->stride, 0, 0);
	buf->wl = zwp_linux_buffer_params_v1_create_immed(params, W, H,
							  DRM_FORMAT_XRGB8888, 0);
	zwp_linux_buffer_params_v1_destroy(params);
	/* the compositor has its own reference once the request is sent */
	wl_buffer_add_listener(buf->wl, &buffer_listener, buf);
	close(fd);
	return 0;
}

/* A gradient moving with the frame, with a white bar to see tearing. */
static void draw(struct buffer *buf, unsigned int frame)
{
	unsigned int x, y;

	for (y = 0; y < H; y++) {
		uint32_t *row = buf->px + y * buf->stride / 4;

		for (x = 0; x < W; x++)
			row[x] = ((x + frame) & 0xff) << 16 | y << 8 |
				 ((x + y + frame) & 0xff);
		row[(frame * 2) % W] = 0xffffff;
	}
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time);
static const struct wl_callback_listener frame_listener = { frame_done };

/* Draws into a released buffer and commits it, asking for the next frame. */
static void redraw(void)
{
	struct buffer *buf = &app.buffers[app.frame & 1];
	struct timespec now;
	double dt;

	if (buf->busy)
		buf = &app.buffers[!(app.frame & 1)];
	/* the frame callback may come before the release, which then draws */
	app.pending = buf->busy;
	if (buf->busy)
		return;

	draw(buf, app.frame++);
	buf->busy = 1;
	wl_surface_attach(app.surface, buf->wl, 0, 0);
	wl_surface_damage(app.surface, 0, 0, W, H);
	wl_callback_add_listener(wl_surface_frame(app.surface),
				 &frame_listener, NULL);
	wl_surface_commit(app.surface);

	app.frames++;
	clock_gettime(CLOCK_MONOTONIC, &now);
	dt = now.tv_sec - app.since.tv_sec +
	     (now.tv_nsec - app.since.tv_nsec) / 1e9;
	if (dt >= 5) {
		fprintf(stderr, "wl-dmabuf: %.1f frames/s\n", app.frames / dt);
		app.frames = 0;
		app.since = now;
	}
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
	(void)data, (void)time;
	wl_callback_destroy(cb);
	redraw();
}

int main(int argc, char **argv)
{
	static char card_buf[32];
	const char *card = NULL;
	struct wl_display *display;
	struct wl_registry *registry;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;
	int drm = -1, nvmap = -1, use_nvmap = 0, i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--nvmap"))
			use_nvmap = 1;
		else
			card = argv[i];
	}

	display = wl_display_connect(NULL);
	if (!display) {
		fprintf(stderr, "can't connect to the Wayland display\n");
		return 1;
	}
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!app.compositor || !app.wm_base || !app.dmabuf) {
		fprintf(stderr, "no wl_compositor, xdg_wm_base or zwp_linux_dmabuf_v1 v3\n");
		return 1;
	}
	xdg_wm_base_add_listener(app.wm_base, &wm_base_listener, NULL);

	for (i = 0; !card && i < 8; i++) {
		snprintf(card_buf, sizeof(card_buf), "/dev/dri/card%d", i);
		if (!access(card_buf, F_OK))
			card = card_buf;
	}
	if (use_nvmap)
		nvmap = open("/dev/nvmap", O_RDWR | O_CLOEXEC);
	else if (card)
		drm = open(card, O_RDWR | O_CLOEXEC);
	if (nvmap < 0 && drm < 0) {
		perror(use_nvmap ? "/dev/nvmap" : card ? card : "/dev/dri/card*");
		return 1;
	}
	for (i = 0; i < 2; i++)
		if (make_buffer(drm, nvmap, &app.buffers[i]))
			return 1;
	fprintf(stderr, "wl-dmabuf: %s buffers, stride %u\n", use_nvmap ? "nvmap" : "Tegra DRM dumb",
	       app.buffers[0].stride);

	app.surface = wl_compositor_create_surface(app.compositor);
	xdg_surface = xdg_wm_base_get_xdg_surface(app.wm_base, app.surface);
	xdg_surface_add_listener(xdg_surface, &xdg_surface_listener, NULL);
	toplevel = xdg_surface_get_toplevel(xdg_surface);
	xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_title(toplevel, "wl-dmabuf");
	wl_surface_commit(app.surface);
	while (!app.configured && wl_display_dispatch(display) >= 0)
		;

	clock_gettime(CLOCK_MONOTONIC, &app.since);
	redraw();
	/* a failed import kills the connection, which ends this too */
	while (!app.closed && wl_display_dispatch(display) >= 0)
		;
	if (!app.closed)
		fprintf(stderr, "Wayland connection lost: %s\n",
			strerror(wl_display_get_error(display)));

	wl_display_disconnect(display);
	return app.closed ? 0 : 1;
}
