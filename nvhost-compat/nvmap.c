// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/nvmap: memory handles for the L4T blobs.
 *
 * Every handle is backed by a single dma_alloc_wc() buffer, whatever heap is
 * requested, so it is physically contiguous (CMA) and its DMA address is what
 * the blobs expect from a pin on Tegra20. Requested cache attributes are
 * ignored: the kernel and userspace mappings are always write-combined, which
 * keeps the CPU and the engines coherent without cache maintenance.
 *
 * Handles can also be made of dma-bufs (NVMAP_IOC_FROM_FD): ours give the
 * handle they export, others are attached to the nvmap device and must be
 * contiguous for it. Their kernel mapping is the exporter's vmap, userspace
 * mappings are write-combined like ours, so they must be too (Tegra DRM's on
 * Tegra20 are). Engines get them through their own attachments.
 *
 * Handle values are global IDs (downstream used kernel pointers), so the value
 * returned by NVMAP_IOC_GET_ID is the handle itself, like downstream.
 */

#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/host1x.h>
#include <linux/iosys-map.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/xarray.h>

#include "nvhost_compat.h"
#include "nvmap_abi.h"

struct nvmap_client;

struct nvmap_handle {
	struct kref kref;
	struct host1x_bo bo;		/* for host1x jobs, shares kref */
	u32 id;
	size_t size;			/* page aligned */
	u32 orig_size;			/* as requested */
	struct mutex lock;		/* serializes allocation */
	void *vaddr;			/* NULL until allocated */
	dma_addr_t iova;
	u32 heap;
	atomic_t pins;
	bool global;			/* may be duplicated by anyone */
	struct nvmap_client *owner;	/* only compared, never dereferenced */

	/* the backing of an imported dma-buf, set before vaddr is */
	struct dma_buf *import;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct iosys_map vmap;

	/* EXPERIMENT: overrun detection, see nvmap_check_user() */
	char last_user[48];
	bool overrun_seen;
};

/*
 * EXPERIMENT: every allocation is followed by this much padding, filled with
 * NVMAP_PAD_BYTE and checked when the handle is released, to catch engines
 * writing past the end of their buffers.
 */
#define NVMAP_PAD_BYTE	0xa5

static size_t nvmap_pad(size_t size)
{
	return size + SZ_1M;
}

/*
 * EXPERIMENT: called for each buffer a job references, before submitting it.
 * Checks the start of the padding, which overruns write first, and logs the
 * previous job's submitter, the likely writer, the first time it's dirty.
 */
void nvmap_check_user(struct host1x_bo *bo, const char *engine)
{
	struct nvmap_handle *h = container_of(bo, struct nvmap_handle, bo);
	u8 *pad;

	if (h->import || !h->vaddr)
		return;

	pad = (u8 *)h->vaddr + h->size;
	if (!h->overrun_seen && memchr_inv(pad, NVMAP_PAD_BYTE, SZ_4K)) {
		h->overrun_seen = true;
		pr_warn("nvmap: handle %u (%zu bytes) overrun, found by %s %s, previous job by %s\n",
			h->id, h->size, current->comm, engine,
			h->last_user[0] ? h->last_user : "nobody");
	}
	snprintf(h->last_user, sizeof(h->last_user), "%s %s", current->comm,
		 engine);
}

static void nvmap_check_pad(struct nvmap_handle *h)
{
	u8 *pad = (u8 *)h->vaddr + h->size;
	size_t len = nvmap_pad(h->size);
	u8 *first = memchr_inv(pad, NVMAP_PAD_BYTE, len);
	size_t last;

	if (!first)
		return;

	for (last = len; last > 0 && pad[last - 1] == NVMAP_PAD_BYTE; last--)
		;

	pr_warn("nvmap: handle %u (%zu bytes, requested %u, heap %#x) overrun: bytes %#zx..%#zx past its end written\n",
		h->id, h->size, h->orig_size, h->heap, (size_t)(first - pad), last);
}

/* A client's reference to a handle, counting duplicates and pins */
struct nvmap_ref {
	struct nvmap_handle *h;
	unsigned int dupes;
	unsigned int pins;
};

/* One per open file */
struct nvmap_client {
	struct mutex lock;		/* protects refs */
	struct xarray refs;		/* handle id -> struct nvmap_ref */
};

/* VMA from mmap() on /dev/nvmap, bound to a handle by NVMAP_IOC_MMAP */
struct nvmap_vma {
	refcount_t count;		/* shared by VMAs split from it */
	struct nvmap_handle *h;
};

static DEFINE_XARRAY_ALLOC1(nvmap_handles);
static const struct vm_operations_struct nvmap_vm_ops;
static struct miscdevice nvmap_misc;

/* The ABI carries 32-bit user pointers. */
static void __user *nvmap_uptr(u32 ptr)
{
	return (void __user *)(uintptr_t)ptr;
}

