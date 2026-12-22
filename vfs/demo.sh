#!/bin/sh
# demo.sh - walk through the command-line tool.
set -e
CLI=${CLI:-./vfs_cli}
IMG=${IMG:-demo.img}
run() { echo "\$ $*"; sh -c "$*"; }
run "$CLI $IMG format 256"
run "echo 'hello from the container' | $CLI $IMG write greeting.txt"
run "echo 'second line' | $CLI $IMG append greeting.txt"
run "$CLI $IMG cat greeting.txt"
run "head -c 100000 /dev/urandom > host.bin"
run "$CLI $IMG write random.bin < host.bin"
run "$CLI $IMG cat random.bin | cmp - host.bin && echo 'contents identical'"
run "$CLI $IMG ls"
run "$CLI $IMG rm random.bin"
run "$CLI $IMG ls"
run "$CLI $IMG check"
rm -f host.bin "$IMG"
