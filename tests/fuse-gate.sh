#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A file server mounted in a view, without privilege and without the setuid
# fusermount; it ends with the view. And the kernel's 9P client: recorded,
# whichever way it answers. (Run by "make check" under timeout.)
. "$(dirname "$0")/lib.sh"
need_views
[ -x "$HERE/fusehello" ] || { echo "SKIP: fusehello not built"; exit 77; }
[ -r /dev/fuse ] && [ -w /dev/fuse ] || { echo "SKIP: no /dev/fuse"; exit 77; }

mkdir "$T/f" "$T/n"
out=$("$S" -e "mount fuse $T/f $HERE/fusehello %f served-$$" . cat "$T/f/hello" 2> "$T/err"); rc=$?
if [ $rc != 0 ] && grep -q "Operation not permitted" "$T/err"; then
    echo "SKIP: FUSE mounts are not permitted here: $(cat "$T/err")"; exit 77
fi
is "served-$$" "$out" "a FUSE server's file is read in the view"
is "hello" "$("$S" -e "mount fuse $T/f $HERE/fusehello %f x" . ls "$T/f")" "its directory is listed"
is "" "$(ls "$T/f")" "nothing is mounted outside the view"
# The server must end when the view's last process has gone.
n=0; while pgrep -f "fusehello /dev/fd/[0-9]* served-$$" > /dev/null && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
pgrep -f "fusehello /dev/fd/[0-9]* served-$$" > /dev/null && fail "the file server outlived its view" || pass "the file server ended with its view"
"$S" -e "mount fuse $T/f $T/no-such-server %f" . cat "$T/f/hello" > /dev/null 2>&1; [ $? != 0 ] && pass "a server that cannot start gives errors, not a hang" || fail "read from a dead server worked"

# The kernel's own 9P client needs a right no user namespace gives (v9fs
# is not marked FS_USERNS_MOUNT); when a kernel allows it this line says so.
"$S" -e "mount v9fs $T/no-socket $T/n" . true 2> "$T/err"
if grep -q "Operation not permitted" "$T/err"; then
    pass "kernel 9P mount in a view: refused by this kernel (EPERM) -- as DESIGN.md records"
else
    pass "kernel 9P mount in a view: NOT refused for lack of privilege: $(cat "$T/err") -- update DESIGN.md"
fi
finish
