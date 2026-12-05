/**
 * @file hexahedron/task/syscalls/fsync.c
 * @brief fsync
 * 
 * 
 * @copyright
 * This file is part of the Hexahedron kernel, which is part of the Ethereal Operating System.
 * It is released under the terms of the BSD 3-clause license.
 * Please see the LICENSE file in the main repository for more details.
 * 
 * Copyright (C) 2026 Samuel Stuart
 */

#include <kernel/task/process.h>

long sys_fsync(int fd) {
    vfs_file_t *f = GET_FD_OR_ERROR(fd);
    int r = 0;

    if (f->ops && f->ops->fsync) {
        r = f->ops->fsync(f);
    } else if (f->inode->cache) {
        r = cache_syncInode(f->inode);
    }
    
    FD_FINISH(f);
    return r;
}

void sys_sync() {
    cache_sync();
}