static struct device *nvmap_dev(void)
{
	return nvmap_misc.this_device;
}

/*
 * Allocation state is written once under h->lock and read without it. The
 * acquire pairs with the release in nvmap_ioctl_alloc(), so that iova and heap
 * are visible once vaddr is.
 */
static void *nvmap_vaddr(struct nvmap_handle *h)
{
	return smp_load_acquire(&h->vaddr);
}

static void nvmap_handle_release(struct kref *kref)
{
	struct nvmap_handle *h = container_of(kref, struct nvmap_handle, kref);

	xa_erase(&nvmap_handles, h->id);
	if (h->import) {
		dma_buf_vunmap_unlocked(h->import, &h->vmap);
		dma_buf_unmap_attachment_unlocked(h->attach, h->sgt,
						  DMA_BIDIRECTIONAL);
		dma_buf_detach(h->import, h->attach);
		dma_buf_put(h->import);
	} else if (h->vaddr) {
		nvmap_check_pad(h);
		dma_free_wc(nvmap_dev(), h->size + nvmap_pad(h->size), h->vaddr,
			    h->iova);
	}
	kfree(h);
}

static void nvmap_handle_put(struct nvmap_handle *h)
{
	kref_put(&h->kref, nvmap_handle_release);
}

static struct nvmap_handle *nvmap_bo_handle(struct host1x_bo *bo)
{
	return container_of(bo, struct nvmap_handle, bo);
}

static struct host1x_bo *nvmap_bo_get_ref(struct host1x_bo *bo)
{
	kref_get(&nvmap_bo_handle(bo)->kref);
	return bo;
}

static void nvmap_bo_put(struct host1x_bo *bo)
{
	nvmap_handle_put(nvmap_bo_handle(bo));
}

/* Only allocated handles are handed to host1x, see nvmap_bo_get(). */
static struct host1x_bo_mapping *nvmap_bo_pin(struct device *dev,
					      struct host1x_bo *bo,
					      enum dma_data_direction dir)
{
	struct nvmap_handle *h = nvmap_bo_handle(bo);
	struct host1x_bo_mapping *map;
	int err;

	map = kzalloc_obj(*map);
	if (!map)
		return ERR_PTR(-ENOMEM);

	kref_init(&map->ref);
	map->bo = bo;
	map->direction = dir;
	map->dev = dev;
	map->size = h->size;

	/* an imported dma-buf, the engine gets an attachment of its own */
	if (h->import) {
		map->attach = dma_buf_attach(h->import, dev);
		if (IS_ERR(map->attach)) {
			err = PTR_ERR(map->attach);
			goto free;
		}
		map->sgt = dma_buf_map_attachment_unlocked(map->attach, dir);
		if (IS_ERR(map->sgt)) {
			err = PTR_ERR(map->sgt);
			dma_buf_detach(h->import, map->attach);
			goto free;
		}
		map->phys = sg_dma_address(map->sgt->sgl);
		map->chunks = map->sgt->nents;
		return map;
	}

	map->sgt = kzalloc_obj(*map->sgt);
	if (!map->sgt) {
		err = -ENOMEM;
		goto free;
	}

	/* the buffer belongs to the nvmap device, map it for dev */
	err = dma_get_sgtable(nvmap_dev(), map->sgt, nvmap_vaddr(h), h->iova,
			      h->size);
	if (err)
		goto free_sgt;

	/* write-combined everywhere, there is no cache to maintain */
	err = dma_map_sgtable(dev, map->sgt, dir, DMA_ATTR_SKIP_CPU_SYNC);
	if (err)
		goto free_table;

	map->phys = sg_dma_address(map->sgt->sgl);
	map->chunks = map->sgt->nents;

	return map;

free_table:
	sg_free_table(map->sgt);
free_sgt:
	kfree(map->sgt);
free:
	kfree(map);
	return ERR_PTR(err);
}

static void nvmap_bo_unpin(struct host1x_bo_mapping *map)
{
	if (map->attach) {
		dma_buf_unmap_attachment_unlocked(map->attach, map->sgt,
						  map->direction);
		dma_buf_detach(map->attach->dmabuf, map->attach);
		kfree(map);
		return;
	}

	dma_unmap_sgtable(map->dev, map->sgt, map->direction,
			  DMA_ATTR_SKIP_CPU_SYNC);
	sg_free_table(map->sgt);
	kfree(map->sgt);
	kfree(map);
}

/* host1x patches relocations through this, the mapping is write-combined */
static void *nvmap_bo_mmap(struct host1x_bo *bo)
{
	return nvmap_vaddr(nvmap_bo_handle(bo));
}

static void nvmap_bo_munmap(struct host1x_bo *bo, void *addr)
{
}

