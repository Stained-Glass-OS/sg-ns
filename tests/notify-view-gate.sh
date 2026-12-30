#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Notifications as files IN A VIEW, as programs get them: through the bridge
# in its "callers" mode. Each program that touches the files has its own
# tree, by the kernel's word on who called; a second program at the same
# mount, a moment later, finds nothing of the first's, not by listing and
# not by a name it was told. (The server is built here in the gate form: its
# bridge is the sg-9pfs under test, not root's installed one.)
. "$(dirname "$0")/lib.sh"
TAB=$(printf '\t')
need_views
BR=${SG_NS_9PFS:-$HERE/../sg-9pfs}
[ -x "$BR" ] || { echo "SKIP: sg-9pfs not built"; exit 77; }
[ -r /dev/fuse ] && [ -w /dev/fuse ] || { echo "SKIP: no /dev/fuse"; exit 77; }
command -v python3 > /dev/null && command -v cc > /dev/null || { echo "SKIP: no python3 or no compiler"; exit 77; }
SRC=${SG_NS_SRC:-$HERE/../src}
[ -f "$SRC/notifyd.c" ] || { echo "SKIP: no sources"; exit 77; }
PY=$(readlink -f "$(command -v python3)")
mkdir "$T/m" "$T/srv"; chmod 700 "$T/srv"; cp "$PY" "$T/prog-b"; M=$T/m
if [ -n "${SG_9PFS_MUTANT:-}" ]; then   # (SG_MUTANT_9PFS_ONE_CALLER, SG_MUTANT_9PFS_EXEC_SAME, SG_MUTANT_9PFS_NODE_BY_NUMBER; the server's: SG_NOTIFY_MUTANT=SG_MUTANT_NOTIFY_CTL_NO_ID, =SG_MUTANT_P9S_WAKE_IN_READ)
    cc -std=c11 -O2 -D_GNU_SOURCE -DSGNS_VERSION='"gate"' "-D$SG_9PFS_MUTANT" -o "$T/sg-9pfs" "$SRC/9pfs.c" -lpthread 2> "$T/cc.err" || { cat "$T/cc.err"; fail "the mutant bridge builds"; finish; }
    BR=$T/sg-9pfs
