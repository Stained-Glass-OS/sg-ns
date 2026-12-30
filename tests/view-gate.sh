#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Views: every statement does what it says, inside the view only. (Run by
# "make check" under timeout.)
. "$(dirname "$0")/lib.sh"
need_views

mkdir "$T/a" "$T/b" "$T/m" "$T/up"
echo A > "$T/a/fa"; echo B > "$T/b/fb"; echo secret > "$T/file"
# the mounts, less the X lock covers of a gate wrapper (netns-run.sh): when a lock they cover is removed
# outside, the kernel takes the cover away in here too, whenever that happens
mounts() { grep -v ' /tmp/\.X[0-9]*-lock ' /proc/self/mountinfo; }
before=$(mounts)

is "fa" "$("$S" -e "bind $T/a $T/m" . ls "$T/m")" "bind: new appears at old"
is "" "$(ls "$T/m")" "bind: not outside the view"
is "fa fb" "$("$S" -e "bind -b $T/a $T/b" . ls "$T/b" | tr '\n' ' ' | sed 's/ $//')" "bind -b: union"
is "fa fb" "$("$S" -e "bind -a $T/a $T/b" . ls "$T/b" | tr '\n' ' ' | sed 's/ $//')" "bind -a: union"
echo OLD > "$T/b/same"; echo NEW > "$T/a/same"
is "NEW" "$("$S" -e "bind -b $T/a $T/b" . cat "$T/b/same")" "bind -b: new is searched first"
is "OLD" "$("$S" -e "bind -a $T/a $T/b" . cat "$T/b/same")" "bind -a: old is searched first"
rm "$T/b/same" "$T/a/same"
"$S" -e "bind -b $T/a $T/b" . touch "$T/b/x" 2> /dev/null; is 1 $? "union without -c is read-only"
"$S" -e "bind -bc $T/up $T/b" . sh -c "echo made > $T/b/created"
is "made" "$(cat "$T/up/created" 2> /dev/null)" "bind -bc: files are created in new"
[ ! -e "$T/b/created" ] && pass "bind -bc: old is untouched" || fail "bind -bc wrote into old"
# -bc is the one statement that makes something on a real file system: the
# overlay's work directory, beside new, the caller's own (0700), left there.
is "$(id -u) 700" "$(stat -c '%u %a' "$T/.sg-ns-work.up" 2> /dev/null)" "bind -bc: its work directory is made beside new, the caller's alone"
is ".sg-ns-work.up a b file m up" "$(ls -A "$T" | LC_ALL=C sort | grep -v -x -e locked -e open -e export | tr '\n' ' ' | sed 's/ $//')" "...and it is the only thing a view left behind so far"

is "kept" "$("$S" -e "mount tmpfs $T/m" . sh -c "echo kept > $T/m/f && cat $T/m/f")" "mount tmpfs: writable"
is "" "$(ls "$T/m")" "mount tmpfs: gone with the view"
is "A" "$("$S" -e "ro $T/a" . cat "$T/a/fa")" "ro: readable"
"$S" -e "ro $T/a" . touch "$T/a/x" 2> /dev/null; is 1 $? "ro: not writable"
is "0" "$("$S" -e "hide $T/a" . sh -c "ls -A $T/a | wc -l")" "hide: a directory looks empty"
is "" "$("$S" -e "hide $T/file" . cat "$T/file")" "hide: a file reads as nothing"
"$S" -e "hide $T/nothing-here" . true; is 0 $? "hide: nothing to hide is fine"
"$S" -e "bind $T/nothing-here $T/m" . true 2> /dev/null; is 125 $? "a failing statement stops the start"
"$S" -e "bind -q $T/nothing-here $T/m" . true; is 0 $? "-q: a failing statement is skipped"
"$S" -e 'bind -q $SG_NS_GATE_NO_SUCH_VARIABLE/x '"$T/m" . true; is 0 $? "-q: so is one that names a variable that is not set"
"$S" -e 'bind $SG_NS_GATE_NO_SUCH_VARIABLE/x '"$T/m" . true 2> /dev/null; is 125 $? "...which without -q is an error"

