#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# When a view cannot be had. With -o the command runs where the caller is,
# told so (SG_NS_FAILED), and it is said once; without -o the start fails.
# Nothing falls back to a namespace of its own without saying so. Also: -u,
# one server per socket, an unmapped uid, descriptors that cannot be handed
# over, peers the server cannot look at. (Run by "make check" under timeout.)
. "$(dirname "$0")/lib.sh"
need_views

mkdir "$T/m" "$T/run" "$T/rec" "$T/rec/windows.d"; chmod 700 "$T/run"
XDG_RUNTIME_DIR=$T/run; SG_NS_PATH=$T/rec; export XDG_RUNTIME_DIR SG_NS_PATH
unset SG_NS_SOCKET
SOCK=$T/run/sg-ns/spawn
printf 'mount tmpfs %s\n' "$T/m" > "$T/rec/windows"; : > "$T/rec/linux"; printf 'env BARE=1\n' > "$T/rec/bare"
base_user=$(readlink /proc/self/ns/user); base_mnt=$(readlink /proc/self/ns/mnt)
where='echo "$(readlink /proc/self/ns/user) $(readlink /proc/self/ns/mnt) failed=${SG_NS_FAILED:-}"'
# (once more if it found the server before it still letting go of the lock: a server unlinks its socket a
# moment before it ends)
start_server() { for _try in 1 2; do "$S" -s 2>> "$T/server.err" & SRV=$!; n=0; while [ ! -S "$SOCK" ] && [ $n -lt 50 ] && kill -0 $SRV 2> /dev/null; do nap 0.1; n=$((n + 1)); done; [ -S "$SOCK" ] && kill -0 $SRV 2> /dev/null && return 0; nap 0.5; done; }
stop_server() { kill "$SRV" 2> /dev/null; wait "$SRV" 2> /dev/null; SRV=""; }
SRV=""; trap '[ -n "$SRV" ] && kill $SRV 2>/dev/null; rm -rf --one-file-system "$T"' EXIT

# --- no server at all, no socket: -o runs the command where the caller is
is "$base_user $base_mnt failed=windows" "$("$S" -o windows sh -c "$where" 2> "$T/e1")" "-o, no session server: the command runs where the caller is, told so"
grep -q "cannot be had" "$T/e1" && pass "...and it is said" || fail "nothing was said: $(cat "$T/e1")"
grep -q "cannot be had (no session server answers)" "$T/run/sg-ns/failed.windows" 2> /dev/null && pass "...and the reason stays in the runtime directory for whoever looks later (sg-ns/failed.windows)" || fail "no reason left behind: $(cat "$T/run/sg-ns/failed.windows" 2>&1)"
"$S" -o windows true 2> "$T/e2"; [ ! -s "$T/e2" ] && pass "...once: the second time nothing is said" || fail "said again: $(cat "$T/e2")"
is "0" "$("$S" -o linux sh -c 'echo ${SG_NS_FAILED:-0}')" "-o, a view without mounts and no server: nothing failed"
"$S" -o -e "mount tmpfs $T/m" windows true 2> /dev/null; is 125 $? "-o with -e is refused"
rm -f "$T/run/sg-ns"/failed.*

start_server
[ -S "$SOCK" ] || { fail "the server did not start"; finish; }
if [ "$("$S" windows readlink /proc/self/ns/user)" = "$base_user" ]; then
    # root: views are no user namespace; the namespace rows below have nothing to tell apart
    rootly=1
else
    rootly=0
