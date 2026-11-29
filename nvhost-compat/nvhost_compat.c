// SPDX-License-Identifier: GPL-2.0-only
/*
 * nvhost/nvmap compatibility layer on top of host1x and Tegra DRM, for running
 * the L4T userspace blobs. Out-of-tree, not meant for upstream.
 */

#include <linux/module.h>

static int __init nvhost_compat_init(void)
{
	pr_info("nvhost-compat: loaded\n");
	return 0;
}
module_init(nvhost_compat_init);

static void __exit nvhost_compat_exit(void)
{
	pr_info("nvhost-compat: unloaded\n");
}
module_exit(nvhost_compat_exit);

MODULE_DESCRIPTION("nvhost/nvmap compatibility layer for Tegra");
MODULE_LICENSE("GPL");
