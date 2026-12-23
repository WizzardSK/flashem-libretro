/* The frontend's VFS for the paths only it can open (libretro_vfs.c). */
#ifndef FLASHEM_LIBRETRO_VFS_H
#define FLASHEM_LIBRETRO_VFS_H
#include "libretro.h"

/* Asks the frontend for its VFS (version 3) and, where stdio can wrap it,
 * routes the disc paths with a scheme ("saf://...") through it (cdrom_fopen_hook). */
void flashem_vfs_init(retro_environment_t environ_cb);

#endif