static const struct host1x_bo_ops nvmap_bo_ops = {
	.get = nvmap_bo_get_ref,
	.put = nvmap_bo_put,
	.pin = nvmap_bo_pin,
	.unpin = nvmap_bo_unpin,
	.mmap = nvmap_bo_mmap,
	.munmap = nvmap_bo_munmap,
};

/* Returns a new reference to a handle the client holds a reference to. */
static struct nvmap_handle *nvmap_client_handle(struct nvmap_client *c, u32 id)
{
	struct nvmap_handle *h = NULL;
	struct nvmap_ref *ref;

	mutex_lock(&c->lock);
	ref = xa_load(&c->refs, id);
	if (ref) {
		h = ref->h;
		kref_get(&h->kref);
	}
	mutex_unlock(&c->lock);

	return h;
}

/* Adds a reference to the client, consuming the caller's handle reference. */
static int nvmap_add_ref(struct nvmap_client *c, struct nvmap_handle *h)
{
	struct nvmap_ref *ref;
	int err = 0;

	mutex_lock(&c->lock);
	ref = xa_load(&c->refs, h->id);
	if (ref) {
		ref->dupes++;
		nvmap_handle_put(h);
		goto out;
	}

	ref = kzalloc_obj(*ref);
	if (!ref) {
		err = -ENOMEM;
		goto out;
	}
	ref->h = h;
	ref->dupes = 1;
	err = xa_insert(&c->refs, h->id, ref, GFP_KERNEL);
	if (err)
		kfree(ref);
out:
	mutex_unlock(&c->lock);
	return err;
}

/* Drops a reference removed from the client's refs, called unlocked. */
static void nvmap_drop_ref(struct nvmap_client *c, struct nvmap_ref *ref)
{
	struct nvmap_handle *h = ref->h;

	if (ref->pins) {
		pr_warn_ratelimited("nvmap: %s frees handle %u with %u pins\n",
				    current->comm, h->id, ref->pins);
		atomic_sub(ref->pins, &h->pins);
	}
	if (READ_ONCE(h->owner) == c)
		WRITE_ONCE(h->owner, NULL);

	nvmap_handle_put(h);
	kfree(ref);
}

static void nvmap_free_id(struct nvmap_client *c, u32 id)
{
	struct nvmap_ref *ref;

	mutex_lock(&c->lock);
	ref = xa_load(&c->refs, id);
	if (!ref || --ref->dupes) {
		mutex_unlock(&c->lock);
		return;
	}
	xa_erase(&c->refs, id);
	mutex_unlock(&c->lock);

	nvmap_drop_ref(c, ref);
}

/* A new, unallocated handle owned by c, with its ID. */
static struct nvmap_handle *nvmap_handle_new(struct nvmap_client *c,
					     size_t size, u32 orig_size)
{
	struct nvmap_handle *h;
	int err;

	h = kzalloc_obj(*h);
	if (!h)
		return ERR_PTR(-ENOMEM);

	kref_init(&h->kref);
	host1x_bo_init(&h->bo, &nvmap_bo_ops);
	mutex_init(&h->lock);
	atomic_set(&h->pins, 0);
	h->size = size;
	h->orig_size = orig_size;
	h->owner = c;

	err = xa_alloc(&nvmap_handles, &h->id, h, xa_limit_32b, GFP_KERNEL);
	if (err) {
		kfree(h);
		return ERR_PTR(err);
	}

	return h;
}

static int nvmap_ioctl_create(struct nvmap_client *c, void __user *uarg)
{
	struct nvmap_create_handle op;
	struct nvmap_handle *h;
	size_t size;
	int err;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	size = PAGE_ALIGN((size_t)op.size);
	if (!size)
		return -EINVAL;

	h = nvmap_handle_new(c, size, op.size);
	if (IS_ERR(h))
		return PTR_ERR(h);

	op.handle = h->id;
	err = nvmap_add_ref(c, h);
	if (err) {
		nvmap_handle_put(h);
		return err;
	}

	if (copy_to_user(uarg, &op, sizeof(op))) {
		nvmap_free_id(c, op.handle);
		return -EFAULT;
	}

	return 0;
}

static int nvmap_ioctl_from_id(struct nvmap_client *c, void __user *uarg)
{
	struct nvmap_create_handle op;
	struct nvmap_handle *h;
	int err;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	xa_lock(&nvmap_handles);
	h = xa_load(&nvmap_handles, op.id);
	if (h && !kref_get_unless_zero(&h->kref))
		h = NULL;
	xa_unlock(&nvmap_handles);
	if (!h)
		return -EPERM;

	if (!h->global && READ_ONCE(h->owner) != c) {
		nvmap_handle_put(h);
		return -EPERM;
	}
	if (!nvmap_vaddr(h)) {
		nvmap_handle_put(h);
		return -EINVAL;
	}

	op.handle = h->id;
	err = nvmap_add_ref(c, h);
	if (err) {
		nvmap_handle_put(h);
		return err;
	}

	if (copy_to_user(uarg, &op, sizeof(op))) {
		nvmap_free_id(c, op.handle);
		return -EFAULT;
	}

	return 0;
}

