/*
 * vfs.h - public interface of a small virtual filesystem stored in ONE host file.
 *
 * Every call mirrors its POSIX namesake: it returns -1 (or NULL) on failure and
 * sets errno. Only the container is a real host file; names, descriptors and
 * offsets inside it are managed by this library.
 */
#ifndef VFS_H
#define VFS_H

#include <fcntl.h>      /* O_RDONLY, O_CREAT, ... */
#include <stdint.h>
#include <sys/types.h>  /* ssize_t, off_t */
#include <unistd.h>     /* SEEK_SET, SEEK_CUR, SEEK_END */

#define VFS_BLOCK_SIZE  4096u
#define VFS_NAME_MAX    55          /* characters, excluding the NUL */
#define VFS_MAX_FILES   128         /* number of inodes */
#define VFS_MAX_OPEN    32          /* simultaneously open descriptors */
#define VFS_DIRECT      12
#define VFS_PTRS        (VFS_BLOCK_SIZE / sizeof(uint32_t))
#define VFS_MAX_FILE    ((uint64_t)(VFS_DIRECT + VFS_PTRS) * VFS_BLOCK_SIZE)
#define VFS_MIN_BLOCKS  16u
#define VFS_MAX_BLOCKS  32768u      /* one bitmap block covers 128 MiB */

typedef struct vfs vfs_t;           /* opaque mounted filesystem */

typedef struct {
    char     name[VFS_NAME_MAX + 1];
    uint64_t size;                  /* logical length in bytes */
    uint32_t blocks;                /* blocks in use, incl. the indirect block */
} vfs_stat_t;

/* Container life cycle */
int    vfs_format(const char *path, uint32_t total_blocks);
vfs_t *vfs_mount(const char *path);
int    vfs_unmount(vfs_t *fs);
int    vfs_sync(vfs_t *fs);

/* File operations */
int     vfs_creat(vfs_t *fs, const char *name);
int     vfs_open(vfs_t *fs, const char *name, int flags);
ssize_t vfs_read(vfs_t *fs, int fd, void *buf, size_t count);
ssize_t vfs_write(vfs_t *fs, int fd, const void *buf, size_t count);
off_t   vfs_lseek(vfs_t *fs, int fd, off_t offset, int whence);
int     vfs_close(vfs_t *fs, int fd);
int     vfs_unlink(vfs_t *fs, const char *name);

/* Metadata and directory */
int vfs_stat(vfs_t *fs, const char *name, vfs_stat_t *st);
/* Iterate the directory: start with *pos = 0; returns 1 = entry, 0 = end. */
int vfs_readdir(vfs_t *fs, int *pos, vfs_stat_t *st);
uint32_t vfs_free_blocks(const vfs_t *fs);
/* Consistency check: returns 0 if sound; *leaked gets unreferenced blocks. */
int vfs_check(vfs_t *fs, uint32_t *leaked);

#endif /* VFS_H */
