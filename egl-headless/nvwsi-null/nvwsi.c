// SPDX-License-Identifier: GPL-2.0-only
/*
 * Headless replacement for the L4T R16 libnvwsi.so, the window system layer
 * of the NVIDIA libEGL. The original dispatches to a "Null" backend (offscreen
 * windows) and an X11 backend, which claims every native display and fails
 * without the TEGRA-EGL extension of NVIDIA's X driver. This one has no X:
 * displays are left unclaimed, as the original does when no backend wants
 * them, pixmaps and visuals are refused, and windows are offscreen ones like
 * the original Null backend's, with a small swap chain.
 *
 * The interface was reconstructed from the original's disassembly, see
 * WSI.md.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))

/* NVWSI_DEBUG=1 traces every call to stderr */
#define TRACE(fmt, ...) do {						\
	if (getenv("NVWSI_DEBUG"))					\
		fprintf(stderr, "nvwsi: %s" fmt "\n", __func__,	\
			##__VA_ARGS__);					\
} while (0)

/* NvError values the original returns */
#define NV_SUCCESS		0
#define NV_NOT_SUPPORTED	2
#define NV_INSUFFICIENT_MEMORY	6

typedef uint32_t NvError;
typedef void *NvRmDeviceHandle;
typedef void *NvRmMemHandle;

typedef struct {
	uint32_t syncpt_id;
	uint32_t value;
} NvRmFence;

typedef struct {
	uint32_t width;
	uint32_t height;
	uint32_t color_format;
	uint32_t layout;
	uint32_t pitch;
	NvRmMemHandle mem;
	uint32_t offset;
	void *base;
} NvRmSurface;

/* fences on it are already reached, libEGL passes them after a glFinish() */
#define NV_RM_INVALID_SYNCPT		0xffffffffu

#define NV_RM_SURFACE_LAYOUT_PITCH	1
#define NVOS_MEM_READ			1

/* libnvrm and libnvrm_graphics */
void NvRmSurfaceComputePitch(NvRmDeviceHandle rm, uint32_t flags,
			     NvRmSurface *surf);
uint32_t NvRmSurfaceComputeSize(NvRmSurface *surf);
uint32_t NvRmSurfaceComputeAlignment(NvRmDeviceHandle rm, NvRmSurface *surf);
NvError NvRmMemHandleCreate(NvRmDeviceHandle rm, NvRmMemHandle *mem,
			    uint32_t size);
NvError NvRmMemAlloc(NvRmMemHandle mem, const void *heaps, uint32_t num_heaps,
		     uint32_t align, uint32_t coherency);
void NvRmMemHandleFree(NvRmMemHandle mem);
NvError NvRmMemMap(NvRmMemHandle mem, uint32_t offset, uint32_t size,
		   uint32_t flags, void **ptr);
void NvRmMemUnmap(NvRmMemHandle mem, void *ptr, uint32_t size);
NvError NvRmFenceWait(NvRmDeviceHandle rm, const NvRmFence *fence,
		      uint32_t timeout);

/*
 * Only what the exported functions read back; libEGL treats the context as
 * opaque. The original's is 0x68 bytes.
 */
struct nvwsi_context {
	void *rm;
	int display_refs;
	void *callbacks[4];
};

struct nvwsi_display_caps {
	uint32_t a;
	uint32_t b;
	uint8_t c;
};

EXPORT NvError NvWsiContextCreate(struct nvwsi_context **out, void *rm)
{
	struct nvwsi_context *ctx = calloc(1, sizeof(*ctx));

	if (!ctx)
		return NV_INSUFFICIENT_MEMORY;

	ctx->rm = rm;
	*out = ctx;
	TRACE("(rm %p) = %p", rm, (void *)ctx);
	return NV_SUCCESS;
}

EXPORT void NvWsiContextDestroy(struct nvwsi_context *ctx)
{
	TRACE("(%p)", (void *)ctx);
	free(ctx);
}

EXPORT NvError NvWsiNativeDisplayRef(struct nvwsi_context *ctx, void *native)
{
	ctx->display_refs++;
	TRACE("(%p, native %p) refs %d", (void *)ctx, native, ctx->display_refs);
	return NV_SUCCESS;
}

