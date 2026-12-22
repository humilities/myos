#ifndef MYOS_FS_PIPE_H
#define MYOS_FS_PIPE_H

#include "fs/vfs.h"

int pipe_create(struct file **out_r, struct file **out_w);

#endif /* MYOS_FS_PIPE_H */
