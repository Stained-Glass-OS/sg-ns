# SPDX-License-Identifier: GPL-2.0-or-later
# Shared by the gates. Each gate sources this on its second line.
# shellcheck shell=sh disable=SC2034
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
S=${SG_NS:-$HERE/../sg-ns}
RECIPES=$HERE/../recipes
[ -x "$S" ] || { echo "SKIP: $S not built"; exit 77; }
T=$(mktemp -d "${TMPDIR:-/var/tmp}/sg-ns-gate.XXXXXX") || exit 1
# Removed with care: a gate that left a view's process alive may still have
# nothing mounted here (mounts live in the views, never outside them).
trap 'rm -rf --one-file-system "$T"' EXIT
RC=0
pass() { printf 'PASS  %s\n' "$*"; }
fail() { printf 'FAIL  %s\n' "$*"; RC=1; }
# A row whose precondition is missing here says SKIP, never PASS; a gate with
# a skipped row and no failure ends 77 (CI fails on that).
SK=0
skip() { printf 'SKIP  %s\n' "$*"; SK=1; }
finish() { [ "$RC" = 0 ] && [ "$SK" = 1 ] && exit 77; exit "$RC"; }
# A second, real uid to run a command as: SECOND is the prefix, empty when
# there is none (root: nobody; else one of the caller's subordinate uids).
SECOND=""
if ! command -v setpriv > /dev/null; then :
elif [ "$(id -u)" = 0 ] && setpriv --reuid=65534 --regid=65534 --clear-groups true 2> /dev/null; then
    SECOND="setpriv --reuid=65534 --regid=65534 --clear-groups"
elif unshare --map-root-user --map-auto true 2> /dev/null; then
    SECOND="unshare --map-root-user --map-auto setpriv --reuid=1 --regid=1 --clear-groups"
fi
# is EXPECTED GOT NAME
is() { if [ "$1" = "$2" ]; then pass "$3"; else fail "$3: expected '$1', got '$2'"; fi; }
need_views() { "$S" -t || { echo "SKIP: no mount or user namespaces here"; exit 77; }; }
nap() { python3 -c "import time; time.sleep($1)" 2>/dev/null || sleep "$1"; }
# No personal recipes and no session server unless the gate sets them.
SG_NS_PATH=$RECIPES; export SG_NS_PATH
SG_NS_SOCKET=$T/no-server; export SG_NS_SOCKET
