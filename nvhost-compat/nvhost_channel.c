// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/nvhost-gr2d and /dev/nvhost-gr3d: per-engine channels for the L4T
 * blobs. Each node is backed by the Tegra DRM client of its engine and uses
 * that client's syncpoint, which all users of the node share, like the static
 * per-engine syncpoints downstream.
 *
 * A submit is a SUBMIT_EXT ioctl with the header, then write()s with the
 * cmdbufs, relocs, waitchks and (V2) reloc shifts it announced, then FLUSH.
 * Implemented so far: SET_NVMAP_FD, GET_SYNCPOINTS, GET_WAITBASES, SUBMIT_EXT
 * and write(); the other ioctls are stubs.
 */

#include <linux/file.h>
#include <linux/fs.h>
#include <linux/host1x.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "nvhost_compat.h"
#include "nvhost_abi.h"

/* the largest argument, the ioctl numbers encode the sizes */
#define NVHOST_CHANNEL_MAX_ARG_SIZE sizeof(struct nvhost_submit_hdr_ext)

struct nvhost_channel_dev {
	struct miscdevice misc;
	const struct of_device_id *engine;	/* the Tegra DRM client */
	/*
	 * The 2D blobs want a second syncpoint, like downstream's 2D_1. It is
	 * allocated at the first open and kept until the module is unloaded.
	 */
	bool want_syncpt1;
	struct host1x_syncpt *syncpt1;		/* under the engine's device_lock */
};

/*
 * A submit being received. The arrays are sized by the header and the counts
 * say how many entries write() has filled.
 */
struct nvhost_submit {
	struct nvhost_submit_hdr_ext hdr;
	u32 num_relocshifts;		/* expected, V2 only */
	struct nvhost_cmdbuf *cmdbufs;
	struct nvhost_reloc *relocs;
	struct nvhost_waitchk *waitchks;
	struct nvhost_reloc_shift *relocshifts;
	u32 cmdbufs_done;
	u32 relocs_done;
	u32 waitchks_done;
	u32 relocshifts_done;
};

/* One per open file */
struct nvhost_channel_ctx {
	struct nvhost_channel_dev *dev;
	struct host1x_syncpt *syncpt;
	struct mutex lock;		/* protects the fields below */
	struct file *nvmap;		/* /dev/nvmap file of the client */
	struct nvhost_submit *submit;	/* NULL if none started */
};

static const char *nvhost_channel_name(struct file *filp)
{
	struct nvhost_channel_ctx *ctx = filp->private_data;

	return ctx->dev->misc.name;
}

/*
 * Returns a reference to the syncpoint of the engine's Tegra DRM client, and
 * allocates the second syncpoint if the engine needs one. gr2d and gr3d set
 * their struct host1x_client, the first member of their driver data, as the
 * driver data, and request the syncpoint when Tegra DRM binds.
 */
static struct host1x_syncpt *
nvhost_channel_syncpt_get(struct nvhost_channel_dev *dev)
{
	struct host1x_syncpt *sp = ERR_PTR(-ENODEV);
	struct platform_device *pdev;
	struct host1x_client *client;
	struct device_node *np;

	np = of_find_matching_node(NULL, dev->engine);
	if (!np)
		return sp;

	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return sp;

	device_lock(&pdev->dev);
	client = platform_get_drvdata(pdev);
	if (!client || !client->num_syncpts || !client->syncpts[0])
		goto unlock;

	if (dev->want_syncpt1 && !dev->syncpt1) {
		dev->syncpt1 = host1x_syncpt_request(client, 0);
		if (!dev->syncpt1) {
			sp = ERR_PTR(-EBUSY);
			goto unlock;
		}
	}

	sp = host1x_syncpt_get(client->syncpts[0]);
unlock:
	device_unlock(&pdev->dev);

	put_device(&pdev->dev);
	return sp;
}

static int nvhost_channel_stub(struct file *filp, unsigned int cmd)
{
	pr_warn_ratelimited("%s: %s: ioctl %u not implemented\n",
			    nvhost_channel_name(filp), current->comm,
			    _IOC_NR(cmd));
	return -EOPNOTSUPP;
}

static int nvhost_channel_set_nvmap_fd(struct nvhost_channel_ctx *ctx,
				       struct nvhost_set_nvmap_fd_args *args)
{
	struct file *f = nvmap_fget(args->fd);

	if (IS_ERR(f))
		return PTR_ERR(f);

	/* replaces the previous one, like downstream */
	if (ctx->nvmap)
		fput(ctx->nvmap);
	ctx->nvmap = f;

	return 0;
}

static void nvhost_submit_free(struct nvhost_submit *submit)
{
	if (!submit)
		return;

	kvfree(submit->cmdbufs);
	kvfree(submit->relocs);
	kvfree(submit->waitchks);
	kvfree(submit->relocshifts);
	kfree(submit);
}

