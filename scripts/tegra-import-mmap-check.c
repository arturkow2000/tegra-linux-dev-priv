// SPDX-License-Identifier: GPL-2.0
/*
 * Verification harness for a tegra-drm imported-dma-buf mmap bug.
 *
 * tegra_bo_import() leaves bo->pages/bo->vaddr NULL (and bo->iova 0 without a
 * Tegra IOMMU domain). The DRM core does not redirect mmap of imported GEM
 * objects to the exporter, so DRM_IOCTL_TEGRA_GEM_MMAP + mmap() reaches
 * __tegra_gem_mmap(), which calls dma_mmap_wc(dev, vma, NULL, bo->iova, size).
 * On dma-direct (Tegra20, no SMMU) that maps physical memory from bo->iova
 * rather than the imported buffer.
 *
 * This harness imports a udmabuf through the Tegra render node and reports
 * which of three things happens, as a single verdict line:
 *
 *   REJECTED  - the driver refused the mmap (no bug, or an added guard)
 *   MATCH     - the mapping returned the imported buffer's own pages (no bug)
 *   MISMATCH  - the mapping returned different memory (confirms the bug)
 *
 * The Tegra mapping is PROT_READ only; the harness never writes through it and
 * never prints its contents. For MISMATCH it prints only a FNV-1a digest of the
 * first page so two runs can be compared. Run as root.
 *
 * Build on the device:  cc -O2 -o check tegra-import-mmap-check.c
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/memfd.h>
#include <linux/udmabuf.h>
#include <linux/types.h>

/* Minimal DRM/Tegra UAPI copies, so the harness builds without kernel headers. */
#define DRM_IOCTL_BASE 'd'
#define DRM_IOWR(nr, type) _IOWR(DRM_IOCTL_BASE, nr, type)
#define DRM_COMMAND_BASE 0x40

struct drm_version {
	int version_major, version_minor, version_patchlevel;
	__kernel_size_t name_len; char *name;
	__kernel_size_t date_len; char *date;
	__kernel_size_t desc_len; char *desc;
};
#define DRM_IOCTL_VERSION DRM_IOWR(0x00, struct drm_version)

struct drm_prime_handle { __u32 handle; __u32 flags; __s32 fd; };
#define DRM_IOCTL_PRIME_FD_TO_HANDLE DRM_IOWR(0x2e, struct drm_prime_handle)

struct drm_tegra_gem_mmap { __u32 handle; __u32 pad; __u64 offset; };
#define DRM_IOCTL_TEGRA_GEM_MMAP \
	DRM_IOWR(DRM_COMMAND_BASE + 0x01, struct drm_tegra_gem_mmap)

#define BUF_SIZE 0x10000u	/* 64 KiB, page-aligned */
#define PATTERN  0xA5

static uint64_t fnv1a(const void *p, size_t n)
{
	const unsigned char *b = p;
	uint64_t h = 1469598103934665603ULL;

	for (size_t i = 0; i < n; i++) {
		h ^= b[i];
		h *= 1099511628211ULL;
	}
	return h;
}

/* Open the first /dev/dri/renderD* whose driver name is "tegra". */
static int open_tegra_render(void)
{
	DIR *d = opendir("/dev/dri");
	struct dirent *e;
	int fd = -1;

	if (!d) {
		perror("opendir /dev/dri");
		return -1;
	}

	while ((e = readdir(d))) {
		if (strncmp(e->d_name, "renderD", 7))
			continue;

		char path[sizeof("/dev/dri/") + sizeof(e->d_name)], name[32] = {0};
		struct drm_version ver = { .name = name, .name_len = sizeof(name) - 1 };

		snprintf(path, sizeof(path), "/dev/dri/%s", e->d_name);
		int t = open(path, O_RDWR | O_CLOEXEC);
		if (t < 0)
			continue;

		if (ioctl(t, DRM_IOCTL_VERSION, &ver) == 0 &&
		    strcmp(name, "tegra") == 0) {
			printf("using Tegra render node: %s\n", path);
			fd = t;
			break;
		}
		close(t);
	}

	closedir(d);
	if (fd < 0)
		fprintf(stderr, "no tegra render node found\n");
	return fd;
}

/* Create a sealed memfd filled with PATTERN and wrap it in a udmabuf. */
static int make_udmabuf(void)
{
	int mfd = memfd_create("repro", MFD_ALLOW_SEALING | MFD_CLOEXEC);
	if (mfd < 0) {
		perror("memfd_create");
		return -1;
	}
	if (ftruncate(mfd, BUF_SIZE) < 0) {
		perror("ftruncate");
		close(mfd);
		return -1;
	}

	void *m = mmap(NULL, BUF_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (m == MAP_FAILED) {
		perror("mmap memfd");
		close(mfd);
		return -1;
	}
	memset(m, PATTERN, BUF_SIZE);
	munmap(m, BUF_SIZE);

	if (fcntl(mfd, F_ADD_SEALS, F_SEAL_SHRINK) < 0) {
		perror("F_ADD_SEALS");
		close(mfd);
		return -1;
	}

	int udev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
	if (udev < 0) {
		perror("open /dev/udmabuf");
		close(mfd);
		return -1;
	}

	struct udmabuf_create create = {
		.memfd = (__u32)mfd,
		.flags = UDMABUF_FLAGS_CLOEXEC,
		.offset = 0,
		.size = BUF_SIZE,
	};
	int dmabuf = ioctl(udev, UDMABUF_CREATE, &create);
	if (dmabuf < 0)
		perror("UDMABUF_CREATE");

	close(udev);
	close(mfd);
	return dmabuf;
}

int main(void)
{
	int tegra = open_tegra_render();
	if (tegra < 0)
		return 2;

	int dmabuf = make_udmabuf();
	if (dmabuf < 0)
		return 2;

	struct drm_prime_handle prime = { .fd = dmabuf };
	if (ioctl(tegra, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) {
		perror("PRIME_FD_TO_HANDLE");
		return 2;
	}
	printf("imported dma-buf as tegra handle %u\n", prime.handle);

	struct drm_tegra_gem_mmap gm = { .handle = prime.handle };
	if (ioctl(tegra, DRM_IOCTL_TEGRA_GEM_MMAP, &gm) < 0) {
		perror("TEGRA_GEM_MMAP");
		return 2;
	}

	/* PROT_READ only: never write through this mapping. */
	void *p = mmap(NULL, BUF_SIZE, PROT_READ, MAP_SHARED, tegra, gm.offset);
	if (p == MAP_FAILED) {
		printf("VERDICT: REJECTED (mmap failed: %s)\n", strerror(errno));
		return 0;
	}

	/* Touch one page's worth, read-only, and classify. */
	unsigned char first = *(volatile unsigned char *)p;
	int all_pattern = 1;
	for (size_t i = 0; i < 4096; i++) {
		if (((volatile unsigned char *)p)[i] != PATTERN) {
			all_pattern = 0;
			break;
		}
	}
	uint64_t digest = fnv1a(p, 4096);
	(void)first;

	if (all_pattern)
		printf("VERDICT: MATCH (mapped the imported buffer; no bug)\n");
	else
		printf("VERDICT: MISMATCH (mapped non-buffer memory; first-page digest %016llx)\n",
		       (unsigned long long)digest);

	munmap(p, BUF_SIZE);
	return 0;
}