fi
# --- the view can be had: -o changes nothing
v=$("$S" windows sh -c "$where"); is "$v" "$("$S" -o windows sh -c "$where")" "-o, the view can be had: the same view as without -o, nothing failed"
[ "${v#* }" != "$base_mnt failed=" ] && pass "...and it is a view" || fail "not a view: $v"
# --- a broken drop-in
echo "no-such-statement here" > "$T/rec/windows.d/50-broken"
"$S" windows true 2> /dev/null; is 125 $? "a broken drop-in, without -o: the start fails"
is "$base_user $base_mnt failed=windows" "$("$S" -o windows sh -c "$where" 2> "$T/e3")" "a broken drop-in, with -o: the command runs outside the view"
grep -q "50-broken" "$T/e3" && pass "...and the file and line in error are named" || fail "the error does not name the file: $(cat "$T/e3")"
rm -f "$T/rec/windows.d/50-broken" "$T/run/sg-ns"/failed.*
# --- something in a drop-in directory that is not a file (a subdirectory): passed over, the view is as it was
mkdir "$T/rec/windows.d/60-subdir"; echo "env INSUB=1" > "$T/rec/windows.d/60-subdir/x"
is "$v" "$("$S" windows sh -c "$where" 2>&1)" "a subdirectory in a drop-in directory is passed over: the view is had as before"
rm -rf "$T/rec/windows.d/60-subdir"
# --- a recipe that cannot even be read: a drop-in naming an include that is not there, a drop-in the user may
# not read, no recipe at all (gone in the middle of an upgrade)
echo ". $T/no-such-include" > "$T/rec/windows.d/55-include"
"$S" windows true 2> /dev/null; is 125 $? "an include that is not there, without -o: the start fails"
is "$base_user $base_mnt failed=windows" "$("$S" -o windows sh -c "$where" 2> /dev/null)" "an include that is not there, with -o: the command runs outside the view"
rm -f "$T/rec/windows.d/55-include" "$T/run/sg-ns"/failed.*
if [ "$(id -u)" != 0 ]; then
    echo "env X=1" > "$T/rec/windows.d/56-closed"; chmod 000 "$T/rec/windows.d/56-closed"
    is "$base_user $base_mnt failed=windows" "$("$S" -o windows sh -c "$where" 2> /dev/null)" "a drop-in the user may not read, with -o: the command runs outside the view"
    rm -f "$T/rec/windows.d/56-closed" "$T/run/sg-ns"/failed.*
else
    skip "root reads every file: the row for a drop-in that cannot be read"