static int nvmap_ioctl_get_id(struct nvmap_client *c, void __user *uarg)
{
	struct nvmap_create_handle op;
	struct nvmap_ref *ref;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	mutex_lock(&c->lock);
	ref = xa_load(&c->refs, op.handle);
	if (!ref) {
		mutex_unlock(&c->lock);
		return -EPERM;
	}
	/* like downstream, only the owner publishing the ID makes it global */
	if (READ_ONCE(ref->h->owner) == c)
		ref->h->global = true;
	op.id = ref->h->id;
	mutex_unlock(&c->lock);

	return copy_to_user(uarg, &op, sizeof(op)) ? -EFAULT : 0;
}

/*
 * dma-buf export, for scanout by Tegra DRM. The buffer is contiguous and
 * write-combined everywhere, so there is no cache to maintain.
 */
static struct sg_table *nvmap_dmabuf_map(struct dma_buf_attachment *attach,
					 enum dma_data_direction dir)
{
	struct nvmap_handle *h = attach->dmabuf->priv;
	struct sg_table *sgt;
	int err;

	sgt = kzalloc_obj(*sgt);
	if (!sgt)
		return ERR_PTR(-ENOMEM);

	err = dma_get_sgtable(nvmap_dev(), sgt, h->vaddr, h->iova, h->size);
	if (err)
		goto free;

	err = dma_map_sgtable(attach->dev, sgt, dir, DMA_ATTR_SKIP_CPU_SYNC);
	if (err)
		goto free_table;

	return sgt;

free_table:
	sg_free_table(sgt);
free:
	kfree(sgt);
	return ERR_PTR(err);
}

static void nvmap_dmabuf_unmap(struct dma_buf_attachment *attach,
			       struct sg_table *sgt,
			       enum dma_data_direction dir)
{
	dma_unmap_sgtable(attach->dev, sgt, dir, DMA_ATTR_SKIP_CPU_SYNC);
	sg_free_table(sgt);
	kfree(sgt);
}

static void nvmap_dmabuf_release(struct dma_buf *buf)
{
	nvmap_handle_put(buf->priv);
}

static int nvmap_dmabuf_mmap(struct dma_buf *buf, struct vm_area_struct *vma)
{
	struct nvmap_handle *h = buf->priv;

	return dma_mmap_wc(nvmap_dev(), vma, h->vaddr, h->iova, h->size);
}

static int nvmap_dmabuf_vmap(struct dma_buf *buf, struct iosys_map *map)
{
	struct nvmap_handle *h = buf->priv;

	iosys_map_set_vaddr(map, h->vaddr);
	return 0;
}

static const struct dma_buf_ops nvmap_dmabuf_ops = {
	.map_dma_buf = nvmap_dmabuf_map,
	.unmap_dma_buf = nvmap_dmabuf_unmap,
	.release = nvmap_dmabuf_release,
	.mmap = nvmap_dmabuf_mmap,
	.vmap = nvmap_dmabuf_vmap,
};

/*
 * Exports an allocated handle the client holds as a dma-buf, returning its
 * fd. Each call makes a new dma-buf, holding a reference to the handle.
 */
static int nvmap_ioctl_share(struct nvmap_client *c, void __user *uarg)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	struct nvmap_create_handle op;
	struct nvmap_handle *h;
	struct dma_buf *buf;
	int fd;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	h = nvmap_client_handle(c, op.handle);
	if (!h)
		return -EINVAL;
	if (!nvmap_vaddr(h)) {
		nvmap_handle_put(h);
		return -EINVAL;
	}

	/* an imported one is shared as it came */
	if (h->import) {
		buf = h->import;
		get_dma_buf(buf);
		nvmap_handle_put(h);
		goto install;
	}

	info.ops = &nvmap_dmabuf_ops;
	info.size = h->size;
	info.flags = O_RDWR;
	info.priv = h;
	buf = dma_buf_export(&info);
	if (IS_ERR(buf)) {
		nvmap_handle_put(h);
		return PTR_ERR(buf);
	}

	/* from here, the dma-buf owns the handle reference */
install:
	fd = dma_buf_fd(buf, O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(buf);
		return fd;
	}

	op.fd = fd;
	if (copy_to_user(uarg, &op, sizeof(op))) {
		/* the fd is installed, userspace can still close it */
		return -EFAULT;
	}

	return 0;
}

/* The DMA range of an attachment, if it is a single one. */
static int nvmap_sgt_contiguous(struct sg_table *sgt, dma_addr_t *addr)
{
	struct scatterlist *sg;
	dma_addr_t next = 0;
	unsigned int i;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		if (i && sg_dma_address(sg) != next)
			return 0;
		next = sg_dma_address(sg) + sg_dma_len(sg);
	}
	*addr = sg_dma_address(sgt->sgl);
	return 1;
}

