#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Propagation: a drive mounted on the host after a view started appears in
# the view; nothing mounted in a view appears outside it. The "host" here is
# an outer namespace of the gate's own (root in a user namespace, mounts
# shared among themselves, private toward the real host): the gate never
# mounts on the real system. (Run by "make check" under timeout.)
. "$(dirname "$0")/lib.sh"
need_views
unshare -r -m --propagation private true 2> /dev/null || { echo "SKIP: cannot make the stand-in host namespace"; exit 77; }

mkdir "$T/late" "$T/inview" "$T/before"
cat > "$T/host.sh" <<'X'
# Runs as the stand-in host: $1 = sg-ns, $2 = scratch, $3 = how the view is started
S=$1; T=$2; HOW=$3
mount --make-rshared / || exit 3
case $HOW in
root) run() { "$@"; } ;;
# An ordinary user of the stand-in host (a subordinate uid, no rights): the
# launcher has to make a user namespace of its own, as on a real system.
user) run() { setpriv --reuid=1 --regid=1 --clear-groups "$@"; } ;;
esac
mount -t tmpfs none "$T/before" && touch "$T/before/mark"
run "$S" -e "mount tmpfs $T/inview" . sh -c "
    grep -q Cap /proc/self/status
    touch $T/inview/mark
    [ -e $T/before/mark ] && echo before-seen > $T/$HOW.before
    readlink /proc/self/ns/user > $T/$HOW.userns
    touch $T/$HOW.ready
    n=0; while [ ! -e $T/late/mark ] && [ \$n -lt 100 ]; do sleep 0.1; n=\$((n + 1)); done
    [ -e $T/late/mark ] && echo late-seen > $T/$HOW.late
    umount $T/late 2> /dev/null && echo could-unmount > $T/$HOW.umount
    touch $T/$HOW.done" &
n=0; while [ ! -e "$T/$HOW.ready" ] && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
# The view runs. Now the host mounts a drive.
mount -t tmpfs none "$T/late" && touch "$T/late/mark"
n=0; while [ ! -e "$T/$HOW.done" ] && [ $n -lt 150 ]; do sleep 0.1; n=$((n + 1)); done
[ -e "$T/inview/mark" ] && echo leaked > "$T/$HOW.leak"
[ -e "$T/late/mark" ] && echo host-keeps > "$T/$HOW.hostkeeps"
readlink /proc/self/ns/user > "$T/$HOW.hostuserns"
wait
umount "$T/late" "$T/before"
X
chmod 777 "$T" "$T/late" "$T/inview" "$T/before"; chmod 644 "$T/host.sh"
for how in root user; do
    if [ $how = root ]; then map="-r"; else
        # Needs subordinate uids (newuidmap); not to be had inside "unshare -r".
        map="--map-root-user --map-auto"
        # shellcheck disable=SC2086
        if ! command -v setpriv > /dev/null || ! unshare $map true 2> /dev/null; then
            pass "(no subordinate uids here: the ordinary-user rows are skipped)"; continue
        fi
    fi
    # shellcheck disable=SC2086
    timeout 60 unshare $map -m --propagation private sh "$T/host.sh" "$S" "$T" $how 2> "$T/$how.err"
    is 0 $? "$how: stand-in host ran"
    is "before-seen" "$(cat "$T/$how.before" 2> /dev/null)" "$how: what was mounted before is in the view"
    is "late-seen" "$(cat "$T/$how.late" 2> /dev/null)" "$how: a mount made on the host after the view started appears in the view"
    [ ! -e "$T/$how.leak" ] && pass "$how: a mount made in the view is not seen on the host" || fail "$how: the view's mount reached the host"
    is "host-keeps" "$(cat "$T/$how.hostkeeps" 2> /dev/null)" "$how: the host's mount is still there after the view ended"
    if [ $how = user ]; then
        [ "$(cat "$T/user.userns")" != "$(cat "$T/user.hostuserns")" ] && pass "user: the view was in a user namespace of its own" || fail "user: no user namespace was made (row did not test what it says)"
    fi
done
[ ! -e "$T/late/mark" ] && [ ! -e "$T/inview/mark" ] && pass "nothing is mounted outside the stand-in host" || fail "a mount reached the gate's own namespace"
finish
