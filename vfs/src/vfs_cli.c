/* vfs_cli.c - command-line front end for the library. */
#include "vfs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static int usage(void)
{
    fputs("usage: vfs_cli IMAGE COMMAND [ARG]\n"
          "  format [BLOCKS]  create image (default 1024 blocks = 4 MiB)\n"
          "  ls               list files\n"
          "  write NAME       replace file with stdin\n"
          "  append NAME      append stdin to file\n"
          "  cat NAME         print file\n"
          "  rm NAME          delete file\n"
          "  check            verify consistency\n"
          "  touch NAME       create an empty file\n"
          "  shell            interactive prompt (mounts once)\n", stderr);
    return 2;
}

static int fail(const char *what)
{
    perror(what);
    return 1;
}

/* stdin -> file. A short write means the filesystem or file limit is full. */
static int copy_in(vfs_t *fs, const char *name, int flags, int src)
{
    char buf[8192];
    ssize_t n;
    int fd = vfs_open(fs, name, flags), rc = 0;

    if (fd < 0)
        return fail(name);
    while ((n = read(src, buf, sizeof buf)) > 0) {
        for (ssize_t off = 0, w; off < n; off += w) {
            if ((w = vfs_write(fs, fd, buf + off, (size_t)(n - off))) < 0) {
                rc = fail(name);
                goto out;
            }
        }
    }
    if (n < 0)
        rc = fail("stdin");
out:
    vfs_close(fs, fd);
    return rc;
}

static int copy_out(vfs_t *fs, const char *name, int dst)
{
    char buf[8192];
    ssize_t n;
    int fd = vfs_open(fs, name, O_RDONLY), rc = 0;

    if (fd < 0)
        return fail(name);
    while ((n = vfs_read(fs, fd, buf, sizeof buf)) > 0) {
        for (ssize_t off = 0, w; off < n; off += w)
            if ((w = write(dst, buf + off, (size_t)(n - off))) < 0) {
                vfs_close(fs, fd);
                return fail("stdout");
            }
    }
    if (n < 0)
        rc = fail(name);
    vfs_close(fs, fd);
    return rc;
}

/* Create an empty file; an existing file is left untouched. */
static int touch(vfs_t *fs, const char *name)
{
    int fd = vfs_open(fs, name, O_WRONLY | O_CREAT);
    if (fd < 0)
        return fail(name);
    vfs_close(fs, fd);
    return 0;
}

static void list(vfs_t *fs)
{
    vfs_stat_t st;
    int pos = 0;
    printf("%-20s %10s %6s\n", "NAME", "BYTES", "BLOCKS");
    while (vfs_readdir(fs, &pos, &st))
        printf("%-20s %10llu %6u\n", st.name, (unsigned long long)st.size, st.blocks);
    printf("free blocks: %u\n", vfs_free_blocks(fs));
}

/* echo-style: store the text plus a newline. */
static int put_text(vfs_t *fs, const char *name, const char *text, int flags)
{
    int fd = vfs_open(fs, name, flags), rc = 0;
    if (fd < 0)
        return fail(name);
    if (vfs_write(fs, fd, text, strlen(text)) < 0 || vfs_write(fs, fd, "\n", 1) < 0)
        rc = fail(name);
    vfs_close(fs, fd);
    return rc;
}

static int import_file(vfs_t *fs, const char *host, const char *name)
{
    int src = open(host, O_RDONLY);
    if (src < 0)
        return fail(host);
    int rc = copy_in(fs, name, O_WRONLY | O_CREAT | O_TRUNC, src);
    close(src);
    return rc;
}

static int export_file(vfs_t *fs, const char *name, const char *host)
{
    int dst = open(host, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dst < 0)
        return fail(host);
    int rc = copy_out(fs, name, dst);
    if (close(dst))
        rc = fail(host);
    return rc;
}

