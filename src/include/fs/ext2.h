#ifndef MYOS_FS_EXT2_H
#define MYOS_FS_EXT2_H

#include "types.h"

bool ext2_mount(const char *mount_path);
bool ext2_is_mounted(void);
int ext2_sync(void);
void ext2_print_info(void);

#endif /* MYOS_FS_EXT2_H */
