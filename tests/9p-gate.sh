#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A 9P2000 server's tree mounted in a view through sg-9pfs (FUSE bridge, no
# privilege): reading, writing, directories, attributes; a read the server
# answers late blocks nobody else and can be interrupted (Tflush); the
# bridge ends with the view. (Run by "make check" under timeout.)
. "$(dirname "$0")/lib.sh"
need_views
[ -x "$HERE/p9serve" ] && [ -x "$HERE/../sg-9pfs" ] || { echo "SKIP: p9serve or sg-9pfs not built"; exit 77; }
[ -r /dev/fuse ] && [ -w /dev/fuse ] || { echo "SKIP: no /dev/fuse"; exit 77; }

mkdir "$T/export" "$T/mnt" "$T/export/sub"
echo hello > "$T/export/greeting"; : > "$T/export/empty"; : > "$T/export/sg-9p-block"; : > "$T/export/sg-9p-kick"
head -c 3000000 /dev/urandom > "$T/export/big"
P9SERVE_LOG=$T/serve.log "$HERE/p9serve" "$T/sock" "$T/export" & SRV=$!
trap 'kill $SRV 2>/dev/null; rm -rf --one-file-system "$T"' EXIT
n=0; while [ ! -S "$T/sock" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
M=$T/mnt; X=$T/export
V() { "$S" -e "mount 9p $T/sock $M" . "$@"; }
VC() { "$S" -e "mount 9p $T/sock $M cache" . "$@"; }

out=$(V cat "$M/greeting" 2> "$T/err"); rc=$?
if [ $rc != 0 ] && grep -q "Operation not permitted" "$T/err"; then echo "SKIP: FUSE mounts are not permitted here"; exit 77; fi
is "hello" "$out" "a file is read"
is "big empty greeting sg-9p-block sg-9p-kick sub" "$(V ls "$M" | tr '\n' ' ' | sed 's/ $//')" "the directory is listed"
is "" "$(ls "$M")" "nothing is mounted outside the view"
V cmp "$M/big" "$X/big"; is 0 $? "3 MB read through the mount are the server's bytes"
is "0" "$(V sh -c "wc -c < $M/empty")" "an empty file"
is "$(stat -c '%s %a' "$X/big")" "$(V stat -c '%s %a' "$M/big")" "size and mode"
is "$(id -u):$(id -g)" "$(V stat -c '%u:%g' "$M/big")" "files show as the user's"
is "$(stat -c %Y "$X/greeting")" "$(V stat -c %Y "$M/greeting")" "modification time"

V sh -c "cp $X/big $M/copy && echo text > $M/new && mkdir $M/dir && echo in > $M/dir/f && echo more >> $M/new"; is 0 $? "create, write, mkdir, append"
cmp -s "$X/big" "$X/copy" && pass "3 MB written through the mount arrive whole" || fail "written file differs"
is "text more" "$(tr '\n' ' ' < "$X/new" | sed 's/ $//')" "appended text is on the server"
is "in" "$(cat "$X/dir/f" 2> /dev/null)" "a file in a new directory"
V sh -c "mv $M/new $M/renamed && echo old > $M/target && mv $M/renamed $M/target"; is 0 $? "rename, also onto an existing name"
is "text more" "$(tr '\n' ' ' < "$X/target" | sed 's/ $//')" "the renamed file replaced the target"
[ ! -e "$X/new" ] && [ ! -e "$X/renamed" ] && pass "the old names are gone" || fail "old name left"
V mv "$M/target" "$M/dir/moved"; is 0 $? "mv into another directory (copy and delete: 9P2000 has no such rename)"
is "text more" "$(tr '\n' ' ' < "$X/dir/moved" 2> /dev/null | sed 's/ $//')" "...arrived"
V sh -c "truncate -s 5 $M/copy && chmod 600 $M/copy && touch -d @1000000000 $M/copy && : > $M/greeting"; is 0 $? "truncate, chmod, set time, open with truncation"
is "5 600 1000000000" "$(stat -c '%s %a %Y' "$X/copy")" "...are the server's file's"
is "0" "$(stat -c %s "$X/greeting")" "...and O_TRUNC emptied the file"
V sh -c "rm $M/copy $M/dir/f $M/dir/moved && rmdir $M/dir"; is 0 $? "remove files and a directory"
[ ! -e "$X/copy" ] && [ ! -e "$X/dir" ] && pass "they are gone on the server" || fail "remove did not reach the server"
V rmdir "$M/sub" && mkdir "$X/sub"; V sh -c "cat $M/no-such 2> /dev/null"; is 1 $? "a missing file is ENOENT"
V sh -c "mkdir $M/sub/x && rmdir $M/sub 2> /dev/null"; [ $? != 0 ] && pass "a directory that is not empty stays" || fail "rmdir of a full directory worked"
V ln -s x "$M/link" 2> /dev/null; [ $? != 0 ] && pass "symbolic links are refused (not in 9P2000)" || fail "symlink worked?"
mkdir "$X/many"; (cd "$X/many" && seq 1 3000 | xargs touch)
is "3000" "$(V sh -c "ls $M/many | wc -l")" "a directory of 3000 names is listed whole"
is "3000" "$(V sh -c "ls -l $M/many | grep -c '^-'")" "...and every one can be looked up"

# A read the server holds back: others go on; a kick answers it.
V sh -c "cat $M/sg-9p-block > $T/blocked & b=\$!
    n=0; while ! grep -q holding $T/serve.log 2> /dev/null && [ \$n -lt 100 ]; do sleep 0.1; n=\$((n + 1)); done
    timeout -k 2 5 cat $M/sub/../big > /dev/null && echo others-go-on > $T/others
    timeout -k 2 5 sh -c 'echo k > $M/sg-9p-kick'
    n=0; while [ ! -s $T/blocked ] && [ \$n -lt 50 ]; do sleep 0.1; n=\$((n + 1)); done
    # cat reads on and is held again: a signal must end it (the bridge
    # flushes the read); only if that fails is the server told to let go.
    kill \$b 2> /dev/null
    n=0; while kill -0 \$b 2> /dev/null && [ \$n -lt 30 ]; do sleep 0.1; n=\$((n + 1)); done
    kill -0 \$b 2> /dev/null && { echo stuck > $T/stuck; pkill -USR1 -P $SRV; }
    wait \$b 2> /dev/null"
is "others-go-on" "$(cat "$T/others" 2> /dev/null)" "a held read does not block other requests"
is "kicked" "$(cat "$T/blocked" 2> /dev/null)" "the held read is answered when the server is ready"
[ ! -e "$T/stuck" ] && pass "a reader held by the server is ended by an ordinary signal" || fail "a held reader did not end on a signal (the server had to let it go)"
# Interrupted: the server is told to give the read up (Tflush).
before=$(grep -c "flushed a held read" "$T/serve.log" 2> /dev/null)
V sh -c "(sleep 6; pkill -USR1 -P $SRV) & timeout -s INT 2 cat $M/sg-9p-block; n=0; while [ \$(grep -c flushed $T/serve.log 2> /dev/null) -le ${before:-0} ] && [ \$n -lt 50 ]; do sleep 0.1; n=\$((n + 1)); done; cat $M/empty; wait"
[ "$(grep -c "flushed a held read" "$T/serve.log" 2> /dev/null)" -gt "${before:-0}" ] && pass "an interrupted read is flushed at the server" || fail "no Tflush reached the server"

# A server that answers short (it may), and one that answers wrongly: the
# reader gets the bytes, or an error; the bridge stays up and the mount
# goes on answering.
echo hello > "$X/still"; head -c 5000 "$X/big" > "$X/sg-9p-short"; echo x > "$X/sg-9p-wrongtag"; echo x > "$X/sg-9p-bigcount"
V cmp "$M/sg-9p-short" "$X/sg-9p-short"; is 0 $? "a server that answers 3 bytes at a time: the whole file is read"
VC cmp "$M/sg-9p-short" "$X/sg-9p-short"; is 0 $? "...with the kernel's cache too (a short answer is not the end of the file)"
is "hello" "$(V sh -c "cat $M/sg-9p-bigcount > /dev/null 2>&1; echo rc=\$? > $T/bigcount; cat $M/still")" "a count larger than its message: the mount goes on answering"
[ "$(cat "$T/bigcount")" != "rc=0" ] && pass "...and the read is an error, not bytes from elsewhere" || fail "a wrong count was read as data"
head -c 5000 "$X/big" > "$X/sg-9p-over"
V sh -c "dd if=$M/sg-9p-over bs=10 count=1 > $T/over.out 2> /dev/null; echo \$? > $T/over.rc; cat $M/still > $T/over.after"
[ "$(cat "$T/over.rc")" != 0 ] && [ "$(wc -c < "$T/over.out")" -le 10 ] && pass "more bytes than were asked for: an error, nothing beyond what was asked reaches the reader" || fail "an answer longer than asked was taken ($(wc -c < "$T/over.out") bytes, rc $(cat "$T/over.rc"))"
is "hello" "$(cat "$T/over.after")" "...and the mount goes on answering"
# The same in cache mode, where short answers are gathered: a short answer, then answers longer than what
# was still asked for. Each must be refused; added up they run past the bridge's buffer, which nobody sees
# from outside (the reader gets an error either way). So this row runs a bridge built to notice (the
# compiler's address checker): it ends at the first byte written past a buffer, and the mount with it.
head -c 1000000 "$X/big" > "$X/sg-9p-over2"
BSRC=${SG_NS_9PFS_SRC:-$HERE/../src/9pfs.c}
if command -v cc > /dev/null && cc -std=c11 -g -fsanitize=address -fno-omit-frame-pointer -o "$T/sg-9pfs-checked" "$BSRC" -lpthread 2> "$T/asan.err"; then
    VCA() { SG_NS_9PFS="$T/sg-9pfs-checked" ASAN_OPTIONS=detect_leaks=0 "$S" -e "mount 9p $T/sock $M cache" . "$@"; }
    is "hello" "$(VCA cat "$M/still" 2>&1)" "(the bridge built with the address checker serves)"
    VCA sh -c "cat $M/sg-9p-over2 > $T/over2.out 2> /dev/null; echo \$? > $T/over2.rc; cat $M/still > $T/over2.after 2>&1" 2> "$T/over2.err"
    [ "$(cat "$T/over2.rc")" != 0 ] && pass "cache: a short answer, then more than was asked for: an error" || fail "cache: answers longer than asked were taken ($(wc -c < "$T/over2.out") bytes)"
    is "hello" "$(cat "$T/over2.after")" "...and nothing was written past the bridge's buffer: it is whole and the mount goes on answering"
else
    skip "no compiler with the address checker here: the row for answers longer than asked in cache mode"
fi
is "hello" "$(V sh -c "timeout -s INT 2 cat $M/sg-9p-wrongtag > /dev/null 2>&1; echo rc=\$? > $T/wrongtag; cat $M/still")" "an answer with a tag nobody waits for: ignored, the mount goes on answering"
is "rc=124" "$(cat "$T/wrongtag")" "...and the read that got no answer of its own ends when it is interrupted"
# More readers held by the server than the bridge has workers: one worker
# is always left to hear interrupts, so they can all be ended; a request
# beyond the workers is told "busy" at once instead of waiting.
V sh -c "for i in \$(seq 300); do cat $M/sg-9p-block > /dev/null 2>&1 & done; sleep 3; timeout 5 cat $M/still > /dev/null 2>&1; echo \$? > $T/meanwhile; pkill -TERM -P \$\$ cat; n=0; while pgrep -P \$\$ cat > /dev/null && [ \$n -lt 80 ]; do sleep 0.1; n=\$((n + 1)); done; pgrep -P \$\$ cat | wc -l > $T/left; cat $M/still > $T/after 2>&1"
[ "$(cat "$T/meanwhile")" != 124 ] && pass "300 reads held by the server: another request is answered or told busy at once, it does not hang" || fail "a request hung behind the held reads"
is "0" "$(cat "$T/left")" "...every one of them ends when interrupted"
is "hello" "$(cat "$T/after")" "...and the mount answers afterwards"
rm -f "$X/still" "$X/sg-9p-over" "$X/sg-9p-over2" "$X/sg-9p-short" "$X/sg-9p-wrongtag" "$X/sg-9p-bigcount"

# With the kernel's caches.
is "3000" "$(VC sh -c "ls $M/many | wc -l")" "cache: directory listing"
VC sh -c "cmp $M/big $X/big && cp $M/big $M/copy2 && cmp $M/copy2 $X/big"; is 0 $? "cache: read and write 3 MB"
cmp -s "$X/big" "$X/copy2" && pass "cache: written file is whole on the server" || fail "cache: written file differs"

n=0; while pgrep -f "sg-9pfs /dev/fd/[0-9]* $T/sock" > /dev/null && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
pgrep -f "sg-9pfs /dev/fd/[0-9]* $T/sock" > /dev/null && fail "a bridge outlived its view" || pass "the bridge ends with its view"
# The server goes away: errors, not a hang.
V sh -c "pkill -P $SRV 2> /dev/null; kill $SRV; sleep 0.3; timeout 5 ls $M > /dev/null 2>&1"; rc=$?
[ $rc != 0 ] && [ $rc != 124 ] && pass "a server that went away gives errors, not a hang" || fail "after the server died: rc=$rc"
# A message shorter than a header: the bridge gives the server up (errors
# from then on), it does not crash and nothing hangs.
P9SERVE_LOG=$T/serve2.log "$HERE/p9serve" "$T/sock2" "$T/export" & SRV2=$!
n=0; while [ ! -S "$T/sock2" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
echo x > "$X/sg-9p-shortmsg"
"$S" -e "mount 9p $T/sock2 $M" . sh -c "timeout 5 cat $M/sg-9p-shortmsg > /dev/null 2>&1; echo \$? > $T/shortmsg; timeout 5 ls $M > /dev/null 2>&1; echo \$? >> $T/shortmsg" 2> "$T/bridge.err"
case "$(tr '\n' ' ' < "$T/shortmsg")" in "124 "*|*" 124 ") fail "a malformed message: something hung ($(tr '\n' ' ' < "$T/shortmsg"))" ;; "0 "*) fail "a malformed message was read as data" ;; *) pass "a message that says it is shorter than a header: errors, nothing hangs" ;; esac
grep -qi "segmentation\|core dumped\|aborted" "$T/bridge.err" && fail "the bridge crashed: $(cat "$T/bridge.err")" || pass "...and the bridge did not crash"
kill $SRV2 2> /dev/null; rm -f "$X/sg-9p-shortmsg"
"$S" -e "mount 9p $T/no-socket $M" . true 2> /dev/null; is 125 $? "no server at all: the statement fails"
is "plain" "$("$S" -e "mount -q 9p $T/no-socket $M" . sh -c "touch $M/x 2> /dev/null && echo plain; rm -f $M/x")" "...and with -q is skipped: nothing is mounted"
finish
