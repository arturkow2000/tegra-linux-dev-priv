// SPDX-License-Identifier: GPL-2.0-only
/*
 * GBM backend for Mesa's libgbm loader (gbm_backend_abi.h), so that GBM users
 * like kmscube can show what the L4T blobs render. It is built into
 * libnvwsi.so, with the window code it shares its buffers with, and loaded
 * through the tegra_gbm.so shim (GBM_BACKENDS_PATH, GBM_BACKEND=tegra).
 *
 * A GBM surface becomes an EGL window when eglCreateWindowSurface() is given
 * it. The window allocates its buffers through libnvrm as usual, and each is
 * exported once from nvmap as a dma-buf (NVMAP_IOC_SHARE) and imported into
 * the user's DRM device, whose GEM handle its gbm_bo carries. A buffer goes
 * from free to rendering (get_buffers), queued with its render fence
 * (present), locked by the user once rendered (lock_front_buffer) and back to
 * free (release_buffer).
 *
 * Plain buffer objects (gbm_bo_create()) are allocated in nvmap directly,
 * linear, and handed out the same way. They can't be mapped, written or
 * imported (ENOSYS), wlroots doesn't need that. Buffer states and the links
 * between surfaces and windows are under nvwsi_lock.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <drm.h>
#include <gbm.h>

#include "gbm_backend_abi.h"
#include "nvmap_abi.h"
#include "nvwsi.h"

#define DRM_FORMAT_MOD_LINEAR	0ull
#define DRM_FORMAT_MOD_INVALID	0x00ffffffffffffffull

struct nvgbm_device {
	struct gbm_device base;
	int nvmap;		/* our own client, to export buffers */
};

struct nvgbm_bo {
	struct gbm_bo base;
	struct nvwsi_window *win;	/* NULL for plain buffer objects */
	struct nvwsi_buffer *buf;
	__u32 nvmap_handle;	/* in the device's nvmap client */
};

struct nvgbm_surface {
	struct gbm_surface base;
	struct nvwsi_window *win;	/* the EGL window on it, if any */
};

static const struct gbm_core *nvgbm_core;

static struct nvgbm_device *to_device(struct gbm_device *gbm)
{
	return (struct nvgbm_device *)gbm;
}

static struct nvgbm_bo *to_bo(struct gbm_bo *bo)
{
	return (struct nvgbm_bo *)bo;
}

static struct nvgbm_surface *to_surface(struct gbm_surface *surf)
{
	return (struct nvgbm_surface *)surf;
}

/* The formats buffers can be asked for in, see NvWsiGetNativeVisual(). */
static int nvgbm_format_supported(uint32_t format)
{
	format = nvgbm_core->v0.format_canonicalize(format);
	switch (format) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_RGB565:
		return 1;
	default:
		return 0;
	}
}

static void nvgbm_device_destroy(struct gbm_device *gbm)
{
	struct nvgbm_device *dev = to_device(gbm);

	TRACE("(%p)", (void *)gbm);
	nvhook_close(dev->nvmap);
	free(dev);
}

static int nvgbm_is_format_supported(struct gbm_device *gbm, uint32_t format,
				     uint32_t usage)
{
	(void)gbm;
	(void)usage;
	return nvgbm_format_supported(format);
}

/* buffers are linear and single plane */
static int nvgbm_get_format_modifier_plane_count(struct gbm_device *gbm,
						 uint32_t format,
						 uint64_t modifier)
{
	(void)gbm;
	if (!nvgbm_format_supported(format) || modifier != DRM_FORMAT_MOD_LINEAR)
		return -1;
	return 1;
}

static void nvgbm_bo_free(struct nvgbm_device *dev, struct nvgbm_bo *bo);
static int nvgbm_bo_gem(struct nvgbm_device *dev, struct nvgbm_bo *bo);

/* Linear only, like surfaces; LINEAR or INVALID must be among the modifiers. */
static int nvgbm_linear_ok(const uint64_t *modifiers, unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		if (modifiers[i] == DRM_FORMAT_MOD_LINEAR ||
		    modifiers[i] == DRM_FORMAT_MOD_INVALID)
			return 1;
	return !count;
}