fi
BR=$(readlink -f "$BR"); SG_NS_9PFS=$BR; export SG_NS_9PFS
# shellcheck disable=SC2086
cc -std=c11 -O2 -DSG_NOTIFY_GATE -DSG_NOTIFY_BRIDGE="\"$BR\"" ${SG_NOTIFY_MUTANT:+-D$SG_NOTIFY_MUTANT} -o "$T/sg-notifyd" "$SRC/notifyd.c" 2> "$T/cc.err" || { cat "$T/cc.err"; fail "the server builds"; finish; }
timeout 300 "$T/sg-notifyd" "$T/srv/notify" < /dev/null > "$T/sink" 2> "$T/err" & SRV=$!
trap 'kill $SRV 2>/dev/null; rm -rf --one-file-system "$T"' EXIT
n=0; while [ ! -S "$T/srv/notify" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
V() { "$S" -e "mount 9p $T/srv/notify $M callers" . "$@"; }
cat > "$T/a.py" <<'PYEOF'
import os, sys
m, what = sys.argv[1], sys.argv[2]
try:
    if what == 'post':
        fd = os.open(m + '/new', os.O_RDWR)
        os.write(fd, sys.argv[3].encode() + b'\n')
        print(os.pread(fd, 100, 0).decode().strip())
        os.close(fd)
    elif what == 'ls':
        print(' '.join(sorted(os.listdir(m))))
    elif what == 'cat':
        print(open(m + '/' + sys.argv[3]).read().strip())
    elif what == 'stat':
        os.stat(m + '/' + sys.argv[3]); print('there')
    elif what == 'write':
        open(m + '/' + sys.argv[3], 'w').write(sys.argv[4]); print('ok')
    elif what == 'rmdir':
        os.rmdir(m + '/' + sys.argv[3]); print('ok')
except OSError as e:
    print('ERR %s' % e.strerror)
PYEOF
out=$(V python3 "$T/a.py" "$M" ls 2> "$T/verr"); rc=$?
if [ $rc != 0 ] && grep -q "Operation not permitted" "$T/verr"; then echo "SKIP: FUSE mounts are not permitted here"; exit 77; fi
is "ctl event new post" "$out" "in a view, through the bridge: a program sees its own (empty) tree"
# one view, one mount, one bridge: program A, then program B, then A again
cat > "$T/seq.sh" <<SEQEOF
A="python3 $T/a.py $M"; B="env PYTHONHOME=/usr $T/prog-b $T/a.py $M"
ID=\$(\$A post 'from A'); echo "id \$ID"
echo "A-ls \$(\$A ls)"; echo "A-title \$(\$A cat \$ID/title)"; echo "A-stat \$(\$A stat \$ID)"
echo "B-ls \$(\$B ls)"; echo "B-stat \$(\$B stat \$ID)"; echo "B-cat \$(\$B cat \$ID/title)"; echo "B-write \$(\$B write \$ID/title stolen)"; echo "B-rmdir \$(\$B rmdir \$ID)"
BID=\$(\$B post 'from B'); echo "bid \$BID"; echo "B-ls2 \$(\$B ls)"
echo "A-ls2 \$(\$A ls)"; echo "A-title2 \$(\$A cat \$ID/title)"; echo "A-statB \$(\$A stat \$BID)"
printf 'from the shell\n' > $M/new; echo "sh-rc \$?"
echo "A-rmdir \$(\$A rmdir \$ID)"; echo "A-state \$(\$A cat \$ID/state)"
SEQEOF
V sh "$T/seq.sh" > "$T/seq.out" 2>&1
g() { sed -n "s/^$1 //p" "$T/seq.out"; }
ID=$(g id); BID=$(g bid)
is "$ID" "$(g A-ls | tr ' ' '\n' | grep -v -x -e ctl -e event -e new -e post | tr '\n' ' ' | sed 's/ $//')" "a program posts by writing new and lists what it posted"
is "from A" "$(g A-title)" "...and reads it back"
is "ctl event new post" "$(g B-ls)" "another program at the same mount, a moment later: lists nothing of the first's"
is "ERR No such file or directory" "$(g B-stat)" "...the first's ID, told to it, is not there for it (though the first just looked it up)"
is "ERR No such file or directory" "$(g B-cat)" "...cannot read it"
is "ERR No such file or directory" "$(g B-write)" "...cannot change it"
case "$(g B-rmdir)" in ERR*) pass "...cannot withdraw it" ;; *) fail "B withdrew A's: $(g B-rmdir)" ;; esac
is "$BID" "$(g B-ls2 | tr ' ' '\n' | grep -v -x -e ctl -e event -e new -e post | tr '\n' ' ' | sed 's/ $//')" "it posts and lists its own"
is "$ID" "$(g A-ls2 | tr ' ' '\n' | grep -v -x -e ctl -e event -e new -e post | tr '\n' ' ' | sed 's/ $//')" "the first still lists its own only"
is "from A" "$(g A-title2)" "...unchanged"
is "ERR No such file or directory" "$(g A-statB)" "...and the second's is not there for the first"
is "0" "$(g sh-rc)" "a shell posts with printf > new"
is "ok" "$(g A-rmdir)" "rmdir ID withdraws one's own"
is "closed withdrawn" "$(g A-state)" "...its state says so"
grep -q "^post${TAB}linux:$PY${TAB}$ID${TAB}admin=0${TAB}normal${TAB}from A" "$T/sink" && grep -q "^post${TAB}linux:$T/prog-b${TAB}$BID${TAB}" "$T/sink" && pass "the host is told which program each came from: the executables the server found, not the bridge" || fail "sink: $(cat "$T/sink")"
grep -q "^post${TAB}linux:$(readlink -f /bin/sh)${TAB}[0-9a-f]*${TAB}admin=0${TAB}normal${TAB}from the shell" "$T/sink" && pass "...and the shell's as the shell's" || fail "no line for the shell: $(cat "$T/sink")"
# Drafts one after another in one mount, and each program reading what it posted itself. (The server gives a
# draft that is gone its number to the next one made, and the same numbers in every program's tree: the bridge
# once knew a file by that number, handed the first draft's node out for the second, and the second's files
# were not found.)
cat > "$T/draft.py" <<'PYEOF'
import os, sys
m, name = sys.argv[1], sys.argv[2]
try:
    before = set(os.listdir(m))
    os.mkdir(m + '/post/' + name)
    for f in ('title', 'body'):
        open(m + '/post/' + name + '/' + f, 'w').write(f + ' of ' + name)
    open(m + '/ctl', 'w').write('commit %s\n' % name)
    i = (set(os.listdir(m)) - before).pop()
    print(open(m + '/' + i + '/title').read())
