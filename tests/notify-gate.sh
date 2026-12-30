#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# sg-notifyd: notifications as files. A program posts, and reads, changes and
# withdraws only its own; whose it is the server decides from the peer;
# another program sees nothing of it; an attach for a calling process is
# taken from the bridge alone; a program run as administrator may post and
# nothing else, marked; a SYSTEM service may not. Clients speak 9P to the
# socket here (tests/p9c.py); the rows through the bridge in a view are in
# notify-view-gate.sh. The server under test is built here, in the gate
# form: the bridge is a file of the gate's, and the SYSTEM account is played
# by this user (the rows with the real account are for an installed machine).
. "$(dirname "$0")/lib.sh"
TAB=$(printf '\t')
command -v python3 > /dev/null && command -v cc > /dev/null || { echo "SKIP: no python3 or no compiler"; exit 77; }
SRC=${SG_NS_SRC:-$HERE/../src}
[ -f "$SRC/notifyd.c" ] || { echo "SKIP: no sources"; exit 77; }
PY=$(readlink -f "$(command -v python3)")
mkdir "$T/srv" "$T/adm"; chmod 700 "$T/srv"
cp "$PY" "$T/prog-b"; cp "$PY" "$T/bridge"; cp "$(readlink -f /bin/sh)" "$T/sg-elevated-run"; cp "$(readlink -f /bin/sh)" "$T/some-service"
# shellcheck disable=SC2086
cc -std=c11 -O2 -DSG_NOTIFY_GATE -DSG_NOTIFY_BRIDGE="\"$T/bridge\"" ${SG_NOTIFY_MUTANT:+-D$SG_NOTIFY_MUTANT} -o "$T/sg-notifyd" "$SRC/notifyd.c" 2> "$T/cc.err" || { cat "$T/cc.err"; fail "the server builds"; finish; }
mkfifo "$T/host"; exec 9<> "$T/host"
timeout 300 "$T/sg-notifyd" "$T/srv/notify" "$T/adm/notify" < "$T/host" > "$T/sink" 2> "$T/err" & SRV=$!
trap 'kill $SRV ${SRV2:-} 2>/dev/null; rm -rf --one-file-system "$T"' EXIT
n=0; while [ ! -S "$T/adm/notify" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
A() { python3 "$HERE/p9c.py" "$T/srv/notify" "$@" 2>&1; }                          # program A
B() { PYTHONHOME=/usr "$T/prog-b" "$HERE/p9c.py" "$T/srv/notify" "$@" 2>&1; }      # program B: another executable
last() { tail -1; }

# --- a program and its own
is "ctl event new post" "$(A ls /)" "a program that has posted nothing sees the four names and no more"
ID=$(A post 'Build finished\n\n214 tests passed\n')
case "$ID" in [0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]) pass "a text written to new is posted; a read on the same open gives its ID" ;; *) fail "post: '$ID'" ;; esac
is "Build finished" "$(A cat "$ID/title")" "its title is the first line"
is "214 tests passed" "$(A cat "$ID/body")" "its body the rest"
is "shown" "$(A cat "$ID/state")" "its state: shown"
grep -q "^post${TAB}linux:$PY${TAB}$ID${TAB}admin=0${TAB}normal${TAB}Build finished${TAB}214 tests passed" "$T/sink" && pass "the host is told: the program (its executable, the server's own finding), the ID, not an administrator's" || fail "sink: $(cat "$T/sink")"
is "$ID" "$(A post 'Title: T2\nUrgency: critical\n\nbody two\n' ls / | last | tr ' ' '\n' | grep -x "$ID")" "a second post: the first is still listed beside it"
grep -q "admin=0${TAB}critical${TAB}T2${TAB}body two" "$T/sink" && pass "Key: value lines at the head: title and urgency" || fail "sink: $(tail -1 "$T/sink")"
is "ok" "$(A write "$ID/title" 'Build done' | last)" "its own title can be changed"
grep -q "^update${TAB}linux:$PY${TAB}$ID${TAB}Build done${TAB}214 tests passed" "$T/sink" && pass "...and the host is told" || fail "no update line: $(tail -1 "$T/sink")"
case "$(A write "$ID/state" x)" in ERR*) pass "state cannot be written" ;; *) fail "state was written" ;; esac
# --- drafts
is "ok ok ok ok ok" "$(A mkdir post/d write post/d/title 'Draft' write post/d/body 'made of files' write post/d/actions 'open\tOpen it\nlater\tLater' write ctl 'commit d' | tr '\n' ' ' | sed 's/ $//')" "a notification put together under post/ and committed"
grep -q "normal${TAB}Draft${TAB}made of files${TAB}open\\\\tOpen it\\\\nlater\\\\tLater" "$T/sink" && pass "...is posted with its actions" || fail "sink: $(tail -1 "$T/sink")"
is "" "$(A ls post)" "...and the draft is gone"
case "$(A mkdir post/e write post/e/icon 'not a picture' write ctl 'commit e' | last)" in ERR*) pass "an icon that is not a PNG: the commit is refused" ;; *) fail "a bad icon was taken" ;; esac
# --- what the person did comes back
DID=$(grep "${TAB}Draft${TAB}" "$T/sink" | cut -f3)
is "action open" "$(A wait "$DID/event" after "printf 'action\tlinux:$PY\t$DID\topen\n' > $T/host" 5)" "a read of its event file waits and gets the action the person chose"
is "$DID closed dismissed" "$(A wait event after "printf 'closed\tlinux:$PY\t$DID\tdismissed\n' > $T/host" 5)" "the program's event file: one of its own was dismissed"
is "closed dismissed" "$(A cat "$DID/state")" "...and its state says so"
# --- withdrawing
is "ok" "$(A write ctl "close $ID" | last)" "close ID on ctl"
is "closed withdrawn" "$(A cat "$ID/state")" "...withdrawn"
grep -q "^close${TAB}linux:$PY${TAB}$ID${TAB}withdrawn" "$T/sink" && pass "...and the host is told" || fail "no close line"
# --- another program: nothing of A's, in no way
BID=$(B post 'from B\n')
is "$BID" "$(B ls / | tr ' ' '\n' | grep -v -x -e ctl -e event -e new -e post | tr '\n' ' ' | sed 's/ $//')" "another program lists its own and nothing of the first's"
case "$(B cat "$DID/title")" in ERR*) pass "...cannot read the first's by its ID" ;; *) fail "B read A's title" ;; esac
case "$(B write "$DID/title" stolen)" in ERR*) pass "...cannot change it" ;; *) fail "B changed A's title" ;; esac
case "$(B write ctl "close $DID")" in ERR*) pass "...cannot withdraw it" ;; *) fail "B withdrew A's" ;; esac
case "$(B rm "$DID")" in ERR*) pass "...cannot remove it" ;; *) fail "B removed A's" ;; esac
is "ERR timed out" "$(B wait event after "printf 'action\tlinux:$PY\t$(A post 'again\n')\tx\n' > $T/host" 2)" "...and hears nothing of the first's events"
grep -q "^post${TAB}linux:$T/prog-b${TAB}$BID${TAB}" "$T/sink" && pass "the host is told which program each is from" || fail "sink has no line for B"
# --- an attach for a calling process: from the bridge alone
sleep 30 & SL=$!
case "$(A "aname=caller=$SL" ls /)" in ERR*) pass "a program that names a calling process is refused (it is not the bridge)" ;; *) fail "an attach by name was taken from a program" ;; esac
is "ctl event new post" "$(PYTHONHOME=/usr "$T/bridge" "$HERE/p9c.py" "$T/srv/notify" "aname=caller=$SL" ls /)" "the bridge's attach for a calling process: that process's own tree"
CID=$(PYTHONHOME=/usr "$T/bridge" "$HERE/p9c.py" "$T/srv/notify" "aname=caller=$SL" post 'by the caller\n')
grep -q "^post${TAB}linux:$(readlink -f "$(command -v sleep)")${TAB}$CID${TAB}" "$T/sink" && pass "...what is posted through it is the calling program's, not the bridge's" || fail "sink: $(tail -1 "$T/sink")"
is "" "$(PYTHONHOME=/usr "$T/bridge" "$HERE/p9c.py" "$T/srv/notify" ls /)" "the bridge itself, with no caller, has an empty tree"
case "$(PYTHONHOME=/usr "$T/bridge" "$HERE/p9c.py" "$T/srv/notify" "aname=caller=1" ls /)" in ERR*) pass "a calling process of another user (pid 1) is refused" ;; *) [ "$(id -u)" = 0 ] && pass "(as root pid 1 is this user's)" || fail "pid 1 was taken" ;; esac
kill $SL 2> /dev/null
# --- the administrators' socket: a program run as administrator for this user posts, and nothing else
ADM="python3 $HERE/p9c.py $T/adm/notify"
case "$($ADM ls /)" in ERR*) pass "administrators' socket: a process not run by the elevation runner (a service) is refused" ;; *) fail "a plain process was let in on the administrators' socket" ;; esac
case "$("$T/some-service" -c "$ADM ls /" x --uid "$(id -u)")" in ERR*) pass "...whatever its own command line says" ;; *) fail "a service with a made-up command line was let in" ;; esac
case "$("$T/sg-elevated-run" -c "$ADM ls /" x --uid "$(id -u)" --system)" in ERR*) pass "...the runner's --system form (a service's helper) is refused" ;; *) fail "--system was let in" ;; esac
case "$("$T/sg-elevated-run" -c "$ADM ls /" x --uid 4242)" in ERR*) pass "...a program run as administrator for ANOTHER user is refused" ;; *) fail "another user's elevated program was let in" ;; esac
R() { "$T/sg-elevated-run" -c "$ADM $1" x --uid "$(id -u)"; }
is "new" "$(R "ls /")" "a program run as administrator for this user: sees new and nothing else"
is "ok" "$(R "write new 'Disk check finished\n'")" "...posts"
grep -q "^post${TAB}administrator${TAB}[0-9a-f]*${TAB}admin=1${TAB}normal${TAB}Disk check finished" "$T/sink" && pass "...and the host is told it is an administrator program's (the mark)" || fail "sink: $(tail -1 "$T/sink")"
case "$(R "post 'second\n'")" in ERR*) pass "...cannot read, not even the ID of what it posted" ;; *) fail "an administrator program read from new" ;; esac
AID=$(grep "^post${TAB}administrator" "$T/sink" | head -1 | cut -f3)
for what in "cat $AID/title" "cat ctl" "ls post" "cat event" "write ctl 'close $AID'" "rm $AID" "cat $DID/title"; do
    case "$(R "$what")" in ERR*) pass "...cannot: $what" ;; *) fail "an administrator program could: $what" ;; esac