static struct gbm_bo *nvgbm_bo_create(struct gbm_device *gbm, uint32_t width,
				      uint32_t height, uint32_t format,
				      uint32_t usage, const uint64_t *modifiers,
				      const unsigned int count)
{
	struct nvgbm_device *dev = to_device(gbm);
	struct nvmap_create_handle create = { 0 };
	struct nvmap_alloc_handle alloc = {
		.heap_mask = NVMAP_HEAP_CARVEOUT_GENERIC,
		.flags = NVMAP_HANDLE_WRITE_COMBINE,
	};
	uint32_t cpp;
	struct nvgbm_bo *bo;

	format = nvgbm_core->v0.format_canonicalize(format);
	TRACE("(%p, %ux%u %.4s, usage %#x, %u modifiers)", (void *)gbm, width,
	      height, (char *)&format, usage, count);
	if (!nvgbm_format_supported(format) || !width || !height ||
	    width > 16384 || height > 16384 || !nvgbm_linear_ok(modifiers, count)) {
		errno = EINVAL;
		return NULL;
	}
	cpp = format == DRM_FORMAT_RGB565 ? 2 : 4;

	bo = calloc(1, sizeof(*bo));
	if (!bo)
		return NULL;
	bo->base.gbm = gbm;
	bo->base.v0.width = width;
	bo->base.v0.height = height;
	bo->base.v0.format = format;
	/* shortcut: 64 byte pitch alignment, enough for the display and the 3D engine so far */
	bo->base.v0.stride = (width * cpp + 63) & ~63u;

	create.size = bo->base.v0.stride * height;
	if (nvhook_ioctl(dev->nvmap, NVMAP_IOC_CREATE, &create))
		goto fail;
	bo->nvmap_handle = create.handle;
	alloc.handle = create.handle;
	if (nvhook_ioctl(dev->nvmap, NVMAP_IOC_ALLOC, &alloc) || nvgbm_bo_gem(dev, bo))
		goto fail;
	return &bo->base;

fail:
	nvgbm_bo_free(dev, bo);
	return NULL;
}

static struct gbm_bo *nvgbm_bo_import(struct gbm_device *gbm, uint32_t type,
				      void *buffer, uint32_t usage)
{
	TRACE("(%p, type %#x, %p, usage %#x) = not supported", (void *)gbm,
	      type, buffer, usage);
	errno = ENOSYS;
	return NULL;
}

static void *nvgbm_bo_map(struct gbm_bo *bo, uint32_t x, uint32_t y,
			  uint32_t width, uint32_t height, uint32_t flags,
			  uint32_t *stride, void **map_data)
{
	(void)bo, (void)x, (void)y, (void)width, (void)height, (void)flags;
	(void)stride, (void)map_data;
	errno = ENOSYS;
	return NULL;
}

static void nvgbm_bo_unmap(struct gbm_bo *bo, void *map_data)
{
	(void)bo, (void)map_data;
}

static int nvgbm_bo_write(struct gbm_bo *bo, const void *buf, size_t count)
{
	(void)bo, (void)buf, (void)count;
	errno = ENOSYS;
	return -1;
}

/* a new dma-buf of the buffer, which the caller owns */
static int nvgbm_bo_get_fd(struct gbm_bo *gbm_bo)
{
	struct nvgbm_device *dev = to_device(gbm_bo->gbm);
	struct nvgbm_bo *bo = to_bo(gbm_bo);
	struct nvmap_create_handle share = { .handle = bo->nvmap_handle };

	if (nvhook_ioctl(dev->nvmap, NVMAP_IOC_SHARE, &share))
		return -1;
	return share.fd;
}

static int nvgbm_bo_get_planes(struct gbm_bo *bo)
{
	(void)bo;
	return 1;
}

static union gbm_bo_handle nvgbm_bo_get_handle(struct gbm_bo *bo, int plane)
{
	union gbm_bo_handle none = { .s32 = -1 };

	return plane ? none : bo->v0.handle;
}

static int nvgbm_bo_get_plane_fd(struct gbm_bo *bo, int plane)
{
	return plane ? -1 : nvgbm_bo_get_fd(bo);
}

static uint32_t nvgbm_bo_get_stride(struct gbm_bo *bo, int plane)
{
	return plane ? 0 : bo->v0.stride;
}