# A recipe that builds on a tmpfs of its own: mount points made inside it,
# and only inside it.
is "fa" "$("$S" -e "mount tmpfs $T/m" -e "mkdir $T/m/x/y" -e "bind $T/a $T/m/x/y" . ls "$T/m/x/y")" "mkdir: a mount point made inside the recipe's own tmpfs"
is "secret" "$("$S" -e "mount tmpfs $T/m" -e "touch $T/m/f" -e "bind $T/file $T/m/f" . cat "$T/m/f")" "touch: a file to bind onto"
"$S" -e "mkdir $T/outside-made" . true 2> /dev/null; is 125 $? "mkdir outside a tmpfs of the recipe is refused"
[ ! -e "$T/outside-made" ] && pass "...and nothing was made" || fail "mkdir made a directory on a real file system"
"$S" -e "mount tmpfs $T/m" -e "mkdir $T/m/b" -e "bind $T/b $T/m/b" -e "mkdir $T/m/b/sub" . true 2> /dev/null; is 125 $? "mkdir through a bind inside that tmpfs (a real directory again) is refused"
[ ! -e "$T/b/sub" ] && pass "...and the real directory is untouched" || fail "mkdir reached a real directory through a bind"
"$S" -e "mount tmpfs $T/m" -e "mkdir $T/m/x" -e "mkdir $T/m/x" . true; is 0 $? "mkdir of what is there already is fine"
# Everything read-only but a list.
"$S" -e "ro /" . touch "$T/a/no" 2> /dev/null; is 1 $? "ro /: the whole view is read-only"
is "A" "$("$S" -e "ro /" . cat "$T/a/fa")" "ro /: and readable"
"$S" -e "ro /" -e "rw $T/b" . sh -c "touch $T/b/yes && ! touch $T/a/no 2> /dev/null"; is 0 $? "rw: one directory writable again, the rest not"
rm -f "$T/b/yes"
[ ! -e "$T/a/no" ] && touch "$T/a/still-writable-outside" && rm "$T/a/still-writable-outside" && pass "ro /: nothing changed outside the view" || fail "ro / leaked"
# A program that makes namespaces of its own inside a view (Darling does:
# user mapped to 0, mount, PID, a fresh /proc, a tmpfs, an overlay).
if unshare -r -m -p -f --mount-proc true 2> /dev/null; then
    mkdir -p "$T/lo" "$T/ov"
    is "inner 0 1" "$("$S" -e "mount tmpfs $T/m" . unshare -r -m -p -f --mount-proc sh -c "mount -t tmpfs none $T/m && mount -t overlay -o lowerdir=$T/a:$T/lo none $T/ov && echo inner \$(id -u) \$\$" 2>&1)" "inside a view a program makes its own user, mount and PID namespaces, a fresh /proc, an overlay"
else
    skip "no nested namespaces to be had here"
fi

is "v/w" "$("$S" -e "env GATE_A=v" -e 'env GATE_B=$GATE_A/w' . sh -c 'echo $GATE_B')" "env"
is "$T/a" "$("$S" -e "cd $T/a" . pwd)" "cd"
is "fb" "$(cd "$T/a" && "$S" -e "bind $T/b $T/a" . ls)" "the working directory is looked up in the view"
"$S" . sh -c 'exit 9'; is 9 $? "exit status"
"$S" . "$T/no-such-program" 2> /dev/null; is 127 $? "missing program"

