/*
 * vfs.c - virtual filesystem inside a single binary container file.
 *
 * On-disk layout (all blocks are VFS_BLOCK_SIZE bytes):
 *   block 0      superblock
 *   block 1      free-block bitmap (1 bit per block, 1 = in use)
 *   blocks 2..5  inode table (128 inodes x 128 bytes)
 *   blocks 6..   data blocks and indirect blocks
 *
 * The host is reached only through creat(), open(), read(), write(), lseek(),
 * close(), plus fsync(), flock() and fstat() for durability and safety.
 *
 * Write ordering (protects against the process dying mid-operation):
 *   allocate:  zero block -> mark bitmap -> store pointer in inode
 *   free:      clear inode -> clear bitmap
 * An interruption can therefore leak blocks, but never leaves an inode pointing
 * at a block that is free. Power-loss safety would additionally need a journal.
 *
 * The integers are stored in host byte order. The library is not thread-safe.
 */
#include "vfs.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>

#define VFS_MAGIC     0x31534656u   /* "VFS1" */
#define VFS_VERSION   1u
#define BITMAP_BLOCK  1u
#define ITABLE_BLOCK  2u
#define ITABLE_BLOCKS 4u
#define DATA_START    (ITABLE_BLOCK + ITABLE_BLOCKS)

/* ---------------------------------------------------------------- types */

typedef struct {
    uint32_t magic, version, block_size, total_blocks, inode_count, data_start;
} superblock_t;

/* A flat directory: each inode carries its own name. 128 bytes on disk. */
typedef struct {
    uint32_t used;
    char     name[VFS_NAME_MAX + 1];
    uint32_t reserved;
    uint64_t size;
    uint32_t direct[VFS_DIRECT];    /* 0 = hole (block 0 is the superblock) */
    uint32_t indirect;              /* block holding VFS_PTRS more pointers */
} inode_t;

_Static_assert(sizeof(inode_t) == 128, "inode must be 128 bytes");
_Static_assert(VFS_MAX_FILES * sizeof(inode_t) == ITABLE_BLOCKS * VFS_BLOCK_SIZE,
               "inode table size mismatch");

/* One open-file description; kept in memory only. */
typedef struct {
    int      used;
    int      ino;
    int      flags;
    uint64_t offset;
} openfile_t;

struct vfs {
    int          hostfd;                    /* descriptor of the container */
    superblock_t sb;
    uint8_t      bitmap[VFS_BLOCK_SIZE];    /* cached, written through */
    inode_t      inodes[VFS_MAX_FILES];     /* cached, written through */
    openfile_t   files[VFS_MAX_OPEN];
};

/* ---------------------------------------------------------------- host I/O */

/* Position the container and transfer exactly len bytes. read() and write()
 * may move fewer bytes than asked, or be interrupted, so loop until done. */
