/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * dma-buf pixmaps, shared by the EGL proxy and the headless libnvwsi. The
 * proxy turns eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) into the blob's
 * eglCreateImageKHR(EGL_NATIVE_PIXMAP_KHR) of such a pixmap, which libnvwsi's
 * NvWsiPixmapCreate() imports into nvmap. The pixmap is only read during that
 * call.
 */
#ifndef NVWSI_DMABUF_H
#define NVWSI_DMABUF_H

#include <stdint.h>

#define NVWSI_DMABUF_PIXMAP_MAGIC	0x4e56444du	/* "NVDM" */

struct nvwsi_dmabuf_pixmap {
	uint32_t magic;
	int32_t fd;
	uint32_t width;
	uint32_t height;
	uint32_t drm_format;
	uint32_t pitch;
	uint32_t offset;
};

#define NVWSI_FOURCC(a, b, c, d) \
	((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

/*
 * The single plane, linear DRM formats the blob can render and sample, with
 * their NVIDIA colour formats. ARGB/XRGB are B, G, R, A in memory, ABGR/XBGR
 * R, G, B, A.
 */
static const struct {
	uint32_t drm_format;
	uint32_t color_format;
} nvwsi_dmabuf_formats[] = {
	{ NVWSI_FOURCC('A', 'R', '2', '4'), 0x2010d114 },
	{ NVWSI_FOURCC('X', 'R', '2', '4'), 0x201ad114 },
	{ NVWSI_FOURCC('A', 'B', '2', '4'), 0x20105314 },
	{ NVWSI_FOURCC('X', 'B', '2', '4'), 0x201a5314 },
	{ NVWSI_FOURCC('R', 'G', '1', '6'), 0x101a880a },
};

#define NVWSI_DMABUF_NUM_FORMATS \
	(sizeof(nvwsi_dmabuf_formats) / sizeof(nvwsi_dmabuf_formats[0]))

static inline uint32_t nvwsi_dmabuf_color_format(uint32_t drm_format)
{
	unsigned int i;

	for (i = 0; i < NVWSI_DMABUF_NUM_FORMATS; i++)
		if (nvwsi_dmabuf_formats[i].drm_format == drm_format)
			return nvwsi_dmabuf_formats[i].color_format;
	return 0;
}

#endif
