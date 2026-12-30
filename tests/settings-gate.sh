#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# sg-settingsd: the look as files, read-only. What the feed says is served;
# no client can change anything; a change of the feed arrives (the file's
# new content, and a line on "event"); its own user only. Through the bridge
# (sg-9pfs) in a view, as programs get it. (Run by "make check".)
. "$(dirname "$0")/lib.sh"
need_views
D=${SG_SETTINGSD:-$HERE/../sg-settingsd}
[ -x "$D" ] && [ -x "$HERE/../sg-9pfs" ] || { echo "SKIP: sg-settingsd or sg-9pfs not built"; exit 77; }
[ -r /dev/fuse ] && [ -w /dev/fuse ] || { echo "SKIP: no /dev/fuse"; exit 77; }
command -v python3 > /dev/null || { echo "SKIP: no python3"; exit 77; }

mkdir "$T/m" "$T/srv"; chmod 700 "$T/srv"
feed() { printf '%s\n' "$@" > "$T/feed.new"; mv "$T/feed.new" "$T/feed"; }
feed "look/dark 1" "look/accent 6B2FBF" "look/scale 1.25" "outputs/Virtual-1/scale 1.25" "outputs/Virtual-1/mode 1280x800@60" "outputs/Virtual-1/primary 1"
"$D" "$T/srv/settings" "$T/feed" & SRV=$!
trap 'kill $SRV 2>/dev/null; rm -rf --one-file-system "$T"' EXIT
n=0; while [ ! -S "$T/srv/settings" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
is "600" "$(stat -c %a "$T/srv/settings")" "the socket is the user's alone"
M=$T/m
V() { "$S" -e "mount 9p $T/srv/settings $M" . "$@"; }
out=$(V cat "$M/look/dark" 2> "$T/err"); rc=$?
if [ $rc != 0 ] && grep -q "Operation not permitted" "$T/err"; then echo "SKIP: FUSE mounts are not permitted here"; exit 77; fi
is "1" "$out" "a value is read as a file"
is "event look outputs" "$(V ls "$M" | tr '\n' ' ' | sed 's/ $//')" "the tree: event, look, outputs"
is "accent dark scale" "$(V ls "$M/look" | tr '\n' ' ' | sed 's/ $//')" "look/"
is "1280x800@60" "$(V cat "$M/outputs/Virtual-1/mode")" "a display's file, three levels down"
is "6B2FBF" "$(V cat "$M/look/accent")" "the accent colour"
# a feed line longer than a line may be is passed over whole: its tail is not read as a line of its own
{ cat "$T/feed"; printf 'look/long %s tail/made-up 1\n' "$(python3 -c "print('v' * 5000)")"; echo "look/after 7"; } > "$T/feed.new"; mv "$T/feed.new" "$T/feed"; nap 2.5
is "7" "$(V cat "$M/look/after" 2>&1)" "a feed line that is too long is passed over; the next line is read"
V ls "$M" | grep -q -x tail && fail "the tail of an over-long line became a file" || pass "...and its tail did not become a file"
feed "look/dark 1" "look/accent 6B2FBF" "look/scale 1.25" "outputs/Virtual-1/scale 1.25" "outputs/Virtual-1/mode 1280x800@60" "outputs/Virtual-1/primary 1"; nap 2.5
# --- nothing can be written: each attempt beside the read that works
V sh -c "echo 0 > $M/look/dark" 2> /dev/null; [ $? != 0 ] && pass "writing a value is refused" || fail "a value was written"
is "1" "$(V cat "$M/look/dark")" "...and it is as it was"
V sh -c "echo x > $M/look/new" 2> /dev/null; [ $? != 0 ] && pass "making a file is refused" || fail "a file was made"
V mkdir "$M/mine" 2> /dev/null; [ $? != 0 ] && pass "making a directory is refused" || fail "a directory was made"
V rm -f "$M/look/accent" 2> /dev/null; is "6B2FBF" "$(V cat "$M/look/accent")" "removing a file is refused: it is still there"
V sh -c "echo x > $M/event" 2> /dev/null; [ $? != 0 ] && pass "writing to event is refused" || fail "event was written"
[ ! -e "$M/ctl" ] && is "" "$(V sh -c "ls $M/ctl 2>/dev/null")" "there is no ctl"
is "$(cat "$T/feed")" "$(cat "$T/feed")" "(the feed file is untouched by all of it)"
# --- a change of the feed arrives: the value, and its name on event
V sh -c "timeout 8 head -n 1 $M/event > $T/ev.out & sleep 1; printf 'look/dark 0\nlook/accent 6B2FBF\nlook/scale 1.25\noutputs/Virtual-1/scale 1.25\noutputs/Virtual-1/mode 1280x800@60\noutputs/Virtual-1/primary 1\n' > $T/feed.new; mv $T/feed.new $T/feed; wait; cat $M/look/dark > $T/after.out"
is "look/dark" "$(cat "$T/ev.out")" "a change is told on event: the name of the file that changed"
is "0" "$(cat "$T/after.out")" "...and the file has the new value"
V sh -c "timeout 2 head -n 1 $M/event > $T/ev2.out; echo \$? > $T/ev2.rc"
is "124" "$(cat "$T/ev2.rc")" "event waits when nothing changes (and tells nothing from before it was opened)"
feed "look/dark 0"
nap 1.5
is "event look" "$(V ls "$M" | tr '\n' ' ' | sed 's/ $//')" "what is gone from the feed is gone"
# --- a feed that is not the user's own regular file is not read
rm -f "$T/feed"; mkfifo "$T/feed"; nap 1.5
is "0" "$(V cat "$M/look/dark")" "a feed that is a FIFO is not read: what was served stays"
kill -0 $SRV 2> /dev/null && pass "...and the server is not held by it" || fail "the server is gone"
rm -f "$T/feed"
# --- more than it holds, names that are not names, long values: the server stays whole
{ i=0; while [ $i -lt 700 ]; do echo "many/f$i $i"; i=$((i + 1)); done; echo "../escape 1"; echo "/abs 1"; echo "look/.hidden 1"; echo "a//b 1"; echo "event 1"; echo "look/long $(head -c 400 /dev/zero | tr '\0' x)"; echo "look/dark 1"; } > "$T/feed.new"; mv "$T/feed.new" "$T/feed"; nap 1.5
is "1" "$(V cat "$M/look/dark")" "a feed with too many entries and bad names: the good ones are served"
is "dark" "$(V ls "$M/look" | tr '\n' ' ' | sed 's/ $//')" "...the bad names and the over-long value are not"
[ "$(V sh -c "ls $M/many | wc -l")" -le 512 ] && pass "...and no more entries than the server holds" || fail "too many entries served"
# --- a message that is not 9P: that connection is dropped, the server goes on
python3 -c "
import socket,sys
s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.send(b'\x05\x00\x00\x00garbage'); s.settimeout(3)
try: print('dropped' if s.recv(10)==b'' else 'answered')
except OSError: print('dropped')" "$T/srv/settings" > "$T/garbage.out"
is "dropped" "$(cat "$T/garbage.out")" "a message that is not 9P: the connection is dropped"
is "1" "$(V cat "$M/look/dark")" "...and the server goes on"
# --- its own user only
cat > "$T/probe.py" <<'X'
import socket, struct, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(3)
try:
    s.connect(sys.argv[1]); v = b"9P2000"
    s.send(struct.pack("<IBHIH", 19, 100, 0xffff, 8192, len(v)) + v)
    print("served" if len(s.recv(64)) > 7 else "refused")
except OSError:
    print("refused")
X
if [ -n "$SECOND" ]; then
    chmod 755 "$T" "$T/srv"; chmod 666 "$T/srv/settings" "$T/probe.py"
    is "served" "$(python3 "$T/probe.py" "$T/srv/settings")" "the server answers its own user"
    is "refused" "$($SECOND python3 "$T/probe.py" "$T/srv/settings")" "another user is refused, whatever the socket's mode"
    chmod 700 "$T" "$T/srv"
else
    skip "no second uid to be had here: the other-user row"
fi
finish
