/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nvmap userspace ABI, as in the downstream Tegra kernels
 * (drivers/video/tegra/nvmap/nvmap_ioctl.h, mach/nvmap.h). The blobs are
 * 32-bit, so the downstream "unsigned long" fields are __u32 here.
 */
#ifndef NVMAP_ABI_H
#define NVMAP_ABI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define NVMAP_HEAP_SYSMEM		(1u << 31)
#define NVMAP_HEAP_IOVMM		(1u << 30)
#define NVMAP_HEAP_CARVEOUT_IRAM	(1u << 29)
#define NVMAP_HEAP_CARVEOUT_VPR		(1u << 28)
#define NVMAP_HEAP_CARVEOUT_GENERIC	(1u << 0)

#define NVMAP_HANDLE_UNCACHEABLE	(0x0u << 0)
#define NVMAP_HANDLE_WRITE_COMBINE	(0x1u << 0)
#define NVMAP_HANDLE_INNER_CACHEABLE	(0x2u << 0)
#define NVMAP_HANDLE_CACHEABLE		(0x3u << 0)
#define NVMAP_HANDLE_SECURE		(0x1u << 2)

enum {
	NVMAP_HANDLE_PARAM_SIZE = 1,
	NVMAP_HANDLE_PARAM_ALIGNMENT,
	NVMAP_HANDLE_PARAM_BASE,
	NVMAP_HANDLE_PARAM_HEAP,
};

enum {
	NVMAP_CACHE_OP_WB = 0,
	NVMAP_CACHE_OP_INV,
	NVMAP_CACHE_OP_WB_INV,
};

struct nvmap_create_handle {
	union {
		__u32 key;	/* ClaimPreservedHandle */
		__u32 id;	/* FromId */
		__u32 size;	/* CreateHandle */
		__s32 fd;	/* Share */
	};
	__u32 handle;
};

struct nvmap_alloc_handle {
	__u32 handle;
	__u32 heap_mask;
	__u32 flags;
	__u32 align;
};

struct nvmap_map_caller {
	__u32 handle;
	__u32 offset;	/* page aligned */
	__u32 length;
	__u32 flags;
	__u32 addr;	/* user pointer */
};

struct nvmap_rw_handle {
	__u32 addr;	/* user pointer */
	__u32 handle;
	__u32 offset;
	__u32 elem_size;
	__u32 hmem_stride;
	__u32 user_stride;
	__u32 count;	/* elements in, bytes copied out */
};

/*
 * With count == 1, handles is the handle itself and the address is returned
 * in addr. Otherwise both are user pointers to arrays.
 */
struct nvmap_pin_handle {
	__u32 handles;
	__u32 addr;
	__u32 count;
};

struct nvmap_handle_param {
	__u32 handle;
	__u32 param;
	__u32 result;
};

struct nvmap_cache_op {
	__u32 addr;
	__u32 handle;
	__u32 len;
	__s32 op;
};

#define NVMAP_IOC_MAGIC 'N'

#define NVMAP_IOC_CREATE	_IOWR(NVMAP_IOC_MAGIC, 0, struct nvmap_create_handle)
#define NVMAP_IOC_CLAIM		_IOWR(NVMAP_IOC_MAGIC, 1, struct nvmap_create_handle)
#define NVMAP_IOC_FROM_ID	_IOWR(NVMAP_IOC_MAGIC, 2, struct nvmap_create_handle)
#define NVMAP_IOC_ALLOC		_IOW(NVMAP_IOC_MAGIC, 3, struct nvmap_alloc_handle)
#define NVMAP_IOC_FREE		_IO(NVMAP_IOC_MAGIC, 4)
#define NVMAP_IOC_MMAP		_IOWR(NVMAP_IOC_MAGIC, 5, struct nvmap_map_caller)
#define NVMAP_IOC_WRITE		_IOW(NVMAP_IOC_MAGIC, 6, struct nvmap_rw_handle)
#define NVMAP_IOC_READ		_IOW(NVMAP_IOC_MAGIC, 7, struct nvmap_rw_handle)
#define NVMAP_IOC_PARAM		_IOWR(NVMAP_IOC_MAGIC, 8, struct nvmap_handle_param)
#define NVMAP_IOC_PIN_MULT	_IOWR(NVMAP_IOC_MAGIC, 10, struct nvmap_pin_handle)
#define NVMAP_IOC_UNPIN_MULT	_IOW(NVMAP_IOC_MAGIC, 11, struct nvmap_pin_handle)
#define NVMAP_IOC_CACHE		_IOW(NVMAP_IOC_MAGIC, 12, struct nvmap_cache_op)
#define NVMAP_IOC_GET_ID	_IOWR(NVMAP_IOC_MAGIC, 13, struct nvmap_create_handle)
/* not in R16, from later downstream: exports a handle as a dma-buf fd */
#define NVMAP_IOC_SHARE		_IOWR(NVMAP_IOC_MAGIC, 14, struct nvmap_create_handle)
/* not in R16, our own: a handle of a dma-buf fd, in fd, out handle */
#define NVMAP_IOC_FROM_FD	_IOWR(NVMAP_IOC_MAGIC, 15, struct nvmap_create_handle)

#endif
