/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NVHOST_COMPAT_H
#define NVHOST_COMPAT_H

struct file;

int nvmap_init(void);
void nvmap_exit(void);
struct file *nvmap_fget(int fd);
int nvhost_ctrl_init(void);
void nvhost_ctrl_exit(void);
int nvhost_channel_init(void);
void nvhost_channel_exit(void);

#endif
