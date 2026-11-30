// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/nvhost-ctrl: syncpoints, module mutexes and register access for the
 * L4T blobs. Only GET_VERSION is implemented so far, the rest are stubs.
 */

#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/sched.h>
#include <linux/uaccess.h>

#include "nvhost_compat.h"
#include "nvhost_abi.h"

/* the largest argument, the ioctl numbers encode the sizes */
#define NVHOST_CTRL_MAX_ARG_SIZE sizeof(struct nvhost_ctrl_module_regrdwr_args)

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

static long nvhost_ctrl_ioctl(struct file *filp, unsigned int cmd,
			      unsigned long arg)
{
	u8 buf[NVHOST_CTRL_MAX_ARG_SIZE];
	void __user *uarg = (void __user *)arg;
	int err;

	if (_IOC_TYPE(cmd) != NVHOST_IOCTL_MAGIC ||
	    _IOC_SIZE(cmd) > sizeof(buf))
		return -ENOTTY;

	if ((_IOC_DIR(cmd) & _IOC_WRITE) &&
	    copy_from_user(buf, uarg, _IOC_SIZE(cmd)))
		return -EFAULT;

	switch (cmd) {
	case NVHOST_IOCTL_CTRL_SYNCPT_READ:
	case NVHOST_IOCTL_CTRL_SYNCPT_INCR:
	case NVHOST_IOCTL_CTRL_SYNCPT_WAIT:
	case NVHOST_IOCTL_CTRL_MODULE_MUTEX:
	case NVHOST_IOCTL_CTRL_MODULE_REGRDWR:
	case NVHOST_IOCTL_CTRL_SYNCPT_WAITEX:
		err = nvhost_ctrl_stub(cmd);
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

static const struct file_operations nvhost_ctrl_fops = {
	.owner = THIS_MODULE,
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