static void nvhost_channel_submit_reset(struct nvhost_channel_ctx *ctx)
{
	nvhost_submit_free(ctx->submit);
	ctx->submit = NULL;
}

/* true if write() hasn't delivered everything the header announced */
static bool nvhost_submit_pending(const struct nvhost_submit *submit)
{
	return submit &&
	       (submit->cmdbufs_done < submit->hdr.num_cmdbufs ||
		submit->relocs_done < submit->hdr.num_relocs ||
		submit->waitchks_done < submit->hdr.num_waitchks ||
		submit->relocshifts_done < submit->num_relocshifts);
}

static bool nvhost_channel_owns_syncpt(struct nvhost_channel_ctx *ctx, u32 id)
{
	struct host1x_syncpt *sp1 = ctx->dev->syncpt1;

	return id == host1x_syncpt_id(ctx->syncpt) ||
	       (sp1 && id == host1x_syncpt_id(sp1));
}

static int nvhost_channel_submit_ext(struct nvhost_channel_ctx *ctx,
				     struct nvhost_submit_hdr_ext *hdr)
{
	const char *name = ctx->dev->misc.name;
	struct nvhost_submit *submit;
	gfp_t gfp;

	if (nvhost_submit_pending(ctx->submit)) {
		pr_warn_ratelimited("%s: %s: submit out of sync\n", name,
				    current->comm);
		nvhost_channel_submit_reset(ctx);
		return -EIO;
	}
	/* a complete but unflushed submit is replaced, like downstream */
	nvhost_channel_submit_reset(ctx);

	if (hdr->submit_version > NVHOST_SUBMIT_VERSION_MAX_SUPPORTED)
		return -EINVAL;

	/*
	 * Downstream accepted any syncpoint, only allow the channel's own so
	 * that a client can't advance another engine's fences.
	 */
	if (!hdr->num_cmdbufs ||
	    !nvhost_channel_owns_syncpt(ctx, hdr->syncpt_id))
		return -EIO;

	if (!ctx->nvmap)
		return -EFAULT;

	submit = kzalloc_obj(*submit, GFP_KERNEL_ACCOUNT);
	if (!submit)
		return -ENOMEM;

	submit->hdr = *hdr;
	if (hdr->submit_version >= NVHOST_SUBMIT_VERSION_V2)
		submit->num_relocshifts = hdr->num_relocs;

	/* the counts come from userspace, don't warn when they are absurd */
	gfp = GFP_KERNEL_ACCOUNT | __GFP_NOWARN;
	submit->cmdbufs = kvcalloc(hdr->num_cmdbufs, sizeof(*submit->cmdbufs),
				   gfp);
	submit->relocs = kvcalloc(hdr->num_relocs, sizeof(*submit->relocs),
				  gfp);
	submit->waitchks = kvcalloc(hdr->num_waitchks,
				    sizeof(*submit->waitchks), gfp);
	submit->relocshifts = kvcalloc(submit->num_relocshifts,
				       sizeof(*submit->relocshifts), gfp);
	/* zero-sized arrays come back as ZERO_SIZE_PTR, not NULL */
	if (!submit->cmdbufs || !submit->relocs || !submit->waitchks ||
	    !submit->relocshifts) {
		nvhost_submit_free(submit);
		return -ENOMEM;
	}

	pr_debug("%s: %s: submit v%u syncpt %u incrs %u cmdbufs %u relocs %u waitchks %u\n",
		 name, current->comm, hdr->submit_version, hdr->syncpt_id,
		 hdr->syncpt_incrs, hdr->num_cmdbufs, hdr->num_relocs,
		 hdr->num_waitchks);

	ctx->submit = submit;
	return 0;
}

static int nvhost_channel_get_syncpoints(struct nvhost_channel_ctx *ctx,
					 struct nvhost_get_param_args *args)
{
	struct host1x_syncpt *sp1 = ctx->dev->syncpt1;
	u32 id = host1x_syncpt_id(ctx->syncpt);
	u32 id1 = sp1 ? host1x_syncpt_id(sp1) : 0;

	/* the ABI is a 32-bit mask, enough for Tegra20 and Tegra30 */
	if (id >= 32 || id1 >= 32)
		return -EINVAL;

	/*
	 * The blobs take the lowest bit as the first syncpoint, which must be
	 * the client's own: host1x synchronizes its wait base for every job.
	 */
	if (sp1 && id1 < id) {
		pr_warn_ratelimited("%s: syncpoint %u is below %u\n",
				    ctx->dev->misc.name, id1, id);
		return -EINVAL;
	}

	args->value = BIT(id) | (sp1 ? BIT(id1) : 0);
	return 0;
}

