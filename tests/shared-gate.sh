#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# One namespace per view and session: every start of a view joins the
# namespace the session server built for it, so its file servers exist once;
# -e gives a private copy; when the session ends nothing is left, neither
# mounts nor processes. (Run by "make check" under timeout.)
. "$(dirname "$0")/lib.sh"
need_views
[ -x "$HERE/fusehello" ] && [ -r /dev/fuse ] && [ -w /dev/fuse ] || { echo "SKIP: needs fusehello and /dev/fuse"; exit 77; }

mkdir "$T/m" "$T/f" "$T/x" "$T/sock"; chmod 700 "$T/sock"
cat > "$T/rec" <<X
mount tmpfs $T/m
mount fuse $T/f $HERE/fusehello %f shared-$$
X
cat > "$T/rec2" <<X
mount tmpfs $T/m
X
# the mounts, less the X lock covers of a gate wrapper (netns-run.sh): when a lock they cover is removed
# outside, the kernel takes the cover away in here too, whenever that happens
mounts() { grep -v ' /tmp/\.X[0-9]*-lock ' /proc/self/mountinfo; }
before=$(mounts)
# (by their numbers, found by the tag only this run has: never by a pattern alone)
kill_servers() { for _p in $(pgrep -f "fusehello /dev/fd/[0-9]* shared-$$"); do kill "$_p" 2> /dev/null; done; }
servers() { pgrep -f "fusehello /dev/fd/[0-9]* shared-$$" | wc -l; }
gone() { n=0; while [ "$(servers)" != 0 ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done; servers; }

# Without a session server every start is on its own.
"$S" "$T/rec" touch "$T/m/alone" 2> "$T/err"; rc=$?
if [ $rc != 0 ] && grep -q "Operation not permitted" "$T/err"; then echo "SKIP: FUSE mounts are not permitted here"; exit 77; fi
is "0" "$("$S" "$T/rec" sh -c "ls $T/m | wc -l")" "no server: each start has its own namespace"
is "0" "$(gone)" "no server: the file server ends with its start"

SG_NS_SOCKET=$T/sock/spawn; export SG_NS_SOCKET
"$S" -s 2> "$T/server.err" & SRV=$!
trap 'kill $SRV 2>/dev/null; rm -rf --one-file-system "$T"' EXIT
n=0; while [ ! -S "$SG_NS_SOCKET" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done

a=$("$S" "$T/rec" sh -c "echo from-a > $T/m/a; readlink /proc/self/ns/mnt")
b=$("$S" "$T/rec" sh -c "cat $T/m/a; readlink /proc/self/ns/mnt" | tr '\n' ' ')
is "from-a $a " "$b" "a second start is in the first one's namespace and sees its files"
is "shared-$$" "$("$S" "$T/rec" cat "$T/f/hello")" "the view's file server answers"
is "1" "$(servers)" "three starts, one file server"
is "" "$(ls -A "$T/m"; ls -A "$T/f")" "nothing of the view outside it"
[ "$a" != "$(readlink /proc/self/ns/mnt)" ] && pass "the view is not the session's own namespace" || fail "view = base"

# Six starts of a view nobody has asked for yet, at once: one of them
# builds it, the others wait for that one; one namespace, one file server.
printf 'mount tmpfs %s\nmount fuse %s %s %%f par-%s\n' "$T/m" "$T/f" "$HERE/fusehello" "$$" > "$T/rec3"
pp=""; for i in 1 2 3 4 5 6; do "$S" "$T/rec3" readlink /proc/self/ns/mnt > "$T/par.$i" 2> "$T/par-err.$i" & pp="$pp $!"; done
for i in $pp; do wait "$i"; done
is "1" "$(cat "$T"/par.[1-6] | sort -u | wc -l)" "six starts of a new view at once: one namespace"
is "6" "$(cat "$T"/par.[1-6] | wc -l)" "...all six started"
is "1" "$(pgrep -f "fusehello /dev/fd/[0-9]* par-$$" | wc -l)" "...and one file server"

# A file server that dies: its mount answers with errors; the next start
# that looks the view over (not more often than every 2 s, or "sg-ns -r"
# at once) starts it again, for the programs already in the view too.
"$S" "$T/rec" sh -c "while [ ! -e $T/m/stop ]; do sleep 0.2; done; cat $T/f/hello > $T/m/holder-saw 2>&1; sleep 1" & holder=$!
nap 0.5
kill_servers; nap 0.3
"$S" "$T/rec" cat "$T/f/hello" > /dev/null 2>&1; [ $? != 0 ] && pass "a file server that died: its mount gives errors" || fail "the dead server's mount still answers"
"$S" -r "$T/rec"; is 0 $? "sg-ns -r: the view is looked over"
is "shared-$$" "$("$S" "$T/rec" cat "$T/f/hello" 2>&1)" "...and the file server is started again"
is "from-a" "$("$S" "$T/rec" cat "$T/m/a")" "...in the same view (its files are there)"
is "1" "$(servers)" "...one file server again"
"$S" "$T/rec" sh -c "touch $T/m/stop; sleep 0.6; cat $T/m/holder-saw"> "$T/holder.out" 2>&1; wait $holder
is "shared-$$" "$(cat "$T/holder.out")" "...and a program that was in the view all along sees it too"
kill_servers; nap 2.2
is "shared-$$" "$("$S" "$T/rec" cat "$T/f/hello" 2>&1)" "without -r: a start more than 2 s after the last look finds the dead server and starts it again"
# A file server that is alive but says nothing (stopped): asked what it is, it is given 2 s, then taken for
# dead; the start is answered, a new server is mounted, and no process of the look is left behind.
fp=$(pgrep -f "fusehello /dev/fd/[0-9]* shared-$$" | head -n 1); kill -STOP "$fp"; nap 2.2
t0=$(date +%s); out=$("$S" "$T/rec" cat "$T/f/hello" 2>&1); t1=$(date +%s)
is "shared-$$" "$out" "a file server that has stalled: the next start that looks gets a new one"
[ $((t1 - t0)) -lt 8 ] && pass "...after the 2 s it is given, not after minutes ($((t1 - t0)) s)" || fail "the start waited $((t1 - t0)) s for a stalled file server"
nap 0.5; is "0" "$(pgrep -P $SRV | wc -l)" "...and no process of the look is left"
kill -CONT "$fp" 2> /dev/null; kill "$fp" 2> /dev/null; nap 0.5
is "1" "$(servers)" "...the stalled one, let go, is gone: one file server"
# Two looks asked for at once, with the file server dead: one of them mounts it, once.
kill_servers; nap 0.3
"$S" -r "$T/rec" & r1=$!; "$S" -r "$T/rec" & r2=$!; "$S" -r "$T/rec" & r3=$!; wait $r1; wait $r2; wait $r3
is "1" "$(servers)" "three looks asked for at once: the file server is started once"
is "1" "$("$S" "$T/rec" sh -c "grep -c ' $T/f ' /proc/self/mountinfo")" "...and mounted once"
# A look whose looker ends without a word (it could not get into the view) knows nothing: a healthy file
# server's mount is left alone, no second server. (A server built by the gate whose looker says nothing.)
SRCDIR=${SG_NS_SRC:-$HERE/../src}
if command -v cc > /dev/null && [ -f "$SRCDIR/view.c" ] && cc -std=c11 -D_GNU_SOURCE -DSGNS_VERSION='"gate"' -DSGNS_TEST_LOOKER_SILENT -o "$T/sg-ns-silent" "$SRCDIR"/main.c "$SRCDIR"/recipe.c "$SRCDIR"/view.c "$SRCDIR"/spawn.c "$SRCDIR"/util.c 2> "$T/cc.err"; then
    kill $SRV; wait $SRV 2> /dev/null; n=0; while [ -S "$SG_NS_SOCKET" ] && [ $n -lt 30 ]; do nap 0.1; n=$((n + 1)); done
    kill_servers; nap 0.3
    "$T/sg-ns-silent" -s 2>> "$T/server.err" & SRV=$!
    n=0; while [ ! -S "$SG_NS_SOCKET" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
    is "shared-$$" "$("$S" "$T/rec" cat "$T/f/hello" 2>&1)" "(a view with its file server, under a server whose looker says nothing)"
    "$S" -r "$T/rec"; nap 2.2; "$S" "$T/rec" true; "$S" -r "$T/rec"
    is "1" "$(servers)" "a looker that ends without a word: the healthy file server is left alone, no second one is started"
    is "1" "$("$S" "$T/rec" sh -c "grep -c ' $T/f ' /proc/self/mountinfo")" "...and nothing is mounted over it"
    kill $SRV; wait $SRV 2> /dev/null; n=0; while [ -S "$SG_NS_SOCKET" ] && [ $n -lt 30 ]; do nap 0.1; n=$((n + 1)); done
    kill_servers; nap 0.3
    "$S" -s 2>> "$T/server.err" & SRV=$!
    n=0; while [ ! -S "$SG_NS_SOCKET" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
    a=$("$S" "$T/rec" sh -c "echo from-a > $T/m/a; readlink /proc/self/ns/mnt")   # the view anew, for the rows below
else
    skip "no compiler or sources here: the row for a looker that says nothing"
fi
# A file server that is not up when the view is built (-q): mounted when it
# has come up.
if [ -x "$HERE/p9serve" ] && [ -x "$HERE/../sg-9pfs" ]; then
    mkdir "$T/x9" "$T/f9"; echo late > "$T/x9/there"
    printf 'mount tmpfs %s\nmount -q 9p %s %s\n' "$T/m" "$T/sock9" "$T/f9" > "$T/rec9"
    is "0" "$("$S" "$T/rec9" sh -c "ls $T/f9 | wc -l")" "a -q file server that is not up: the view is built without it"
    "$HERE/p9serve" "$T/sock9" "$T/x9" & P9=$!
    n=0; while [ ! -S "$T/sock9" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
    "$S" -r "$T/rec9"
    is "late" "$("$S" "$T/rec9" cat "$T/f9/there" 2>&1)" "...and mounted once it is up (sg-ns -r, as the session does after starting it)"
    kill $P9 2> /dev/null
else
    skip "p9serve or sg-9pfs not built: the late file server rows"
fi

# From inside another view: the same shared namespace.
if [ "$("$S" -e "mount tmpfs $T/x" . readlink /proc/self/ns/user)" != "$(readlink /proc/self/ns/user)" ]; then
    is "from-a $a " "$("$S" -e "mount tmpfs $T/x" . "$S" "$T/rec" sh -c "cat $T/m/a; readlink /proc/self/ns/mnt" | tr '\n' ' ')" "a start from inside another view joins it too"
    is "1" "$(servers)" "...still one file server"
fi
# -e: a copy of the caller's own. Its change is not the shared view's.
c=$("$S" -e "mount tmpfs $T/x" "$T/rec" sh -c "touch $T/x/mine; cat $T/m/a; readlink /proc/self/ns/mnt" | tr '\n' ' ')
[ "$c" != "from-a $a " ] && [ "${c#from-a }" != "$c" ] && pass "-e: a namespace of its own that starts as the shared one" || fail "-e start: '$c'"
is "0" "$("$S" "$T/rec" sh -c "ls $T/x | wc -l")" "-e: its mount is not in the shared view"
is "1" "$(servers)" "-e: no second file server"
# Another recipe is another view.
d=$("$S" "$T/rec2" sh -c "ls $T/m | wc -l; readlink /proc/self/ns/mnt" | tr '\n' ' ')
[ "$d" != "0 $a " ] && [ "${d#0 }" != "$d" ] && pass "another recipe: another namespace, without the first one's files" || fail "other recipe: '$d'"
# A view that cannot be built: the reason reaches the caller.
echo "bind $T/nothing $T/m" > "$T/bad"
"$S" "$T/bad" true 2> "$T/bad.err"; is 125 $? "a view that cannot be built fails the start"
grep -q "nothing" "$T/bad.err" && pass "...and says why, to the caller" || fail "no message: $(cat "$T/bad.err")"
is "ok" "$("$S" "$T/rec" echo ok)" "the server goes on after that"

# The session ends while a program still runs in the view: the view stays
# for that program, then goes.
"$S" "$T/rec" sh -c "while [ ! -e $T/x/stop ]; do sleep 0.1; done; cat $T/f/hello > $T/x/last" &
nap 0.5
kill $SRV; wait $SRV 2> /dev/null
is "1" "$(servers)" "session ended, a program still in the view: its file server stays"
touch "$T/x/stop"; wait
is "shared-$$" "$(cat "$T/x/last" 2> /dev/null)" "...and still answered it"
is "0" "$(gone)" "last program gone: the file server is gone"
is "$before" "$(mounts)" "no mount is left in the session's namespace"
is "" "$(pgrep -f "$T" | tr '\n' ' ')" "no process of the session is left"
[ ! -e "$T/sock/spawn" ] && pass "the socket is removed" || fail "socket left"
finish
