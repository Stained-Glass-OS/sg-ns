#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Wine, unchanged, inside the windows view: a new prefix, console programs,
# files both ways, a window on an X server outside the view, memory access
# between Windows programs started separately, and a Windows program that
# starts a Linux program in the linux view.
#
# Not part of "make check": needs a Wine tree (WINE_TREE, default
# /opt/wine-sg) and Xvfb. "make check-wine WINE_TREE=...". Every Wine command
# has its own timeout. It uses a HOME, runtime directory and display of its
# own and reaches no session bus and no Wayland compositor; on a person's
# machine run it in a private network namespace all the same.
. "$(dirname "$0")/lib.sh"
need_views
TREE=${WINE_TREE:-/opt/wine-sg}
[ -x "$TREE/bin/wine" ] || { echo "SKIP: no Wine in $TREE"; exit 77; }
command -v Xvfb > /dev/null && command -v xwininfo > /dev/null || { echo "SKIP: needs Xvfb and xwininfo"; exit 77; }

mkdir -p "$T/home" "$T/xrt"; chmod 700 "$T/xrt"
HOME=$T/home; XDG_RUNTIME_DIR=$T/xrt; WINEPREFIX=$HOME/.wine
XDG_CONFIG_HOME=$HOME/.config; XDG_CACHE_HOME=$HOME/.cache; XDG_DATA_HOME=$HOME/.local/share
WAYLAND_DISPLAY=sg-ns-gate-no-wayland
WINEDLLOVERRIDES="winemenubuilder.exe=d"; WINEDEBUG=${WINEDEBUG:--all}
DBUS_SESSION_BUS_ADDRESS=unix:path=$T/no-session-bus; DBUS_SYSTEM_BUS_ADDRESS=unix:path=$T/no-system-bus
SG_FIREWALL_NOTIFY=$T/no-firewall-notify; SG_POWERCTL=$T/no-power-helper
# Wine asks the machine's SG Defender service about every image it maps: not from a gate.
SG_DEFENDER_SOCKET=$T/no-defender
SG_NS_SOCKET=$XDG_RUNTIME_DIR/spawn
export HOME XDG_RUNTIME_DIR WINEPREFIX XDG_CONFIG_HOME XDG_CACHE_HOME XDG_DATA_HOME WAYLAND_DISPLAY
export WINEDLLOVERRIDES WINEDEBUG DBUS_SESSION_BUS_ADDRESS DBUS_SYSTEM_BUS_ADDRESS SG_FIREWALL_NOTIFY SG_POWERCTL
export SG_DEFENDER_SOCKET
unset DISPLAY

W=/opt/wine-sg/bin
if [ "$TREE" = /opt/wine-sg ]; then V() { "$S" windows "$@"; }
else V() { "$S" -e "bind $TREE /opt/wine-sg" windows "$@"; }; fi
unix2dos() { printf 'Z:%s' "$1" | tr / '\\'; }
waitfor() { n=0; while ! "$@" > /dev/null 2>&1 && [ $n -lt 300 ]; do nap 0.2; n=$((n + 1)); done; "$@" > /dev/null 2>&1; }

XP=""; SRV=""
cleanup() {
    [ -d "$WINEPREFIX" ] && V timeout 30 $W/wineserver -k 2> /dev/null
    [ -n "$SRV" ] && kill "$SRV" 2> /dev/null
    [ -n "$XP" ] && kill "$XP" 2> /dev/null
    rm -rf --one-file-system "$T"
}
trap cleanup EXIT

"$S" -s & SRV=$!
waitfor test -S "$SG_NS_SOCKET" || { fail "no spawn server"; exit 1; }
Xvfb -displayfd 3 -screen 0 1280x800x24 -nolisten tcp 3> "$T/display" > /dev/null 2>&1 & XP=$!
waitfor test -s "$T/display" || { fail "Xvfb did not start"; exit 1; }
DISPLAY=:$(cat "$T/display"); export DISPLAY