done
case "$(python3 "$HERE/p9c.py" "$T/adm/notify" ls /; A ls / > /dev/null && echo fine)" in ERR*fine) pass "the user's own socket is not affected by any of it" ;; *) fail "own socket" ;; esac
# --- a Windows program: its key holds backslashes; what the host sends back names it as the host was told it
cp "$PY" "$T/wine-py"
W() { PYTHONHOME=/usr python3 -c "import os, sys; os.execv(sys.argv[1], ['C:\\\\Program Files\\\\App\\\\app.exe'] + sys.argv[2:])" "$T/wine-py" "$HERE/p9c.py" "$T/srv/notify" "$@" 2>&1; }
WID=$(W post 'from a Windows program\n')
WKEY=$(grep "${TAB}$WID${TAB}" "$T/sink" | cut -f2)
case "$WKEY" in 'windows:C:\\Program Files\\App\\app.exe') pass "a Windows program's key goes to the host with its backslashes escaped" ;; *) fail "key on the pipe: '$WKEY'" ;; esac
is "action open" "$(W wait "$WID/event" after "printf 'action\t%s\t%s\topen\n' '$WKEY' $WID > $T/host" 5)" "...an action the host sends back with that key reaches the program"
printf 'closed\t%s\t%s\tdismissed\n' "$WKEY" "$WID" > "$T/host"; nap 1.5
is "closed dismissed" "$(W cat "$WID/state")" "...and a dismissal: the notification leaves 'shown'"
i=0; while [ $i -lt 4 ]; do nap 1.05; args=""; k=0; while [ $k -lt 16 ]; do args="$args post w$i-$k"; k=$((k + 1)); done; W $args > "$T/wfill.$i"; i=$((i + 1)); done
case "$(W post 'the 65th' | last)" in ERR*) pass "(64 shown: the 65th is refused)" ;; *) fail "the 65th was taken while 64 are shown" ;; esac
cat "$T"/wfill.* | grep -v '^ERR' | while read -r id; do printf 'closed\t%s\t%s\tdismissed\n' "$WKEY" "$id"; done > "$T/host"; nap 2.5
case "$(W post 'after the dismissals' | last)" in ERR*) fail "after 64 dismissals the program still cannot post" ;; *) pass "after the person dismissed them the program posts again" ;; esac
# --- an open for reading is not written through
RID=$(A post 'read only\n')
case "$(A rwrite "$RID/actions" 'x y')" in ERR*) pass "a file opened for reading cannot be written through" ;; *) fail "written through a read-only open" ;; esac
case "$(A rwrite "$RID/title" 'changed')" in ERR*) pass "...not a writable one either (the open said reading)" ;; *) fail "title written through a read-only open" ;; esac
is "read only" "$(A cat "$RID/title")" "...and it is as it was"
# --- many Windows programs: each its own, none shut out by the others (they all run the same loader)
n=0; i=0; while [ $i -lt 40 ]; do [ $((i % 15)) = 14 ] && nap 1.05; r=$(PYTHONHOME=/usr python3 -c "import os, sys; os.execv(sys.argv[1], ['C:\\\\apps\\\\prog$i.exe'] + sys.argv[2:])" "$T/wine-py" "$HERE/p9c.py" "$T/srv/notify" post "from program $i" 2>&1); case "$r" in ERR*) n=$((n + 1)) ;; esac; i=$((i + 1)); done
is "0" "$n" "40 different Windows programs (one loader) post, each under its own key: none is refused"
is "40" "$(grep -c "^post${TAB}windows:C:\\\\\\\\apps\\\\\\\\prog[0-9]*.exe${TAB}" "$T/sink")" "...and the host is told of each"
# --- a program that names itself anew each time, with nothing alive: forgotten when its place is needed
n=0; i=0; while [ $i -lt 300 ]; do r=$(PYTHONHOME=/usr python3 -c "import os, sys; os.execv(sys.argv[1], ['C:\\\\idle$i.exe'] + sys.argv[2:])" "$T/wine-py" "$HERE/p9c.py" "$T/srv/notify" ls / 2>&1); case "$r" in ERR*) n=$((n + 1)) ;; esac; i=$((i + 1)); done
is "0" "$n" "300 names with nothing alive (more than the table holds): none is refused, each is forgotten when its place is needed"
case "$(PYTHONHOME=/usr python3 -c "import os, sys; os.execv(sys.argv[1], ['C:\\\\apps\\\\late.exe'] + sys.argv[2:])" "$T/wine-py" "$HERE/p9c.py" "$T/srv/notify" post 'a program not seen before')" in ERR*) fail "a new program is refused after them" ;; *) pass "...and a program not seen before still posts" ;; esac
is "from program 7" "$(PYTHONHOME=/usr python3 -c "import os, sys; os.execv(sys.argv[1], ['C:\\\\apps\\\\prog7.exe'] + sys.argv[2:])" "$T/wine-py" "$HERE/p9c.py" "$T/srv/notify" ls / | tr ' ' '\n' | grep -v -x -e ctl -e event -e new -e post | head -1 | { read -r id; PYTHONHOME=/usr python3 -c "import os, sys; os.execv(sys.argv[1], ['C:\\\\apps\\\\prog7.exe'] + sys.argv[2:])" "$T/wine-py" "$HERE/p9c.py" "$T/srv/notify" cat "$id/title"; })" "...and a program with something alive was not forgotten: it still has its own"
# --- icon bytes of one program's drafts together
big=$(python3 -c "print('x' * 120000)")
r=$(A mkdir post/i1 write post/i1/icon "$big" mkdir post/i2 write post/i2/icon "$big" mkdir post/i3 write post/i3/icon "$big" mkdir post/i4 write post/i4/icon "$big" mkdir post/i5 write post/i5/icon "$big" | tr '\n' ' ')
case "$r" in "ok ok ok ok ok ok ok ok ok ERR"*) pass "a program's drafts hold 512 KiB of icons together: the fifth 120 KiB is refused" ;; *) fail "icon bytes: $r" ;; esac
A write ctl 'drop i1' write ctl 'drop i2' write ctl 'drop i3' write ctl 'drop i4' write ctl 'drop i5' > /dev/null
# --- a host that reads slowly: lines may be lost (the oldest), never joined
mkdir "$T/srv2"; chmod 700 "$T/srv2"; mkfifo "$T/sink2"; exec 8<> "$T/sink2"
timeout 120 "$T/sg-notifyd" "$T/srv2/notify" < /dev/null > "$T/sink2" 2> "$T/err2" & SRV2=$!
n=0; while [ ! -S "$T/srv2/notify" ] && [ $n -lt 50 ]; do nap 0.1; n=$((n + 1)); done
body=$(python3 -c "print('b' * 16000)"); args=""; k=0; while [ $k -lt 19 ]; do args="$args post t$k\\n\\n$body"; k=$((k + 1)); done
# (two programs, 19 posts of 16 KiB each: twice what the pipe and the queue hold together)
# shellcheck disable=SC2086
python3 "$HERE/p9c.py" "$T/srv2/notify" $args > "$T/flood.out" 2>&1
# shellcheck disable=SC2086
PYTHONHOME=/usr "$T/prog-b" "$HERE/p9c.py" "$T/srv2/notify" $args > "$T/flood2.out" 2>&1
is "ctl event new post" "$(timeout 5 python3 "$HERE/p9c.py" "$T/srv2/notify" ls / | tr ' ' '\n' | grep -x -e ctl -e event -e new -e post | tr '\n' ' ' | sed 's/ $//')" "a host that reads nothing (600 KiB for it): the server still answers"
python3 "$HERE/p9c.py" "$T/srv2/notify" post 'the last one' > /dev/null 2>&1
timeout 10 python3 -c "
import os, sys, time
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_NONBLOCK); data = b''; end = time.time() + 6
while time.time() < end and b'the last one' not in data:
    try:
        d = os.read(fd, 65536)
    except BlockingIOError:
        time.sleep(0.05); continue
    data += d
