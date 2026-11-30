// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/nvhost-gr2d and /dev/nvhost-gr3d: per-engine channels for the L4T
 * blobs. Each node is backed by the Tegra DRM client of its engine and uses
 * that client's syncpoint, which all users of the node share, like the static
 * per-engine syncpoints downstream. Only SET_NVMAP_FD, GET_SYNCPOINTS and
 * GET_WAITBASES are implemented so far, the other ioctls and the write()
 * submit interface are stubs.
 */

#include <linux/file.h>
#include <linux/fs.h>
#include <linux/host1x.h>
#include <linux/miscdevice.h>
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

/* One per open file */
struct nvhost_channel_ctx {
	struct nvhost_channel_dev *dev;
	struct host1x_syncpt *syncpt;
	struct file *nvmap;		/* /dev/nvmap file of the client */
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
	f = xchg(&ctx->nvmap, f);
	if (f)
		fput(f);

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

	switch (cmd) {
	case NVHOST_IOCTL_CHANNEL_FLUSH:
	case NVHOST_IOCTL_CHANNEL_GET_MODMUTEXES:
	case NVHOST_IOCTL_CHANNEL_NULL_KICKOFF:
	case NVHOST_IOCTL_CHANNEL_SUBMIT_EXT:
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
	default:
		pr_warn_ratelimited("%s: %s: unknown ioctl %#x\n",
				    nvhost_channel_name(filp), current->comm,
				    cmd);
		return -ENOTTY;
	}

	if (!err && (_IOC_DIR(cmd) & _IOC_READ) &&
	    copy_to_user(uarg, buf, _IOC_SIZE(cmd)))
		return -EFAULT;

	return err;
}

/* the V0 submit interface: header, cmdbufs, relocs and waitchks */
static ssize_t nvhost_channel_write(struct file *filp, const char __user *buf,
				    size_t count, loff_t *offp)
{
	pr_warn_ratelimited("%s: %s: write() submit not implemented\n",
			    nvhost_channel_name(filp), current->comm);
	return -EOPNOTSUPP;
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
	filp->private_data = ctx;

	return 0;
}

static int nvhost_channel_release(struct inode *inode, struct file *filp)
{
	struct nvhost_channel_ctx *ctx = filp->private_data;

	if (ctx->nvmap)
		fput(ctx->nvmap);
	host1x_syncpt_put(ctx->syncpt);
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