/* Makes h the handle of a foreign dma-buf, see the top of the file. */
static int nvmap_handle_import(struct nvmap_handle *h, struct dma_buf *buf)
{
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	dma_addr_t iova;
	int err;

	attach = dma_buf_attach(buf, nvmap_dev());
	if (IS_ERR(attach))
		return PTR_ERR(attach);

	sgt = dma_buf_map_attachment_unlocked(attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt)) {
		err = PTR_ERR(sgt);
		goto detach;
	}
	err = -EINVAL;
	if (!nvmap_sgt_contiguous(sgt, &iova) || !sg_page(sgt->sgl))
		goto unmap;

	err = dma_buf_vmap_unlocked(buf, &h->vmap);
	if (err)
		goto unmap;
	if (h->vmap.is_iomem) {
		err = -EINVAL;
		goto vunmap;
	}

	get_dma_buf(buf);
	h->import = buf;
	h->attach = attach;
	h->sgt = sgt;
	h->iova = iova;
	h->heap = NVMAP_HEAP_CARVEOUT_GENERIC;
	/* publish the backing before vaddr, see nvmap_vaddr() */
	smp_store_release(&h->vaddr, h->vmap.vaddr);
	return 0;

vunmap:
	dma_buf_vunmap_unlocked(buf, &h->vmap);
unmap:
	dma_buf_unmap_attachment_unlocked(attach, sgt, DMA_BIDIRECTIONAL);
detach:
	dma_buf_detach(buf, attach);
	return err;
}

/*
 * Gives the client a handle of a dma-buf: the one it was exported from for
 * ours, a new one otherwise. Holding the fd is the permission, which makes
 * the handle global.
 */
static int nvmap_ioctl_from_fd(struct nvmap_client *c, void __user *uarg)
{
	struct nvmap_create_handle op;
	struct nvmap_handle *h;
	struct dma_buf *buf;
	int err;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	buf = dma_buf_get(op.fd);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	if (buf->ops == &nvmap_dmabuf_ops) {
		h = buf->priv;
		kref_get(&h->kref);
	} else if (!buf->size || buf->size & ~PAGE_MASK) {
		err = -EINVAL;
		goto put_buf;
	} else {
		h = nvmap_handle_new(c, buf->size, buf->size);
		if (IS_ERR(h)) {
			err = PTR_ERR(h);
			goto put_buf;
		}
		err = nvmap_handle_import(h, buf);
		if (err) {
			nvmap_handle_put(h);
			goto put_buf;
		}
	}
	dma_buf_put(buf);

	/*
	 * Whoever has the dma-buf may share it on, so its handle may be
	 * duplicated by ID too, which libnvrm needs (NvRmMemHandleFromId()).
	 */
	h->global = true;

	op.handle = h->id;
	err = nvmap_add_ref(c, h);
	if (err) {
		nvmap_handle_put(h);
		return err;
	}

	if (copy_to_user(uarg, &op, sizeof(op))) {
		nvmap_free_id(c, op.handle);
		return -EFAULT;
	}
	return 0;

put_buf:
	dma_buf_put(buf);
	return err;
}

/* Heaps a handle can be reported to come from, in order of preference. */
static const u32 nvmap_heaps[] = {
	NVMAP_HEAP_CARVEOUT_GENERIC,
	NVMAP_HEAP_IOVMM,
	NVMAP_HEAP_SYSMEM,
};

static int nvmap_ioctl_alloc(struct nvmap_client *c, void __user *uarg)
{
	struct nvmap_alloc_handle op;
	struct nvmap_handle *h;
	dma_addr_t iova;
	void *vaddr;
	u32 heap = 0;
	unsigned int i;
	int err = 0;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	if (!op.heap_mask || (op.align & (op.align - 1)))
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(nvmap_heaps) && !heap; i++)
		heap = op.heap_mask & nvmap_heaps[i];
	/* the IRAM and VPR carveouts aren't provided */
	if (!heap)
		return -ENOMEM;

	h = nvmap_client_handle(c, op.handle);
	if (!h)
		return -EINVAL;

	mutex_lock(&h->lock);
	if (h->vaddr)
		goto out;

	vaddr = dma_alloc_wc(nvmap_dev(), h->size + nvmap_pad(h->size), &iova,
			     GFP_KERNEL | __GFP_NOWARN);
	if (!vaddr) {
		err = -ENOMEM;
		goto out;
	}
	memset((u8 *)vaddr + h->size, NVMAP_PAD_BYTE, nvmap_pad(h->size));

	/* CMA aligns to the allocation order, which covers sane alignments */
	if (iova & (max_t(u32, op.align, PAGE_SIZE) - 1)) {
		dma_free_wc(nvmap_dev(), h->size + nvmap_pad(h->size), vaddr,
			    iova);
		err = -ENOMEM;
		goto out;
	}

	h->iova = iova;
	h->heap = heap;
	/* publish iova and heap before vaddr, see nvmap_vaddr() */
	smp_store_release(&h->vaddr, vaddr);