static uint32_t nvgbm_bo_get_offset(struct gbm_bo *bo, int plane)
{
	struct nvwsi_buffer *buf = to_bo(bo)->buf;

	return plane || !buf ? 0 : buf->surf.offset;
}

static uint64_t nvgbm_bo_get_modifier(struct gbm_bo *bo)
{
	(void)bo;
	return DRM_FORMAT_MOD_LINEAR;
}

/*
 * Surface buffers belong to the window and stay. The loader already called
 * the user data destructor, it must not run again.
 */
static void nvgbm_bo_destroy(struct gbm_bo *bo)
{
	TRACE("(%p)%s", (void *)bo, to_bo(bo)->win ? " of a surface, kept" : "");
	bo->v0.user_data = NULL;
	bo->v0.destroy_user_data = NULL;
	if (!to_bo(bo)->win)
		nvgbm_bo_free(to_device(bo->gbm), to_bo(bo));
}

static struct gbm_surface *nvgbm_surface_create(struct gbm_device *gbm,
						uint32_t width, uint32_t height,
						uint32_t format, uint32_t flags,
						const uint64_t *modifiers,
						const unsigned int count)
{
	struct nvgbm_surface *surf;

	TRACE("(%p, %ux%u %.4s, flags %#x, %u modifiers)", (void *)gbm, width,
	      height, (char *)&format, flags, count);
	if (!nvgbm_format_supported(format)) {
		errno = EINVAL;
		return NULL;
	}
	if (!nvgbm_linear_ok(modifiers, count)) {
		errno = EINVAL;
		return NULL;
	}

	surf = calloc(1, sizeof(*surf));
	if (!surf)
		return NULL;

	surf->base.gbm = gbm;
	surf->base.v0.width = width;
	surf->base.v0.height = height;
	surf->base.v0.format = nvgbm_core->v0.format_canonicalize(format);
	surf->base.v0.flags = flags;
	return &surf->base;
}

/* The oldest presented buffer, once rendering into it finished. */
static struct gbm_bo *nvgbm_surface_lock_front_buffer(struct gbm_surface *gbm_surf)
{
	struct nvwsi_buffer *front = NULL;
	struct nvwsi_window *win;
	NvRmDeviceHandle rm;
	int i;

	pthread_mutex_lock(&nvwsi_lock);
	win = to_surface(gbm_surf)->win;
	for (i = 0; win && i < NUM_BUFFERS; i++) {
		struct nvwsi_buffer *buf = &win->buffers[i];

		if (buf->state == BUFFER_QUEUED &&
		    (!front || buf->queued < front->queued))
			front = buf;
	}
	if (!front) {
		pthread_mutex_unlock(&nvwsi_lock);
		TRACE("(%p) nothing presented", (void *)gbm_surf);
		errno = EBUSY;
		return NULL;
	}
	/* the user's from here, the wait doesn't need the lock */
	front->state = BUFFER_LOCKED;
	rm = win->ctx->rm;
	pthread_mutex_unlock(&nvwsi_lock);

	if (front->has_fence && NvRmFenceWait(rm, &front->fence, 0xffffffff))
		fprintf(stderr, "nvwsi: waiting for frame %u failed\n",
			front->queued);
	TRACE("(%p) = %p, frame %u", (void *)gbm_surf, (void *)front->bo,
	      front->queued);
	return &front->bo->base;
}

static void nvgbm_surface_release_buffer(struct gbm_surface *surf,
					 struct gbm_bo *gbm_bo)
{
	struct nvgbm_bo *bo = to_bo(gbm_bo);

	TRACE("(%p, %p)", (void *)surf, (void *)gbm_bo);
	pthread_mutex_lock(&nvwsi_lock);
	if (bo->buf->state == BUFFER_LOCKED)
		bo->buf->state = BUFFER_FREE;
	pthread_mutex_unlock(&nvwsi_lock);
}

static int nvgbm_surface_has_free_buffers(struct gbm_surface *surf)
{
	struct nvwsi_window *win;
	int i, ret = 0;

	pthread_mutex_lock(&nvwsi_lock);
	win = to_surface(surf)->win;
	for (i = 0; win && i < NUM_BUFFERS; i++)
		if (win->buffers[i].state == BUFFER_FREE)
			ret = 1;
	pthread_mutex_unlock(&nvwsi_lock);
	return win ? ret : 1;
}

