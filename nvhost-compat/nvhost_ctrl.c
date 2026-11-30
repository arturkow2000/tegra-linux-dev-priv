// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/nvhost-ctrl: syncpoints, module mutexes and register access for the
 * L4T blobs, on top of host1x. Implemented so far: GET_VERSION and the
 * SYNCPT_* ioctls, the rest are stubs.
 */

#include <linux/fs.h>
#include <linux/host1x.h>
#include <linux/jiffies.h>
#include <linux/miscdevice.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "nvhost_compat.h"
#include "nvhost_abi.h"

/* the largest argument, the ioctl numbers encode the sizes */
#define NVHOST_CTRL_MAX_ARG_SIZE sizeof(struct nvhost_ctrl_module_regrdwr_args)

/* One per open file */
struct nvhost_ctrl_ctx {
	struct platform_device *pdev;	/* host1x, kept resumed */
	struct host1x *host1x;
};

static const struct of_device_id nvhost_host1x_match[] = {
	{ .compatible = "nvidia,tegra114-host1x" },
	{ .compatible = "nvidia,tegra30-host1x" },
	{ .compatible = "nvidia,tegra20-host1x" },
	{ }
};

static int nvhost_ctrl_stub(unsigned int cmd)
{
	pr_warn_ratelimited("nvhost-ctrl: %s: ioctl %u not implemented\n",
			    current->comm, _IOC_NR(cmd));
	return -EOPNOTSUPP;
}

static int nvhost_ctrl_get_version(struct nvhost_get_param_args *args)
{
	args->value = NVHOST_SUBMIT_VERSION_MAX_SUPPORTED;
	return 0;
}

/* Downstream read any syncpoint from the hardware, so does this. */
static int nvhost_ctrl_syncpt_read(struct nvhost_ctrl_ctx *ctx,
				   struct nvhost_ctrl_syncpt_read_args *args)
{
	struct host1x_syncpt *sp;

	sp = host1x_syncpt_get_by_id_noref(ctx->host1x, args->id);
	if (!sp)
		return -EINVAL;

	args->value = host1x_syncpt_read(sp);
	return 0;
}

/*
 * Waits for any syncpoint, like downstream. The timeout is in ms, negative
 * (NVHOST_NO_TIMEOUT) waits forever and 0 only checks. Returns -EAGAIN on
 * timeout. SYNCPT_WAIT shares the layout without the value.
 */
static int nvhost_ctrl_syncpt_waitex(struct nvhost_ctrl_ctx *ctx,
				     struct nvhost_ctrl_syncpt_waitex_args *args)
{
	struct host1x_syncpt *sp;
	long timeout;

	sp = host1x_syncpt_get_by_id_noref(ctx->host1x, args->id);
	if (!sp)
		return -EINVAL;

	timeout = args->timeout < 0 ? -1 : msecs_to_jiffies(args->timeout);

	return host1x_syncpt_wait(sp, args->thresh, timeout, &args->value);
}

/*
 * Increments a syncpoint from the CPU. Downstream allowed any syncpoint, only
 * allow the channels' ones so that a client can't complete another engine's
 * or the display's fences. Like downstream, the tracked max follows only for
 * client managed syncpoints.
 */
static int nvhost_ctrl_syncpt_incr(struct nvhost_ctrl_syncpt_incr_args *args)
{
	struct host1x_syncpt *sp;
	bool client_managed;

	sp = nvhost_channel_find_syncpt(args->id, &client_managed);
	if (!sp) {
		pr_warn_ratelimited("nvhost-ctrl: %s: can't increment syncpoint %u\n",
				    current->comm, args->id);
		return -EINVAL;
	}

	if (client_managed)
		host1x_syncpt_incr_max(sp, 1);

	return host1x_syncpt_incr(sp);
}