out:
	mutex_unlock(&h->lock);
	nvmap_handle_put(h);
	return err;
}

static int nvmap_ioctl_mmap(struct nvmap_client *c, void __user *uarg)
{
	struct nvmap_map_caller op;
	struct vm_area_struct *vma;
	struct nvmap_handle *h;
	struct nvmap_vma *priv;
	void *vaddr;
	int err = 0;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	h = nvmap_client_handle(c, op.handle);
	if (!h)
		return -EPERM;

	/* L4T rejects unallocated handles first */
	vaddr = nvmap_vaddr(h);
	if (!vaddr) {
		err = -EFAULT;
		goto put;
	}

	if (op.offset & ~PAGE_MASK) {
		err = -EFAULT;
		goto put;
	}
	if (op.offset > h->size || op.length > h->size - op.offset) {
		err = -EADDRNOTAVAIL;
		goto put;
	}

	mmap_write_lock(current->mm);

	vma = vma_lookup(current->mm, op.addr);
	if (!vma || vma->vm_ops != &nvmap_vm_ops || vma->vm_start != op.addr ||
	    vma->vm_end - vma->vm_start != op.length) {
		err = -EPERM;
		goto unlock;
	}

	priv = vma->vm_private_data;
	if (priv->h) {
		if (priv->h != h)
			err = -EADDRNOTAVAIL;
		goto unlock;
	}

	if (h->import) {
		/* contiguous, see nvmap_handle_import() */
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
		err = remap_pfn_range(vma, vma->vm_start,
				      page_to_pfn(sg_page(h->sgt->sgl)) +
				      (op.offset >> PAGE_SHIFT),
				      vma->vm_end - vma->vm_start,
				      vma->vm_page_prot);
	} else {
		err = dma_mmap_wc(nvmap_dev(), vma, vaddr + op.offset,
				  h->iova + op.offset, h->size - op.offset);
	}
	if (!err) {
		/* the mapping keeps the handle alive */
		priv->h = h;
		h = NULL;
	}
unlock:
	mmap_write_unlock(current->mm);
put:
	if (h)
		nvmap_handle_put(h);
	return err;
}

static int nvmap_ioctl_rw(struct nvmap_client *c, bool is_read,
			  void __user *uarg)
{
	struct nvmap_rw_handle __user *urw = uarg;
	struct nvmap_rw_handle op;
	struct nvmap_handle *h;
	size_t elem, count, end, copied = 0;
	char __user *user;
	void *vaddr;
	size_t i;
	int err = 0;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	if (!op.handle || !op.addr || !op.count || !op.elem_size)
		return -EINVAL;

	elem = op.elem_size;
	count = op.count;
	/* the last element must end within the handle */
	if (check_mul_overflow((size_t)op.hmem_stride, count - 1, &end) ||
	    check_add_overflow(end, (size_t)op.offset, &end) ||
	    check_add_overflow(end, elem, &end))
		return -EINVAL;

	h = nvmap_client_handle(c, op.handle);
	if (!h)
		return -EPERM;

	vaddr = nvmap_vaddr(h);
	if (!vaddr || end > h->size) {
		err = -EINVAL;
		goto put;
	}

	/* contiguous on both sides: one copy */
	if (op.hmem_stride == elem && op.user_stride == elem) {
		elem *= count;
		count = 1;
	}

	user = nvmap_uptr(op.addr);
	for (i = 0; i < count; i++) {
		void *hmem = vaddr + op.offset + i * op.hmem_stride;
		char __user *u = user + i * op.user_stride;
		unsigned long left;

		if (is_read)
			left = copy_to_user(u, hmem, elem);
		else
			left = copy_from_user(hmem, u, elem);

		copied += elem - left;
		if (left) {
			err = -EFAULT;
			break;
		}
		cond_resched();
	}

	if (put_user(copied, &urw->count))
		err = -EFAULT;
put:
	nvmap_handle_put(h);
	return err;
}