/* The window stays usable for EGL, as an offscreen one. */
static void nvgbm_surface_destroy(struct gbm_surface *gbm_surf)
{
	struct nvgbm_surface *surf = to_surface(gbm_surf);

	TRACE("(%p)", (void *)gbm_surf);
	pthread_mutex_lock(&nvwsi_lock);
	if (surf->win)
		surf->win->gbm = NULL;
	pthread_mutex_unlock(&nvwsi_lock);
	free(surf);
}

static struct gbm_device *nvgbm_create_device(int fd, uint32_t version)
{
	struct nvgbm_device *dev;

	TRACE("(fd %d, version %u)", fd, version);
	dev = calloc(1, sizeof(*dev));
	if (!dev)
		return NULL;

	dev->nvmap = nvhook_open("/dev/nvmap", O_RDWR | O_CLOEXEC);
	if (dev->nvmap < 0) {
		free(dev);
		return NULL;
	}

	dev->base.v0.backend_version = version;
	dev->base.v0.fd = fd;
	dev->base.v0.name = "nvwsi";
	dev->base.v0.destroy = nvgbm_device_destroy;
	dev->base.v0.is_format_supported = nvgbm_is_format_supported;
	dev->base.v0.get_format_modifier_plane_count =
		nvgbm_get_format_modifier_plane_count;
	dev->base.v0.bo_create = nvgbm_bo_create;
	dev->base.v0.bo_import = nvgbm_bo_import;
	dev->base.v0.bo_map = nvgbm_bo_map;
	dev->base.v0.bo_unmap = nvgbm_bo_unmap;
	dev->base.v0.bo_write = nvgbm_bo_write;
	dev->base.v0.bo_get_fd = nvgbm_bo_get_fd;
	dev->base.v0.bo_get_planes = nvgbm_bo_get_planes;
	dev->base.v0.bo_get_handle = nvgbm_bo_get_handle;
	dev->base.v0.bo_get_plane_fd = nvgbm_bo_get_plane_fd;
	dev->base.v0.bo_get_stride = nvgbm_bo_get_stride;
	dev->base.v0.bo_get_offset = nvgbm_bo_get_offset;
	dev->base.v0.bo_get_modifier = nvgbm_bo_get_modifier;
	dev->base.v0.bo_destroy = nvgbm_bo_destroy;
	dev->base.v0.surface_create = nvgbm_surface_create;
	dev->base.v0.surface_lock_front_buffer = nvgbm_surface_lock_front_buffer;
	dev->base.v0.surface_release_buffer = nvgbm_surface_release_buffer;
	dev->base.v0.surface_has_free_buffers = nvgbm_surface_has_free_buffers;
	dev->base.v0.surface_destroy = nvgbm_surface_destroy;
	return &dev->base;
}

static const struct gbm_backend nvgbm_backend = {
	.v0 = {
		.backend_version = GBM_BACKEND_ABI_VERSION,
		.backend_name = "nvwsi",
		.create_device = nvgbm_create_device,
	},
};

/* called by the tegra_gbm.so shim's gbmint_get_backend() */
EXPORT const struct gbm_backend *nvwsi_gbm_get_backend(const struct gbm_core *core)
{
	nvgbm_core = core;
	return &nvgbm_backend;
}

/*
 * A GBM surface of ours, or NULL. Other native windows (small X11 IDs) are
 * not looked into; anything else must be a gbm_surface.
 */
struct nvgbm_surface *nvgbm_surface_from_native(void *native)
{
	struct gbm_surface *surf = native;

	/* a wl_egl_window starts with its version, too small for a pointer */
	if ((uintptr_t)native < 0x10000 || (uintptr_t)surf->gbm < 0x10000 ||
	    surf->gbm->v0.destroy != nvgbm_device_destroy)
		return NULL;
	return to_surface(surf);
}

void nvgbm_surface_size(struct nvgbm_surface *surf, uint32_t *width,
			uint32_t *height)
{
	*width = surf->base.v0.width;
	*height = surf->base.v0.height;
}