static long nvhost_ctrl_ioctl(struct file *filp, unsigned int cmd,
			      unsigned long arg)
{
	struct nvhost_ctrl_ctx *ctx = filp->private_data;
	u8 buf[NVHOST_CTRL_MAX_ARG_SIZE] = { };
	void __user *uarg = (void __user *)arg;
	int err;

	if (_IOC_TYPE(cmd) != NVHOST_IOCTL_MAGIC ||
	    _IOC_SIZE(cmd) > sizeof(buf))
		return -ENOTTY;

	if ((_IOC_DIR(cmd) & _IOC_WRITE) &&
	    copy_from_user(buf, uarg, _IOC_SIZE(cmd)))
		return -EFAULT;

	switch (cmd) {
	case NVHOST_IOCTL_CTRL_MODULE_MUTEX:
	case NVHOST_IOCTL_CTRL_MODULE_REGRDWR:
		err = nvhost_ctrl_stub(cmd);
		break;
	case NVHOST_IOCTL_CTRL_SYNCPT_READ:
		err = nvhost_ctrl_syncpt_read(ctx, (void *)buf);
		break;
	case NVHOST_IOCTL_CTRL_SYNCPT_INCR:
		err = nvhost_ctrl_syncpt_incr((void *)buf);
		break;
	case NVHOST_IOCTL_CTRL_SYNCPT_WAIT:
	case NVHOST_IOCTL_CTRL_SYNCPT_WAITEX:
		/* buf is large enough and zeroed past what WAIT copied in */
		err = nvhost_ctrl_syncpt_waitex(ctx, (void *)buf);
		break;
	case NVHOST_IOCTL_CTRL_GET_VERSION:
		err = nvhost_ctrl_get_version((void *)buf);
		break;
	default:
		pr_warn_ratelimited("nvhost-ctrl: %s: unknown ioctl %#x\n",
				    current->comm, cmd);
		return -ENOTTY;
	}

	if (!err && (_IOC_DIR(cmd) & _IOC_READ) &&
	    copy_to_user(uarg, buf, _IOC_SIZE(cmd)))
		return -EFAULT;

	return err;
}

static int nvhost_ctrl_open(struct inode *inode, struct file *filp)
{
	struct nvhost_ctrl_ctx *ctx;
	struct device_node *np;
	int err = -ENODEV;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return -ENOMEM;

	np = of_find_matching_node(NULL, nvhost_host1x_match);
	if (np) {
		ctx->pdev = of_find_device_by_node(np);
		of_node_put(np);
	}
	if (!ctx->pdev)
		goto free;

	/* struct host1x is host1x's driver data, set once it probed */
	device_lock(&ctx->pdev->dev);
	ctx->host1x = platform_get_drvdata(ctx->pdev);
	if (ctx->host1x)
		err = pm_runtime_resume_and_get(&ctx->pdev->dev);
	device_unlock(&ctx->pdev->dev);
	if (err)
		goto put;

	filp->private_data = ctx;
	return 0;

put:
	put_device(&ctx->pdev->dev);
free:
	kfree(ctx);
	return err;
}

static int nvhost_ctrl_release(struct inode *inode, struct file *filp)
{
	struct nvhost_ctrl_ctx *ctx = filp->private_data;

	pm_runtime_put(&ctx->pdev->dev);
	put_device(&ctx->pdev->dev);
	kfree(ctx);

	return 0;
}

static const struct file_operations nvhost_ctrl_fops = {
	.owner = THIS_MODULE,
	.open = nvhost_ctrl_open,
	.release = nvhost_ctrl_release,
	.unlocked_ioctl = nvhost_ctrl_ioctl,
};

static struct miscdevice nvhost_ctrl_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "nvhost-ctrl",
	.fops = &nvhost_ctrl_fops,
};

int nvhost_ctrl_init(void)
{
	return misc_register(&nvhost_ctrl_misc);
}

void nvhost_ctrl_exit(void)
{
	misc_deregister(&nvhost_ctrl_misc);
}