except OSError as e:
    print('ERR %s' % e.strerror)
PYEOF
is "title of d1|title of d2|title of d3|title of e1|title of d4" "$(V sh -c "python3 $T/draft.py $M d1; python3 $T/draft.py $M d2; python3 $T/draft.py $M d3; env PYTHONHOME=/usr $T/prog-b $T/draft.py $M e1; python3 $T/draft.py $M d4" 2>&1 | tr '\n' '|' | sed 's/|$//')" "drafts one after another in one mount, by two programs: each is made, committed, and read back by its poster"
# Two (here: eight) processes of ONE program commit at the same moment. They share a tree, so "which directory
# is new" tells none of them which is its own; each reads its ID from the open it wrote "commit" to.
cat > "$T/both.py" <<'PYEOF'
import os, sys, time
m, name, at = sys.argv[1], sys.argv[2], float(sys.argv[3])
try:
    os.mkdir(m + '/post/' + name)
    open(m + '/post/' + name + '/title', 'w').write('title of ' + name)
    fd = os.open(m + '/ctl', os.O_RDWR)
    time.sleep(max(0, at - time.time()))
    os.write(fd, ('commit %s\n' % name).encode())
    i = os.pread(fd, 100, 0).decode().strip()
    os.close(fd)
    print(name, open(m + '/' + i + '/title').read() == 'title of ' + name and len(i) == 8)
except OSError as e:
    print(name, 'ERR %s' % e.strerror)
PYEOF
is "c1 True|c2 True|c3 True|c4 True|c5 True|c6 True|c7 True|c8 True" "$(V sh -c "at=\$(python3 -c 'import time; print(time.time() + 1.5)'); for i in 1 2 3 4 5 6 7 8; do python3 $T/both.py $M c\$i \$at & done; wait" 2>&1 | sort | tr '\n' '|' | sed 's/|$//')" "eight processes of one program commit at the same moment: each reads its own ID from the open it committed through"
# A commit that is read for its ID and that closes the notification it replaces, while a thread of the same
# program waits on "event" for exactly that: the reader of ctl gets its ID and the waiter its event. (The
# server once answered the waiter from inside the answer to ctl's reader, twice, and ctl's reader never.)
cat > "$T/repl.py" <<'PYEOF'
import os, sys, threading, time
m = sys.argv[1]; got = []
def ev():
    fd = os.open(m + '/event', os.O_RDONLY)
    got.append(os.read(fd, 200).decode().strip())
threading.Thread(target=ev, daemon=True).start(); time.sleep(0.4)
def post(name, replaces=None):
    os.mkdir(m + '/post/' + name)
    open(m + '/post/' + name + '/title', 'w').write(name)
    if replaces:
        open(m + '/post/' + name + '/replaces', 'w').write(replaces)
    fd = os.open(m + '/ctl', os.O_RDWR); os.write(fd, ('commit %s\n' % name).encode())
    i = os.pread(fd, 100, 0).decode().strip(); os.close(fd)
    return i