static int nvmap_ioctl_param(struct nvmap_client *c, void __user *uarg)
{
	struct nvmap_handle_param op;
	struct nvmap_handle *h;
	int err = 0;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	h = nvmap_client_handle(c, op.handle);
	if (!h)
		return -EINVAL;

	switch (op.param) {
	case NVMAP_HANDLE_PARAM_SIZE:
		op.result = h->orig_size;
		break;
	case NVMAP_HANDLE_PARAM_ALIGNMENT:
		op.result = nvmap_vaddr(h) ? h->iova & -h->iova : 0;
		break;
	case NVMAP_HANDLE_PARAM_BASE:
		/* only valid while pinned, like downstream */
		if (nvmap_vaddr(h) && atomic_read(&h->pins))
			op.result = h->iova;
		else
			op.result = -1u;
		break;
	case NVMAP_HANDLE_PARAM_HEAP:
		op.result = nvmap_vaddr(h) ? h->heap : 0;
		break;
	default:
		err = -EINVAL;
		break;
	}

	nvmap_handle_put(h);

	if (!err && copy_to_user(uarg, &op, sizeof(op)))
		err = -EFAULT;
	return err;
}

static void nvmap_unpin_ids(struct nvmap_client *c, const u32 *ids,
			    unsigned int count)
{
	struct nvmap_ref *ref;
	unsigned int i;

	mutex_lock(&c->lock);
	for (i = 0; i < count; i++) {
		ref = xa_load(&c->refs, ids[i]);
		if (!ref || !ref->pins) {
			pr_warn_ratelimited("nvmap: %s unpins unpinned handle %u\n",
					    current->comm, ids[i]);
			continue;
		}
		ref->pins--;
		atomic_dec(&ref->h->pins);
	}
	mutex_unlock(&c->lock);
}

static int nvmap_pin_ids(struct nvmap_client *c, const u32 *ids, u32 *addrs,
			 unsigned int count)
{
	struct nvmap_ref *ref;
	unsigned int i;
	int err = 0;

	mutex_lock(&c->lock);
	for (i = 0; i < count; i++) {
		ref = xa_load(&c->refs, ids[i]);
		if (!ref) {
			err = -EPERM;
			break;
		}
		if (!nvmap_vaddr(ref->h)) {
			err = -EINVAL;
			break;
		}
		/* memory is never moved, pinning only counts */
		ref->pins++;
		atomic_inc(&ref->h->pins);
		addrs[i] = ref->h->iova;
	}
	mutex_unlock(&c->lock);

	if (err)
		nvmap_unpin_ids(c, ids, i);
	return err;
}

static int nvmap_ioctl_pinop(struct nvmap_client *c, bool is_pin,
			     void __user *uarg)
{
	struct nvmap_pin_handle __user *upin = uarg;
	struct nvmap_pin_handle op;
	u32 one_id, one_addr;
	u32 *ids = &one_id, *addrs = &one_addr;
	int err;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	if (!op.count)
		return -EINVAL;

	if (op.count == 1) {
		one_id = op.handles;
	} else {
		ids = kvmalloc_array(op.count, 2 * sizeof(u32), GFP_KERNEL);
		if (!ids)
			return -ENOMEM;
		addrs = ids + op.count;

		if (copy_from_user(ids, nvmap_uptr(op.handles),
				   op.count * sizeof(u32))) {
			err = -EFAULT;
			goto out;
		}
	}

	if (!is_pin) {
		nvmap_unpin_ids(c, ids, op.count);
		err = 0;
		goto out;
	}

	err = nvmap_pin_ids(c, ids, addrs, op.count);
	if (err)
		goto out;

	if (op.count == 1)
		err = put_user(one_addr, &upin->addr);
	else if (op.addr && copy_to_user(nvmap_uptr(op.addr), addrs,
					 op.count * sizeof(u32)))
		err = -EFAULT;

	if (err)
		nvmap_unpin_ids(c, ids, op.count);
out:
	if (ids != &one_id)
		kvfree(ids);
	return err;
}

static int nvmap_ioctl_cache(struct nvmap_client *c, void __user *uarg)
{
	struct nvmap_cache_op op;
	struct nvmap_handle *h;

	if (copy_from_user(&op, uarg, sizeof(op)))
		return -EFAULT;

	if (!op.handle || !op.addr || op.op < NVMAP_CACHE_OP_WB ||
	    op.op > NVMAP_CACHE_OP_WB_INV)
		return -EINVAL;

	h = nvmap_client_handle(c, op.handle);
	if (!h)
		return -EFAULT;

	/* all mappings are write-combined, there is nothing to maintain */
	nvmap_handle_put(h);
	return 0;
}

