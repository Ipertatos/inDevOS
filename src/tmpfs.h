#pragma once
/* Minimal writable ramfs mounted at /tmp (live CD Case A is FAT32 RO). */
int tmpfs_mount_tmp(void);
struct vfs_fs_ops;
struct vfs_fs_ops *tmpfs_get_ops(void);
#include <stdbool.h>
/* True when /home/user is the live CD's in-memory copy. */
bool tmpfs_home_active(void);