/* Interactive loop: the image is mounted once, so no repeated start-up. */
static int shell(vfs_t *fs)
{
    char line[1024];
    int tty = isatty(STDIN_FILENO);

    if (tty)
        puts("vfs shell. Type 'help' for commands, 'exit' to leave.");
    for (;;) {
        if (tty) {
            fputs("vfs> ", stdout);
            fflush(stdout);
        }
        if (!fgets(line, sizeof line, stdin))
            break;
        /* Split into: command, first argument, and the rest of the line. */
        char *cmd = line, *arg = "", *rest = "";
        while (isspace((unsigned char)*cmd))
            cmd++;
        char *p = cmd;
        while (*p && !isspace((unsigned char)*p))
            p++;
        if (*p) {
            *p++ = '\0';
            while (isspace((unsigned char)*p))
                p++;
            arg = p;
            while (*p && !isspace((unsigned char)*p))
                p++;
            if (*p) {
                *p++ = '\0';
                while (isspace((unsigned char)*p))
                    p++;
                rest = p;
            }
        }
        for (char *e = rest + strlen(rest); e > rest && isspace((unsigned char)e[-1]); )
            *--e = '\0';

        if (!*cmd) {
            continue;
        } else if (!strcmp(cmd, "exit") || !strcmp(cmd, "quit")) {
            break;
        } else if (!strcmp(cmd, "help")) {
            puts("  ls                    list files\n"
                 "  cat NAME              print a file\n"
                 "  touch NAME            create an empty file\n"
                 "  write NAME TEXT       replace a file with TEXT\n"
                 "  append NAME TEXT      add TEXT and a newline to a file\n"
                 "  rm NAME               delete a file\n"
                 "  stat NAME             size and blocks\n"
                 "  df                    free space\n"
                 "  import HOSTFILE NAME  copy a host file in\n"
                 "  export NAME HOSTFILE  copy a file out to the host\n"
                 "  check                 verify consistency\n"
                 "  exit                  leave the shell");
        } else if (!strcmp(cmd, "ls")) {
            list(fs);
        } else if (!strcmp(cmd, "cat") && *arg) {
            copy_out(fs, arg, STDOUT_FILENO);
        } else if (!strcmp(cmd, "touch") && *arg) {
            touch(fs, arg);
        } else if (!strcmp(cmd, "write") && *arg) {
            put_text(fs, arg, rest, O_WRONLY | O_CREAT | O_TRUNC);
        } else if (!strcmp(cmd, "append") && *arg) {
            put_text(fs, arg, rest, O_WRONLY | O_CREAT | O_APPEND);
        } else if (!strcmp(cmd, "rm") && *arg) {
            if (vfs_unlink(fs, arg))
                fail(arg);
        } else if (!strcmp(cmd, "stat") && *arg) {
            vfs_stat_t st;
            if (vfs_stat(fs, arg, &st))
                fail(arg);
            else
                printf("%s: %llu bytes, %u blocks\n", st.name,
                       (unsigned long long)st.size, st.blocks);
        } else if (!strcmp(cmd, "df")) {
            printf("free: %u blocks (%u KiB)\n", vfs_free_blocks(fs),
                   vfs_free_blocks(fs) * (VFS_BLOCK_SIZE / 1024));
        } else if (!strcmp(cmd, "import") && *arg && *rest) {
            import_file(fs, arg, rest);
        } else if (!strcmp(cmd, "export") && *arg && *rest) {
            export_file(fs, arg, rest);
        } else if (!strcmp(cmd, "check")) {
            uint32_t leaked;
            if (vfs_check(fs, &leaked))
                fail("check");
            else
                printf("filesystem OK, leaked blocks: %u\n", leaked);
        } else {
            printf("unknown or incomplete command: %s (try 'help')\n", cmd);
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3)
        return usage();
    const char *img = argv[1], *cmd = argv[2], *arg = argc > 3 ? argv[3] : NULL;

    if (!strcmp(cmd, "format")) {
        char *end = "";
        unsigned long blocks = arg ? strtoul(arg, &end, 10) : 1024;
        if (*end || blocks > VFS_MAX_BLOCKS) {
            errno = EINVAL;
            return fail("format");
        }
        return vfs_format(img, (uint32_t)blocks) ? fail("format") : 0;
    }

    vfs_t *fs = vfs_mount(img);
    if (!fs)
        return fail(img);

    int rc = 0;
    if (!strcmp(cmd, "ls")) {
        list(fs);
    } else if (!strcmp(cmd, "write") && arg) {
        rc = copy_in(fs, arg, O_WRONLY | O_CREAT | O_TRUNC, STDIN_FILENO);
    } else if (!strcmp(cmd, "append") && arg) {
        rc = copy_in(fs, arg, O_WRONLY | O_CREAT | O_APPEND, STDIN_FILENO);
    } else if (!strcmp(cmd, "cat") && arg) {
        rc = copy_out(fs, arg, STDOUT_FILENO);
    } else if (!strcmp(cmd, "rm") && arg) {
        rc = vfs_unlink(fs, arg) ? fail(arg) : 0;
    } else if (!strcmp(cmd, "touch") && arg) {
        rc = touch(fs, arg);
    } else if (!strcmp(cmd, "shell")) {
        rc = shell(fs);
    } else if (!strcmp(cmd, "check")) {
        uint32_t leaked;
        if (vfs_check(fs, &leaked))
            rc = fail("check");
        else
            printf("filesystem OK, leaked blocks: %u\n", leaked);
    } else {
        rc = usage();
    }
    if (vfs_unmount(fs))
        rc = fail("unmount");
    return rc;
}
