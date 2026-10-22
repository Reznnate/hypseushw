/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 HypseusHW contributors
 *
 * The frontend's file system (RETRO_ENVIRONMENT_GET_VFS_INTERFACE) for the
 * engine: the part the core and the MP4 demuxers use.  The C library
 * replacements the engine calls (lr_fopen, lr_stat, lr_opendir, ...) are
 * declared in lr_compat.h, which every engine file includes.
 *
 * A libretro frontend can hand the core paths the C library cannot open: on
 * Android, content picked through the Storage Access Framework arrives as
 * "saf://<tree>/<path>", and libretro-common also knows "smb://" and
 * "nfs://".  Such a path, one with a URI scheme, always goes through the
 * frontend's interface.  With the Frontend File Access core option on, plain
 * paths go through it too where the platform can wrap the frontend's handle
 * in a FILE* (glibc's fopencookie, bionic's funopen); on Windows plain paths
 * stay with the C runtime.
 *
 * A relative path is joined onto the virtual working directory when one is
 * set: a batch game whose folder is a frontend path cannot chdir() there, so
 * lr_core.cpp sets it here instead, and the "." and ".." segments of a
 * frontend path are folded before the frontend sees them.
 */
#ifndef LR_VFS_H
#define LR_VFS_H

#include <stdbool.h>
#include <stdint.h>

#define LR_COMPAT_NO_RENAMES
#include "lr_compat.h"

#ifdef __cplusplus
extern "C" {
#endif

struct retro_vfs_interface;

/* The frontend's interface (version 3 or newer: files, directories, stat and
 * mkdir), or NULL for none. */
void lr_vfs_init(const struct retro_vfs_interface *iface, unsigned version);
/* Stops the helper thread (see lr_vfs.cpp); at retro_deinit. */
void lr_vfs_shutdown(void);
unsigned lr_vfs_version(void);
/* Routes plain paths through the frontend as well (the core option). */
void lr_vfs_set_route_all(bool on);
bool lr_vfs_route_all(void);

/* Resolves 'path' as the frontend's functions will see it (joined onto the
 * virtual working directory when relative, segments folded).  Returns the
 * result of lr_vfs_routed() for it. */
bool lr_vfs_resolve(const char *path, char *out, size_t outsize);

/* The virtual working directory: a frontend path, or "" for none. */
void lr_vfs_set_cwd(const char *dir);

/* The frontend's handle itself, for code that reads at offsets (the MP4
 * demuxers).  Each call is thread-safe on its own and lr_vfs_read_at() is
 * atomic.  'mode' is fopen's. */
typedef struct lr_vfs_file lr_vfs_file;
lr_vfs_file *lr_vfs_open(const char *path, const char *mode);
int64_t lr_vfs_size(lr_vfs_file *f);
int64_t lr_vfs_tell(lr_vfs_file *f);
int64_t lr_vfs_seek(lr_vfs_file *f, int64_t offset, int whence); /* new position, -1 */
int64_t lr_vfs_read(lr_vfs_file *f, void *buf, uint64_t len);
int64_t lr_vfs_read_at(lr_vfs_file *f, int64_t offset, void *buf, uint64_t len);
int64_t lr_vfs_write(lr_vfs_file *f, const void *buf, uint64_t len);
int lr_vfs_close(lr_vfs_file *f);

/* An SDL stream over the frontend's handle (NULL if it cannot be opened). */
struct SDL_IOStream;
struct SDL_IOStream *lr_vfs_open_io(const char *path, const char *mode);

/* Implemented by lr_core.cpp: a warning in the frontend's log. */
void lr_vfs_log(const char *fmt, ...);
/* Implemented by lr_core.cpp: whether the caller runs on the engine's
 * coroutine stack (its calls into the frontend take a helper thread, see
 * lr_vfs.cpp). */
bool lr_on_emu_stack(void);

#ifdef __cplusplus
}
#endif

#endif