static int host_io(int fd, uint64_t pos, void *buf, size_t len, int writing)
{
    uint8_t *p = buf;

    if (lseek(fd, (off_t)pos, SEEK_SET) == (off_t)-1)
        return -1;
    while (len > 0) {
        ssize_t n = writing ? write(fd, p, len) : read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {               /* container is shorter than expected */
            errno = EIO;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static uint64_t block_pos(uint32_t blk)
{
    return (uint64_t)blk * VFS_BLOCK_SIZE;
}

/* ---------------------------------------------------------------- bitmap */

static int bit_get(const uint8_t *map, uint32_t i) { return (map[i / 8] >> (i % 8)) & 1; }
static void bit_set(uint8_t *map, uint32_t i) { map[i / 8] |= (uint8_t)(1u << (i % 8)); }
static void bit_clear(uint8_t *map, uint32_t i) { map[i / 8] &= (uint8_t)~(1u << (i % 8)); }

static int bitmap_flush(vfs_t *fs)
{
    return host_io(fs->hostfd, block_pos(BITMAP_BLOCK), fs->bitmap, VFS_BLOCK_SIZE, 1);
}

/* First-fit allocation. Returns a zero-filled block, or 0 with errno set. */
static uint32_t block_alloc(vfs_t *fs)
{
    static const uint8_t zeros[VFS_BLOCK_SIZE];

    for (uint32_t b = fs->sb.data_start; b < fs->sb.total_blocks; b++) {
        if (bit_get(fs->bitmap, b))
            continue;
        /* Zero first so old data from a deleted file can never be read. */
        if (host_io(fs->hostfd, block_pos(b), (void *)zeros, VFS_BLOCK_SIZE, 1))
            return 0;
        bit_set(fs->bitmap, b);
        if (bitmap_flush(fs)) {
            bit_clear(fs->bitmap, b);
            return 0;
        }
        return b;
    }
    errno = ENOSPC;
    return 0;
}

uint32_t vfs_free_blocks(const vfs_t *fs)
{
    uint32_t n = 0;
    for (uint32_t b = fs->sb.data_start; b < fs->sb.total_blocks; b++)
        n += !bit_get(fs->bitmap, b);
    return n;
}

/* ---------------------------------------------------------------- inodes */

static int inode_flush(vfs_t *fs, int ino)
{
    uint64_t pos = block_pos(ITABLE_BLOCK) + (uint64_t)ino * sizeof(inode_t);
    return host_io(fs->hostfd, pos, &fs->inodes[ino], sizeof(inode_t), 1);
}

static int name_valid(const char *name)
{
    if (!name || !*name) {
        errno = ENOENT;
        return 0;
    }
    if (strnlen(name, VFS_NAME_MAX + 1) > VFS_NAME_MAX) {
        errno = ENAMETOOLONG;
        return 0;
    }
    if (strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) {
        errno = EINVAL;             /* the directory is flat */
        return 0;
    }
    return 1;
}

static int inode_find(const vfs_t *fs, const char *name)
{
    for (int i = 0; i < VFS_MAX_FILES; i++)
        if (fs->inodes[i].used && !strcmp(fs->inodes[i].name, name))
            return i;
    return -1;
}

/* Map file block number fbn to a container block. With alloc set, missing
 * blocks are created. *out == 0 means "hole". The caller flushes the inode. */
static int bmap(vfs_t *fs, inode_t *in, uint32_t fbn, int alloc, uint32_t *out)
{
    *out = 0;
    if (fbn < VFS_DIRECT) {
        if (!in->direct[fbn] && alloc && !(in->direct[fbn] = block_alloc(fs)))
            return -1;
        *out = in->direct[fbn];
        return 0;
    }

    uint32_t idx = fbn - VFS_DIRECT;
    if (!in->indirect) {
        if (!alloc)
            return 0;
        if (!(in->indirect = block_alloc(fs)))
            return -1;
    }
    uint64_t slot = block_pos(in->indirect) + idx * sizeof(uint32_t);
    uint32_t blk;
    if (host_io(fs->hostfd, slot, &blk, sizeof blk, 0))
        return -1;
    if (!blk && alloc) {
        if (!(blk = block_alloc(fs)))
            return -1;
        if (host_io(fs->hostfd, slot, &blk, sizeof blk, 1))
            return -1;
    }
    *out = blk;
    return 0;
}

/* Release all data of an inode and set its size to 0. If remove is set the
 * directory entry is deleted too. The inode is cleared on disk BEFORE the
 * bitmap bits, per the write-ordering rule above. */
static int inode_release(vfs_t *fs, int ino, int remove)
{
    inode_t old = fs->inodes[ino];
    uint32_t ptrs[VFS_PTRS] = {0};

    if (old.indirect &&
        host_io(fs->hostfd, block_pos(old.indirect), ptrs, sizeof ptrs, 0))
        return -1;

    inode_t *in = &fs->inodes[ino];
    if (remove) {
        memset(in, 0, sizeof *in);
    } else {
        in->size = 0;
        in->indirect = 0;
        memset(in->direct, 0, sizeof in->direct);
    }
    if (inode_flush(fs, ino)) {
        *in = old;
        return -1;
    }

    for (int i = 0; i < VFS_DIRECT; i++)
        if (old.direct[i])
            bit_clear(fs->bitmap, old.direct[i]);
    for (size_t i = 0; i < VFS_PTRS; i++)
        if (ptrs[i])
            bit_clear(fs->bitmap, ptrs[i]);
    if (old.indirect)
        bit_clear(fs->bitmap, old.indirect);
    return bitmap_flush(fs);
}

/* ---------------------------------------------------------------- checking */

/* Validate one block pointer and count it; used by vfs_check(). */
static int claim(vfs_t *fs, uint8_t *seen, uint32_t blk)
{
    if (!blk)
        return 0;
    if (blk < fs->sb.data_start || blk >= fs->sb.total_blocks ||
        !bit_get(fs->bitmap, blk) || bit_get(seen, blk))
        return -1;                  /* out of range, free, or shared */
    bit_set(seen, blk);
    return 0;
}

int vfs_check(vfs_t *fs, uint32_t *leaked)
{
    uint8_t seen[VFS_BLOCK_SIZE] = {0};
    uint32_t ptrs[VFS_PTRS];

    for (int i = 0; i < VFS_MAX_FILES; i++) {
        const inode_t *in = &fs->inodes[i];
        if (!in->used)
            continue;
        if (!memchr(in->name, '\0', sizeof in->name) || in->size > VFS_MAX_FILE ||
            inode_find(fs, in->name) != i)          /* duplicate name */
            goto corrupt;
        for (int d = 0; d < VFS_DIRECT; d++)
            if (claim(fs, seen, in->direct[d]))
                goto corrupt;
        if (!in->indirect)
            continue;
        if (claim(fs, seen, in->indirect))
            goto corrupt;
        if (host_io(fs->hostfd, block_pos(in->indirect), ptrs, sizeof ptrs, 0))
            return -1;
        for (size_t p = 0; p < VFS_PTRS; p++)
            if (claim(fs, seen, ptrs[p]))
                goto corrupt;
    }
    if (leaked) {
        *leaked = 0;
        for (uint32_t b = fs->sb.data_start; b < fs->sb.total_blocks; b++)
            *leaked += bit_get(fs->bitmap, b) && !bit_get(seen, b);
    }
    return 0;
corrupt:
    errno = EINVAL;
    return -1;
}

/* ---------------------------------------------------------------- lifecycle */

int vfs_format(const char *path, uint32_t total_blocks)
{
    if (total_blocks < VFS_MIN_BLOCKS || total_blocks > VFS_MAX_BLOCKS) {
        errno = EINVAL;
        return -1;
    }

    /* creat() yields a write-only descriptor, so reopen read/write. It is not
     * used to truncate an existing image until that image has been locked. */
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        if (errno != ENOENT)
            return -1;
        int cfd = creat(path, 0644);
        if (cfd < 0 || close(cfd))
            return -1;
        if ((fd = open(path, O_RDWR)) < 0)
            return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB))
        goto fail;
    int tfd = creat(path, 0644);            /* truncate the locked image */
    if (tfd < 0 || close(tfd))
        goto fail;

    uint8_t block[VFS_BLOCK_SIZE] = {0};
    for (uint32_t b = 0; b < total_blocks; b++)     /* reserve the full size */
        if (host_io(fd, block_pos(b), block, sizeof block, 1))
            goto fail;

    for (uint32_t b = 0; b < DATA_START; b++)       /* metadata is in use */
        bit_set(block, b);
    if (host_io(fd, block_pos(BITMAP_BLOCK), block, sizeof block, 1))
        goto fail;

    /* The superblock goes last: a half-formatted image will not mount. */
    superblock_t sb = { VFS_MAGIC, VFS_VERSION, VFS_BLOCK_SIZE,
                        total_blocks, VFS_MAX_FILES, DATA_START };
    if (fsync(fd) || host_io(fd, 0, &sb, sizeof sb, 1) || fsync(fd))
        goto fail;
    return close(fd);

fail: {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
}

vfs_t *vfs_mount(const char *path)
{
    vfs_t *fs = calloc(1, sizeof *fs);
    struct stat st;

    if (!fs)
        return NULL;
    if ((fs->hostfd = open(path, O_RDWR)) < 0) {
        free(fs);
        return NULL;
    }
    /* One mount at a time: two cached bitmaps would corrupt the image. */
    if (flock(fs->hostfd, LOCK_EX | LOCK_NB) || fstat(fs->hostfd, &st))
        goto fail;
    if (st.st_size < (off_t)block_pos(DATA_START))
        goto invalid;
    if (host_io(fs->hostfd, 0, &fs->sb, sizeof fs->sb, 0))
        goto fail;
    if (fs->sb.magic != VFS_MAGIC || fs->sb.version != VFS_VERSION ||
        fs->sb.block_size != VFS_BLOCK_SIZE || fs->sb.inode_count != VFS_MAX_FILES ||
        fs->sb.data_start != DATA_START || fs->sb.total_blocks < VFS_MIN_BLOCKS ||
        fs->sb.total_blocks > VFS_MAX_BLOCKS ||
        st.st_size < (off_t)block_pos(fs->sb.total_blocks))
        goto invalid;
    if (host_io(fs->hostfd, block_pos(BITMAP_BLOCK), fs->bitmap, VFS_BLOCK_SIZE, 0) ||
        host_io(fs->hostfd, block_pos(ITABLE_BLOCK), fs->inodes, sizeof fs->inodes, 0) ||
        vfs_check(fs, NULL))        /* refuse damaged metadata */
        goto fail;
    return fs;

invalid:
    errno = EINVAL;
fail: {
        int e = errno;
        close(fs->hostfd);
        free(fs);
        errno = e;
        return NULL;
    }
}

int vfs_sync(vfs_t *fs)
{
    return fsync(fs->hostfd);
}

int vfs_unmount(vfs_t *fs)
{
    int rc = fsync(fs->hostfd);
    if (close(fs->hostfd))          /* closing also drops the lock */
        rc = -1;
    free(fs);
    return rc;
}

/* ---------------------------------------------------------------- files */

static openfile_t *get_file(vfs_t *fs, int fd)
{
    if (fd < 0 || fd >= VFS_MAX_OPEN || !fs->files[fd].used) {
        errno = EBADF;
        return NULL;
    }
    return &fs->files[fd];
}

int vfs_open(vfs_t *fs, const char *name, int flags)
{
    int acc = flags & O_ACCMODE;

    if (!name_valid(name))
        return -1;
    if (acc == O_ACCMODE || (flags & ~(O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND)) ||
        ((flags & O_TRUNC) && acc == O_RDONLY)) {
        errno = EINVAL;
        return -1;
    }

    /* Reserve the descriptor first so failure has no side effects on disk. */
    int fd = 0;
    while (fd < VFS_MAX_OPEN && fs->files[fd].used)
        fd++;
    if (fd == VFS_MAX_OPEN) {
        errno = EMFILE;
        return -1;
    }

    int ino = inode_find(fs, name);
    if (ino >= 0) {
        if ((flags & O_CREAT) && (flags & O_EXCL)) {
            errno = EEXIST;
            return -1;
        }
        if ((flags & O_TRUNC) && inode_release(fs, ino, 0))
            return -1;
    } else {
        if (!(flags & O_CREAT)) {
            errno = ENOENT;
            return -1;
        }
        for (ino = 0; ino < VFS_MAX_FILES && fs->inodes[ino].used; ino++)
            ;
        if (ino == VFS_MAX_FILES) {
            errno = ENOSPC;
            return -1;
        }
        inode_t *in = &fs->inodes[ino];
        memset(in, 0, sizeof *in);
        in->used = 1;
        strcpy(in->name, name);     /* length checked by name_valid() */
        if (inode_flush(fs, ino)) {
            in->used = 0;
            return -1;
        }
    }

    fs->files[fd] = (openfile_t){ .used = 1, .ino = ino, .flags = flags, .offset = 0 };
    return fd;
}

int vfs_creat(vfs_t *fs, const char *name)
{
    return vfs_open(fs, name, O_WRONLY | O_CREAT | O_TRUNC);
}

int vfs_close(vfs_t *fs, int fd)
{
    openfile_t *f = get_file(fs, fd);
    if (!f)
        return -1;
    f->used = 0;
    return 0;
}

ssize_t vfs_read(vfs_t *fs, int fd, void *buf, size_t count)
{
    openfile_t *f = get_file(fs, fd);
    if (!f)
        return -1;
    if ((f->flags & O_ACCMODE) == O_WRONLY) {
        errno = EBADF;
        return -1;
    }

    inode_t *in = &fs->inodes[f->ino];
    if (f->offset >= in->size)
        return 0;                               /* end of file */
    if (count > in->size - f->offset)
        count = (size_t)(in->size - f->offset); /* short read at EOF */

    uint8_t *out = buf;
    size_t done = 0;
    while (done < count) {
        uint32_t within = (uint32_t)(f->offset % VFS_BLOCK_SIZE), blk;
        size_t chunk = VFS_BLOCK_SIZE - within;
        if (chunk > count - done)
            chunk = count - done;
        if (bmap(fs, in, (uint32_t)(f->offset / VFS_BLOCK_SIZE), 0, &blk))
            break;
        if (!blk)
            memset(out + done, 0, chunk);       /* holes read as zeros */
        else if (host_io(fs->hostfd, block_pos(blk) + within, out + done, chunk, 0))
            break;
        done += chunk;
        f->offset += chunk;
    }
    return (done || !count) ? (ssize_t)done : -1;
}

ssize_t vfs_write(vfs_t *fs, int fd, const void *buf, size_t count)
{
    openfile_t *f = get_file(fs, fd);
    if (!f)
        return -1;
    if ((f->flags & O_ACCMODE) == O_RDONLY) {
        errno = EBADF;
        return -1;
    }
    if (count == 0)
        return 0;

    inode_t *in = &fs->inodes[f->ino];
    if (f->flags & O_APPEND)                    /* always write at the end */
        f->offset = in->size;
    if (f->offset >= VFS_MAX_FILE) {
        errno = EFBIG;
        return -1;
    }
    if (count > VFS_MAX_FILE - f->offset)
        count = (size_t)(VFS_MAX_FILE - f->offset);

    const uint8_t *src = buf;
    size_t done = 0;
    int err = 0;
    while (done < count) {
        uint32_t within = (uint32_t)(f->offset % VFS_BLOCK_SIZE), blk;
        size_t chunk = VFS_BLOCK_SIZE - within;
        if (chunk > count - done)
            chunk = count - done;
        if (bmap(fs, in, (uint32_t)(f->offset / VFS_BLOCK_SIZE), 1, &blk) ||
            host_io(fs->hostfd, block_pos(blk) + within, (void *)(src + done), chunk, 1)) {
            err = errno;
            break;
        }
        done += chunk;
        f->offset += chunk;
        if (f->offset > in->size)
            in->size = f->offset;
    }
    /* Flush even after an error: bmap() may have attached new blocks. */
    if (inode_flush(fs, f->ino))
        return -1;
    if (!done) {
        errno = err;
        return -1;
    }
    return (ssize_t)done;                       /* may be a short write */
}

off_t vfs_lseek(vfs_t *fs, int fd, off_t offset, int whence)
{
    openfile_t *f = get_file(fs, fd);
    if (!f)
        return -1;

    int64_t base;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (int64_t)f->offset; break;
    case SEEK_END: base = (int64_t)fs->inodes[f->ino].size; break;
    default:
        errno = EINVAL;
        return -1;
    }
    /* Allowed range is 0..VFS_MAX_FILE; written to avoid signed overflow. */
    if (offset < -base || offset > (int64_t)VFS_MAX_FILE - base) {
        errno = EINVAL;
        return -1;
    }
    f->offset = (uint64_t)(base + offset);
    return (off_t)f->offset;
}

int vfs_unlink(vfs_t *fs, const char *name)
{
    if (!name_valid(name))
        return -1;
    int ino = inode_find(fs, name);
    if (ino < 0) {
        errno = ENOENT;
        return -1;
    }
    for (int i = 0; i < VFS_MAX_OPEN; i++)
        if (fs->files[i].used && fs->files[i].ino == ino) {
            errno = EBUSY;          /* simpler than POSIX delayed deletion */
            return -1;
        }
    return inode_release(fs, ino, 1);
}

/* ---------------------------------------------------------------- directory */

static void fill_stat(vfs_t *fs, const inode_t *in, vfs_stat_t *st)
{
    uint32_t ptrs[VFS_PTRS], n = 0;

    memcpy(st->name, in->name, sizeof st->name);
    st->size = in->size;
    for (int i = 0; i < VFS_DIRECT; i++)
        n += in->direct[i] != 0;
    if (in->indirect) {
        n++;
        if (!host_io(fs->hostfd, block_pos(in->indirect), ptrs, sizeof ptrs, 0))
            for (size_t i = 0; i < VFS_PTRS; i++)
                n += ptrs[i] != 0;
    }
    st->blocks = n;
}

int vfs_stat(vfs_t *fs, const char *name, vfs_stat_t *st)
{
    if (!name_valid(name))
        return -1;
    int ino = inode_find(fs, name);
    if (ino < 0) {
        errno = ENOENT;
        return -1;
    }
    fill_stat(fs, &fs->inodes[ino], st);
    return 0;
}

int vfs_readdir(vfs_t *fs, int *pos, vfs_stat_t *st)
{
    while (*pos >= 0 && *pos < VFS_MAX_FILES) {
        const inode_t *in = &fs->inodes[(*pos)++];
        if (in->used) {
            fill_stat(fs, in, st);
            return 1;
        }
    }
    return 0;
}
