// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exercises dma-buf import into nvmap (NVMAP_IOC_FROM_FD): of nvmap's own
 * exports, which give back the exported handle, and of a Tegra DRM dumb
 * buffer, which becomes a new handle sharing its memory.
 *
 * dmabuf_test [/dev/dri/cardN]. Built with nolibc, see the nvhost-test recipe
 * in the justfile.
 */

#include <drm/drm.h>
#include <drm/drm_mode.h>

#include "../nvmap_abi.h"

static int failures;

#define CHECK(cond) do {						\
	if (!(cond)) {							\
		printf("FAIL %s:%d: %s (errno %d)\n", __FILE__, __LINE__,\
		       #cond, errno);					\
		failures++;						\
	}								\
} while (0)

#define SIZE	65536u

static int nvmap_rw(int fd, unsigned long cmd, __u32 handle, __u32 offset,
		    void *buf, __u32 len)
{
	struct nvmap_rw_handle rw = {
		.addr = (__u32)(unsigned long)buf, .handle = handle,
		.offset = offset, .elem_size = len, .hmem_stride = len,
		.user_stride = len, .count = 1,
	};

	return ioctl(fd, cmd, &rw);
}

/* Our own export comes back as the handle it was exported from. */
static void own(int fd1, int fd2)
{
	struct nvmap_create_handle create = { .size = SIZE }, share, imp;
	struct nvmap_alloc_handle alloc = {
		.heap_mask = NVMAP_HEAP_CARVEOUT_GENERIC,
		.flags = NVMAP_HANDLE_WRITE_COMBINE,
	};
	unsigned char out[16] = "nvmap dma-buf!", in[16] = { 0 };

	CHECK(ioctl(fd1, NVMAP_IOC_CREATE, &create) == 0);
	alloc.handle = create.handle;
	CHECK(ioctl(fd1, NVMAP_IOC_ALLOC, &alloc) == 0);
	CHECK(nvmap_rw(fd1, NVMAP_IOC_WRITE, create.handle, 4096, out, 16) == 0);

	share = (struct nvmap_create_handle){ .handle = create.handle };
	CHECK(ioctl(fd1, NVMAP_IOC_SHARE, &share) == 0);

	/* into another client, without the ID being global */
	imp = (struct nvmap_create_handle){ .fd = share.fd };
	CHECK(ioctl(fd2, NVMAP_IOC_FROM_FD, &imp) == 0);
	CHECK(imp.handle == create.handle);
	CHECK(nvmap_rw(fd2, NVMAP_IOC_READ, imp.handle, 4096, in, 16) == 0);
	CHECK(memcmp(in, out, 16) == 0);

	/* the import keeps the memory after the owner frees it */
	CHECK(ioctl(fd1, NVMAP_IOC_FREE, create.handle) == 0);
	close(share.fd);
	CHECK(nvmap_rw(fd2, NVMAP_IOC_READ, imp.handle, 4096, in, 16) == 0);
	CHECK(memcmp(in, out, 16) == 0);
	CHECK(ioctl(fd2, NVMAP_IOC_FREE, imp.handle) == 0);
	printf("own export: done\n");
}

/* A Tegra DRM dumb buffer becomes an nvmap handle sharing its memory. */
static void foreign(int nvmap, const char *card)
{
	struct drm_mode_create_dumb dumb = { .width = 128, .height = 128, .bpp = 32 };
	struct drm_mode_map_dumb map_dumb = { 0 };
	struct drm_mode_destroy_dumb destroy = { 0 };
	struct drm_prime_handle prime = { 0 };
	struct nvmap_create_handle imp = { 0 }, share;
	struct nvmap_handle_param param;
	struct nvmap_map_caller map;
	unsigned char in[16], out[16] = "written by nvmap";
	unsigned char *drm_px, *nv_px;
	unsigned int i;
	int drm;

	drm = open(card, O_RDWR | O_CLOEXEC);
	CHECK(drm >= 0);
	if (drm < 0)
		return;
	CHECK(ioctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0);
	map_dumb.handle = dumb.handle;
	CHECK(ioctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &map_dumb) == 0);
	drm_px = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm,
		      map_dumb.offset);
	CHECK(drm_px != MAP_FAILED);
	for (i = 0; i < dumb.size; i++)
		drm_px[i] = i * 7;

	prime.handle = dumb.handle;
	prime.flags = DRM_CLOEXEC | DRM_RDWR;
	CHECK(ioctl(drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) == 0);

	imp.fd = prime.fd;
	CHECK(ioctl(nvmap, NVMAP_IOC_FROM_FD, &imp) == 0);
	param = (struct nvmap_handle_param){ imp.handle, NVMAP_HANDLE_PARAM_SIZE };
	CHECK(ioctl(nvmap, NVMAP_IOC_PARAM, &param) == 0 &&
	      param.result == dumb.size);

	/* nvmap sees what DRM wrote and the other way around */
	CHECK(nvmap_rw(nvmap, NVMAP_IOC_READ, imp.handle, 1000, in, 16) == 0);
	for (i = 0; i < 16; i++)
		CHECK(in[i] == (unsigned char)((1000 + i) * 7));
	CHECK(nvmap_rw(nvmap, NVMAP_IOC_WRITE, imp.handle, 2000, out, 16) == 0);
	CHECK(memcmp(drm_px + 2000, out, 16) == 0);

	/* and through an nvmap mapping */
	nv_px = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		     nvmap, 0);
	CHECK(nv_px != MAP_FAILED);
	map = (struct nvmap_map_caller){
		.handle = imp.handle, .length = dumb.size,
		.addr = (__u32)(unsigned long)nv_px,
	};
	CHECK(ioctl(nvmap, NVMAP_IOC_MMAP, &map) == 0);
	CHECK(nv_px[3000] == (unsigned char)(3000 * 7));
	nv_px[4000] = 0xa5;
	CHECK(drm_px[4000] == 0xa5);
	munmap(nv_px, dumb.size);

	/* shared as it came */
	share = (struct nvmap_create_handle){ .handle = imp.handle };
	CHECK(ioctl(nvmap, NVMAP_IOC_SHARE, &share) == 0);
	close(share.fd);

	CHECK(ioctl(nvmap, NVMAP_IOC_FREE, imp.handle) == 0);
	close(prime.fd);
	munmap(drm_px, dumb.size);
	destroy.handle = dumb.handle;
	CHECK(ioctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) == 0);
	close(drm);
	printf("Tegra DRM dumb buffer: done\n");
}

int main(int argc, char **argv)
{
	struct nvmap_create_handle bad;
	int fd1, fd2;

	fd1 = open("/dev/nvmap", O_RDWR | O_CLOEXEC);
	fd2 = open("/dev/nvmap", O_RDWR | O_CLOEXEC);
	if (fd1 < 0 || fd2 < 0) {
		printf("FAIL open /dev/nvmap: %d\n", errno);
		return 1;
	}

	/* not dma-bufs */
	bad = (struct nvmap_create_handle){ .fd = -1 };
	CHECK(ioctl(fd1, NVMAP_IOC_FROM_FD, &bad) < 0);
	bad.fd = fd2;
	CHECK(ioctl(fd1, NVMAP_IOC_FROM_FD, &bad) < 0);

	own(fd1, fd2);
	foreign(fd1, argc > 1 ? argv[1] : "/dev/dri/card0");

	printf("%s\n", failures ? "FAIL" : "PASS");
	return failures != 0;
}
