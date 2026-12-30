#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The clipboard file server (prototype, src/clipd.c) mounted in views
# through sg-9pfs: text, several formats set at once, a reader that waits
# for a change (also from another view), limits, and who is let in. (Run by
# "make check" under timeout.)
. "$(dirname "$0")/lib.sh"
need_views
D=${SG_CLIPD:-$HERE/../sg-clipd}
[ -x "$D" ] && [ -x "$HERE/../sg-9pfs" ] || { echo "SKIP: sg-clipd or sg-9pfs not built"; exit 77; }
[ -r /dev/fuse ] && [ -w /dev/fuse ] || { echo "SKIP: no /dev/fuse"; exit 77; }

mkdir "$T/c" "$T/x" "$T/srv"; chmod 700 "$T/srv"
"$D" -m 200000 "$T/srv/clipboard" & SRV=$!
SRV2=""
trap 'kill $SRV $SRV2 2>/dev/null; rm -rf --one-file-system "$T"' EXIT
n=0; while [ ! -S "$T/srv/clipboard" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
C=$T/c
V() { "$S" -e "mount 9p $T/srv/clipboard $C" . "$@"; }

out=$(V sh -c "ls $C | tr '\n' ' '" 2> "$T/err"); rc=$?
if [ $rc != 0 ] && grep -q "Operation not permitted" "$T/err"; then echo "SKIP: FUSE mounts are not permitted here"; exit 77; fi
is "ctl event formats offer seq text " "$out" "the files"
is "600" "$(stat -c %a "$T/srv/clipboard")" "the socket is the user's alone"
is "1" "$(V cat "$C/seq")" "a new clipboard is number 1"
is "0" "$(V sh -c "wc -c < $C/text")" "...and empty"

# Plain text, the short way.
V sh -c "echo hello > $C/text"; is 0 $? "write text"
is "hello 2" "$(V sh -c "cat $C/text $C/seq" | tr '\n' ' ' | sed 's/ $//')" "read it back; the number went up"
is "hello" "$(V cat "$C/formats/text/plain")" "it is the text/plain format"
is "text" "$(V ls "$C/formats")" "...the only one"
V sh -c "printf 'two ' > $C/text; printf 'writes' >> $C/text"
is "writes" "$(V cat "$C/text")" "each open-and-write is one new content (appending makes a new one)"

# Several formats at once.
head -c 100000 /dev/urandom > "$T/x/img"
V sh -c "mkdir $C/offer/o1 $C/offer/o1/text $C/offer/o1/image &&
    printf '<b>rich</b>' > $C/offer/o1/text/html && printf 'rich' > $C/offer/o1/text/plain &&
    cp $T/x/img $C/offer/o1/image/png && ls $C/offer/o1 | tr '\n' ' ' > $T/x/offer-ls &&
    cat $C/text > $T/x/before-commit && echo 'commit o1' > $C/ctl"; is 0 $? "an offer of three formats is put together and committed"
is "image text " "$(cat "$T/x/offer-ls")" "the offer lists its types while it is made"
is "writes" "$(cat "$T/x/before-commit")" "until the commit the old content stands"
is "image text" "$(V ls "$C/formats" | tr '\n' ' ' | sed 's/ $//')" "after it: the new formats"
is "html plain" "$(V ls "$C/formats/text" | tr '\n' ' ' | sed 's/ $//')" "...both text formats"
is "<b>rich</b>|rich|rich" "$(V sh -c "cat $C/formats/text/html; echo '|'; cat $C/formats/text/plain; echo '|'; cat $C/text" | tr -d '\n')" "...with their contents, text included"
V cmp "$C/formats/image/png" "$T/x/img"; is 0 $? "100 kB of binary come back the same"
is "" "$(V ls "$C/offer")" "the offer is gone once committed"
V sh -c "echo 'commit o1' > $C/ctl" 2> /dev/null; [ $? != 0 ] && pass "committing what is not there is an error" || fail "commit of nothing worked"
V sh -c "echo frobnicate > $C/ctl" 2> /dev/null; [ $? != 0 ] && pass "an unknown command is an error" || fail "unknown command accepted"
V sh -c "echo x > $C/formats/text/plain" 2> /dev/null; [ $? != 0 ] && pass "formats are read-only" || fail "wrote into formats"
V sh -c "echo x > $C/new" 2> /dev/null; [ $? != 0 ] && pass "nothing can be made in the root" || fail "made a file in the root"
V sh -c "mkdir $C/offer/big && mkdir $C/offer/big/a && head -c 300000 /dev/zero > $C/offer/big/a/b" 2> /dev/null; [ $? != 0 ] && pass "more than the limit is refused" || fail "the limit did not hold"
V sh -c "rmdir $C/offer/big 2> /dev/null || rm -r $C/offer/big"; is "" "$(V ls "$C/offer")" "an abandoned offer can be removed"

# A reader waits for a change; the change comes from another view.
s0=$(V cat "$C/seq")
V sh -c "head -n 1 $C/event > $T/x/event; cat $C/text > $T/x/event-text" & w=$!
"$S" -e "mount 9p $T/srv/clipboard $T/x" . sh -c "sleep 1; echo from-another-view > $T/x/text"
n=0; while [ ! -s "$T/x/event-text" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
[ -s "$T/x/event" ] || kill $w 2> /dev/null; wait $w 2> /dev/null
is "$((s0 + 1))" "$(cat "$T/x/event" 2> /dev/null)" "a reader of event is woken by a change made in another view"
is "from-another-view" "$(cat "$T/x/event-text" 2> /dev/null)" "...and then reads the new content"
# No change: the reader waits, and a signal ends it.
V sh -c "timeout -s INT 1 head -n 1 $C/event > $T/x/none; echo \$? > $T/x/none-rc; cat $C/seq > $T/x/after"
is "124" "$(cat "$T/x/none-rc")" "without a change the reader waits, and an interrupt ends it"
is "" "$(cat "$T/x/none")" "...with nothing read"
is "$((s0 + 1))" "$(cat "$T/x/after")" "the server goes on"
V sh -c "echo clear > $C/ctl"; is "0 0" "$(V sh -c "ls $C/formats | wc -l; wc -c < $C/text" | tr '\n' ' ' | sed 's/ $//')" "clear empties it"
V sh -c ": > $C/text"; is "$((s0 + 3))" "$(V cat "$C/seq")" "truncating text is a change too (an empty clipboard)"
is "seq $((s0 + 3))" "$(V head -n 1 "$C/ctl")" "ctl reports the state"
# A view that ends right after a program closed a file: the kernel tells the close late, and drops it when
# the mount goes. What was written must not be lost. (A bridge built here whose closes come late; with the
# bridge as it was, this row fails every time, and the row above failed now and then on a busy machine.)
SRCDIR=${SG_NS_SRC:-$HERE/../src}
if command -v cc > /dev/null && [ -f "$SRCDIR/9pfs.c" ] && cc -std=c11 -O2 -DSGNS_VERSION='"gate"' -DSGNS_TEST_SLOW_RELEASE ${SG_9PFS_MUTANT:+-D$SG_9PFS_MUTANT} -o "$T/sg-9pfs-slow" "$SRCDIR/9pfs.c" -lpthread 2> "$T/cc.err"; then
    SG_NS_9PFS=$T/sg-9pfs-slow V sh -c "echo written-then-gone > $C/text"
    is "written-then-gone" "$(V cat "$C/text")" "a write closed just before its view ended is kept (the bridge closes what is open when the mount goes)"
else
    skip "no compiler or sources here: the row for a close the kernel tells late"
fi

# Who is let in. Another uid: refused even with the file modes opened up.
cat > "$T/probe.py" <<'X'
import socket, struct, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(5)
try:
    s.connect(sys.argv[1])
    v = b"9P2000"
    body = struct.pack("<BHIH", 100, 0xffff, 8192, len(v)) + v
    s.sendall(struct.pack("<I", len(body) + 4) + body)
    d = s.recv(64)
except OSError as e:
    print("refused")
else:
    print("served" if b"9P2000" in d else "refused" if d == b"" else "other")
X
other=""
if ! command -v python3 > /dev/null || ! command -v setpriv > /dev/null; then :
elif [ "$(id -u)" = 0 ] && setpriv --reuid=65534 --regid=65534 --clear-groups true 2> /dev/null; then
    other="setpriv --reuid=65534 --regid=65534 --clear-groups"
elif unshare --map-root-user --map-auto true 2> /dev/null; then
    other="unshare --map-root-user --map-auto setpriv --reuid=1 --regid=1 --clear-groups"
fi
if command -v python3 > /dev/null; then
    is "served" "$(python3 "$T/probe.py" "$T/srv/clipboard")" "the server serves its own user"
fi
if [ -n "$other" ]; then
    chmod 755 "$T" "$T/srv"; chmod 666 "$T/srv/clipboard" "$T/probe.py"
    is "refused" "$($other python3 "$T/probe.py" "$T/srv/clipboard")" "another user is refused, whatever the socket's mode"
    chmod 700 "$T" "$T/srv"; chmod 600 "$T/srv/clipboard"
else
    skip "no second uid to be had here: the other-user row"
fi
# Another login session of the same user: refused. (The server is told it
# belongs to a session that is not the caller's.)
SG_CLIPD_SESSION=424242 "$D" "$T/srv/other" & SRV2=$!
n=0; while [ ! -S "$T/srv/other" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
if command -v python3 > /dev/null; then
    is "refused" "$(python3 "$T/probe.py" "$T/srv/other")" "a client from another login session is refused"
fi
"$S" -e "mount 9p $T/srv/other $C" . timeout 5 cat "$C/seq" > /dev/null 2>&1; [ $? != 0 ] && pass "...and so is a mount from one" || fail "mounted a foreign session's clipboard"
finish
