#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The recipe language: what is accepted, what is refused. (Run by "make
# check" under timeout; needs no namespaces.)
. "$(dirname "$0")/lib.sh"

cat > "$T/inc" <<'X'
hide /included
X
cat > "$T/r" <<'X'
# a comment
bind /a /b            # trailing comment
bind -b '/with space' /b
bind -aq /a /b
bind -bc /up /b
env WHERE=/somewhere
bind $WHERE/x ${WHERE}/y
bind '/$WHERE' '/it''s'
mount tmpfs /t size=1m
mount -q fuse /f server %f 'two words'
mount 9p /sock /n cache
mount v9fs /sock /n version=9p2000.L
ro /r
. inc
cd /tmp
X
cat > "$T/want" <<'X'
bind /a -> /b
bind before /with space -> /b
bind after /a -> /b (optional)
bind before create /up -> /b
bind /somewhere/x -> /somewhere/y
bind /$WHERE -> /it's
tmpfs /t size=1m
fuse /f: server %f two words (optional)
9p /sock -> /n cache
v9fs /sock -> /n version=9p2000.L
ro /r
hide /included
cd /tmp
X
"$S" -p "$T/r" > "$T/got" 2> "$T/err"
is 0 $? "recipe parses"
if cmp -s "$T/want" "$T/got"; then pass "statements, quotes, variables, include"; else
    fail "parsed plan differs"; diff "$T/want" "$T/got"; fi

refused() { # NAME STATEMENT
    "$S" -p -e "$2" . > /dev/null 2> "$T/err"
    is 125 $? "refused: $1"
    grep -q -- "-e:1" "$T/err" || fail "$1: error does not name the line"
}
refused "unknown statement" "frobnicate /a"
refused "relative path" "bind a /b"
refused "bind with one path" "bind /a"
refused "-a with -b" "bind -ab /a /b"
refused "-c without -b" "bind -ac /a /b"
refused "unknown flag" "bind -x /a /b"
refused "unset variable" 'bind /a$SG_NS_GATE_NO_SUCH_VARIABLE /b'
SG_NS_GATE_EMPTY=""; export SG_NS_GATE_EMPTY
refused "empty variable in a path" 'hide $SG_NS_GATE_EMPTY/secret'
is "0" "$("$S" -p -e 'env COPY=$SG_NS_GATE_EMPTY' linux > /dev/null 2>&1; echo $?)" "an empty variable may be copied by env"
refused "open quote" "bind '/a /b"
refused "env without value" "env NAME"
refused "unknown mount kind" "mount ext4 /dev/sda1 /mnt"

"$S" -p ../etc/passwd/x > /dev/null 2>&1; is 125 $? "missing recipe file"
"$S" -p no-such-view > /dev/null 2>&1; is 125 $? "unknown view name"
"$S" -p mac > /dev/null 2>&1; is 125 $? "mac: no recipe until the package that implements it brings one"
# statements added for recipes that build on a tmpfs of their own
is "ro / rw /proc mkdir /t/a (optional) touch /t/f " "$("$S" -p -e 'ro /' -e 'rw /proc' -e 'mkdir -q /t/a' -e 'touch /t/f' . | tr '\n' ' ')" "ro /, rw, mkdir, touch parse"
printf '# a comment\nXDG_DOCUMENTS_DIR="$HOME/Dokumente"\nPLAIN=value\n' > "$T/dirs"
is "bind $HOME/Dokumente -> /x/value" "$("$S" -p -e "env -f $T/dirs" -e 'bind $XDG_DOCUMENTS_DIR /x/$PLAIN' .)" "env -f: names from a settings file (user-dirs.dirs)"
"$S" -p -e "env -f $T/no-such-file" . > /dev/null 2>&1; is 125 $? "env -f: a missing file is an error"
"$S" -p -e "env -fq $T/no-such-file" . > /dev/null 2>&1; is 0 $? "env -fq: ...unless -q"
# what other packages add to a view: NAME.d in every directory of the path
mkdir -p "$T/sys/demo.d" "$T/adm/demo.d"
echo "hide /from-recipe" > "$T/sys/demo"; echo "hide /sys-20" > "$T/sys/demo.d/20-b"; echo "hide /sys-10" > "$T/sys/demo.d/10-a"
echo "hide /adm-50" > "$T/adm/demo.d/50-c"; echo "hide /backup" > "$T/sys/demo.d/30-x~"
is "hide /from-recipe hide /sys-10 hide /sys-20 hide /adm-50 " "$(SG_NS_PATH=$T/adm:$T/sys "$S" -p demo | tr '\n' ' ')" "drop-ins: the recipe, then NAME.d of the system, then of the administrator, in name order"
echo "hide /adm-own" > "$T/adm/demo"
is "hide /adm-own hide /sys-10 hide /sys-20 hide /adm-50 " "$(SG_NS_PATH=$T/adm:$T/sys "$S" -p demo | tr '\n' ' ')" "...and a recipe earlier in the path replaces the later one, drop-ins stay"
# -q: is there such a view? Nothing is built; three answers.
is "0" "$(SG_NS_PATH=$T/adm:$T/sys "$S" -q demo 2>&1; echo $?)" "-q: a view that is there: 0, nothing written"
is "1" "$(SG_NS_PATH=$T/adm:$T/sys "$S" -q no-such-view 2>&1; echo $?)" "-q: no such view: 1, nothing written"
mkdir -p "$T/q"; echo "no-such-statement x" > "$T/q/broken"
out=$(SG_NS_PATH=$T/q "$S" -q broken 2>&1); is "2" "$?" "-q: a recipe that does not read: 2"
[ -n "$out" ] && pass "...and what is wrong with it is written" || fail "-q said nothing about a broken recipe"
is "125" "$(SG_NS_PATH=$T/q "$S" no-such-view true 2> /dev/null; echo $?)" "(a start of a view that is not there is still 125)"
"$S" -p '..' > /dev/null 2>&1; is 125 $? "view name with dots only"
printf '. loop\n' > "$T/loop"
"$S" -p "$T/loop" > /dev/null 2>&1; is 125 $? "include loop ends"
for v in linux windows plan9; do
    "$S" -p "$v" > /dev/null 2>&1; is 0 $? "shipped recipe: $v"
    (unset XDG_RUNTIME_DIR; "$S" -p "$v" > /dev/null 2>&1); is 0 $? "shipped recipe without a runtime directory: $v"
