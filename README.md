# Virtual Filesystem with System Calls

A small filesystem written in C that lives inside **one binary container file**.
Create, read, write, seek, append, delete and list files without touching the
host filesystem for anything but that one file. Includes a library, a
command-line tool, an interactive shell and a Docker setup.

## Features

- `vfs_creat`, `vfs_open`, `vfs_read`, `vfs_write`, `vfs_lseek`, `vfs_close`,
  with POSIX-style behaviour and `errno` codes
- Open flags: `O_RDONLY`, `O_WRONLY`, `O_RDWR`, `O_CREAT`, `O_EXCL`, `O_TRUNC`, `O_APPEND`
- Deletion (`vfs_unlink`), directory listing (`vfs_readdir`), file info (`vfs_stat`)
- Sparse files (seeking past the end), files up to about 4 MiB
- Consistency checker run at every mount; one mount per image at a time (`flock`)
- The container is reached only through `creat`, `open`, `read`, `write`,
  `lseek` and `close`, plus `fsync`, `flock` and `fstat`

## Build and test (Linux, gcc, make)

    make          # builds libvfs.a, vfs_cli, test_vfs
    make test     # 12 library tests + a scripted shell test
    make asan     # the library tests under AddressSanitizer and UBSan
    make demo     # command-line walkthrough
    make clean

## Interactive shell

    ./vfs_cli disk.img format 1024        # once; creates a 4 MiB image (ERASES disk.img)
    ./vfs_cli disk.img shell

    vfs> write notes.txt hello
    vfs> append notes.txt more text
    vfs> cat notes.txt
    vfs> touch empty.txt
    vfs> import report.pdf report.pdf     # host file -> container
    vfs> export notes.txt copy.txt        # container -> host file
    vfs> ls
    vfs> exit

| Command | Action |
|---|---|
| `ls` | list files with size and blocks, and free blocks |
| `cat NAME` | print a file |
| `touch NAME` | create an empty file (existing files are unchanged) |
| `write NAME TEXT` | replace the file with TEXT |
| `append NAME TEXT` | add TEXT and a newline to the file |
| `rm NAME` | delete a file |
| `stat NAME` | size and blocks |
| `df` | free space |
| `import HOSTFILE NAME` | copy a host file into the container |
| `export NAME HOSTFILE` | copy a file out to the host |
| `check` | verify consistency |
| `help`, `exit` | list commands, leave |

The image stays mounted for the whole session, so another `vfs_cli` cannot open
it until you exit (it fails with "Resource temporarily unavailable").

## One-shot commands

    echo hello | ./vfs_cli disk.img write a.txt
    echo again | ./vfs_cli disk.img append a.txt
    ./vfs_cli disk.img cat a.txt
    ./vfs_cli disk.img ls
    ./vfs_cli disk.img touch empty.txt
    ./vfs_cli disk.img rm a.txt
    ./vfs_cli disk.img check

## Library use

```c
#include "vfs.h"

vfs_format("disk.img", 1024);
vfs_t *fs = vfs_mount("disk.img");
int fd = vfs_open(fs, "notes", O_RDWR | O_CREAT);
vfs_write(fs, fd, "hi", 2);
vfs_lseek(fs, fd, 0, SEEK_SET);
char buf[2];
vfs_read(fs, fd, buf, 2);
vfs_close(fs, fd);
vfs_unmount(fs);
```

Compile with `gcc -Iinclude app.c libvfs.a`. Failures return -1 (or NULL) and
set `errno`. See `include/vfs.h` for every function.

## Docker

The Dockerfile compiles a static binary, runs the tests during the build, and
ships only `vfs_cli`. The container image is kept on a volume, so it outlasts
each container.

    docker build -t vfs .
    docker run --rm -v vfsdata:/data vfs format 1024
    echo hello | docker run --rm -i -v vfsdata:/data vfs write a.txt
    docker run --rm -v vfsdata:/data vfs ls
    docker run -it --rm -v vfsdata:/data vfs shell       # interactive

The `import` and `export` shell commands see only the container's filesystem.
To reach host files, mount a folder, for example `-v "$PWD":/host`, and use
paths such as `/host/report.pdf`.

## Limits

| Item | Value |
|---|---|
| Block size | 4096 bytes |
| Image size | 16 to 32768 blocks (64 KiB to 128 MiB) |
| Files | 128, in one flat directory (no subdirectories) |
| File name | 55 characters, no `/` |
| File size | 4,243,456 bytes (about 4 MiB) |
| Open descriptors | 32 |

Not thread-safe. No journal, permissions or timestamps. Deleting an open file
fails with `EBUSY`. Images use host byte order. A killed process cannot corrupt
the image, but a power cut might, because there is no journal.

## How it works

Block 0 is the superblock, block 1 the free-block bitmap, blocks 2 to 5 the
inode table, and the rest hold data. Each inode has 12 direct block pointers
and one indirect pointer. Write ordering (allocate before linking, unlink before
freeing) means an interruption can leak blocks but not corrupt files. The
design document and project report in `docs/` give the details.

## Project layout

    vfs/
    ├── include/
    │   └── vfs.h            # public API
    ├── src/
    │   ├── vfs.c            # library
    │   └── vfs_cli.c        # command-line tool and shell
    ├── tests/
    │   ├── test_vfs.c       # library tests (TC01-TC07, EC01-EC05)
    │   └── shell_test.sh    # scripted shell test
    ├── demo.sh              # walkthrough used by `make demo`
    └── Dockerfile           # multi-stage build