want=$("$TREE/bin/wine" --version)
is "$want" "$(V $W/wine --version)" "the view's /opt/wine-sg is the tree under test ($want)"
u1=$(V readlink /proc/self/ns/user); u2=$(V readlink /proc/self/ns/user)
is "$u1" "$u2" "two starts of the view share the session's user namespace"

V timeout 300 $W/wineboot -i > "$T/boot.log" 2>&1; is 0 $? "a new prefix is made inside the view"
V timeout 120 $W/wineserver -w
[ -f "$WINEPREFIX/system.reg" ] && pass "the prefix is on disk" || { fail "no prefix"; tail -5 "$T/boot.log"; }
is "$(id -u)" "$(stat -c %u "$WINEPREFIX/system.reg")" "its files belong to the user, seen from outside"

is "hello-from-view" "$(V timeout 60 $W/wine cmd /c echo hello-from-view 2> /dev/null | tr -d '\r')" "console program: cmd /c echo"
echo unix-made > "$HOME/in.txt"
is "unix-made" "$(V timeout 60 $W/wine cmd /c "type $(unix2dos "$HOME/in.txt")" 2> /dev/null | tr -d '\r')" "a file made outside is read by a Windows program"
V timeout 60 $W/wine cmd /c "echo wine-made> C:\\out.txt" > /dev/null 2>&1
is "wine-made" "$(tr -d '\r' < "$WINEPREFIX/drive_c/out.txt" 2> /dev/null)" "a file made by a Windows program is read outside"
is "$(id -un)" "$(V timeout 60 $W/wine cmd /c "echo %USERNAME%" 2> /dev/null | tr -d '\r ')" "the Windows user name is the user's"

V timeout 120 $W/wine notepad > "$T/notepad.log" 2>&1 &
has_window() { xwininfo -root -tree 2> /dev/null | grep -q '"Untitled - Notepad"'; }
waitfor has_window && pass "GUI program: Notepad's window is on the X server outside the view" || fail "no Notepad window"

# A Windows program starts a Linux program in the linux view.
V timeout 60 $W/wine start /wait /unix "$(readlink -f "$S")" linux /bin/sh -c "readlink /proc/self/ns/user > $T/linux-ns; echo \$SG_NS_VIEW > $T/linux-view" > "$T/start.log" 2>&1
waitfor test -s "$T/linux-view"   # "start /wait" does not wait for a Linux program
if [ "$u1" = "$(readlink /proc/self/ns/user)" ]; then pass "(no user namespace in use here: linux start not told apart)"; else
    is "$(readlink /proc/self/ns/user)" "$(cat "$T/linux-ns" 2> /dev/null)" "a Windows program starts a Linux program outside the view"
    is "linux" "$(cat "$T/linux-view" 2> /dev/null)" "...in the linux view"
fi

# Windows programs started separately reach each other's memory (debuggers,
# launchers and updaters do): Wine's server must be allowed to trace every
# client, which the shared user namespace gives.
if command -v x86_64-w64-mingw32-gcc > /dev/null; then
    x86_64-w64-mingw32-gcc -O2 -o "$WINEPREFIX/drive_c/rpm.exe" "$HERE/rpm.c" 2> "$T/cc.log" || fail "rpm.c does not build"
    V timeout 60 $W/wine 'C:\rpm.exe' serve 'C:\mark.txt' > /dev/null 2>&1 &
    waitfor test -s "$WINEPREFIX/drive_c/mark.txt"
    # shellcheck disable=SC2046
    out=$(V timeout 60 $W/wine 'C:\rpm.exe' read $(cat "$WINEPREFIX/drive_c/mark.txt") 2> /dev/null | tr -d '\r' | tr '\n' ' ')
    is "read: SG-NS-MEMORY-MARK write: ok " "$out" "ReadProcessMemory/WriteProcessMemory between two starts of the view"
else
    skip "no mingw compiler: the memory access row"
fi
finish