EXPORT void NvWsiNativeDisplayUnref(struct nvwsi_context *ctx)
{
	ctx->display_refs--;
	TRACE("(%p) refs %d", (void *)ctx, ctx->display_refs);
}

/* no backend claimed the display */
EXPORT void *NvWsiGetNativeDisplay(struct nvwsi_context *ctx)
{
	TRACE("(%p)", (void *)ctx);
	return NULL;
}

/* the defaults the original sets before asking the backends */
EXPORT void NvWsiGetDisplayCaps(struct nvwsi_context *ctx,
				struct nvwsi_display_caps *caps)
{
	TRACE("(%p, %p)", (void *)ctx, (void *)caps);
	caps->a = 0;
	caps->b = 1;
	caps->c = 0;
}

/*
 * Offscreen windows, named like the Null backend's: 0xC0000000 | width << 14 |
 * height.
 */
#define OFFSCREEN_TAG(native)		((uintptr_t)(native) >> 28)
#define OFFSCREEN_WIDTH(native)		(((uintptr_t)(native) >> 14) & 0x3fff)
#define OFFSCREEN_HEIGHT(native)	((uintptr_t)(native) & 0x3fff)

#define NUM_BUFFERS 3

struct nvwsi_buffer {
	NvRmSurface surf;
	NvRmFence fence;		/* rendering into it finished */
	int has_fence;
};

/*
 * The window object libEGL calls through. Only the members up to fn30 are
 * the interface, at the offsets checked below.
 */
struct nvwsi_window {
	void (*destroy)(struct nvwsi_window *win);
	void *unused[5];
	uint32_t flags;
	NvError (*get_buffers)(struct nvwsi_window *win, NvRmSurface *color,
			       NvRmSurface *aux1, NvRmSurface *aux2, uint8_t a,
			       NvRmFence *fences, uint32_t *num_fences,
			       uint8_t *b);
	NvError (*present)(struct nvwsi_window *win, const NvRmFence *done,
			   uint32_t c, uint8_t d, uint8_t e);
	void *fn24;
	NvError (*fn28)(struct nvwsi_window *win, void *out);
	void *fn2c;
	void *fn30;

	struct nvwsi_context *ctx;
	struct nvwsi_buffer buffers[NUM_BUFFERS];
	unsigned int back;		/* buffer handed out for rendering */
	unsigned int frame;
};

_Static_assert(offsetof(struct nvwsi_window, flags) == 0x18, "flags");
_Static_assert(offsetof(struct nvwsi_window, get_buffers) == 0x1c, "get");
_Static_assert(offsetof(struct nvwsi_window, present) == 0x20, "present");
_Static_assert(offsetof(struct nvwsi_window, fn28) == 0x28, "fn28");

static void window_destroy(struct nvwsi_window *win)
{
	int i;

	TRACE("(%p)", (void *)win);
	for (i = 0; i < NUM_BUFFERS; i++)
		if (win->buffers[i].surf.mem)
			NvRmMemHandleFree(win->buffers[i].surf.mem);
	free(win);
}

/*
 * Hands out the back buffer, with the fence of its last rendering, which the
 * consumer of the presented frame would extend to its own release.
 */
static NvError window_get_buffers(struct nvwsi_window *win, NvRmSurface *color,
				  NvRmSurface *aux1, NvRmSurface *aux2,
				  uint8_t a, NvRmFence *fences,
				  uint32_t *num_fences, uint8_t *b)
{
	struct nvwsi_buffer *buf = &win->buffers[win->back];

	TRACE("(%p, a %u) buffer %u", (void *)win, a, win->back);
	*color = buf->surf;
	memset(aux1, 0, sizeof(*aux1));
	memset(aux2, 0, sizeof(*aux2));
	*num_fences = 0;
	if (buf->has_fence) {
		fences[0] = buf->fence;
		*num_fences = 1;
	}
	if (b)
		*b = 0;
	return NV_SUCCESS;
}