done
is "" "$("$S" -p linux)" "linux is the identity (no statement)"
# The default search path (no SG_NS_PATH): the user's own directory first
# (XDG_CONFIG_HOME, else HOME/.config), then /etc/sg-ns and /usr/share/sg-ns.
# A name no system directory has is found in the user's and nowhere else.
N=gate-$$-view
if [ ! -e "/etc/sg-ns/$N" ] && [ ! -e "/usr/share/sg-ns/$N" ]; then
    mkdir -p "$T/cfg/sg-ns" "$T/home/.config/sg-ns" "$T/cfg/sg-ns/$N.d" "$T/empty"
    echo "hide /from-xdg" > "$T/cfg/sg-ns/$N"; echo "hide /from-home" > "$T/home/.config/sg-ns/$N"; echo "hide /from-dropin" > "$T/cfg/sg-ns/$N.d/10-more"
    is "hide /from-xdg hide /from-dropin " "$(env -u SG_NS_PATH XDG_CONFIG_HOME="$T/cfg" HOME="$T/home" "$S" -p "$N" | tr '\n' ' ')" "default path: XDG_CONFIG_HOME/sg-ns first, with its drop-ins"
    is "hide /from-home " "$(env -u SG_NS_PATH -u XDG_CONFIG_HOME HOME="$T/home" "$S" -p "$N" | tr '\n' ' ')" "default path: else HOME/.config/sg-ns"
    env -u SG_NS_PATH XDG_CONFIG_HOME="$T/empty" HOME="$T/empty" "$S" -p "$N" > /dev/null 2> "$T/nf"; is 125 $? "default path: a view nobody has is an error"
    env -u SG_NS_PATH -u HOME XDG_CONFIG_HOME=relative "$S" -p "$N" > /dev/null 2>&1; is 125 $? "default path: a relative XDG_CONFIG_HOME and no HOME: the system directories only"
    if [ -r /usr/share/sg-ns/linux ] || [ -r /etc/sg-ns/linux ]; then
        echo "hide /user-own-linux" > "$T/cfg/sg-ns/linux"
        is "hide /user-own-linux " "$(env -u SG_NS_PATH XDG_CONFIG_HOME="$T/cfg" "$S" -p linux | tr '\n' ' ')" "default path: the user's recipe is found before the system's of the same name"
        env -u SG_NS_PATH XDG_CONFIG_HOME="$T/empty" HOME="$T/empty" "$S" -p linux > /dev/null; is 0 $? "default path: the system's recipe is found when the user has none"
    else
        skip "sg-ns is not installed here (/usr/share/sg-ns): the system directories' rows"
    fi
else
    skip "a view named $N exists here"
fi
finish
