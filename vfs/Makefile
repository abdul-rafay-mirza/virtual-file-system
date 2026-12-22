CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -Wpedantic -O2
CPPFLAGS += -Iinclude -D_DEFAULT_SOURCE

all: libvfs.a vfs_cli test_vfs

vfs.o: src/vfs.c include/vfs.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

libvfs.a: vfs.o
	ar rcs $@ $^

vfs_cli: src/vfs_cli.c libvfs.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -o $@

test_vfs: tests/test_vfs.c libvfs.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -o $@

test: test_vfs vfs_cli
	./test_vfs
	./tests/shell_test.sh

demo: vfs_cli
	./demo.sh

asan:
	$(CC) $(CPPFLAGS) -std=c11 -g -fsanitize=address,undefined -fno-sanitize-recover=all src/vfs.c tests/test_vfs.c -o test_asan
	./test_asan

clean:
	rm -f vfs.o libvfs.a vfs_cli test_vfs test_asan *.img host.bin

.PHONY: all test demo asan clean