fi
mv "$T/rec/windows" "$T/rec/windows.away"
is "$base_user $base_mnt failed=windows" "$("$S" -o windows sh -c "$where" 2> "$T/e7")" "no windows recipe at all, with -o: the command runs outside the view"
grep -q "cannot be read" "$T/e7" && pass "...and it is said" || fail "nothing said: $(cat "$T/e7")"
mv "$T/rec/windows.away" "$T/rec/windows"; rm -f "$T/run/sg-ns"/failed.*
# --- a recipe, include or env file that is not a regular file is refused, at once (a FIFO would hold the start)
mkfifo "$T/fifo"
echo "env -f $T/fifo" > "$T/rec/windows.d/57-fifo"
t0=$(date +%s); "$S" windows true 2> "$T/e8"; rc=$?; t1=$(date +%s)
is 125 $rc "env -f on a FIFO: refused"
[ $((t1 - t0)) -lt 3 ] && pass "...at once, nothing waits for a writer" || fail "the start waited $((t1 - t0)) s on a FIFO"
echo ". $T/fifo" > "$T/rec/windows.d/57-fifo"
t0=$(date +%s); "$S" -o windows true 2> /dev/null; t1=$(date +%s)
[ $((t1 - t0)) -lt 3 ] && pass "an include that is a FIFO: not waited for either" || fail "the start waited $((t1 - t0)) s on a FIFO include"
rm -f "$T/rec/windows.d/57-fifo" "$T/run/sg-ns"/failed.*
# --- with -o the recipe's env statements are applied once, and none stays after a fall-back
echo 'env ONCE=${ONCE}x' > "$T/rec/windows.d/58-once"
is "x" "$(ONCE="" "$S" -o windows sh -c 'echo $ONCE')" "-o: an env statement that builds on itself is applied once"
echo "no-such-statement here" > "$T/rec/windows.d/59-broken"
is "" "$(ONCE="" "$S" -o windows sh -c 'echo $ONCE' 2> /dev/null)" "-o, fallen back: the recipe's env statements are not in the command's environment"
rm -f "$T/rec/windows.d/58-once" "$T/rec/windows.d/59-broken" "$T/run/sg-ns"/failed.*
# --- a statement that fails while the view is built (the source is not there)
echo "bind $T/not-there $T/m" > "$T/rec/windows.d/60-missing"
is "$base_user $base_mnt failed=windows" "$("$S" -o windows sh -c "$where" 2> /dev/null)" "a view that cannot be built, with -o: the command runs outside it"
rm -f "$T/rec/windows.d/60-missing" "$T/run/sg-ns"/failed.*
# --- what editors and dpkg leave beside a drop-in is not a recipe
for n in 50-x.dpkg-old 50-x.dpkg-dist 50-x.bak 50-x~ .50-x; do echo "no-such-statement here" > "$T/rec/windows.d/$n"; done
echo "env DROPIN=read" > "$T/rec/windows.d/50-x"
is "read" "$("$S" windows sh -c 'echo $DROPIN' 2>&1)" "drop-ins: only names of letters, digits, _ and - are read (.dpkg-old, .bak, ~ are not)"
rm -f "$T/rec/windows.d"/* "$T/rec/windows.d"/.50-x
# --- -u: a named view without mounts
if [ $rootly = 0 ]; then
    is "$base_user" "$("$S" bare readlink /proc/self/ns/user)" "a view without mounts: the caller's namespace"
    [ "$("$S" -u bare readlink /proc/self/ns/user)" = "$("$S" windows readlink /proc/self/ns/user)" ] && pass "-u: it joins the session's user namespace all the same" || fail "-u did not join the session's user namespace"
    is "1" "$("$S" -u bare sh -c 'echo $BARE')" "-u: the recipe's environment is there"
    [ "$("$S" windows "$S" -u bare readlink /proc/self/ns/user)" = "$("$S" windows readlink /proc/self/ns/user)" ] && pass "-u from inside a view (handed to the server): the session's user namespace too" || fail "-u from inside a view ran in $("$S" windows "$S" -u bare readlink /proc/self/ns/user)"
    # from inside a view: started by the server; what cannot be started there runs where the caller is with -o
    in_view() { "$S" windows "$@"; }
    is "$base_user" "$(in_view "$S" -o linux readlink /proc/self/ns/user)" "-o from inside a view, all well: started in the session's namespace"
    echo "no-such-statement here" > "$T/rec/linux"
    out=$(in_view "$S" -o linux sh -c 'echo "$(readlink /proc/self/ns/user) failed=${SG_NS_FAILED:-}"' 2> /dev/null)
    is "$(in_view readlink /proc/self/ns/user) failed=linux" "$out" "-o from inside a view, the recipe broken: the command runs in the caller's view"
    in_view "$S" linux true 2> /dev/null; is 125 $? "...and without -o it fails"
    : > "$T/rec/linux"; rm -f "$T/run/sg-ns"/failed.*
    # more open descriptors than can be handed over
    cat > "$T/many.py" <<X
import os, subprocess, sys
for i in range(300): os.set_inheritable(os.open("/dev/null", os.O_RDONLY), True)
sys.exit(subprocess.call(sys.argv[1:], close_fds=False))
X
    in_view python3 "$T/many.py" "$S" linux true 2> "$T/e4"; is 125 $? "300 open descriptors, more than can be handed over: the start is refused"
    grep -q "descriptors" "$T/e4" && pass "...saying why" || fail "refused without a word"
    is "failed=linux" "$(in_view python3 "$T/many.py" "$S" -o linux sh -c 'echo failed=$SG_NS_FAILED' 2> /dev/null)" "...and with -o the command runs where the caller is, with all of them"
    rm -f "$T/run/sg-ns"/failed.*
else
    skip "views are no user namespace for this account: the -u and from-inside rows"
fi
# --- one server per socket, also when two start at once
"$S" -s 2> /dev/null; is 125 $? "a second server is refused"
stop_server
[ ! -e "$SOCK" ] && pass "the server removes its socket" || fail "socket left"
"$S" -s 2> "$T/a.err" & a=$!; "$S" -s 2> "$T/b.err" & b=$!
n=0; while [ ! -S "$SOCK" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done; nap 0.5
alive=0; kill -0 $a 2> /dev/null && alive=$((alive + 1)); kill -0 $b 2> /dev/null && alive=$((alive + 1))
is "1" "$alive" "two servers started at once: one stays"
[ "$("$S" windows sh -c 'echo ok' 2> /dev/null)" = ok ] && pass "...and it serves" || fail "the one that stayed does not serve"
kill $a $b 2> /dev/null; wait $a $b 2> /dev/null
# --- a server killed outright while a command it started still runs: its lock is not held by that command,
# a new server starts on the socket
if [ $rootly = 0 ]; then
    "$S" -s 2> /dev/null & k=$!
    n=0; while [ ! -S "$SOCK" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
    "$S" windows "$S" linux sleep 30 & held=$!
    nap 1; kill -KILL $k; wait $k 2> /dev/null; rm -f "$SOCK"
    "$S" -s 2> "$T/again.err" & k2=$!
    n=0; while [ ! -S "$SOCK" ] && [ $n -lt 30 ]; do nap 0.1; n=$((n + 1)); done
    kill -0 $k2 2> /dev/null && [ -S "$SOCK" ] && pass "a server killed outright while a command it started lives: a new server starts" || fail "no new server: $(cat "$T/again.err")"
    pkill -P $held 2> /dev/null; kill $held $k2 2> /dev/null; wait $held $k2 2> /dev/null
fi
# --- a socket file nobody listens on (a server that died): said, never silent
python3 -c "import socket,sys; s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1])" "$SOCK"
[ -S "$SOCK" ] || fail "could not make a stale socket"
"$S" windows true 2> "$T/e5"; rc=$?
if [ $rootly = 0 ]; then
    grep -q "nobody answers" "$T/e5" && pass "a stale socket, without -o: the view gets a namespace of its own and that is said" || fail "silent: rc=$rc $(cat "$T/e5")"
fi
is "$base_user $base_mnt failed=windows" "$("$S" -o windows sh -c "$where" 2> /dev/null)" "a stale socket, with -o: the command runs where the caller is"
rm -f "$SOCK" "$T/run/sg-ns"/failed.*
# --- user namespaces switched off (for an account in a namespace where the limit is 0)
if [ -n "$SECOND" ] && [ "$(id -u)" != 0 ] && unshare --map-root-user --map-auto sh -c 'echo 0 > /proc/sys/user/max_user_namespaces' 2> /dev/null; then
    chmod -R go+rwX "$T"; chmod 755 "$T"
    cat > "$T/off.sh" <<X
echo 0 > /proc/sys/user/max_user_namespaces
exec setpriv --reuid=1 --regid=1 --clear-groups sh -c '
    export XDG_RUNTIME_DIR=$T/run2 SG_NS_PATH=$T/rec; mkdir -m 700 \$XDG_RUNTIME_DIR
    "$S" -t; echo "t=\$?"
    "$S" -s > /dev/null 2>&1 & srvp=\$!; n=0; while [ ! -S \$XDG_RUNTIME_DIR/sg-ns/spawn ] && [ \$n -lt 30 ]; do sleep 0.1; n=\$((n + 1)); done
    "$S" windows true 2> /dev/null; echo "plain=\$?"
    "$S" -o windows sh -c "echo failed=\\\$SG_NS_FAILED" 2> /dev/null
    kill \$srvp'
X
    out=$(unshare --map-root-user --map-auto sh "$T/off.sh" 2> /dev/null | tr '\n' ' ')
    is "t=1 plain=125 failed=windows " "$out" "user namespaces switched off: -t says no, a plain start fails, -o runs the command outside"
    chmod -R go-rwx "$T/run"
else
    skip "no way to switch user namespaces off for a second uid here"
fi
# --- an account that is not mapped in its user namespace
if [ "$(id -u)" != 0 ] && unshare -U true 2> /dev/null; then
    unshare -U "$S" -s 2> "$T/e6"; is 125 $? "a user that is not mapped in its namespace: no server"
    grep -q "not mapped" "$T/e6" && pass "...saying why" || fail "$(cat "$T/e6")"
else
    skip "no user namespace without a mapping to be had here"
fi
# (the account whose number is the overflow id, nobody, is mapped where it is real: it has its server)
if [ "$(id -u)" != 0 ] && unshare --map-root-user --map-auto setpriv --reuid=65534 --regid=65534 --clear-groups true 2> /dev/null; then
    mkdir "$T/nb"; chmod 777 "$T/nb"; chmod 755 "$T"
    out=$(unshare --map-root-user --map-auto setpriv --reuid=65534 --regid=65534 --clear-groups sh -c "mkdir -m 700 $T/nb/run; XDG_RUNTIME_DIR=$T/nb/run $S -s > /dev/null 2> $T/nb/err & p=\$!; sleep 1; [ -S $T/nb/run/sg-ns/spawn ] && echo serves; kill \$p" 2> /dev/null)
    is "serves" "$out" "the account nobody (the overflow id's number, but mapped): its server runs"
    unshare --map-root-user --map-auto rm -rf "$T/nb"
    chmod 700 "$T"
else
    skip "no second uid to be had here: the row for the account nobody"
fi
# --- the server keeps nothing of its starter's but stderr: a pipe the starter reads from ends, a descriptor
# it had open does not reach the commands the server starts
stop_server 2> /dev/null
t0=$(date +%s); kp=$( ( exec 7< "$T/rec/linux"; "$S" -s 2> /dev/null & echo $! ) ); t1=$(date +%s)
n=0; while [ ! -S "$SOCK" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
[ -n "$kp" ] && [ $((t1 - t0)) -lt 3 ] && pass "a server started from a command substitution does not hold its pipe" || fail "the starter's pipe was held $((t1 - t0)) s"
if [ $rootly = 0 ]; then is "no" "$("$S" windows "$S" linux sh -c '[ -e /proc/self/fd/7 ] && echo yes || echo no')" "a descriptor the server's starter had open does not reach a command it starts"; fi
[ -n "$kp" ] && kill "$kp" 2> /dev/null; n=0; while [ -S "$SOCK" ] && [ $n -lt 30 ]; do nap 0.1; n=$((n + 1)); done
# --- peers the server cannot look at are refused
start_server
cat > "$T/peer.py" <<'X'
import ctypes, os, socket, sys, time
how, path = sys.argv[1], sys.argv[2]
s = socket.socket(socket.AF_UNIX); s.settimeout(5)
if how == "child":                      # a child connects and ends; the parent uses the connection
    import signal                      # (the server is held meanwhile, so that it looks afterwards)
    os.kill(int(sys.argv[3]), signal.SIGSTOP)
    pid = os.fork()
    if pid == 0:
        s.connect(path); os._exit(0)
    os.waitpid(pid, 0)
    os.kill(int(sys.argv[3]), signal.SIGCONT)
elif how == "hidden":                   # the peer made itself unreadable
    ctypes.CDLL(None).prctl(4, 0, 0, 0, 0)   # PR_SET_DUMPABLE 0
    s.connect(path)
else:
    s.connect(path)
try:
    d = s.recv(16)
except OSError:
    d = b""
print("hello" if d.startswith(b"SGNS1") else "refused")
X
is "hello" "$(python3 "$T/peer.py" plain "$SOCK")" "the server greets a peer it can look at"
is "refused" "$(python3 "$T/peer.py" child "$SOCK" "$SRV")" "a connection made by a process that is gone is refused"
if [ "$(id -u)" != 0 ]; then
    is "refused" "$(python3 "$T/peer.py" hidden "$SOCK")" "a peer that has made itself unreadable is refused"
fi
stop_server
# --- a peer that makes itself unreadable BETWEEN the server's two looks at it (root reachable, then the mark):
# the second look fails with "permission denied", which is not "no mark". A server built to wait between the
# looks (gates only) makes the moment.
SRCDIR=${SG_NS_SRC:-$HERE/../src}
if [ "$(id -u)" != 0 ] && command -v cc > /dev/null && [ -f "$SRCDIR/spawn.c" ]; then
    if cc -std=c11 -D_GNU_SOURCE -DSGNS_VERSION='"gate"' -DSGNS_TEST_LOOK_PAUSE_MS=1500 -o "$T/sg-ns-pause" "$SRCDIR"/main.c "$SRCDIR"/recipe.c "$SRCDIR"/view.c "$SRCDIR"/spawn.c "$SRCDIR"/util.c 2> "$T/cc.err"; then
        "$T/sg-ns-pause" -s 2> /dev/null & SRV=$!
        n=0; while [ ! -S "$SOCK" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
        cat > "$T/turn.py" <<'X'
import ctypes, socket, sys, time
s = socket.socket(socket.AF_UNIX); s.settimeout(8); s.connect(sys.argv[1])
if sys.argv[2] == "turn":
    time.sleep(0.5); ctypes.CDLL(None).prctl(4, 0, 0, 0, 0)   # PR_SET_DUMPABLE 0, after the first look
try:
    d = s.recv(16)
except OSError:
    d = b""
print("hello" if d.startswith(b"SGNS1") else "refused")
X
        is "hello" "$(python3 "$T/turn.py" "$SOCK" stay)" "(the server that waits between its two looks greets a peer that stays as it is)"
        is "refused" "$(python3 "$T/turn.py" "$SOCK" turn)" "a peer that makes itself unreadable between the two looks is refused"
        stop_server
    else
        fail "the gate's own build of the server failed: $(head -3 "$T/cc.err")"
    fi
else
    skip "no compiler or sources here (or root, who reads every process): the row for a peer that changes between the looks"
fi
# --- THE INVARIANT: a program of another account (an elevated program runs as one) is never put into a namespace
# that this account made. Whatever it is handed (this session's socket, made reachable for the test), the
# server does not take it: without -o the start fails, with -o the command runs where its caller already is.
if [ -n "$SECOND" ]; then
    start_server
    mine=$("$S" windows sh -c 'readlink /proc/self/ns/user; readlink /proc/self/ns/mnt' | tr '\n' ' ')
    chmod o+x "$T" "$T/run" "$T/run/sg-ns"; chmod o+rw "$SOCK"; chmod -R o+rX "$T/rec"
    cat > "$T/other.sh" <<X
export SG_NS_SOCKET=$SOCK SG_NS_PATH=$T/rec XDG_RUNTIME_DIR=/nonexistent HOME=/nonexistent
echo "own \$(readlink /proc/self/ns/user) \$(readlink /proc/self/ns/mnt)"
"$S" windows sh -c 'echo "plain \$(readlink /proc/self/ns/user) \$(readlink /proc/self/ns/mnt)"' 2> /dev/null; echo "plain-rc \$?"
"$S" -o windows sh -c 'echo "orhere \$(readlink /proc/self/ns/user) \$(readlink /proc/self/ns/mnt) failed=\${SG_NS_FAILED:-}"' 2> /dev/null
"$S" -o -u windows sh -c 'echo "join \$(readlink /proc/self/ns/user)"' 2> /dev/null
X
    chmod o+r "$T/other.sh"
    # shellcheck disable=SC2086
    $SECOND sh "$T/other.sh" > "$T/other.out" 2>&1
    own=$(sed -n 's/^own //p' "$T/other.out")
    case "$(sed -n 's/^plain //p' "$T/other.out") " in "$mine"*) fail "another account's program was put into this session's view" ;; *) pass "another account, handed this session's socket: its program is not put into this account's view (a plain start gives it a view of its own making or none: $(sed -n 's/^plain-rc //p' "$T/other.out"))" ;; esac
    is "$own failed=windows" "$(sed -n 's/^orhere //p' "$T/other.out")" "...with -o its command runs in the namespaces its caller was in already, and is told the view failed"
    case "$(sed -n 's/^join //p' "$T/other.out") " in "${mine%% *} "*) fail "another account's program joined this session's user namespace (-u)" ;; *) pass "...and -u does not bring it into this session's user namespace either" ;; esac
    chmod o-rwx "$T" "$T/run" "$T/run/sg-ns" "$SOCK"
    stop_server
else
    skip "no second uid to be had here: the rows for another account's program and this account's namespaces"
fi
finish
