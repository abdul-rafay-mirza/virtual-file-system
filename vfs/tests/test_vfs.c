/*
 * test_vfs.c - automated tests. Each test formats a fresh image, so tests are
 * independent. TC = normal behaviour, EC = edge case.
 */
#include "vfs.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#define IMG "test.img"

static int failed_checks;

#define CHECK(c) do { if (!(c)) { failed_checks++; \
    printf("    check failed, line %d: %s (errno=%s)\n", __LINE__, #c, strerror(errno)); } } while (0)
/* Expect a call to return -1 with a particular errno. */
#define FAILS(call, err) do { errno = 0; CHECK((call) == -1 && errno == (err)); } while (0)

static vfs_t *fresh(uint32_t blocks)
{
    vfs_t *fs = NULL;
    if (vfs_format(IMG, blocks) || !(fs = vfs_mount(IMG))) {
        perror("setup");
        exit(2);
    }
    return fs;
}

static void create_write_read(void)
{
    vfs_t *fs = fresh(64);
    char buf[32] = {0};
    int fd = vfs_creat(fs, "hello.txt");
    CHECK(fd >= 0);
    CHECK(vfs_write(fs, fd, "hello world", 11) == 11);
    CHECK(vfs_close(fs, fd) == 0);
    fd = vfs_open(fs, "hello.txt", O_RDONLY);
    CHECK(vfs_read(fs, fd, buf, sizeof buf) == 11);
    CHECK(!memcmp(buf, "hello world", 11));
    CHECK(vfs_read(fs, fd, buf, sizeof buf) == 0);      /* EOF */
    vfs_close(fs, fd);
    vfs_unmount(fs);
}

static void seek_and_overwrite(void)
{
    vfs_t *fs = fresh(64);
    char buf[16] = {0};
    int fd = vfs_open(fs, "s", O_RDWR | O_CREAT);
    CHECK(vfs_write(fs, fd, "0123456789", 10) == 10);
    CHECK(vfs_lseek(fs, fd, 2, SEEK_SET) == 2);
    CHECK(vfs_write(fs, fd, "AB", 2) == 2);
    CHECK(vfs_lseek(fs, fd, 1, SEEK_CUR) == 5);
    CHECK(vfs_lseek(fs, fd, -3, SEEK_END) == 7);
    CHECK(vfs_read(fs, fd, buf, 3) == 3 && !memcmp(buf, "789", 3));
    vfs_lseek(fs, fd, 0, SEEK_SET);
    CHECK(vfs_read(fs, fd, buf, 10) == 10 && !memcmp(buf, "01AB456789", 10));
    vfs_close(fs, fd);
    vfs_unmount(fs);
}

static void append_mode(void)
{
    vfs_t *fs = fresh(64);
    char buf[16] = {0};
    int fd = vfs_creat(fs, "log");
    vfs_write(fs, fd, "one;", 4);
    vfs_close(fs, fd);
    fd = vfs_open(fs, "log", O_RDWR | O_APPEND);
    CHECK(vfs_lseek(fs, fd, 0, SEEK_SET) == 0);
    CHECK(vfs_write(fs, fd, "two;", 4) == 4);           /* ignores the seek */
    vfs_lseek(fs, fd, 0, SEEK_SET);
    CHECK(vfs_read(fs, fd, buf, sizeof buf) == 8 && !memcmp(buf, "one;two;", 8));
    vfs_close(fs, fd);
    vfs_unmount(fs);
}

static void directory_and_delete(void)
{
    vfs_t *fs = fresh(64);
    vfs_stat_t st;
    int pos = 0, n = 0;
    uint32_t before = vfs_free_blocks(fs);
    const char *names[] = { "a", "b", "c" };
    for (int i = 0; i < 3; i++) {
        int fd = vfs_creat(fs, names[i]);
        vfs_write(fs, fd, "data", 4);
        vfs_close(fs, fd);
    }
    CHECK(vfs_unlink(fs, "b") == 0);
    while (vfs_readdir(fs, &pos, &st)) {
        CHECK(strcmp(st.name, "b") && st.size == 4 && st.blocks == 1);
        n++;
    }
    CHECK(n == 2);
    CHECK(vfs_free_blocks(fs) == before - 2);
    FAILS(vfs_open(fs, "b", O_RDONLY), ENOENT);
    FAILS(vfs_unlink(fs, "b"), ENOENT);
    vfs_unmount(fs);
}

static void large_file_and_persistence(void)
{
    vfs_t *fs = fresh(256);
    size_t len = 200 * 1024 + 123;                  /* needs indirect block */
    unsigned char *in = malloc(len), *out = malloc(len);
    for (size_t i = 0; i < len; i++)
        in[i] = (unsigned char)(i * 31 + i / 4096);
    int fd = vfs_creat(fs, "big.bin");
    CHECK(vfs_write(fs, fd, in, len) == (ssize_t)len);
    vfs_close(fs, fd);
    CHECK(vfs_unmount(fs) == 0);

    CHECK((fs = vfs_mount(IMG)) != NULL);           /* survives remount */
    fd = vfs_open(fs, "big.bin", O_RDONLY);
    CHECK(vfs_read(fs, fd, out, len) == (ssize_t)len);
    CHECK(!memcmp(in, out, len));
    uint32_t leaked = 99;
    CHECK(vfs_check(fs, &leaked) == 0 && leaked == 0);
    vfs_close(fs, fd);
    CHECK(vfs_unlink(fs, "big.bin") == 0);          /* frees indirect tree */
    CHECK(vfs_free_blocks(fs) == 256 - 6);
    CHECK(vfs_sync(fs) == 0);
    vfs_unmount(fs);
    free(in);
    free(out);
}

static void truncate_on_creat(void)
{
    vfs_t *fs = fresh(64);
    vfs_stat_t st;
    static char big[20000];
    uint32_t before = vfs_free_blocks(fs);
    int fd = vfs_creat(fs, "t");
    vfs_write(fs, fd, big, sizeof big);
    vfs_close(fs, fd);
    fd = vfs_creat(fs, "t");                        /* existing name */
    CHECK(fd >= 0);
    CHECK(vfs_stat(fs, "t", &st) == 0 && st.size == 0 && st.blocks == 0);
    CHECK(vfs_free_blocks(fs) == before);
    vfs_close(fs, fd);
    vfs_unmount(fs);
}

static void killed_writer(void)
{
    vfs_unmount(fresh(512));
    for (int round = 0; round < 20; round++) {
        pid_t pid = fork();
        if (pid == 0) {                 /* child: churn until killed */
            static char buf[70000];
            vfs_t *fs = vfs_mount(IMG);
            if (!fs)
                _exit(1);
            for (;;) {
                int fd = vfs_creat(fs, "churn");
                vfs_write(fs, fd, buf, sizeof buf);
                vfs_close(fs, fd);
                vfs_unlink(fs, "churn");
            }
        }
        CHECK(pid > 0);
        usleep(2000 + 700 * (unsigned)round);   /* vary the kill point */
        kill(pid, SIGKILL);
        int status = 0;
        waitpid(pid, &status, 0);
        CHECK(WIFSIGNALED(status));
        vfs_t *fs = vfs_mount(IMG);     /* mount re-runs the checker */
        CHECK(fs != NULL);
        if (fs)
            vfs_unmount(fs);
    }
}

static void disk_full(void)                         /* edge */
{
    vfs_t *fs = fresh(VFS_MIN_BLOCKS);              /* 10 data blocks */
    static char buf[16 * VFS_BLOCK_SIZE];
    int fd = vfs_creat(fs, "fill");
    CHECK(vfs_write(fs, fd, buf, sizeof buf) == 10 * VFS_BLOCK_SIZE);  /* short */
    FAILS(vfs_write(fs, fd, buf, 1), ENOSPC);
    vfs_close(fs, fd);
    CHECK(vfs_free_blocks(fs) == 0);
    CHECK(vfs_unlink(fs, "fill") == 0 && vfs_free_blocks(fs) == 10);
    vfs_unmount(fs);

    fs = fresh(20);             /* 14 blocks: 12 direct + indirect + 1 */
    fd = vfs_creat(fs, "fill");
    CHECK(vfs_write(fs, fd, buf, sizeof buf) == 13 * VFS_BLOCK_SIZE);
    uint32_t leaked = 99;
    CHECK(vfs_check(fs, &leaked) == 0 && leaked == 0);
    vfs_close(fs, fd);
    vfs_unmount(fs);
}

static void sparse_and_max_size(void)               /* edge */
{
    vfs_t *fs = fresh(64);
    vfs_stat_t st;
    char buf[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };
    const char zero[8] = {0};
    int fd = vfs_open(fs, "sparse", O_RDWR | O_CREAT);
    CHECK(vfs_lseek(fs, fd, 1000000, SEEK_SET) == 1000000);
    CHECK(vfs_write(fs, fd, "X", 1) == 1);
    vfs_stat(fs, "sparse", &st);
    CHECK(st.size == 1000001 && st.blocks == 2);    /* indirect + 1 data */
    vfs_lseek(fs, fd, 5000, SEEK_SET);
    CHECK(vfs_read(fs, fd, buf, 8) == 8 && !memcmp(buf, zero, 8));
    CHECK(vfs_lseek(fs, fd, (off_t)VFS_MAX_FILE, SEEK_SET) == (off_t)VFS_MAX_FILE);
    FAILS(vfs_write(fs, fd, "Y", 1), EFBIG);
    vfs_lseek(fs, fd, -1, SEEK_CUR);
    CHECK(vfs_write(fs, fd, "YZ", 2) == 1);         /* clipped at the limit */
    FAILS(vfs_lseek(fs, fd, 1, SEEK_CUR), EINVAL);
    FAILS(vfs_lseek(fs, fd, -1, SEEK_SET), EINVAL);
    FAILS(vfs_lseek(fs, fd, 0, 42), EINVAL);
    vfs_close(fs, fd);
    vfs_unmount(fs);
}

static void invalid_names_and_descriptors(void)     /* edge */
{
    vfs_t *fs = fresh(64);
    char longname[VFS_NAME_MAX + 2], c;
    memset(longname, 'n', sizeof longname - 1);
    longname[sizeof longname - 1] = '\0';
    FAILS(vfs_creat(fs, longname), ENAMETOOLONG);
    longname[VFS_NAME_MAX] = '\0';                  /* exactly the limit */
    int fd = vfs_creat(fs, longname);
    CHECK(fd >= 0);
    FAILS(vfs_creat(fs, ""), ENOENT);
    FAILS(vfs_creat(fs, "dir/file"), EINVAL);
    FAILS(vfs_open(fs, longname, O_RDWR | O_CREAT | O_EXCL), EEXIST);
    FAILS(vfs_read(fs, fd, &c, 1), EBADF);          /* write-only */
    FAILS(vfs_unlink(fs, longname), EBUSY);
    CHECK(vfs_close(fs, fd) == 0);
    FAILS(vfs_close(fs, fd), EBADF);                /* double close */
    FAILS(vfs_write(fs, 999, &c, 1), EBADF);
    FAILS(vfs_read(fs, -1, &c, 1), EBADF);
    fd = vfs_open(fs, longname, O_RDONLY);
    FAILS(vfs_write(fs, fd, &c, 1), EBADF);         /* read-only */
    vfs_unmount(fs);
}

static void table_limits(void)                      /* edge */
{
    vfs_t *fs = fresh(64);
    char name[16];
    for (int i = 0; i < VFS_MAX_FILES; i++) {
        snprintf(name, sizeof name, "f%d", i);
        int fd = vfs_creat(fs, name);
        CHECK(fd >= 0);
        vfs_close(fs, fd);
    }
    FAILS(vfs_creat(fs, "one-too-many"), ENOSPC);
    for (int i = 0; i < VFS_MAX_OPEN; i++)
        CHECK(vfs_open(fs, "f0", O_RDONLY) == i);
    FAILS(vfs_open(fs, "f0", O_RDONLY), EMFILE);
    vfs_unmount(fs);
}

static void corrupt_and_locked_image(void)          /* edge */
{
    vfs_t *fs = fresh(64);
    errno = 0;
    CHECK(vfs_mount(IMG) == NULL && errno == EWOULDBLOCK);  /* already mounted */
    FAILS(vfs_format(IMG, 64), EWOULDBLOCK);
    vfs_unmount(fs);

    int h = open(IMG, O_WRONLY);                    /* damage the magic number */
    CHECK(write(h, "JUNK", 4) == 4);
    close(h);
    errno = 0;
    CHECK(vfs_mount(IMG) == NULL && errno == EINVAL);

    CHECK(vfs_format(IMG, 64) == 0);
    h = open(IMG, O_WRONLY);                        /* truncated container */
    CHECK(ftruncate(h, 100) == 0);
    close(h);
    errno = 0;
    CHECK(vfs_mount(IMG) == NULL && errno == EINVAL);
    FAILS(vfs_format(IMG, VFS_MIN_BLOCKS - 1), EINVAL);

    /* Point the first file's first block outside the image. The inode table
     * starts at block 2; direct[0] is 72 bytes into the 128-byte inode. */
    CHECK(vfs_format(IMG, 64) == 0);
    fs = vfs_mount(IMG);
    int fd = vfs_creat(fs, "victim");
    CHECK(vfs_write(fs, fd, "x", 1) == 1);
    vfs_unmount(fs);
    uint32_t bad = 5000;
    h = open(IMG, O_WRONLY);
    CHECK(lseek(h, 2 * VFS_BLOCK_SIZE + 72, SEEK_SET) > 0);
    CHECK(write(h, &bad, sizeof bad) == sizeof bad);
    close(h);
    errno = 0;
    CHECK(vfs_mount(IMG) == NULL && errno == EINVAL);
}

int main(void)
{
    struct { const char *id, *name; void (*fn)(void); } t[] = {
        { "TC01", "create, write, read, EOF",           create_write_read },
        { "TC02", "lseek (SET/CUR/END) and overwrite",  seek_and_overwrite },
        { "TC03", "O_APPEND writes at end",             append_mode },
        { "TC04", "directory listing and deletion",     directory_and_delete },
        { "TC05", "large file persists across remount", large_file_and_persistence },
        { "TC06", "creat truncates and frees blocks",   truncate_on_creat },
        { "TC07", "image stays consistent after SIGKILL", killed_writer },
        { "EC01", "disk full: short write, ENOSPC",     disk_full },
        { "EC02", "sparse file and maximum size",       sparse_and_max_size },
        { "EC03", "bad names, modes, descriptors",      invalid_names_and_descriptors },
        { "EC04", "inode and descriptor tables full",   table_limits },
        { "EC05", "locked, corrupt, truncated image",   corrupt_and_locked_image },
    };
    int total = (int)(sizeof t / sizeof *t), passed = 0;

    for (int i = 0; i < total; i++) {
        int before = failed_checks;
        t[i].fn();
        int ok = failed_checks == before;
        passed += ok;
        printf("[%s] %s  %s\n", ok ? "PASS" : "FAIL", t[i].id, t[i].name);
    }
    unlink(IMG);
    printf("\n%d/%d tests passed\n", passed, total);
    return passed == total ? 0 : 1;
}