/* NVWSI_DUMP=<dir> writes every presented frame there, as a PPM. */
static void window_dump(struct nvwsi_window *win, struct nvwsi_buffer *buf,
			const char *dir)
{
	NvRmSurface *surf = &buf->surf;
	uint32_t size = surf->pitch * surf->height;
	unsigned char *px;
	char path[256];
	uint32_t x, y;
	FILE *f;

	/* only 32 bpp RGBA-ordered formats are dumped faithfully */
	if ((buf->has_fence &&
	     NvRmFenceWait(win->ctx->rm, &buf->fence, 0xffffffff)) ||
	    NvRmMemMap(surf->mem, surf->offset, size, NVOS_MEM_READ,
		       (void **)&px)) {
		fprintf(stderr, "nvwsi: can't dump frame %u\n", win->frame);
		return;
	}

	snprintf(path, sizeof(path), "%s/frame%03u.ppm", dir, win->frame);
	f = fopen(path, "wb");
	if (f) {
		fprintf(f, "P6\n%u %u\n255\n", surf->width, surf->height);
		for (y = 0; y < surf->height; y++)
			for (x = 0; x < surf->width; x++)
				fwrite(px + y * surf->pitch + x * 4, 1, 3, f);
		fclose(f);
	}
	NvRmMemUnmap(surf->mem, px, size);
}

/* Takes the back buffer, rendering into it finishes at done. */
static NvError window_present(struct nvwsi_window *win, const NvRmFence *done,
			      uint32_t c, uint8_t d, uint8_t e)
{
	struct nvwsi_buffer *buf = &win->buffers[win->back];
	const char *dump = getenv("NVWSI_DUMP");

	TRACE("(%p, fence %u:%u, c %u d %u e %u) buffer %u frame %u",
	      (void *)win, done ? done->syncpt_id : 0, done ? done->value : 0,
	      c, d, e, win->back, win->frame);
	buf->has_fence = done && done->syncpt_id != NV_RM_INVALID_SYNCPT;
	if (buf->has_fence)
		buf->fence = *done;
	if (dump)
		window_dump(win, buf, dump);

	win->back = (win->back + 1) % NUM_BUFFERS;
	win->frame++;
	return NV_SUCCESS;
}

/* only called for surfaces with NVIDIA's scaling configuration */
static NvError window_fn28(struct nvwsi_window *win, void *out)
{
	TRACE("(%p, %p)", (void *)win, out);
	return NV_NOT_SUPPORTED;
}

static NvError window_alloc_buffer(struct nvwsi_window *win, NvRmSurface *surf,
				   uint32_t width, uint32_t height,
				   uint32_t color_format)
{
	NvRmDeviceHandle rm = win->ctx->rm;
	uint32_t size, align;
	NvError err;

	memset(surf, 0, sizeof(*surf));
	surf->width = width;
	surf->height = height;
	surf->color_format = color_format;
	surf->layout = NV_RM_SURFACE_LAYOUT_PITCH;
	NvRmSurfaceComputePitch(rm, 0, surf);
	size = NvRmSurfaceComputeSize(surf);
	align = NvRmSurfaceComputeAlignment(rm, surf);
	if (!size)
		return NV_INSUFFICIENT_MEMORY;

	err = NvRmMemHandleCreate(rm, &surf->mem, size);
	if (err)
		return err;
	err = NvRmMemAlloc(surf->mem, NULL, 0, align, 0);
	if (err) {
		NvRmMemHandleFree(surf->mem);
		surf->mem = NULL;
	}
	return err;
}

EXPORT NvError NvWsiWindowCreate(struct nvwsi_context *ctx, void *native,
				 uint32_t color_format, uint8_t flag,
				 uint32_t extra, struct nvwsi_window **out)
{
	uint32_t width = OFFSCREEN_WIDTH(native);
	uint32_t height = OFFSCREEN_HEIGHT(native);
	struct nvwsi_window *win;
	NvError err;
	int i;

	TRACE("(%p, native %p, format %#x, flag %u, extra %#x)", (void *)ctx,
	      native, color_format, flag, extra);
	if (OFFSCREEN_TAG(native) != 0xc || !width || !height)
		return NV_NOT_SUPPORTED;

	win = calloc(1, sizeof(*win));
	if (!win)
		return NV_INSUFFICIENT_MEMORY;

	win->destroy = window_destroy;
	win->flags = 1;			/* as the Null backend's */
	win->get_buffers = window_get_buffers;
	win->present = window_present;
	win->fn28 = window_fn28;
	win->ctx = ctx;

	for (i = 0; i < NUM_BUFFERS; i++) {
		err = window_alloc_buffer(win, &win->buffers[i].surf, width,
					  height, color_format);
		if (err) {
			window_destroy(win);
			return err;
		}
	}

	TRACE(" = %p, %ux%u pitch %u", (void *)win, width, height,
	      win->buffers[0].surf.pitch);
	*out = win;
	return NV_SUCCESS;
}