static long nvmap_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct nvmap_client *c = filp->private_data;
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case NVMAP_IOC_CREATE:
		return nvmap_ioctl_create(c, uarg);
	case NVMAP_IOC_CLAIM:
		/* preserved handles aren't supported downstream either */
		return -ENODEV;
	case NVMAP_IOC_FROM_ID:
		return nvmap_ioctl_from_id(c, uarg);
	case NVMAP_IOC_ALLOC:
		return nvmap_ioctl_alloc(c, uarg);
	case NVMAP_IOC_FREE:
		nvmap_free_id(c, arg);
		return 0;
	case NVMAP_IOC_MMAP:
		return nvmap_ioctl_mmap(c, uarg);
	case NVMAP_IOC_WRITE:
	case NVMAP_IOC_READ:
		return nvmap_ioctl_rw(c, cmd == NVMAP_IOC_READ, uarg);
	case NVMAP_IOC_PARAM:
		return nvmap_ioctl_param(c, uarg);
	case NVMAP_IOC_PIN_MULT:
	case NVMAP_IOC_UNPIN_MULT:
		return nvmap_ioctl_pinop(c, cmd == NVMAP_IOC_PIN_MULT, uarg);
	case NVMAP_IOC_CACHE:
		return nvmap_ioctl_cache(c, uarg);
	case NVMAP_IOC_GET_ID:
		return nvmap_ioctl_get_id(c, uarg);
	case NVMAP_IOC_SHARE:
		return nvmap_ioctl_share(c, uarg);
	case NVMAP_IOC_FROM_FD:
		return nvmap_ioctl_from_fd(c, uarg);
	default:
		pr_warn_ratelimited("nvmap: %s: unknown ioctl %#x\n",
				    current->comm, cmd);
		return -ENOTTY;
	}
}

static void nvmap_vma_open(struct vm_area_struct *vma)
{
	struct nvmap_vma *priv = vma->vm_private_data;

	refcount_inc(&priv->count);
}

static void nvmap_vma_close(struct vm_area_struct *vma)
{
	struct nvmap_vma *priv = vma->vm_private_data;

	if (!refcount_dec_and_test(&priv->count))
		return;

	if (priv->h)
		nvmap_handle_put(priv->h);
	kfree(priv);
}

/* No fault handler: the VMA is inaccessible until a handle is bound. */
static const struct vm_operations_struct nvmap_vm_ops = {
	.open = nvmap_vma_open,
	.close = nvmap_vma_close,
};

static int nvmap_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct nvmap_vma *priv;

	/* dma_mmap_wc() maps from the start of the VMA; private mappings would COW */
	if (vma->vm_pgoff || !(vma->vm_flags & VM_SHARED))
		return -EINVAL;

	priv = kzalloc_obj(*priv);
	if (!priv)
		return -ENOMEM;

	refcount_set(&priv->count, 1);
	vma->vm_private_data = priv;
	vma->vm_ops = &nvmap_vm_ops;
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);

	return 0;
}

static int nvmap_open(struct inode *inode, struct file *filp)
{
	struct nvmap_client *c;

	c = kzalloc_obj(*c);
	if (!c)
		return -ENOMEM;

	mutex_init(&c->lock);
	xa_init(&c->refs);
	filp->private_data = c;

	return nonseekable_open(inode, filp);
}

static int nvmap_release(struct inode *inode, struct file *filp)
{
	struct nvmap_client *c = filp->private_data;
	struct nvmap_ref *ref;
	unsigned long id;

	/* nothing else can use the client anymore, no locking needed */
	xa_for_each(&c->refs, id, ref)
		nvmap_drop_ref(c, ref);

	xa_destroy(&c->refs);
	kfree(c);

	return 0;
}

static const struct file_operations nvmap_fops = {
	.owner = THIS_MODULE,
	.open = nvmap_open,
	.release = nvmap_release,
	.unlocked_ioctl = nvmap_ioctl,
	.mmap = nvmap_mmap,
};

/*
 * Takes a reference to the /dev/nvmap file behind fd, which keeps its client
 * and handle references alive. Errors as downstream nvmap_client_get_file().
 */
struct file *nvmap_fget(int fd)
{
	struct file *f = fget(fd);

	if (!f)
		return ERR_PTR(-EINVAL);

	if (f->f_op != &nvmap_fops) {
		fput(f);
		return ERR_PTR(-EFAULT);
	}

	return f;
}

/*
 * Returns a reference to an allocated handle the client of the /dev/nvmap
 * file holds, as a host1x buffer object, and its size.
 */
struct host1x_bo *nvmap_bo_get(struct file *nvmap, u32 id, size_t *size)
{
	struct nvmap_handle *h = nvmap_client_handle(nvmap->private_data, id);

	if (!h)
		return ERR_PTR(-EINVAL);

	if (!nvmap_vaddr(h)) {
		nvmap_handle_put(h);
		return ERR_PTR(-EINVAL);
	}

	*size = h->size;
	return &h->bo;
}

static struct miscdevice nvmap_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "nvmap",
	.fops = &nvmap_fops,
};

int nvmap_init(void)
{
	int err;

	err = misc_register(&nvmap_misc);
	if (err)
		return err;

	/* the misc device itself allocates the buffers, through dma-direct */
	err = dma_coerce_mask_and_coherent(nvmap_dev(), DMA_BIT_MASK(32));
	if (err)
		misc_deregister(&nvmap_misc);

	return err;
}

void nvmap_exit(void)
{
	misc_deregister(&nvmap_misc);
}
