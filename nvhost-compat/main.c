// SPDX-License-Identifier: GPL-2.0-only
/*
 * nvhost/nvmap compatibility layer on top of host1x and Tegra DRM, for running
 * the L4T userspace blobs. Out-of-tree, not meant for upstream.
 */

#include <linux/module.h>

#include "nvhost_compat.h"

static int __init nvhost_compat_init(void)
{
	int err;

	err = nvmap_init();
	if (err)
		return err;

	err = nvhost_ctrl_init();
	if (err)
		goto err_nvmap;

	err = nvhost_channel_init();
	if (err)
		goto err_ctrl;

	return 0;

err_ctrl:
	nvhost_ctrl_exit();
err_nvmap:
	nvmap_exit();
	return err;
}
module_init(nvhost_compat_init);

static void __exit nvhost_compat_exit(void)
{
	nvhost_channel_exit();
	nvhost_ctrl_exit();
	nvmap_exit();
}
module_exit(nvhost_compat_exit);

MODULE_DESCRIPTION("nvhost/nvmap compatibility layer for Tegra");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
