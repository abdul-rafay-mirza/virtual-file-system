#!/bin/sh
# shell_test.sh - drive the interactive shell from a script and check the result.
set -e
CLI=${CLI:-./vfs_cli}; IMG=shell_test.img
trap 'rm -f $IMG host_in.txt host_out.txt out.txt' EXIT
$CLI $IMG format 64
echo "from the host" > host_in.txt
$CLI $IMG shell > out.txt <<'IN'
touch empty
write a.txt hello shell
append a.txt second line
import host_in.txt h.txt
export a.txt host_out.txt
stat a.txt
cat nosuchfile
rm empty
bogus
ls
check
IN
cat out.txt
grep -q "a.txt: 24 bytes, 1 blocks" out.txt
grep -q "unknown or incomplete command: bogus" out.txt
grep -q "filesystem OK, leaked blocks: 0" out.txt
! grep -q "^empty" out.txt
printf 'hello shell\nsecond line\n' | cmp - host_out.txt
$CLI $IMG cat h.txt | cmp - host_in.txt        # state persists after the shell exits
echo "shell test passed"