/*
 * gr2d and gr3d request their syncpoint with a wait base, which host1x loads
 * with the syncpoint's max at the start of every job, as downstream does.
 */
static int nvhost_channel_get_waitbases(struct nvhost_channel_ctx *ctx,
					struct nvhost_get_param_args *args)
{
	struct host1x_syncpt_base *base = host1x_syncpt_get_base(ctx->syncpt);

	args->value = base ? BIT(host1x_syncpt_base_id(base)) : 0;
	return 0;
}

static long nvhost_channel_ioctl(struct file *filp, unsigned int cmd,
				 unsigned long arg)
{
	struct nvhost_channel_ctx *ctx = filp->private_data;
	u8 buf[NVHOST_CHANNEL_MAX_ARG_SIZE];
	void __user *uarg = (void __user *)arg;
	int err;

	if (_IOC_TYPE(cmd) != NVHOST_IOCTL_MAGIC ||
	    _IOC_SIZE(cmd) > sizeof(buf))
		return -ENOTTY;

	if ((_IOC_DIR(cmd) & _IOC_WRITE) &&
	    copy_from_user(buf, uarg, _IOC_SIZE(cmd)))
		return -EFAULT;

	mutex_lock(&ctx->lock);

	switch (cmd) {
	case NVHOST_IOCTL_CHANNEL_FLUSH:
	case NVHOST_IOCTL_CHANNEL_GET_MODMUTEXES:
	case NVHOST_IOCTL_CHANNEL_NULL_KICKOFF:
	case NVHOST_IOCTL_CHANNEL_READ_3D_REG:
	case NVHOST_IOCTL_CHANNEL_GET_CLK_RATE:
	case NVHOST_IOCTL_CHANNEL_SET_CLK_RATE:
	case NVHOST_IOCTL_CHANNEL_SET_TIMEOUT:
	case NVHOST_IOCTL_CHANNEL_GET_TIMEDOUT:
	case NVHOST_IOCTL_CHANNEL_SET_PRIORITY:
		err = nvhost_channel_stub(filp, cmd);
		break;
	case NVHOST_IOCTL_CHANNEL_SET_NVMAP_FD:
		err = nvhost_channel_set_nvmap_fd(ctx, (void *)buf);
		break;
	case NVHOST_IOCTL_CHANNEL_GET_SYNCPOINTS:
		err = nvhost_channel_get_syncpoints(ctx, (void *)buf);
		break;
	case NVHOST_IOCTL_CHANNEL_GET_WAITBASES:
		err = nvhost_channel_get_waitbases(ctx, (void *)buf);
		break;
	case NVHOST_IOCTL_CHANNEL_SUBMIT_EXT:
		err = nvhost_channel_submit_ext(ctx, (void *)buf);
		break;
	default:
		pr_warn_ratelimited("%s: %s: unknown ioctl %#x\n",
				    nvhost_channel_name(filp), current->comm,
				    cmd);
		err = -ENOTTY;
		break;
	}

	mutex_unlock(&ctx->lock);

	if (!err && (_IOC_DIR(cmd) & _IOC_READ) &&
	    copy_to_user(uarg, buf, _IOC_SIZE(cmd)))
		return -EFAULT;

	return err;
}

/*
 * Copies as many whole entries of size bytes as remain in the write and are
 * still expected. Returns how many, 0 if not even one fits.
 */
static int nvhost_submit_copy(void *array, u32 *done, u32 total, size_t size,
			      const char __user **buf, size_t *remaining)
{
	u32 n = min_t(size_t, *remaining / size, total - *done);

	if (!n)
		return 0;

	if (copy_from_user(array + *done * size, *buf, n * size))
		return -EFAULT;

	*done += n;
	*buf += n * size;
	*remaining -= n * size;
	return n;
}

/*
 * Receives the payload announced by SUBMIT_EXT: cmdbufs, relocs, waitchks,
 * then reloc shifts for V2, in any number of writes, like downstream. A
 * trailing partial entry is left unconsumed. Downstream also parsed a V0
 * header here once a submit was complete, but only after a SUBMIT_EXT, which
 * the blobs always use.
 */