lines = data.split(b'\n')[:-1]
bad = [l[:60] for l in lines if not l.startswith(b'post\t') or l.count(b'\t') != 10 or len(l) > 16200]
print('lines %d bad %d last %s' % (len(lines), len(bad), b'the last one' in data), bad[:2])
" "$T/sink2" > "$T/slow.out" 2>&1
case "$(cat "$T/slow.out")" in "lines "*" bad 0 last True []") pass "...and when it reads again every line it gets is one whole line; the newest arrived ($(cut -d' ' -f1-2 "$T/slow.out") of 39 sent)" ;; *) fail "lines at a slow host: $(cut -c1-200 "$T/slow.out")" ;; esac
kill $SRV2 2> /dev/null; exec 8>&-
# --- a notification with its own application ID, its toast and a picture (what a program with a toast of its own posts)
is "ok ok ok ok ok ok ok" "$(A mkdir post/t write post/t/title 'Mail' write post/t/body 'from Ann' write post/t/app 'Gate.Mail.App' write post/t/toast '<toast><visual><binding template="ToastGeneric"><text>Mail</text><text>from Ann</text></binding></visual></toast>' write post/t/icon '\x89PNG\r\n\x1a\n-not-really-a-picture-' write ctl 'commit t' | tr '\n' ' ' | sed 's/ $//')" "a draft takes app, toast and icon, and is committed"
L=$(grep "${TAB}Mail${TAB}from Ann${TAB}" "$T/sink" | tail -1)
is "Gate.Mail.App" "$(echo "$L" | cut -f9)" "the host is told the application ID the program gave (its own word for which Start entry)"
case "$(echo "$L" | cut -f10)" in '<toast><visual>'*'</toast>') pass "...and the toast as it was given" ;; *) fail "toast field: $(echo "$L" | cut -f10 | cut -c1-80)" ;; esac
IC=$(echo "$L" | cut -f11)
case "$IC" in "$T/srv/notify.icons/"*.png) [ "$(head -c 4 "$IC" | tail -c 3)" = PNG ] && [ "$(stat -c %a "$IC")" = 600 ] && pass "...and the picture as a file the SERVER wrote (its own directory, the user's alone), never a path of the poster's" || fail "icon file: $(ls -l "$IC" 2>&1)" ;; *) fail "icon path: '$IC'" ;; esac
is "700" "$(stat -c %a "$T/srv/notify.icons")" "the pictures' directory is the user's alone"
TID=$(echo "$L" | cut -f3)
case "$(A cat "$TID/app")$(A cat "$TID/toast")" in ERR*ERR*) pass "app and toast are not read back from a posted notification (title and body are)" ;; *) fail "app or toast read back" ;; esac
is "" "$(grep "${TAB}Build finished${TAB}" "$T/sink" | head -1 | cut -f9-11 | tr -d '\t')" "a notification without them: the three fields are empty"
case "$(A mkdir post/u1 write post/u1/app 'two
lines' | last)" in ERR*) pass "an application ID is one line: a newline in it is refused" ;; *) fail "an app with a newline was taken" ;; esac
case "$(A mkdir post/u2 write post/u2/app "$(python3 -c "print('a' * 300)")" | last)" in ERR*) pass "...and 256 bytes at most" ;; *) fail "a long app was taken" ;; esac
case "$(A mkdir post/u3 write post/u3/toast "$(python3 -c "print('<toast>' + 'x' * 17000 + '</toast>')")" | last)" in ERR*) pass "a toast over 16 KiB is refused" ;; *) fail "a long toast was taken" ;; esac
case "$(A mkdir post/u4 write post/u4/toast '<toast>\xff\xfe</toast>' | last)" in ERR*) pass "a toast that is not UTF-8 is refused" ;; *) fail "a toast that is not UTF-8 was taken" ;; esac
A write ctl 'drop u1' write ctl 'drop u2' write ctl 'drop u3' write ctl 'drop u4' > /dev/null
# --- what the person typed into the notification comes back to its poster, and to nobody else
is "input reply see you at five|action send" "$(A wait "$TID/event" after "printf 'input\tlinux:$PY\t$TID\treply\tsee you at five\naction\tlinux:$PY\t$TID\tsend\n' > $T/host; sleep 1.5" 5)" "input values: 'input NAME VALUE' lines before the action, in the poster's event file"
is "ERR timed out" "$(B wait event after "printf 'input\tlinux:$PY\t$TID\treply\tnot for B\n' > $T/host" 2)" "...another program hears nothing of them"
long=$(python3 -c "print('v' * 400)")
r=$(A wait "$TID/event" after "printf 'input\tlinux:$PY\t$TID\tlong\t$long\n' > $T/host; sleep 1.5" 5)
[ "${#r}" = $((11 + 256)) ] && pass "...a value is cut to 256 bytes" || fail "long input value: ${#r} characters"
case "$(A wait "$TID/event" after "printf 'input\tlinux:$PY\t$TID\tbad name\tx\naction\tlinux:$PY\t$TID\tok\n' > $T/host; sleep 1.5" 5)" in "action ok") pass "...a name with a space in it is not passed on" ;; *) fail "a bad input name was passed on" ;; esac
# --- limits
case "$(A post "$(python3 -c "print('x' * 300)")")" in ERR*) pass "a title over 256 bytes is refused" ;; *) fail "long title taken" ;; esac
case "$(A post 'bad \xff\xfe text\n')" in ERR*) pass "text that is not UTF-8 is refused" ;; *) fail "not UTF-8 taken" ;; esac
case "$(A post '\n')" in ""|ERR*) pass "an empty notification is not posted" ;; *) fail "empty posted" ;; esac
nap 1.1; n=0; i=0; args=""; while [ $i -lt 25 ]; do args="$args post r$i"; i=$((i + 1)); done
# shellcheck disable=SC2086
n=$(A $args | grep -c '^ERR'); [ "$n" -ge 4 ] && [ "$n" -le 6 ] && pass "25 posts in a second: the ones past 20 are refused ($n)" || fail "rate: $n refused of 25"
i=0; while [ $i -lt 5 ]; do nap 1.05; args=""; k=0; while [ $k -lt 18 ]; do args="$args post f$i-$k"; k=$((k + 1)); done; A $args > "$T/fill.$i"; i=$((i + 1)); done
grep -q "^ERR" "$T/fill.4" && ! grep -q "^ERR" "$T/fill.1" && pass "no more than 64 alive for one program: the next is refused" || fail "64 alive: $(grep -c ERR "$T"/fill.* | tr '\n' ' ')"
is "$BID" "$(B post 'B still posts\n' ls / | last | tr ' ' '\n' | grep -x "$BID")" "...and another program is not held up by it"
kill -0 $SRV 2> /dev/null && pass "the server is still up" || fail "the server died: $(cat "$T/err")"
finish
