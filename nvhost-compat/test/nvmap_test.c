// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exercises /dev/nvmap the way the blobs use it. Built with nolibc, see the
 * nvhost-test recipe in the justfile.
 */

#include "../nvmap_abi.h"

static int failures;

#define CHECK(cond) do {						\
	if (!(cond)) {							\
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);	\
		failures++;						\
	}								\
} while (0)

#define SIZE	10000u		/* not page aligned on purpose */
#define MAPLEN	12288u		/* PAGE_ALIGN(SIZE) */

int main(void)
{
	struct nvmap_create_handle create = { .size = SIZE };
	struct nvmap_alloc_handle alloc = {
		.heap_mask = NVMAP_HEAP_CARVEOUT_GENERIC,
		.flags = NVMAP_HANDLE_WRITE_COMBINE,
	};
	struct nvmap_handle_param param;
	struct nvmap_map_caller map;
	struct nvmap_rw_handle rw;
	struct nvmap_pin_handle pin;
	struct nvmap_create_handle id, dup;
	unsigned char buf[16];
	unsigned char *p;
	unsigned int i;
	__u32 base;
	int fd, fd2;

	fd = open("/dev/nvmap", O_RDWR);
	if (fd < 0) {
		printf("FAIL open /dev/nvmap: %d\n", errno);
		return 1;
	}

	CHECK(ioctl(fd, NVMAP_IOC_CREATE, &create) == 0);
	CHECK(create.handle != 0);

	/* unallocated handles can't be pinned or duplicated */
	pin = (struct nvmap_pin_handle){ .handles = create.handle, .count = 1 };
	CHECK(ioctl(fd, NVMAP_IOC_PIN_MULT, &pin) < 0);

	alloc.handle = create.handle;
	CHECK(ioctl(fd, NVMAP_IOC_ALLOC, &alloc) == 0);

	param = (struct nvmap_handle_param){ create.handle, NVMAP_HANDLE_PARAM_SIZE };
	CHECK(ioctl(fd, NVMAP_IOC_PARAM, &param) == 0 && param.result == SIZE);
	param.param = NVMAP_HANDLE_PARAM_HEAP;
	CHECK(ioctl(fd, NVMAP_IOC_PARAM, &param) == 0 &&
	      param.result == NVMAP_HEAP_CARVEOUT_GENERIC);
	/* not pinned yet */
	param.param = NVMAP_HANDLE_PARAM_BASE;
	CHECK(ioctl(fd, NVMAP_IOC_PARAM, &param) == 0 && param.result == ~0u);

	/* mmap() reserves the VMA, NVMAP_IOC_MMAP binds the handle */
	p = mmap(NULL, MAPLEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(p != MAP_FAILED);
	map = (struct nvmap_map_caller){
		.handle = create.handle, .length = MAPLEN, .addr = (__u32)(unsigned long)p,
	};
	CHECK(ioctl(fd, NVMAP_IOC_MMAP, &map) == 0);
	/* binding the same handle again is fine */
	CHECK(ioctl(fd, NVMAP_IOC_MMAP, &map) == 0);

	/* new allocations are zeroed */
	CHECK(p[0] == 0 && p[SIZE - 1] == 0);

	for (i = 0; i < 16; i++)
		p[100 + i] = i;
	rw = (struct nvmap_rw_handle){
		.addr = (__u32)(unsigned long)buf, .handle = create.handle,
		.offset = 100, .elem_size = 16, .hmem_stride = 16,
		.user_stride = 16, .count = 1,
	};
	CHECK(ioctl(fd, NVMAP_IOC_READ, &rw) == 0 && rw.count == 16);
	for (i = 0; i < 16; i++)
		CHECK(buf[i] == i);

	/* strided write: 4 elements of 2 bytes, every 8 bytes in the handle */
	for (i = 0; i < 8; i++)
		buf[i] = 0xa0 + i;
	rw = (struct nvmap_rw_handle){
		.addr = (__u32)(unsigned long)buf, .handle = create.handle,
		.offset = 4096, .elem_size = 2, .hmem_stride = 8,
		.user_stride = 2, .count = 4,
	};
	CHECK(ioctl(fd, NVMAP_IOC_WRITE, &rw) == 0 && rw.count == 8);
	for (i = 0; i < 4; i++)
		CHECK(p[4096 + 8 * i] == 0xa0 + 2 * i &&
		      p[4097 + 8 * i] == 0xa1 + 2 * i &&
		      p[4098 + 8 * i] == 0);

	/* out of bounds */
	rw.offset = MAPLEN - 1;
	CHECK(ioctl(fd, NVMAP_IOC_WRITE, &rw) < 0);

	/* single handle pin returns the address in pin.addr */
	pin = (struct nvmap_pin_handle){ .handles = create.handle, .count = 1 };
	CHECK(ioctl(fd, NVMAP_IOC_PIN_MULT, &pin) == 0 && pin.addr != 0);
	base = pin.addr;
	CHECK((base & 4095) == 0);
	param.param = NVMAP_HANDLE_PARAM_BASE;
	CHECK(ioctl(fd, NVMAP_IOC_PARAM, &param) == 0 && param.result == base);
	CHECK(ioctl(fd, NVMAP_IOC_UNPIN_MULT, &pin) == 0);

	/* another process (fd) can't use the handle until its ID is published */
	fd2 = open("/dev/nvmap", O_RDWR);
	CHECK(fd2 >= 0);
	dup = (struct nvmap_create_handle){ .id = create.handle };
	CHECK(ioctl(fd2, NVMAP_IOC_FROM_ID, &dup) < 0);
	id = (struct nvmap_create_handle){ .handle = create.handle };
	CHECK(ioctl(fd, NVMAP_IOC_GET_ID, &id) == 0 && id.id == create.handle);
	dup = (struct nvmap_create_handle){ .id = id.id };
	CHECK(ioctl(fd2, NVMAP_IOC_FROM_ID, &dup) == 0 && dup.handle == create.handle);

	/* the duplicate still works after the owner frees its reference */
	CHECK(ioctl(fd, NVMAP_IOC_FREE, create.handle) == 0);
	rw = (struct nvmap_rw_handle){
		.addr = (__u32)(unsigned long)buf, .handle = dup.handle,
		.offset = 100, .elem_size = 1, .hmem_stride = 1,
		.user_stride = 1, .count = 1,
	};
	CHECK(ioctl(fd2, NVMAP_IOC_READ, &rw) == 0 && buf[0] == 0);
	/* and the owner's mapping too */
	CHECK(p[101] == 1);
	CHECK(ioctl(fd, NVMAP_IOC_READ, &rw) < 0);

	CHECK(ioctl(fd2, NVMAP_IOC_FREE, dup.handle) == 0);
	CHECK(munmap(p, MAPLEN) == 0);
	close(fd2);
	close(fd);

	printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
