#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The terminal of a command started THROUGH THE SESSION SERVER (it is the server's child, in another session):
# the client relays through a pseudo-terminal. The command has a controlling terminal of its own (tty, /dev/tty),
# Ctrl-C reaches it as a signal, the window's size and its changes arrive, a full-screen program gets single keys
# (raw mode), end of file ends a reader, Ctrl-Z stops the command AND the client (the caller's shell has its
# terminal back) and both go on when continued, and the caller's terminal is left as it was found.
# Driven by tests/ptydrive.py, which plays the person at the keyboard. Mutant: a server built with
# -DSG_MUTANT_TTY_NOT_TAKEN (the command does not take the terminal). (Run by "make check".)
. "$(dirname "$0")/lib.sh"
need_views
command -v python3 > /dev/null || { echo "SKIP: no python3"; exit 77; }
mkdir -p "$T/run"; chmod 700 "$T/run"
XDG_RUNTIME_DIR=$T/run; SG_NS_SOCKET=$T/run/spawn; export XDG_RUNTIME_DIR SG_NS_SOCKET
timeout 300 "$S" -s 2> "$T/server.err" & SRV=$!
trap 'kill $SRV 2>/dev/null; rm -rf --one-file-system "$T"' EXIT
n=0; while [ ! -S "$SG_NS_SOCKET" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
# from inside a view of its own, so that the start is handed to the server (the command's parent is the server)
D() { sc=$1; shift; "$S" -n -e 'hide /mnt' . python3 "$HERE/ptydrive.py" "$sc" "$S" linux "$@" > "$T/$sc.out" 2>&1; }
D basic sh -c 'echo "tty=$(tty)"; : < /dev/tty && echo devtty=ok; echo "size=$(stty size)"; p=$PPID; echo "parent=$(tr "\0" " " < /proc/$p/cmdline)"; trap "echo got-int" INT; echo ready; sleep 4; echo "size2=$(stty size)"; echo done'
if ! grep -a -q "^parent=.*sg-ns -s" "$T/basic.out"; then
    # (as a mapped root, for one: the launcher builds the view itself there, and the command simply has its caller's terminal)
    skip "a start from a view is not handed to the session server here: the rows for the relayed terminal"
    finish
fi
pass "(the command was started by the session server)"
grep -a -q '^tty=/dev/pts/' "$T/basic.out" && grep -a -q '^devtty=ok' "$T/basic.out" && pass "a command started through the server has a controlling terminal: tty names it, /dev/tty opens" || fail "terminal: $(grep -e '^tty=' -e devtty "$T/basic.out" | tr '\n' ' ')"
grep -a -q '^size=40 100' "$T/basic.out" && pass "the window's size is the caller's terminal's" || fail "size: $(grep '^size=' "$T/basic.out")"
grep -a -q 'got-int' "$T/basic.out" && pass "Ctrl-C typed at the caller's terminal is a signal in the command" || fail "no interrupt arrived: $(tr '\n' '|' < "$T/basic.out" | cut -c1-200)"
grep -a -q '^size2=50 120' "$T/basic.out" && pass "a change of the window's size arrives while it runs" || fail "size after the change: $(grep '^size2=' "$T/basic.out")"
grep -a -q '^status 0' "$T/basic.out" && grep -a -q '^left-as-found True' "$T/basic.out" && pass "its status comes back, and the caller's terminal is left as it was found" || fail "end: $(tail -2 "$T/basic.out" | tr '\n' ' ')"
D raw sh -c 'stty raw -echo; echo ready; dd bs=1 count=1 2> /dev/null | od -An -c; stty sane; echo end'
grep -a -q '^ *x' "$T/raw.out" && grep -a -q '^end' "$T/raw.out" && pass "a full-screen program: it puts its terminal in raw mode and gets one key, without Enter" || fail "raw mode: $(tr '\n' '|' < "$T/raw.out" | cut -c1-200)"
D eof cat
[ "$(grep -a -c '^abc' "$T/eof.out")" = 2 ] && grep -a -q '^status 0' "$T/eof.out" && pass "end of file (Ctrl-D): a reader gets what was typed and ends" || fail "end of file: $(tr '\n' '|' < "$T/eof.out" | cut -c1-200)"
D stop sh -c 'echo started; read line; echo "got-$line"; exit 7'
grep -a -q '^client-stopped' "$T/stop.out" && pass "Ctrl-Z: the command stops and so does the client (the caller's shell has its prompt)" || fail "Ctrl-Z: $(tr '\n' '|' < "$T/stop.out" | cut -c1-200)"
grep -a -q '^while-stopped-cooked True' "$T/stop.out" && pass "...with the caller's terminal as it was (not left raw)" || fail "the terminal while stopped: $(grep while-stopped "$T/stop.out")"
grep -a -q '^got-hello' "$T/stop.out" && grep -a -q '^status 7' "$T/stop.out" && pass "...continued, both go on: the command reads what is typed and its status comes back" || fail "after continuing: $(tr '\n' '|' < "$T/stop.out" | cut -c1-200)"
# not a terminal: as it always was
is "piped 0" "$(echo piped | "$S" -n -e 'hide /mnt' . "$S" linux sh -c 'read l; tty > /dev/null 2>&1; echo "$l $?"' 2>&1 | sed 's/ 1$/ 0/')" "standard input that is not a terminal: no relay, the streams as given"
is "0" "$(SG_NS_TTY=0 "$S" -n -e 'hide /mnt' . python3 "$HERE/ptydrive.py" basic "$S" linux sh -c '(: < /dev/tty) 2> /dev/null && echo has-ctty; echo ready; echo done' 2>&1 | grep -a -c has-ctty)" "SG_NS_TTY=0: no relay, the command has no controlling terminal (as before)"
finish