# Identity: no statement, no namespace.
is "$(readlink /proc/self/ns/mnt)" "$("$S" linux readlink /proc/self/ns/mnt)" "linux: same mount namespace"
is "$(readlink /proc/self/ns/user)" "$("$S" linux readlink /proc/self/ns/user)" "linux: same user namespace"
is "linux" "$("$S" linux sh -c 'echo $SG_NS_VIEW')" "the view's name is in SG_NS_VIEW"
is "$(id -u):$(id -g)" "$("$S" -e "mount tmpfs $T/m" . sh -c 'echo $(id -u):$(id -g)')" "same user and group inside"
[ "$(readlink /proc/self/ns/mnt)" != "$("$S" -e "mount tmpfs $T/m" . readlink /proc/self/ns/mnt)" ] &&
    pass "a view with mounts has its own mount namespace" || fail "no namespace made"

# A view inside a view; what the outer one hid stays hidden.
is "fb fa" "$("$S" -e "bind $T/a $T/m" . "$S" -n -e "bind $T/b $T/a" . sh -c "ls $T/a; ls $T/m" | tr '\n' ' ' | sed 's/ $//')" "a view inside a view"
is "0" "$("$S" -e "hide $T/a" . "$S" -e "mount tmpfs $T/m" . sh -c "ls -A $T/a | wc -l")" "hidden stays hidden in an inner view"
"$S" -e "hide $T/a" . umount "$T/a" 2> /dev/null; [ $? != 0 ] && pass "the program cannot undo the view with umount" || {
    [ "$(id -u)" = 0 ] && pass "(root may unmount in its own view)" || fail "umount worked"; }

# Never wider: what the caller cannot open, no statement opens.
if [ "$(id -u)" != 0 ]; then
    # (each refusal beside the same statement on something the caller may read: the row
    # must not pass because the statement fails anyway)
    echo locked > "$T/locked"; chmod 000 "$T/locked"; echo open > "$T/open"
    is "open" "$("$S" -e "bind $T/open $T/file" . cat "$T/file" 2>&1)" "a readable file bound elsewhere is read"
    out=$("$S" -e "bind $T/locked $T/file" . cat "$T/file" 2>&1); rc=$?
    [ $rc = 1 ] && case "$out" in *"Permission denied"*) pass "an unreadable file stays unreadable when bound elsewhere (the bind is made, the read is denied)" ;; *) fail "not a denied read: $out" ;; esac || fail "bind of a locked file: rc=$rc $out"
    # (Its own files the caller could always reach: only other users' count.)
    if [ -d /root ] && ! ls /root > /dev/null 2>&1; then
        "$S" -e "bind /usr $T/m" . ls "$T/m" > /dev/null 2>&1; is 0 $? "an open directory of root's bound elsewhere is listed"
        out=$("$S" -e "bind /root $T/m" . ls "$T/m" 2>&1); rc=$?
        [ $rc != 0 ] && case "$out" in *"Permission denied"*) pass "another user's closed directory stays closed when bound elsewhere" ;; *) fail "not a denied listing: $out" ;; esac || fail "bind opened /root"
        "$S" -e "bind -q /root/.profile $T/file" . cat "$T/file" 2> /dev/null | grep -q . && [ "$("$S" -e "bind -q /root/.profile $T/file" . cat "$T/file")" != secret ] && fail "bind reached into /root" || pass "nothing inside it can be bound out"
    fi
    if [ -r /etc/shadow ] || [ ! -e /etc/shadow ]; then skip "no unreadable /etc/shadow here"; else
        "$S" -e "bind /etc/passwd $T/file" . cat "$T/file" > /dev/null 2>&1; is 0 $? "/etc/passwd bound elsewhere is read"
        out=$("$S" -e "bind /etc/shadow $T/file" . cat "$T/file" 2>&1); rc=$?
        [ $rc != 0 ] && case "$out" in *"Permission denied"*) pass "/etc/shadow stays unreadable" ;; *) fail "not a denied read: $out" ;; esac || fail "/etc/shadow readable in a view"
    fi
    "$S" -e "mount tmpfs /etc" . true 2> /dev/null; is 0 $? "the caller may cover /etc in its own view"
    [ -s /etc/passwd ] && pass "...and /etc outside is untouched" || fail "/etc changed outside"
fi

is "$before" "$(mounts)" "the caller's own mounts are unchanged"
finish