static ssize_t nvhost_channel_write(struct file *filp, const char __user *buf,
				    size_t count, loff_t *offp)
{
	struct nvhost_channel_ctx *ctx = filp->private_data;
	struct nvhost_submit *submit;
	size_t remaining = count;
	int ret = 0;

	mutex_lock(&ctx->lock);

	submit = ctx->submit;
	if (!submit) {
		ret = -EIO;
		goto unlock;
	}

	while (remaining) {
		if (submit->cmdbufs_done < submit->hdr.num_cmdbufs)
			ret = nvhost_submit_copy(submit->cmdbufs,
						 &submit->cmdbufs_done,
						 submit->hdr.num_cmdbufs,
						 sizeof(*submit->cmdbufs),
						 &buf, &remaining);
		else if (submit->relocs_done < submit->hdr.num_relocs)
			ret = nvhost_submit_copy(submit->relocs,
						 &submit->relocs_done,
						 submit->hdr.num_relocs,
						 sizeof(*submit->relocs),
						 &buf, &remaining);
		else if (submit->waitchks_done < submit->hdr.num_waitchks)
			ret = nvhost_submit_copy(submit->waitchks,
						 &submit->waitchks_done,
						 submit->hdr.num_waitchks,
						 sizeof(*submit->waitchks),
						 &buf, &remaining);
		else if (submit->relocshifts_done < submit->num_relocshifts)
			ret = nvhost_submit_copy(submit->relocshifts,
						 &submit->relocshifts_done,
						 submit->num_relocshifts,
						 sizeof(*submit->relocshifts),
						 &buf, &remaining);
		else
			ret = -EIO;	/* more than the header announced */

		if (ret <= 0)
			break;
	}

	if (ret < 0) {
		pr_warn_ratelimited("%s: %s: submit write error %d\n",
				    ctx->dev->misc.name, current->comm, ret);
		nvhost_channel_submit_reset(ctx);
	}

unlock:
	mutex_unlock(&ctx->lock);
	return ret < 0 ? ret : count - remaining;
}

static int nvhost_channel_open(struct inode *inode, struct file *filp)
{
	/* misc_open() sets private_data to the struct miscdevice */
	struct nvhost_channel_dev *dev =
		container_of(filp->private_data, struct nvhost_channel_dev, misc);
	struct nvhost_channel_ctx *ctx;
	struct host1x_syncpt *sp;

	sp = nvhost_channel_syncpt_get(dev);
	if (IS_ERR(sp))
		return PTR_ERR(sp);

	ctx = kzalloc_obj(*ctx);
	if (!ctx) {
		host1x_syncpt_put(sp);
		return -ENOMEM;
	}

	ctx->dev = dev;
	ctx->syncpt = sp;
	mutex_init(&ctx->lock);
	filp->private_data = ctx;

	return 0;
}

static int nvhost_channel_release(struct inode *inode, struct file *filp)
{
	struct nvhost_channel_ctx *ctx = filp->private_data;

	nvhost_submit_free(ctx->submit);
	if (ctx->nvmap)
		fput(ctx->nvmap);
	host1x_syncpt_put(ctx->syncpt);
	mutex_destroy(&ctx->lock);
	kfree(ctx);

	return 0;
}

static const struct file_operations nvhost_channel_fops = {
	.owner = THIS_MODULE,
	.open = nvhost_channel_open,
	.release = nvhost_channel_release,
	.write = nvhost_channel_write,
	.unlocked_ioctl = nvhost_channel_ioctl,
};

static const struct of_device_id nvhost_gr2d_match[] = {
	{ .compatible = "nvidia,tegra114-gr2d" },
	{ .compatible = "nvidia,tegra30-gr2d" },
	{ .compatible = "nvidia,tegra20-gr2d" },
	{ }
};

static const struct of_device_id nvhost_gr3d_match[] = {
	{ .compatible = "nvidia,tegra114-gr3d" },
	{ .compatible = "nvidia,tegra30-gr3d" },
	{ .compatible = "nvidia,tegra20-gr3d" },
	{ }
};

static struct nvhost_channel_dev nvhost_channels[] = {
	{
		.misc = {
			.minor = MISC_DYNAMIC_MINOR,
			.name = "nvhost-gr2d",
			.fops = &nvhost_channel_fops,
		},
		.engine = nvhost_gr2d_match,
		.want_syncpt1 = true,
	},
	{
		.misc = {
			.minor = MISC_DYNAMIC_MINOR,
			.name = "nvhost-gr3d",
			.fops = &nvhost_channel_fops,
		},
		.engine = nvhost_gr3d_match,
	},
};

int nvhost_channel_init(void)
{
	int i, err;

	for (i = 0; i < ARRAY_SIZE(nvhost_channels); i++) {
		err = misc_register(&nvhost_channels[i].misc);
		if (err)
			goto err_deregister;
	}

	return 0;

err_deregister:
	while (i--)
		misc_deregister(&nvhost_channels[i].misc);
	return err;
}

void nvhost_channel_exit(void)
{
	int i;

	for (i = ARRAY_SIZE(nvhost_channels) - 1; i >= 0; i--) {
		misc_deregister(&nvhost_channels[i].misc);
		if (nvhost_channels[i].syncpt1)
			host1x_syncpt_put(nvhost_channels[i].syncpt1);
	}
}
