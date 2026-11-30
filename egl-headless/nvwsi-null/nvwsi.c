// SPDX-License-Identifier: GPL-2.0-only
/*
 * Headless replacement for the L4T R16 libnvwsi.so, the window system layer
 * of the NVIDIA libEGL. The original dispatches to a "Null" backend (offscreen
 * windows) and an X11 backend, which claims every native display and fails
 * without the TEGRA-EGL extension of NVIDIA's X driver. This one has no
 * backend at all: displays are left unclaimed, as the original does when no
 * backend wants them, and windows, pixmaps and visuals are refused. That is
 * enough for pbuffers and surfaceless contexts.
 *
 * The interface was reconstructed from the original's disassembly.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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

/* The arguments past the context don't matter when nothing is supported. */
EXPORT NvError NvWsiWindowCreate(struct nvwsi_context *ctx)
{
	TRACE("(%p) = not supported", (void *)ctx);
	return NV_NOT_SUPPORTED;
}

EXPORT NvError NvWsiPixmapCreate(struct nvwsi_context *ctx)
{
	TRACE("(%p) = not supported", (void *)ctx);
	return NV_NOT_SUPPORTED;
}

EXPORT NvError NvWsiGetNativeVisual(struct nvwsi_context *ctx)
{
	TRACE("(%p) = not supported", (void *)ctx);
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