static void nvgbm_bo_free(struct nvgbm_device *dev, struct nvgbm_bo *bo)
{
	struct drm_gem_close close_args = { .handle = bo->base.v0.handle.u32 };

	if (bo->base.v0.destroy_user_data)
		bo->base.v0.destroy_user_data(&bo->base, bo->base.v0.user_data);
	if (close_args.handle)
		ioctl(dev->base.v0.fd, DRM_IOCTL_GEM_CLOSE, &close_args);
	if (bo->nvmap_handle)
		nvhook_ioctl(dev->nvmap, NVMAP_IOC_FREE, (void *)(uintptr_t)bo->nvmap_handle);
	free(bo);
}

/* The GEM handle of the buffer in the user's DRM device, through a dma-buf. */
static int nvgbm_bo_gem(struct nvgbm_device *dev, struct nvgbm_bo *bo)
{
	struct nvmap_create_handle share = { .handle = bo->nvmap_handle };
	struct drm_prime_handle prime = { 0 };
	int err;

	if (nvhook_ioctl(dev->nvmap, NVMAP_IOC_SHARE, &share))
		return -1;
	prime.fd = share.fd;
	err = ioctl(dev->base.v0.fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime);
	close(share.fd);
	if (err)
		return -1;
	bo->base.v0.handle.u32 = prime.handle;
	return 0;
}

/* Exports a window buffer from nvmap into the user's DRM device. */
static struct nvgbm_bo *nvgbm_bo_export(struct nvgbm_device *dev,
					struct nvwsi_window *win,
					struct nvwsi_buffer *buf)
{
	struct nvmap_create_handle ref = { .id = NvRmMemGetId(buf->surf.mem) };
	struct nvgbm_bo *bo;

	bo = calloc(1, sizeof(*bo));
	if (!bo)
		return NULL;
	bo->win = win;
	bo->buf = buf;
	bo->base.gbm = &dev->base;
	bo->base.v0.width = buf->surf.width;
	bo->base.v0.height = buf->surf.height;
	bo->base.v0.stride = buf->surf.pitch;
	bo->base.v0.format = nvwsi_drm_format(buf->surf.color_format);

	/* libnvrm's NvRmMemGetId() made the handle global */
	if (!bo->base.v0.format || nvhook_ioctl(dev->nvmap, NVMAP_IOC_FROM_ID, &ref))
		goto fail;
	bo->nvmap_handle = ref.handle;
	if (nvgbm_bo_gem(dev, bo))
		goto fail;

	TRACE("(%p) buffer %u: nvmap %u, GEM %u, %ux%u %.4s pitch %u",
	      (void *)win, (unsigned int)(buf - win->buffers), ref.handle,
	      bo->base.v0.handle.u32, bo->base.v0.width, bo->base.v0.height,
	      (char *)&bo->base.v0.format, bo->base.v0.stride);
	return bo;

fail:
	fprintf(stderr, "nvwsi: exporting a window buffer failed: %s\n",
		strerror(errno));
	nvgbm_bo_free(dev, bo);
	return NULL;
}

/* Called by NvWsiWindowCreate() once the window has its buffers. */
int nvgbm_window_attach(struct nvgbm_surface *surf, struct nvwsi_window *win)
{
	struct nvgbm_device *dev = to_device(surf->base.gbm);
	int i;

	if (surf->win) {
		fprintf(stderr, "nvwsi: GBM surface %p has a window already\n",
			(void *)surf);
		return -1;
	}

	win->gbm = surf;
	for (i = 0; i < NUM_BUFFERS; i++) {
		win->buffers[i].state = BUFFER_FREE;
		win->buffers[i].bo = nvgbm_bo_export(dev, win, &win->buffers[i]);
		if (!win->buffers[i].bo) {
			nvgbm_window_detach(win);
			return -1;
		}
	}
	surf->win = win;
	return 0;
}

/* Called when the window is destroyed, also on attach errors. */
void nvgbm_window_detach(struct nvwsi_window *win)
{
	struct nvgbm_surface *surf = win->gbm;
	int i;

	for (i = 0; i < NUM_BUFFERS; i++) {
		struct nvgbm_bo *bo = win->buffers[i].bo;

		if (bo)
			nvgbm_bo_free(to_device(bo->base.gbm), bo);
		win->buffers[i].bo = NULL;
	}
	if (surf && surf->win == win)
		surf->win = NULL;
	win->gbm = NULL;
}
