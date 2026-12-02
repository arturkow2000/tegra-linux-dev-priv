/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NVHOST_COMPAT_H
#define NVHOST_COMPAT_H

#include <linux/types.h>

struct file;
struct host1x_bo;
struct host1x_syncpt;

int nvmap_init(void);
void nvmap_exit(void);
struct file *nvmap_fget(int fd);
struct host1x_bo *nvmap_bo_get(struct file *nvmap, u32 id, size_t *size);
void nvmap_check_user(struct host1x_bo *bo, const char *engine);
int nvhost_ctrl_init(void);
void nvhost_ctrl_exit(void);
int nvhost_channel_init(void);
void nvhost_channel_exit(void);
struct host1x_syncpt *nvhost_channel_find_syncpt(u32 id, bool *client_managed);

#endif