a = post('r1'); b = post('r2', a); time.sleep(0.6)
print(len(a) == 8 and len(b) == 8 and a != b, got == [a + ' closed replaced'])
PYEOF
is "True True" "$(V timeout 15 python3 "$T/repl.py" "$M" 2>&1 | tail -1)" "a commit read for its ID that replaces a notification a thread waits on: the ID comes back, and the waiter's event"
# After an exec a process is another program: what it posts then is that program's, not the shell's that started it.
V sh -c "printf 'before exec\n' > $M/new; exec python3 $T/a.py $M post 'after exec'" > "$T/exec.out" 2>&1
grep -q "^post${TAB}linux:$PY${TAB}$(cat "$T/exec.out")${TAB}admin=0${TAB}normal${TAB}after exec" "$T/sink" && pass "a process that did an exec posts as the program it is now, not as the one it was" || fail "after exec: $(grep 'after exec' "$T/sink")"
# 2,000 separate processes use the mount, one after another; then a post still works (each caller's attach is
# let go when its process is gone: the mount once died after about 250).
V sh -c "i=0; while [ \$i -lt 2000 ]; do ls $M > /dev/null 2>&1 || { echo failed-at-\$i; break; }; i=\$((i + 1)); done; echo ran-\$i; python3 $T/a.py $M post 'after two thousand'" > "$T/many.out" 2>&1
is "ran-2000" "$(grep '^ran-\|^failed' "$T/many.out" | head -1)" "2,000 separate processes list the mount, each its own tree"
grep -q "${TAB}after two thousand${TAB}" "$T/sink" && pass "...and a post after them still works" || fail "post after 2,000 processes: $(tail -2 "$T/many.out" | tr '\n' ' ')"
# 20 readers of one program wait on its event file: the program's own limit (8) is met, another program still reads and posts.
V sh -c "for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do (timeout 3 python3 -c \"open('$M/event').read(1)\" 2> /dev/null; echo \$? >> $T/waits) & done; sleep 1; env PYTHONHOME=/usr $T/prog-b $T/a.py $M post 'B while A waits'; wait" > "$T/waits.out" 2>&1
grep -q "${TAB}B while A waits${TAB}" "$T/sink" && pass "one program's waiting reads are its own limit: another program posts meanwhile" || fail "B could not post while A's readers waited: $(cat "$T/waits.out")"
[ "$(grep -c -v '^124$' "$T/waits" 2> /dev/null)" -ge 10 ] && pass "...and the readers past the program's own limit are told at once (they do not wait)" || fail "waiting reads: $(sort "$T/waits" | uniq -c | tr '\n' ' ')"
# One program holds as many files open as it can get: it meets its own share, and the mount goes on for the others.
cat > "$T/hold.py" <<'PYEOF'
import os, resource, sys, time
resource.setrlimit(resource.RLIMIT_NOFILE, (min(4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1]),) * 2)
fds = []
try:
    for _ in range(1500):
        fds.append(os.open(sys.argv[1] + '/new', os.O_WRONLY))
except OSError:
    pass
open(sys.argv[2], 'w').write(str(len(fds)))
time.sleep(6)
PYEOF
V sh -c "python3 $T/hold.py $M $T/held & n=0; while [ ! -s $T/held ] && [ \$n -lt 100 ]; do sleep 0.1; n=\$((n + 1)); done; env PYTHONHOME=/usr $T/prog-b $T/a.py $M ls; env PYTHONHOME=/usr $T/prog-b $T/a.py $M post 'B while A holds'; wait" > "$T/hold.out" 2>&1
h=$(cat "$T/held" 2> /dev/null); [ "${h:-9999}" -lt 200 ] && [ "${h:-0}" -ge 50 ] && pass "a program that opens files without end is stopped at its own share ($h open)" || fail "the holder got $h files open"
[ "$(head -1 "$T/hold.out" | tr ' ' '\n' | grep -c -x -e ctl -e event -e new -e post)" = 4 ] && grep -q "${TAB}B while A holds${TAB}" "$T/sink" && pass "...and another program lists and posts meanwhile" || fail "while one program held its files: $(head -3 "$T/hold.out" | tr '\n' ' ')"
kill -0 $SRV 2> /dev/null && pass "the server is still up" || fail "the server died: $(cat "$T/err")"
finish