EXPORT NvError NvWsiPixmapCreate(struct nvwsi_context *ctx)
{
	TRACE("(%p) = not supported", (void *)ctx);
	return NV_NOT_SUPPORTED;
}

/* DRM/GBM fourccs */
#define FOURCC(a, b, c, d) \
	((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define DRM_FORMAT_XRGB8888	FOURCC('X', 'R', '2', '4')
#define DRM_FORMAT_ARGB8888	FOURCC('A', 'R', '2', '4')
#define DRM_FORMAT_XBGR8888	FOURCC('X', 'B', '2', '4')
#define DRM_FORMAT_ABGR8888	FOURCC('A', 'B', '2', '4')
#define DRM_FORMAT_RGB565	FOURCC('R', 'G', '1', '6')

/*
 * The colour formats of the EGL configs. Both 32 bpp ones are R, G, B, A in
 * memory, DRM's ABGR8888, but apps ask for XRGB8888 (kmscube hardcodes it),
 * so they are offered under both names: libEGL duplicates a config whose
 * alternative visual differs. libgbm reports the real layout of the buffers,
 * so that the framebuffers get the right format.
 */
static const struct {
	uint32_t color_format;
	uint32_t visual;
	uint32_t alt_visual;
} nvwsi_visuals[] = {
	{ 0x201a5314, DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888 }, /* RGBX */
	{ 0x20105314, DRM_FORMAT_ARGB8888, DRM_FORMAT_ABGR8888 }, /* RGBA */
	{ 0x101a880a, DRM_FORMAT_RGB565, DRM_FORMAT_RGB565 },
};

/*
 * Called for each window capable config; sets its EGL_NATIVE_VISUAL_ID and,
 * if alt_visual_id differs, a copy of it with that visual. The visual type is
 * left at EGL_NONE.
 */
EXPORT NvError NvWsiGetNativeVisual(struct nvwsi_context *ctx,
				    uint32_t color_format, int32_t *visual_type,
				    int32_t *visual_id, int32_t *alt_visual_id)
{
	unsigned int i;

	(void)visual_type;
	for (i = 0; i < sizeof(nvwsi_visuals) / sizeof(nvwsi_visuals[0]); i++) {
		if (nvwsi_visuals[i].color_format != color_format)
			continue;
		*visual_id = nvwsi_visuals[i].visual;
		*alt_visual_id = nvwsi_visuals[i].alt_visual;
		TRACE("(%p, format %#x) = %.4s, %.4s", (void *)ctx,
		      color_format, (char *)visual_id, (char *)alt_visual_id);
		return NV_SUCCESS;
	}

	TRACE("(%p, format %#x) = not supported", (void *)ctx, color_format);
	return NV_NOT_SUPPORTED;
}

EXPORT NvError NvWsiFreeResources(struct nvwsi_context *ctx)
{
	TRACE("(%p)", (void *)ctx);
	return NV_SUCCESS;
}

EXPORT int NvWsiGetDeviceIndex(void)
{
	TRACE("()");
	return 0;
}

EXPORT void NvWsiSetCallbacks(struct nvwsi_context *ctx, void *a, void *b,
			      void *c, void *d)
{
	ctx->callbacks[0] = a;
	ctx->callbacks[1] = b;
	ctx->callbacks[2] = c;
	ctx->callbacks[3] = d;
	TRACE("(%p, %p, %p, %p, %p)", (void *)ctx, a, b, c, d);
}
