// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/nvhost-gr2d and /dev/nvhost-gr3d: per-engine channels for the L4T
 * blobs. Only SET_NVMAP_FD is implemented so far, the other ioctls and the
 * write() submit interface are stubs.
 */

#include <linux/file.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "nvhost_compat.h"
#include "nvhost_abi.h"

/* the largest argument, the ioctl numbers encode the sizes */
#define NVHOST_CHANNEL_MAX_ARG_SIZE sizeof(struct nvhost_submit_hdr_ext)

/* One per open file */
struct nvhost_channel_ctx {
	struct miscdevice *misc;
	struct file *nvmap;		/* /dev/nvmap file of the client */
};

static const char *nvhost_channel_name(struct file *filp)
{
	struct nvhost_channel_ctx *ctx = filp->private_data;

	return ctx->misc->name;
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
	case NVHOST_IOCTL_CHANNEL_GET_SYNCPOINTS:
	case NVHOST_IOCTL_CHANNEL_GET_WAITBASES:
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
	struct nvhost_channel_ctx *ctx;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return -ENOMEM;

	/* misc_open() sets private_data to the struct miscdevice */
	ctx->misc = filp->private_data;
	filp->private_data = ctx;

	return 0;
}

static int nvhost_channel_release(struct inode *inode, struct file *filp)
{
	struct nvhost_channel_ctx *ctx = filp->private_data;

	if (ctx->nvmap)
		fput(ctx->nvmap);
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

static struct miscdevice nvhost_channel_misc[] = {
	{
		.minor = MISC_DYNAMIC_MINOR,
		.name = "nvhost-gr2d",
		.fops = &nvhost_channel_fops,
	},
	{
		.minor = MISC_DYNAMIC_MINOR,
		.name = "nvhost-gr3d",
		.fops = &nvhost_channel_fops,
	},
};

int nvhost_channel_init(void)
{
	int i, err;

	for (i = 0; i < ARRAY_SIZE(nvhost_channel_misc); i++) {
		err = misc_register(&nvhost_channel_misc[i]);
		if (err)
			goto err_deregister;
	}

	return 0;

err_deregister:
	while (i--)
		misc_deregister(&nvhost_channel_misc[i]);
	return err;
}

void nvhost_channel_exit(void)
{
	int i;

	for (i = ARRAY_SIZE(nvhost_channel_misc) - 1; i >= 0; i--)
		misc_deregister(&nvhost_channel_misc[i]);
}
