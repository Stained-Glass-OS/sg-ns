#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# libsgns: the recipe statements as a library, for a program that applies them to itself. One meaning: what a
# statement does through the library is what it does through the launcher (sg-ns -e); an error comes back as
# text and the program goes on (nothing ends it, nothing is written to its streams). tests/libtest is the
# program. (Run by "make check".)
. "$(dirname "$0")/lib.sh"
need_views
L=$HERE/libtest
[ -x "$L" ] || { echo "SKIP: tests/libtest not built"; exit 77; }
mkdir -p "$T/a" "$T/b" "$T/c" "$T/h"; echo from-a > "$T/a/f"; echo from-b > "$T/b/f"; echo secret > "$T/h/s"; echo keep > "$T/c/k"
timeout 60 true
both() { # 'COMMAND LINE' STATEMENT...: the same through the library and through the launcher
    cmd=$1; shift
    lib=$("$L" "$@" -- sh -c "$cmd" 2>&1 | grep -v '^applied: ')
    n=$#; for a in "$@"; do set -- "$@" -e "$a"; done; shift "$n"
    lau=$("$S" -n "$@" . sh -c "$cmd" 2>&1)
    printf '%s\n--\n%s\n' "$lib" "$lau" > "$T/both.out"; [ "$lib" = "$lau" ]
}
both "cat $T/b/f" "bind $T/a $T/b" && is "from-a" "$(sed -n 1p "$T/both.out")" "bind through the library: what the launcher's bind does" || fail "bind differs: $(tr '\n' '|' < "$T/both.out")"
is "from-b" "$(cat "$T/b/f")" "...and only in the program's own namespace"
both "ls $T/h" "hide $T/h" && is "" "$(sed -n 1p "$T/both.out")" "hide" || fail "hide differs: $(tr '\n' '|' < "$T/both.out")"
both "echo x > $T/c/new 2> /dev/null && echo written || echo read-only" "ro $T/c" && grep -q "^read-only" "$T/both.out" && pass "ro" || fail "ro differs: $(tr '\n' '|' < "$T/both.out")"
both "cat $T/b/f; ls $T/b" "bind -b $T/a $T/b" && pass "bind -b (a union, the new one in front): the same listing and content both ways" || fail "bind -b differs: $(tr '\n' '|' < "$T/both.out")"
both "ls $T/c | wc -l; grep -c ' $T/c ' /proc/self/mountinfo" "mount tmpfs $T/c size=1m" && pass "tmpfs" || fail "tmpfs differs: $(tr '\n' '|' < "$T/both.out")"
out=$(LIBGATE_DIR=$T "$L" "env LIBGATE=yes" "bind \$LIBGATE_DIR/a $T/b" -- sh -c "echo \$LIBGATE; cat $T/b/f" 2>&1 | grep -v '^applied' | tr '\n' ' ')
is "yes from-a " "$out" "env, and \$NAME from the program's environment in a later statement"
# errors come back as text; the program goes on to the next statement
out=$("$L" "bind $T/no-such $T/b" "frobnicate x" "bind -q $T/no-such $T/b" "bind -q -b $T/a $T/b" "hide $T/h" -- sh -c "ls $T/h | wc -l" 2>&1)
echo "$out" | sed -n 1p | grep -q "^error: .*no-such" && pass "a statement that cannot be applied: an error with the reason, as text" || fail "error text: $(echo "$out" | sed -n 1p)"
echo "$out" | sed -n 2p | grep -q "^error: " && pass "an unknown statement: an error, the program is not ended" || fail "unknown statement: $(echo "$out" | sed -n 2p)"
echo "$out" | sed -n 3p | grep -q "^applied: bind -q" && pass "-q: a source that is not there is passed over, no error" || fail "-q: $(echo "$out" | sed -n 3p)"
echo "$out" | sed -n 4p | grep -q "^error: " && pass "flags as two words: an error, as in a recipe" || fail "two flag words: $(echo "$out" | sed -n 4p)"
is "0" "$(echo "$out" | tail -1)" "...and the statements after the errors were applied (the program went on)"
is "" "$("$L" "bind $T/no-such $T/b" 2>&1 > /dev/null)" "nothing is written to the program's standard error by the library"
# mount 9p through the library: a 9P server's tree at a place, through the bridge (sg-9pfs, found by SG_NS_9PFS
# as a program that is not the launcher finds it), the same as the launcher's
if [ -x "$HERE/p9serve" ] && [ -x "$HERE/../sg-9pfs" ] && [ -r /dev/fuse ] && [ -w /dev/fuse ]; then
    mkdir -p "$T/export" "$T/m9"; echo from-the-server > "$T/export/hello"
    "$HERE/p9serve" "$T/sock" "$T/export" > /dev/null 2>&1 & P9=$!
    trap 'kill $P9 2>/dev/null; rm -rf --one-file-system "$T"' EXIT
    n=0; while [ ! -S "$T/sock" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
    SG_NS_9PFS=$(readlink -f "$HERE/../sg-9pfs"); export SG_NS_9PFS
    if both "cat $T/m9/hello; grep -c ' $T/m9 ' /proc/self/mountinfo" "mount 9p $T/sock $T/m9"; then
        is "from-the-server" "$(sed -n 1p "$T/both.out")" "mount 9p through the library: the server's file is read, as through the launcher"
    elif grep -q "Operation not permitted" "$T/both.out"; then skip "FUSE mounts are not permitted here: the row for mount 9p through the library"
    else fail "mount 9p differs: $(tr '\n' '|' < "$T/both.out" | cut -c1-200)"; fi
    out=$("$L" "mount 9p $T/no-such-socket $T/m9" "mount -q 9p $T/no-such-socket $T/m9" 2>&1)
    echo "$out" | sed -n 1p | grep -q "^error: " && echo "$out" | sed -n 2p | grep -q "^applied: " && pass "...a server that is not there: an error; with -q passed over" || fail "mount 9p, no server: $(echo "$out" | tr '\n' '|')"
    # a mount that fails after its file server was got ready (the place is not there): nothing of it stays with
    # a program that goes on living: no descriptor, no server waiting for ever
    out=$(LIBTEST_LEFT=1 "$L" "mount 9p $T/sock $T/no-such-place" 2>&1)
    echo "$out" | sed -n 1p | grep -q "^error: " && is "left: 0 descriptors more, 0 waiting" "$(echo "$out" | sed -n 2p)" "a mount 9p that fails after its server was got ready leaves no descriptor open and no server waiting" || fail "failed mount: $(echo "$out" | tr '\n' '|')"
else
    skip "no p9serve, sg-9pfs or /dev/fuse here: the row for mount 9p through the library"
fi
finish
