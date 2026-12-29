#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# From one view into another through the session's spawn server: the program
# starts in the server's namespace (not nested in the caller's view), with
# the caller's streams, environment, directory; signals and the exit status
# pass through. (Run by "make check" under timeout.)
. "$(dirname "$0")/lib.sh"
need_views

mkdir "$T/m" "$T/d" "$T/sock"; chmod 700 "$T/sock"
SG_NS_SOCKET=$T/sock/spawn; export SG_NS_SOCKET
"$S" -s & SRV=$!
trap 'kill $SRV 2>/dev/null; rm -rf --one-file-system "$T"' EXIT
n=0; while [ ! -S "$SG_NS_SOCKET" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
[ -S "$SG_NS_SOCKET" ] || { fail "the server did not start"; exit 1; }
is "600" "$(stat -c %a "$SG_NS_SOCKET")" "the socket is the user's alone"

base_mnt=$(readlink /proc/self/ns/mnt); base_user=$(readlink /proc/self/ns/user)
in_view() { "$S" -e "mount tmpfs $T/m" -e "env GATE_MARK=from-view" . "$@"; }

is "$base_mnt" "$("$S" linux readlink /proc/self/ns/mnt)" "from the base: started directly"
[ "$(in_view readlink /proc/self/ns/user)" != "$base_user" ] || [ "$(id -u)" = 0 ] || fail "the view has no user namespace of its own"
if [ "$(in_view readlink /proc/self/ns/user)" = "$base_user" ]; then
    # Root (or root in a user namespace) builds views without a further user
    # namespace, so it is never "elsewhere": nothing to hand to the server.
    pass "(views share the caller's user namespace here: server path not needed)"
    in_view touch "$T/m/seen"
    is "direct" "$(in_view "$S" windows sh -c "[ -e $T/m/seen ] && echo nested || echo direct")" "inner start builds on the caller's view"
else
    is "$base_mnt" "$(in_view "$S" linux readlink /proc/self/ns/mnt)" "linux from a view: the base mount namespace"
    is "$base_user" "$(in_view "$S" linux readlink /proc/self/ns/user)" "linux from a view: the base user namespace"
    is "linux from-view" "$(in_view "$S" linux sh -c 'echo $SG_NS_VIEW $GATE_MARK')" "the caller's environment goes along"
    is "$T/d" "$(cd "$T/d" && in_view "$S" linux pwd)" "the working directory goes along"
    is "through" "$(echo through | in_view "$S" linux cat)" "standard streams go along"
    echo by-number > "$T/d/seven"
    is "by-number" "$(in_view sh -c "exec 7< $T/d/seven; $S linux sh -c 'cat <&7'")" "an open descriptor above 2 goes along, at its number"
    in_view sh -c "exec 9> $T/d/nine; $S linux sh -c 'echo written >&9'"; is "written" "$(cat "$T/d/nine")" "...a writable one too"
    is "none" "$(in_view sh -c "exec 7< $T/d/seven; $S linux sh -c 'ls /proc/self/fd | grep -v -x -e 0 -e 1 -e 2 -e 3 -e 7 | wc -l | sed s/^0\$/none/'")" "...and nothing else arrives"
    is "closed" "$(in_view python3 -c "import os,subprocess,sys; fd=os.open('$T/d/seven',os.O_RDONLY); sys.exit(subprocess.call(['$S','linux','sh','-c','cat <&%d 2>/dev/null || echo closed' % fd]))" 2> /dev/null)" "a descriptor marked close-on-exec does not"
    in_view "$S" linux sh -c 'exit 42'; is 42 $? "the exit status comes back"
    in_view "$S" linux sh -c 'kill -TERM $$'; is 143 $? "death by signal comes back as 128+signal"
    in_view "$S" linux "$T/no-such-program" 2> /dev/null; is 127 $? "missing program"
    # A view asked for from inside a view is built from the base, not on top.
    echo outer > "$T/d/f"
    is "0" "$(in_view "$S" -e "bind $T/d $T/d" windows sh -c "ls -A $T/m | wc -l")" "windows from a view: not built on the caller's view"
    [ "$(in_view "$S" -e "mount tmpfs $T/d" windows readlink /proc/self/ns/mnt)" != "$base_mnt" ] && pass "windows from a view: a namespace of its own" || fail "no namespace"
    # Signals pass through to the program.
    in_view "$S" linux sh -c 'trap "exit 7" TERM; echo ready; while :; do sleep 1; done' > "$T/out" & c=$!
    n=0; while ! grep -q ready "$T/out" 2> /dev/null && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
    k=$(pgrep -P $c | head -n 1); kill -TERM "${k:-$c}"
    wait $c; is 7 $? "a signal sent to the caller reaches the program"
    # One user namespace for the session's views, however they were started:
    # programs in different user namespaces cannot trace or read each other.
    v1=$(in_view readlink /proc/self/ns/user); v2=$(in_view readlink /proc/self/ns/user)
    is "$v1" "$v2" "two views started from the base share the session's user namespace"
    is "$v1" "$(in_view "$S" -e "mount tmpfs $T/d" windows readlink /proc/self/ns/user)" "a view started from a view shares it too"
    in_view sh -c "readlink /proc/self/ns/mnt > $T/mnt1; while [ ! -e $T/go ]; do sleep 0.1; done" & h=$!
    n=0; while [ ! -s "$T/mnt1" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
    [ "$(cat "$T/mnt1")" != "$(in_view readlink /proc/self/ns/mnt)" ] && pass "...each with a mount namespace of its own" || fail "views share a mount namespace"
    touch "$T/go"; wait $h
    [ "$(SG_NS_SOCKET=$T/none in_view readlink /proc/self/ns/user)" != "$v1" ] && pass "without a server every view has its own user namespace" || fail "userns shared without a server"
    # -n never asks the server.
    [ "$(in_view "$S" -n linux readlink /proc/self/ns/user)" != "$base_user" ] && pass "-n: stays in the caller's view" || fail "-n went to the server"
fi
# Another user is refused by the server itself, even when the files' modes
# would let them in (opened up here, after the server checked them). The
# other user is a real other uid: nobody when run by root, else one of the
# caller's subordinate uids.
cat > "$T/probe.py" <<'X'
import socket, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(5)
try:
    s.connect(sys.argv[1])
    d = s.recv(16)
except OSError as e:
    print("error", e)
else:
    print("hello" if d.startswith(b"SGNS1") else "refused" if d == b"" else "other")
X
other=""
if ! command -v python3 > /dev/null || ! command -v setpriv > /dev/null; then :
elif [ "$(id -u)" = 0 ] && setpriv --reuid=65534 --regid=65534 --clear-groups true 2> /dev/null; then
    other="setpriv --reuid=65534 --regid=65534 --clear-groups"
elif unshare --map-root-user --map-auto true 2> /dev/null; then
    other="unshare --map-root-user --map-auto setpriv --reuid=1 --regid=1 --clear-groups"
fi
if [ -n "$other" ]; then
    chmod 755 "$T" "$T/sock"; chmod 666 "$SG_NS_SOCKET" "$T/probe.py"
    is "hello" "$(python3 "$T/probe.py" "$SG_NS_SOCKET")" "the server greets its own user"
    is "refused" "$($other python3 "$T/probe.py" "$SG_NS_SOCKET")" "the server refuses another user, whatever the socket's mode"
    chmod 700 "$T" "$T/sock"; chmod 600 "$SG_NS_SOCKET"
else
    skip "no second uid to be had here: the refusal row"
fi
# A client that says nothing, or breaks off midway, costs the others
# nothing: the server never reads a request itself. A stalled client beside
# a start and beside a view: neither waits for it. (One reader at a time
# with a time limit made each of them wait up to 5 s.)
if command -v python3 > /dev/null; then
    cat > "$T/stall.py" <<'X'
import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.recv(16)
open(sys.argv[2], "w").close()
time.sleep(float(sys.argv[3]))
X
    cat > "$T/broken.py" <<'X'
# 100 requests that end midway, of five kinds, some with descriptors in flight
import os, socket, struct, sys
def hdr(strings, kind=b'S', argc=1, envc=0, nfds=0, length=None):
    return struct.pack("8I", len(strings) if length is None else length, ord(kind), 0, 0, argc, envc, 0o22, nfds)
for i in range(100):
    s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.recv(16)
    r, w = os.pipe(); k = i % 5
    body = b"linux\0/\0true\0"
    if k == 0:
        pass                                                   # connects and goes
    elif k == 1:
        socket.send_fds(s, [hdr(body)], [r, w, r])             # header and streams, no strings
    elif k == 2:
        socket.send_fds(s, [hdr(body, length=100)], [r, w, r]); s.send(body[:5])   # strings cut short
    elif k == 3:
        b3 = body + b"7\0008\0009\00010\00011\0"
        socket.send_fds(s, [hdr(b3, nfds=5)], [r, w, r]); s.send(b3)
        socket.send_fds(s, [b"F"], [r, w])                     # two of five descriptors above 2
    else:
        socket.send_fds(s, [hdr(body)], [r])                   # one stream of three
    s.close(); os.close(r); os.close(w)
X
    ms() { echo $(($(date +%s%N) / 1000000)); }
    fds() { ls "/proc/$SRV/fd" | wc -l; }
    kids() { pgrep -P $SRV | wc -l; }
    settle() { n=0; while { [ "$(fds)" != "$1" ] || [ "$(kids)" != 0 ]; } && [ $n -lt 100 ]; do nap 0.1; n=$((n + 1)); done; }
    "$S" linux true; in_view true   # the view exists before anything is counted
    settle x; fd0=$(fds)
    python3 "$T/stall.py" "$SG_NS_SOCKET" "$T/stalled" 4 & st=$!
    n=0; while [ ! -e "$T/stalled" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
    t0=$(ms); in_view true; t1=$(ms)
    [ $((t1 - t0)) -lt 2000 ] && pass "a stalled client beside a view: not delayed" || fail "a view waited $((t1 - t0)) ms for a stalled client"
    if [ "$(in_view readlink /proc/self/ns/user)" != "$base_user" ]; then
        t0=$(ms); is "started" "$(in_view "$S" linux echo started)" "a stalled client beside a start: the start works"; t1=$(ms)
        [ $((t1 - t0)) -lt 2000 ] && pass "...and is not delayed" || fail "a start waited $((t1 - t0)) ms for a stalled client"
    fi
    kill $st 2> /dev/null; wait $st 2> /dev/null
    python3 "$T/broken.py" "$SG_NS_SOCKET" 2> "$T/broken.err" || fail "the broken requests could not be sent: $(cat "$T/broken.err")"
    settle "$fd0"
    is "$fd0" "$(fds)" "100 broken requests: the server has as many descriptors open as before"
    is "0" "$(kids)" "...and no child left"
    is "ok" "$(in_view echo ok)" "...and still serves"
fi
# A program in a Flatpak sandbox that was given the socket's directory is
# refused: the server would start its commands outside the sandbox. (By
# default a sandbox does not see the directory at all.) A stand-in sandbox:
# bubblewrap with the mark Flatpak puts at a sandbox's root.
if command -v bwrap > /dev/null && command -v python3 > /dev/null; then
    : > "$T/flatpak-info"
    box() { bwrap --ro-bind /usr /usr --symlink usr/lib /lib --symlink usr/lib64 /lib64 --symlink usr/bin /bin --proc /proc --dev /dev --bind "$T" "$T" "$@"; }
    if [ "$(box python3 "$T/probe.py" "$SG_NS_SOCKET" 2> /dev/null)" = "hello" ]; then
        pass "a program in a plain bubblewrap box that was given the socket is greeted (it is the user's own doing)"
        is "refused" "$(box --ro-bind "$T/flatpak-info" /.flatpak-info python3 "$T/probe.py" "$SG_NS_SOCKET")" "a program in a Flatpak sandbox is refused even with the socket in reach"
    else
        skip "bubblewrap cannot make a box here: the sandbox rows"
    fi
fi
# Second server on the same socket is refused; a foreign-looking socket directory too.
"$S" -s 2> /dev/null; is 125 $? "a second server is refused"
mkdir "$T/open"; chmod 755 "$T/open"
SG_NS_SOCKET=$T/open/spawn "$S" -s 2> /dev/null; is 125 $? "a socket directory others can enter is refused"
kill $SRV; wait $SRV 2> /dev/null
[ ! -e "$T/sock/spawn" ] && pass "the server removes its socket" || fail "socket left behind"
finish
