# sg-ns: views for personalities

Design record of the namespace launcher. Experimental channel only.

A *personality* (linux, windows, mac, plan9) is a view of the one system,
built per program from the same pieces. `sg-ns VIEW command` builds the view
a recipe describes and starts the command in it. The model is Plan 9: a
namespace is a per-process table of what is bound where; a child inherits its
parent's; a process may rearrange its own; nobody's rights change by it.
(Hamnix's `docs/distro-namespaces.md` states the same rules; rule 6 there is
rule 1 here.)

**A view is not a security boundary.** It changes which files are at which
names, never what the program may do. Anything said below about "hidden" is
about names, not about protection.

Two namespaces are easy to confuse and are kept apart by name throughout:

- the **login namespace**: where the login session itself runs, before any
  view. Its user namespace is, on an ordinary login, the kernel's initial
  one (real ids, setuid works); its mount namespace is the host's.
- the **views' user namespace**: the one user namespace `sg-ns -s` makes
  per session, which every view of that session joins. It maps the user to
  themselves and nobody else.

A program "outside" is in the login namespace; a program "inside" is in a
view, hence in the views' user namespace.

Measured on Debian trixie, kernel 6.12.117+deb13-amd64, 2026-12-28. Every
"measured" below was run on that machine; "inferred" is marked as such.

## 1. Mechanism: the user's own user and mount namespaces

`unshare(CLONE_NEWUSER)`, map the caller's one uid and one gid **to
themselves**, `unshare(CLONE_NEWNS)`, make the copy private, do the recipe's
mounts, `exec`. No setuid program, no file capability, no root service, no
kernel change. Trixie allows it by default (measured:
`kernel.unprivileged_userns_clone=1`; no
`kernel.apparmor_restrict_unprivileged_userns` knob on this kernel, AppArmor
enabled). A distribution that turns that restriction on needs an AppArmor
profile with a `userns,` rule for sg-ns: packaging, not design.

Whoever may already make mount namespaces (root; root inside a user
namespace, e.g. CI under `unshare -r`) gets no further user namespace: for
root one more would only take rights away.

Why not the alternatives: a setuid or capability helper would be new
privileged code whose only job is to do what the kernel already lets the user
do; a root service that mounts into other users' namespaces is a
cross-user and privilege question, reserved for the owner. Neither was
needed for anything in this version.

### What is different inside (uid mapped to itself)

| Matter | Finding |
|---|---|
| Identity | measured: `id -u`, `id -g` unchanged. Files of other users show as `nobody:nogroup` (root's `/usr` too). Cosmetic for `ls -l`. |
| Other groups | measured: shown as `nogroup`, still in force: `/dev/kvm` (group kvm) and `/dev/dri/renderD128` stay writable. `setgroups` is denied in the namespace, so they cannot be dropped either. |
| Rights after exec | measured: none (`CapEff` 0). The program cannot `mount`/`umount`; the launcher does all mounts before exec. |
| Setuid programs | measured: **not honoured.** A setuid-root file's owner is not mapped, so exec runs it as the caller (`AT_SECURE` 0, euid 1000 for `/usr/bin/mount`). `sudo`, `pkexec`, `su`, `fusermount3`, `nvidia-modprobe` do not work inside. This is why linux is the identity view (below) and why cross-view starts leave the namespace (section 3). |
| Our elevation broker | inferred, not tested (`/run/stained-glass*` was off limits): `sg-brokerd` is a root service on a socket, not a setuid program; the kernel translates `SO_PEERCRED` to the receiver's namespace, so it sees the real uid and pid. Must be gated before any use. |
| Wine's server socket | measured: Wine 12 (wine-12.0-rc2, our tree) makes its prefix and runs unchanged. Its checks that the prefix, the server directory and the socket are "owned by you" compare `st_uid` with `getuid()`; both go through the same id map, and the view maps the user to themselves, so the comparison is between the real numbers and holds. (On a shared prefix wine-sg checks by access and mode instead, which no map changes.) |
| D-Bus | measured: a client inside authenticates (EXTERNAL) to a bus outside and the bus sees uid 1000. With the uid mapped to 0 (`unshare -r`) the same call fails. |
| ptrace, `/proc/PID/mem`, `/proc/PID/environ` | measured: outside to inside allowed; inside to outside **denied**; between two views with different user namespaces **denied**. Signals pass in every direction. Consequence: section 3, "one user namespace per session". |
| `/proc`, PIDs | untouched: no PID namespace is made; PIDs mean the same inside and outside (as in Plan 9). |
| X11 | measured: a Wine window appears on an Xvfb outside the view (socket in `/tmp/.X11-unix`). Cookie and `localuser` authentication: inferred fine (same uid, same files). |
| Wayland | inferred (not tested: the only compositor here is the owner's): access is by the socket file's permissions; nothing changes. |
| GPU | measured: `/dev/dri/*` and `/dev/nvidia*` keep their access; `nvidia-smi -L` lists the GPU inside a view. Rendering inside a view: not tested (no display to test on). `nvidia-modprobe` is setuid, so it cannot load the module or make the device nodes from inside; they exist once the session runs. |
| Nesting | measured: views nest (a view inside a view, also inside the test wrapper's root-made mount/network/PID namespaces and inside `unshare -r`). The kernel allows 32 levels of user namespaces: 32 nested launches worked, 34 failed with ENOSPC. Mounts inherited from an outer view are locked: an inner view cannot uncover what an outer one hid. |
| Later mounts of the host | the view's mount namespace is a **slave** of the one it was copied from (owner's decision, 2026-12-28): a drive mounted on the host after a program started appears in its view, as it would for a Windows program; nothing mounted in a view goes back. Gated both ways (`tests/slave-gate.sh`, with an outer namespace standing in for the host), for a launcher with mount rights and for an ordinary user's. For an unprivileged copy the kernel allows no other direction anyway. |

## 2. Recipes

Plain text, one statement a line, after Plan 9's `namespace(6)`:

    bind [-abcq] new old          new appears at old
    mount [-q] tmpfs old [options]
    mount [-q] fuse old command [args...]     %f = the mounted /dev/fuse descriptor
    mount [-q] 9p socket old [options]        a 9P2000 server, through sg-9pfs
    mount [-q] v9fs socket old [options]      the kernel's 9P client
    ro [-q] path                  read-only ("ro /": the whole view)
    rw [-q] path                  writable again
    hide path
    mkdir [-q] path               a directory, only inside a tmpfs this recipe mounted
    touch [-q] path               an empty file, likewise
    env NAME=VALUE      unset NAME      cd dir      . file
    env -f[q] file                NAME=VALUE lines from a file (user-dirs.dirs)

`#` comments, `'quotes'`, `$NAME` from the environment (an unset name is an
error, not an empty string). `-q` (Plan 9's quiet): skip the statement if it
fails, also when it names a variable that is not set or a 9P server that is
not there. Mount points must exist, as in Plan 9; the launcher makes no
directories. Paths are absolute. Found in `$SG_NS_PATH`, else
`~/.config/sg-ns`, `/etc/sg-ns`, `/usr/share/sg-ns`; a name with a slash is a
file; `.` is the caller's present view. `-e statement` adds to any of them.

What Linux can and cannot do of Plan 9's bind:

- `bind new old`: a recursive bind mount. Exact.
- `bind -b` / `-a` (union, before/after): an overlayfs mount (works in a user
  namespace: measured). Not the same thing: the union is of the two
  directory trees as they are found, it does not follow mounts below them,
  changing the lower directories behind its back is undefined, and it is
  read-only.
- `bind -bc`: files are created in `new` (overlay upper directory; a work
  directory `.sg-ns-work.NAME` is made beside it). Unlike Plan 9, changing a
  file that exists only in `old` copies it up into `new` instead of writing
  to `old`. `-ac` (create in the directory searched last) does not exist on
  Linux: refused.
- `hide`: a directory gets an empty read-only tmpfs over it, a file
  `/dev/null`.

Mount points must exist, with one exception (asked for by the mac view):
a recipe that mounts a tmpfs may build in it. `mkdir` and `touch` make a
directory or an empty file whose every new component lies in a tmpfs this
same recipe mounted, checked by device number when it is made; anywhere
else, and through a bind that leads back to a real directory, they fail.
Nothing is ever made on a real file system.

Other packages add to a view without touching its recipe: after the recipe
`NAME`, the files of `NAME.d/` in every directory of the search path are
read, the system's before the administrator's before the user's, in name
order. A personality's recipe belongs to the package that implements it
(sg-ns ships no `mac`).

Notes for recipe writers:

- A bind's source is looked up when its statement runs: after `mount tmpfs
  /home`, the real `/home/...` is no longer there to bind from.
- A program that mounts an overlay itself needs the upper and the work
  directory on one mount: bind their common parent, not the two
  directories (found with Darling: two binds gave EINVAL).
- After `ro /`, `/proc` is read-only too: a program that makes user
  namespaces writes `/proc/self/uid_map` and needs `rw /proc`.
- Programs may make namespaces of their own inside a view (gated: user
  mapped to 0, mount, PID, a fresh `/proc`, an overlay). The view costs one
  of the kernel's 32 levels of user namespaces.

Shipped recipes: `linux` has no statement, so no namespace is made at all and
the program keeps everything, setuid helpers included. `windows` is the
whole system in a namespace of its own with Wine's tree bound at
`/opt/wine-sg` (onto itself; another tree with `-e`, which is how the gate
runs Wine 12 on a host whose `/opt/wine-sg` is 10.0, and how a session could
keep an older Wine while a newer one is installed). `plan9` is a
placeholder without statements; `mac` comes with the package that
implements it.

## 3. From one view into another; changing one's own view

Inherited: a view is the process's mount namespace, so it survives exec and
is passed to children with nothing to do.

Changing one's own: `sg-ns -e 'bind A B' . command` is Plan 9's
`rfork(RFNAMEG)` plus `bind`: a copy of the caller's present view with the
change, for the command and its children. A program does the same in C with
the two `unshare` calls. What Linux does not give: the program has no mount
right after exec, so each such step is one more user namespace (32 levels),
and a multi-threaded process cannot do it to itself. Keeping the mount right
across exec (ambient capabilities) would let any program rearrange freely,
but programs that refuse to run with unexpected capabilities (bubblewrap,
hence Flatpak and Steam's runtime) would break: not done.

Into another view: a process cannot leave its user namespace, so "start this
Linux program" from a Windows program cannot be done from inside: the result
would be a Linux program without sudo. Hence one small server per session,
`sg-ns -s`, the same program run by the same user in the login
namespace:

- A **named view asked for from inside a view** is handed to the server: the
  client sends the recipe text (read with its own eyes), command,
  environment, working directory, umask and its standard streams; the server
  builds the view from the login namespace and starts the command; the
  client stays, forwards signals and ends with the command's exit status.
  So `linux` started from a Windows program is the real, unwrapped system,
  and depth never adds up along a chain of starts.
- A view asked for **from the login namespace** is entered by the
  caller itself (a real child, nothing proxied).
- **One user namespace for the views of a session** (the views' user
  namespace). The server makes it once and hands its descriptor to callers
  in the login namespace; every view joins it.
  Measured need: Wine's server reads and writes its clients' memory with
  ptrace-class access; with one user namespace per start,
  `ReadProcessMemory` between two separately started Windows programs fails
  with access denied; with the shared one it works (gate row).
- **One mount namespace per view and session** (0.1.0-4). The first start
  of a view makes the server build it (a child of the server evaluates the
  recipe with the caller's environment and complains on the caller's
  stderr); the server keeps the namespace by descriptor and hands it to
  every later start, which joins it with `setns`. So a view's file servers
  exist once, and its programs share one namespace, as a Plan 9 process
  group does. Two starts are "the same view" when their recipes come to the
  same operations after variables are expanded. `-e` statements are the
  caller's own: applied on a copy made after joining. When the server ends
  it lets the descriptors go: each view, with its file servers, is gone
  when its last program is (gated: no mount and no process left).
- Without a server each start has its own user and mount namespace, and
  the Wine limit above applies.

The command gets the caller's standard streams and every other open
descriptor not marked close-on-exec, each at its number (0.1.0-10).

**The server only polls** (0.1.0-18). It never reads a request and never
receives a descriptor. Each connection gets a child of the server that
reads the request, with a 5 s limit. For a start that child is the start's
handler, and the server is done with the connection. For a view the child
evaluates the recipe as the client, tells the server the view's key over a
pipe, and builds the view if the server says so; the server answers at
once when it has that view. Asked for a view that is being built, a second
client waits for the first one's build (six starts of a new view at once:
one namespace, one file server; gated). So:

- a client that connects and says nothing, or stalls midway, delays
  nobody (gated: a view and a start beside a stalled client, each under
  2 s; the server before this change made each wait up to 5 s and fails
  the row);
- a request that breaks off midway leaves nothing in the server: the
  descriptors that did arrive were the child's (gated: 100 broken requests
  of five kinds, some with descriptors in flight; the server has as many
  descriptors open as before and no child left);
- a recipe that hangs while it is evaluated or built hangs its own
  client's child, and whoever asked for the same view, not the server. A
  connection with no answer after 120 s is given up and its child killed;
  at most 64 are in the making at once (more wait in the listen queue).

**When a view cannot be had** (0.1.0-19). A machine with views on must
never be unable to start its shell, so the callers that must start
whatever happens (Wine's loader, Wine's start of a Linux child, the Wine
server leaving the view) use `sg-ns -o`: if the recipe is in error (a
broken drop-in), the view cannot be built or entered (user namespaces
switched off), its recipe cannot even be read (an include that is not
there, a drop-in the user may not read, no recipe at all in the middle of
an upgrade), no server answers (a stale socket) or the server cannot
start the command there, the command runs **where the caller is**, with
`SG_NS_FAILED=view` in its environment, and that is said once per session
and view on stderr and in the system log (a stamp
`$XDG_RUNTIME_DIR/sg-ns/failed.VIEW`, cleared by the session at sign-in).
How: a direct entry is tried in a child first (the recipe is evaluated
there too, so its `env` statements are applied once and none stays after
a fall-back), so the caller is still where it was when it fails; a start handed to the server is answered "not
started" when the server's child ends before the command is executed.
Without `-o` a start fails as before (exit 125). All gated in
`fallback-gate.sh`, user namespaces switched off included (an account in a
namespace whose limit is 0).

**Never a namespace of its own without a word.** Where a socket is
expected (the file is there) and no server answers, or the session's user
namespace cannot be entered, a view built privately says so: its programs
and the session's other views' cannot reach each other's memory, Wine's
server included. With `-o` there is no private build at all. Standalone
use (no socket anywhere) stays quiet.

**`-u`.** A named view whose recipe mounts nothing normally is the
caller's own namespace (that is what `linux` is: the real system, with
sudo). A caller that tells "in a view" by the namespace would then find
itself where it started and try again for ever; Wine's loader passes `-u`,
which joins the session's user namespace all the same. (Not for every
named view: `linux` must stay the login namespace.)

**File servers that come late, or die.** A view is built once per session
and plan; a `-q` file-server mount whose server was not up at that moment
was absent for the whole session, and a server that died stayed dead.
Chosen: the server looks a view over again, in the connection's child,
when a start joins it and the last look is more than 2 s old, and at once
when asked (`sg-ns -r VIEW`, which the session runs after it has started
or restarted a file server). The child takes the view's mount namespace
from the server, has a child of its own look from inside which of the
plan's file-server mounts are absent or dead (`statfs`: not FUSE, or "not
connected"; a server that is alive and says nothing for 2 s is dead too,
and the look ends there), starts those
servers outside the view as at the first build, enters the view and
mounts them (a dead mount is taken off first, lazily if a program still
holds a file of it: inside the view's own namespace only). The programs
already in the view see the mount appear: one mount namespace. Building
file-server mounts lazily at first access was the other way; it needs an
automount point per server and a helper the kernel can call, which an
unprivileged user cannot have. One look per view at a time (a second would start the missing server
again and mount it over the first): who asks with `-r` meanwhile waits for
the one under way, a plain start goes on. A look and its mounts have 30 s
at the longest. A mount point the recipe has since covered with something
else is left alone. Only file-server mounts are looked over;
binds and the rest are as built. The environment a file server gets is
that of the start that caused it to be started. Gated in `shared-gate.sh`
(a server killed and back for a program that was in the view all along; a
`-q` 9P server that comes up late).

**Limits that hold, stated:**

- A relative `env -f` file or recipe path is looked up from the caller's
  directory when the caller builds the view, and from the server's when
  the start goes through the server (the server's child changes to the
  caller's directory only for the command). Recipes should name files
  absolutely.
- A variable that is set but empty is an error in every statement but
  `env` (0.1.0-20; before, `hide $X/secret` became `hide /secret`).
- Any process of the same user can hold all 64 connection slots for 120 s
  each, again and again: starts then wait. It is the user's own session;
  the same process could kill the server.
- The server keeps nothing of whoever started it but its stderr: its
  standard input and output are `/dev/null` and every other descriptor it
  inherited is closed (0.1.0-26; before, they went to every command and
  file server of the session, and a pipe its starter read from never
  ended).
- Programs "run as another account" look for the default socket name
  (`sg-ns/spawn` in that account's runtime directory), which the session
  never makes: they stay outside views.
- `bind -bc` makes the overlay's work directory beside `new`
  (`.sg-ns-work.NAME`, the caller's, 0700) and leaves it: the one thing
  the launcher makes on a real file system (gated: it is the only one).
- A user not mapped in their user namespace has no server and no client:
  there every uid reads as the overflow id. (Told by the id map, not by
  the number: the account nobody has that number and is mapped where it is
  real.)
- More than 224 open descriptors, or a number above the server's limit,
  cannot be handed over: the start is refused (with `-o`: runs where the
  caller is, with all of them).
- Drop-in names: letters, digits, `_` and `-` only (run-parts' rule), so
  `.dpkg-old`, `.dpkg-dist`, `.bak` and `~` files are not recipes.
- One server per socket: a lock file beside the socket, held for life by
  the server alone (its children close it, so a command that outlives a
  killed server does not keep a new one out); the file is never removed.
- A recipe, an include or an `env -f` file must be a regular file: a FIFO
  or a device under such a name is refused at once.
- The server refuses a peer it cannot look at; that includes a client
  whose groups differ from the server's (started under `sg` or `newgrp`).
  With `-o` its program runs where it is, said once.
- A server that is there and does not answer costs every start the 5 s
  the client gives it, and after a fall-back each new process tries again
  (a child must try for itself).
- "Not mapped" is told by the id map; in a namespace whose map covers
  65534 but not the caller it says "mapped". That needs entering a
  foreign user namespace, whose every uid is then the caller's anyway.

**Sandboxed programs.** The socket is a path socket in
`$XDG_RUNTIME_DIR/sg-ns` (0700, the socket 0600); whoever reaches it can
have commands started as the user outside any sandbox, so a sandbox must
not reach it:

- Flatpak (checked against its documentation, not run: it is not installed
  on the build host and not in the image; the Store's Linux apps can bring it): by default a sandbox sees none
  of the host's `$XDG_RUNTIME_DIR` except `app/$FLATPAK_ID` and the
  sockets its permissions name; `--filesystem=host` and `home` do not
  include `/run`. Only an explicit `--filesystem=xdg-run/sg-ns` (perhaps
  `host-root` too: not checked) in an app's manifest or a user's override hands it over. For
  that case the server refuses a peer whose root has Flatpak's mark
  (`/proc/PID/root/.flatpak-info`, which a sandboxed program cannot remove;
  the peer is held by descriptor, `SO_PEERPIDFD`, where the kernel has
  it (6.5), so the number cannot have come to mean another process between
  the looks; on older kernels it is by number). The check is closed: a
  peer whose root cannot be looked at (gone: a connection made by a child
  that ended; made unreadable; in a pid namespace not below the server's)
  is refused. Gated: bubblewrap with that mark and the socket bound in is
  refused, a plain box is greeted, a gone peer and an unreadable one are
  refused.
- bubblewrap has no defaults: a box sees what its caller binds, and
  nothing of `/run` unless bound. A caller that binds all of `/` or the
  runtime directory hands over the session bus and the compositor's socket
  as well; the server greets such a box (gated), as it is the user's own
  arrangement and there is no mark to tell it by.

Not done: the server does not give the command the client's terminal as
controlling terminal (job control), and the command is the server's child,
not the caller's (its cgroup and resource limits are the server's).

## 4. What never widens

- The program is not setuid and has no file capability. Everything is done
  with the caller's credentials; the kernel checks each mount source and
  target against them.
- The user namespace maps one uid and one gid, the caller's, to themselves.
  The rights the launcher holds inside it apply only to files whose owner
  and group are mapped, that is, the caller's own. Gated: a root-only file
  (`/etc/shadow`) and directory (`/root`) stay closed when bound elsewhere.
- tmpfs and FUSE mounts are `nosuid,nodev`; a FUSE server runs as the caller.
- All mounts are in the new mount namespace, which only receives. Gated:
  the caller's own mount table is byte-identical before and after, and a
  mount made in a view is not seen in the namespace it came from.
- The spawn server accepts only its own uid (`SO_PEERCRED`, which the
  kernel reports as the server sees it, whatever namespace the peer is in),
  on a 0600 socket in a 0700 directory it checks (the refusal is gated with
  a real second uid and the file modes opened up), and starts programs as
  that same user. It gives nothing the user does not have. But: it is a way
  out of a *view*, and of any confinement that is only a namespace. A sandbox
  (Flatpak, a browser's) must not be handed the socket, exactly as it must
  not be handed the session bus.
- Not done and not to be done here: anything across users, anything that
  needs root. Those are the owner's decisions.

## 5. File servers

The desktop as files (windows, clipboard, notifications, settings) means
mounting user-space file servers in views without privilege.

- **FUSE works** (measured): the launcher opens `/dev/fuse` in the view's
  user namespace, mounts it itself (the setuid `fusermount3` cannot work
  inside), and starts the server with the descriptor as `/dev/fd/N`, the
  form libfuse 3 accepts as a mount point. The server is started outside
  the view's mount namespace, so it does not keep its own view alive, and
  ends when the view's last process has gone (gated). One trap, found the
  hard way: until the server has answered a first `stat`, the root directory
  of a FUSE mount belongs to uid 0 of the user namespace, which is nobody
  there, and the kernel refuses every create, remove and rename in it; the
  launcher therefore asks once (in a child, at most 10 s).
- **The kernel's 9P client does not** (measured: `mount -t 9p` in the view
  fails with EPERM before any connection is made; the same attempt loaded
  the module). v9fs is not marked `FS_USERNS_MOUNT` (from knowledge of the
  kernel source, not read here). Statement `mount v9fs` keeps the kernel
  client reachable for a kernel that allows it; the gate records which
  answer it got.

### sg-9pfs: 9P through FUSE

`mount 9p socket old [options]` starts `sg-9pfs`, a FUSE server that is a 9P
client, on the descriptor the launcher mounted. User space only, in this
package (`src/9pfs.c`, one file).

- **Dialect: plain 9P2000**, not 9P2000.L. The servers this is for are our
  own synthetic ones (a clipboard, a window list), written by us in any
  language: thirteen messages, no Linux-specific ones, and it is what
  Hamnix's kernel and servers speak (its `docs/9p.md` chose 9P2000 on
  purpose), so one server can serve both systems. 9P2000.L exists to carry
  a whole Linux tree faithfully (uids, symlinks, locks, xattrs); when a view
  needs that (a distro root from a file server), `.L` is an addition to the
  bridge, negotiated at Tversion, not a replacement.
- **No libfuse.** The descriptor arrives mounted, so none of libfuse's
  mount machinery would be used; what is left is reading requests and
  writing replies, which `linux/fuse.h` describes. A dependency would buy
  the low-level dispatch loop and cost a library whose defaults (its own
  threads, its own option parsing) we would work around. About 900 lines.
- **Threads** (pthreads, in libc): a pool that grows on demand to 64, one
  9P tag per thread, one reader thread for the socket. A read the server
  answers late (an event file) blocks nobody else (gated), and an
  interrupted request becomes a `Tflush` (gated, at the server).
- **What 9P2000 cannot say** is refused, not faked: symbolic and hard
  links, device nodes, extended attributes, locks, rename into another
  directory (`mv` then copies and deletes). Rename onto an existing name is
  remove-then-rename (not atomic). All files show as the mounting user's;
  the server decides access. Writes of zero bytes do not reach the server
  (the kernel does not send them): a server that takes "empty write" as
  "clear" (Plan 9's snarf) needs open-with-truncate instead, which is sent.
- **Live by default**: no name, attribute or data caching, direct I/O, so a
  file whose content changes at the server is read fresh each time and a
  file of "length 0" is still readable. Option `cache` turns the kernel's
  caches on (1 s names and attributes, page cache) for trees of ordinary
  files.

Reference servers: none could be had on the host without installing (no
diod, no u9fs; Hamnix's servers run only on its kernel, and hamnix-linux's
`user/linux-*.c` are in-process shims, not wire servers). Proven against
the test server in `tests/p9serve.c` only, written from the same Plan 9
manual pages Hamnix's `docs/9p.md` cites, and cross-read against that
document's wire layout, and against the clipboard server of section 8
(synthetic files, a blocking file, several connections). Both are ours: a
server written by someone else is still owed.

Cost, measured 2026-12-28 on this machine (ext4 under `/var/tmp`, test
server single-threaded, host load average about 10 from other work, so
read these as ratios, not absolutes; 512 MB sequential in 1 MB calls, 5000
small files; `exp/perf.py`):

| | plain bind in a view | 9P bridge | 9P bridge, `cache` |
|---|---|---|---|
| write | ~1900 MB/s | ~700 MB/s | ~560 MB/s |
| read (first) | ~6500 MB/s | ~1000 MB/s | ~850 MB/s |
| read again | ~6800 MB/s | ~950 MB/s | ~6700 MB/s |
| 4 KiB reads | ~520 000/s | ~19 000/s | ~650 000/s |
| create | ~19 000/s | ~2 000/s | ~3 200/s |
| stat | ~240 000/s | ~4 000/s | ~17 000/s |
| open+close | ~65 000/s | ~2 500/s | ~5 200/s |
| unlink | ~91 000/s | ~3 600/s | ~4 600/s |
| list 5000 names | 2.4 ms | 18 ms | 18 ms |

A bind in a view costs nothing measurable against the plain directory. The
bridge moves about 1 GB/s and does a few thousand metadata operations a
second: each is two to four 9P round trips, each of those two process
switches on top of FUSE's own. Ample for the desktop's file servers; too
slow to be the root of a personality (a distro tree wants binds, or
overlay, or later a kernel-side answer).

For 9P without the bridge there remain: a small GPL-2.0 module or one-line
patch that lets v9fs be mounted in a user namespace (needs a review of v9fs
against hostile servers, which is what the flag vouches for), or a root
helper that mounts 9P into a user's view (privileged, cross-namespace: the
owner's decision). The bridge does the job, so the "user space provably
cannot" bar for a module is not met; the table above is the number such a
module would have to beat.

## 6. Tests

`make check` (each gate under `timeout`, exit 77 = cannot run here): recipe
language; every statement and the never-wider rows; propagation; FUSE; the
9P bridge; the session server (starts from other views, shared views); the
clipboard. All pass as an ordinary user and under `unshare -r` (where rows
that need subordinate uids say they are skipped).
`make check-wine WINE_TREE=...`: Wine in the windows view (new prefix,
console, files both ways, a window under Xvfb, memory access between two
starts, a Windows program starting a Linux program in the linux view).

## 7. Session integration (design; nothing built outside this repo)

### Who starts the server

`sg-session`, once per login, before the shell: `sg-ns -s` as a child of the
session (so it is in the login's scope and dies with it), in the login
namespace, with `SG_NS_SOCKET=$XDG_RUNTIME_DIR/sg-ns/spawn-$XDG_SESSION_ID`
in the session's environment (the runtime directory is per user, a user may
have a desktop login and an ssh login). Not a `systemd --user` unit: what
the server starts would then live in that unit's cgroup and outside the
login session (no logind session, wrong scope for "sign out ends my
programs").

The server is what makes the views' user namespace exist, so it must be
running before the first Windows program. If it is not (a bare tty, ssh
without the session), `sg-ns windows` still works, each start with its own
user namespace, with the limit measured below.

### How Wine enters the windows view

(Since patch 0002, below: one entrance, the loader; `sg-session` starts the
shell's Wine by its loader like everything else. The two-entrance text is
kept for the record of what was first designed.)

Two entrances, both needed:

1. `sg-session` starts the shell as `sg-ns windows /opt/wine-sg/bin/wine
   explorer.exe ...`. Everything the shell starts inherits the view.
2. Wine started from anywhere else (a terminal, a `.desktop` file, a Linux
   program opening a document): wine-sg's loader, first thing, when
   `SG_NS_VIEW` is not `windows` and views are switched on for the machine
   (a file under `/etc/sg-ns`, experimental channel only), re-executes
   itself through `sg-ns windows`. From the login namespace that is a
   direct start that joins the views' user namespace; from inside
   another view it goes through the server.

A Linux program started by a Windows program (`start /unix`, a file
association, winebrowser) goes the other way: wine-sg's Unix-side exec
becomes `sg-ns linux program`, which the server starts in the login
namespace. Measured with `wine start /unix sg-ns linux ...` (gate row);
making it the default is a wine-sg change.

**As built after review 1** (wine-sg 7915, 2026-12-29):

- The loader calls `sg-ns -o -u windows -- loader ...`. `-o`: a program
  starts whatever happens to views (section 3, "When a view cannot be
  had"); `-u`: it ends in the session's user namespace even if the
  `windows` recipe mounts nothing. It tries once per process: its process
  id goes along in `SG_WINE_VIEW_TRIED`, and the loader that comes back
  from sg-ns finds it, as do the loaders that follow in the same process
  (tools/wine, the loader, the loader again under the preloader); a
  process id and not a flag, because the variable is inherited and a
  child must try for itself. A child of a Windows program begins under
  the preloader, where `/proc/self/exe` is the preloader: the program
  sg-ns is given to run is the loader beside it. So no recipe, and no
  failure of sg-ns, can make the loader start itself for ever.
- "Am I in the initial user namespace?" decides everything here (enter or
  not; believe `stat()` or ask the server; follow the redirect). It is
  asked of the kernel by descriptor (`pidfd_open`,
  `PIDFD_GET_USER_NAMESPACE`, the initial namespace's fixed number), in one
  header for the loader, tools/wine, ntdll and the server. It was read
  from `/proc/self/uid_map`, which whoever owns a mount namespace can
  replace: a faked `/proc` made a process in a user namespace of its own
  take its files for root's (gated: `viewuserns-gate.sh`). Kernels before
  6.11 have no such call and read the maps after all.
- The redirect to the kept Wine while an update waits: a loader in a view
  that nobody vouched for (the session's shell entered before the update
  came, and starts the program now) asks a loader outside, once: itself,
  run through `sg-ns linux --`, which makes every test for real and prints
  the directory. The answer is passed on to children in the variable.
- ntdll's start of a Linux child and the server's leaving the view use
  `sg-ns -o linux` and are behind the machine's switch file like the rest.
- wine-sg Breaks sg-ns before 0.1.0-19 (an older one refuses `-o`).

### First cut, proven in the VM (2026-12-28)

First as patch files; now the `views` branches of sg-session and wine-sg (patch 7913).

- **The switch** is the file `/etc/sg-ns/views`. Without it (or without
  `/usr/bin/sg-ns`) nothing below happens: no server, no view, the released
  paths. Only an experimental package would bring the file.
- `sg-session-start` starts `sg-ns -s` before the shell (default socket,
  `$XDG_RUNTIME_DIR/sg-ns/spawn`; a per-login socket is left for later).
- Wine's loader, after its redirect decision, re-executes itself through
  `sg-ns windows` when it is in the initial user namespace and the
  session's server socket is there. One entrance. Accounts without a
  session server (the machine's services, elevated programs) are not moved.
- A Linux program started by a Windows program in a view is started as
  `sg-ns linux -- program`, so it runs in the login namespace.

In the VM, on the released image with the patched build and script:

| | switch off | switch on |
|---|---|---|
| `sg-session-check` (the product's own) | PASS, 10 rows | PASS, 10 rows |
| the session's Windows processes | 13, all outside | 13, all in one view (one user namespace, one mount namespace) |
| `sg-ns` server | none, no socket | running |
| compositor, Xwayland, PipeWire, `sg-procagent`, machine Wine server | login namespace | login namespace |

With the switch on: Start menu, search and Notepad from it; Notepad, File
Explorer and winecfg started by the loader from the login namespace all
land in the shell's view (same two namespaces); a Linux program started
by a Windows one is in the login namespace with `SG_NS_VIEW=linux`, `sudo`
there gives uid 0 (in a view sudo refuses: "must be owned by uid 0"), and a
Windows program started back from it is in the shell's view again; "run as
administrator" from the session gives the consent prompt and, on Yes, the
program as SYSTEM in the login namespace; a USB stick plugged in after
sign-in is mounted by the session at `/media/STICK`, is in the view's mount
table, gets drive E: and shows in File Explorer; signing out leaves no
process of the user, no `sg-ns`, no file server, and no mount but the
runtime directory's going.

**The first experimental candidate** (2026-12-29): a fresh overlay of the
released image with exactly the experimental packages installed through apt (wine-sg
12.0~rc2-1369~exp1 on stable 1368, sg-session 0.1.0-366~exp1, sg-ns and
sg-views 0.1.0-13). The whole round again, views off (no sg-views) and on:
the tables above hold, as do the owner rows, the elevation prompt, the
late USB mount in File Explorer, the redirect and capture rows, sudo in a
Linux program started from a Windows one, and sign-out from the Start menu
(no process, no mount left). Outputs:.

**The second candidate** (exp2, the same day): the same disk taken from
exp1 to exp2 by a real `apt full-upgrade` (wine-sg 12.0~rc2-1369~exp2 with
the clipboard file driver, sg-session 0.1.0-366~exp2, sg-ns, sg-views and
sg-views-channel 0.1.0-16), then a fresh boot and login with views on.
Run with views on at login this time: the owner rows (Lx owners, `dir /q`,
`icacls`, `whoami`: the same in a view as outside), memory of a program in
a view read and written from outside and from a view, Notepad's start
(215-237 ms outside, 229-243 ms in a view), 13 of 13 Windows processes of
the session in one view with the machine's server, sg-procagent, the
compositor and PipeWire in the login namespace, `sg-session-check` PASS,
the loader's entry rows (usual way, forged `SG_NS_VIEW`, `SG_WINE_VIEWS=0`,
a cron-like start), a prefix of the user's own (its server outside, its
program in the view), the token and capture rows (user refused; SYSTEM and
an elevated administrator, after the consent prompt, let through), the
redirect rows, the session's services from a view, and sign-out from the
Start menu (0 processes, the runtime directory's mount gone, nothing
else). No clipboard server runs in the session yet, so the driver's rows
on the candidate are only its "no directory" case: Windows programs copy
and paste as before. Outputs:.

**The candidate after review 1** (exp5, 2026-12-29): the same disk taken
from exp2 to exp4 and to exp5 by real `apt full-upgrade` (wine-sg
12.0~rc2-1369~exp5, sg-session 0.1.0-366~exp3, sg-ns, sg-views and
sg-views-channel 0.1.0-21):

- 13 of 13 Windows processes in one view, `sg-session-check` PASS.
- A broken drop-in put into `/etc/sg-ns/windows.d` while the session runs:
  programs started afterwards run, outside the view; said once in the
  system log. Signed in with it still there: the session comes up, the
  shell and all 13 processes outside views, no server left, no socket in
  the environment. Drop-in removed, signed in again: views back.
- An update pending (root's redirect to the kept tree) with the shell
  already in its view: a program started inside the view with nobody
  having vouched uses the kept tree, and so does a child started by a
  Windows program that entered the view before the redirect appeared; a
  redirect naming a tree that is not there, no redirect, and a redirect
  file of the user's own are not followed.
- Root with a user's socket named is not moved; another account's socket
  is not entered.
- The tree's gates as real root (they drop to uid 65534): viewredirect 15
  rows (asking outside included), viewcapture 3 (SYSTEM in the machine's
  prefix is let through), viewowner 6, viewserver 18 (the loader's own
  entry, a broken drop-in, a recipe without mounts, a child entering from
  under the preloader), viewdefender 5; the loader mutants
  SG_MUTANT_REDIRECT_NO_ASK and SG_MUTANT_VIEW_TRY_AGAIN fail their rows.
- A USB stick plugged in after sign-in is in the shell's view (`dir E:`);
  consent answered No from a view: refused (1223), nothing elevated; two
  logins of the user: two servers, two sockets, two views, ending one
  leaves the other; sign-out from the Start menu: no process, only the
  runtime directory gone.
- The round found two faults of the fixes themselves, fixed in it: the
  loader under the preloader (wine-sg ~exp5) and the account nobody
  taken for an unmapped user (sg-ns 0.1.0-21).

**The round as one script**, 2026-12-29): everything
above that needs an installed machine or real root is one script now,
each row PASS or FAIL, ending non-zero on any failure, on a skip that is
not expected, or on a stage without rows (wine-sg's CI container has no
user namespaces, so none of the view gates can run there). Its first run found a fault of the session's own fix
of the same day: the trial start's status taken with `; rc=$?` under the
session script's `set -e`, so that a broken `windows` drop-in ended every
sign-in, the greeter's included (a login loop). Fixed (the status in an
`||` list; the unit test runs the function under `set -eu` now).

**Two logins of one user at once** (candidate): the console login and a
second login of the same user running the session script in its headless
Remote Desktop mode (`SG_REMOTE=1`; the Remote Desktop service itself
switched off again when I turned it on from the command line, so the
second login was started with `systemd-run` under PAM, not through an RDP
connection). Two servers on two sockets (`spawn-5`, `spawn-22`), two
shells in different user and mount namespaces; a program started with
either socket lands in that login's view; ending the second login removes
its socket and shell and leaves the console login whole (13 of 13
processes still in its view, new programs still enter it).

### Where Wine's server runs: outside every view

Measured 2026-12-28 with two scratch prefixes (Wine 12, `exp/wine/e10.sh`);
"inside" is a `windows` view in the views' user namespace, "outside" is
no view:

| Wine server | reader | target | ReadProcessMemory/WriteProcessMemory |
|---|---|---|---|
| inside | inside | inside | works |
| inside | inside or outside | **outside** | **fails, error 5** |
| inside | outside | inside | works |
| outside | inside or outside | inside | works |
| outside | inside | outside | works |

So a server inside a view cannot reach a client that was started outside
(the kernel does not let a process trace out of its user namespace); a
server outside reaches everyone. A client outside otherwise runs normally
against a server inside (`cmd /c echo` worked), which makes the failure a
quiet one: only debuggers, launchers and anti-tamper code notice.

Also measured there: a file named by path is found in the **client's**
view whichever side the server is on (a directory bound over another only
in the view; `cmd /c type` read the view's file from inside and the
other from outside, with the server inside and with it outside). Only
that one operation was checked.

Hence the rule: **Wine's server runs in the login namespace, not in a
view.** On the product this is already so: the machine's server is started
at boot as the SYSTEM account, outside every session. In the single-user
arrangement (a developer's own prefix, where the first client starts the
server) wine-sg's `start_server` should start it through `sg-ns linux`.
"Login namespace" here must mean the initial user namespace: the owner
answers of the patch below are only taken from a server that is in it.
With the server outside there is no broken pairing, and "programs already
started outside" (before views were switched on, or by something that
bypassed the loader) keep working beside programs inside.

What still needs a gate on a real session (VM), none of it measured here:
that every path the server itself opens for a client of its own uid means
the same file in the client's view; `sg-procagent` (below); the elevation
broker from inside a view.

### The shared server and several users

The product's Wine server is one per machine, runs as SYSTEM, and serves
every user's session; it tells users apart by `SO_PEERCRED`, lets the
client do file work with its own rights (ADR 0013, wine-sg 0014-0016), and
reaches a user's processes through `sg-procagent`, a helper that runs as
that user.

With one user namespace **per session** (each owned by its user, mapping
only that user):

- The server sees each client's real uid: it is in the initial namespace,
  and the kernel reports credentials as the receiver sees them (measured
  for D-Bus and for sg-ns's own server; the same call).
- The client's checks on a shared prefix are by access and mode, not by
  owner (read in the wine-sg 12 tree, `dlls/ntdll/unix/server.c`:
  `access()` on the prefix and server directory, "must not be accessible
  by other users" by mode bits). Those answers do not change in a user
  namespace. The owner comparisons that remain are on the non-shared
  path, where the owner is the user and is mapped.
- `sg-procagent` must run in the login namespace (started by
  `sg-session`, like the spawn server), not in a view: from there it can
  trace the user's programs inside views (measured direction) and outside.
- Two users' sessions have two user namespaces. Nothing crosses between
  them that does not cross today: they were already different uids, and
  each namespace maps only its own.
- What gets **worse**: inside a view every other account is "nobody".
  Code on the client side that turns a file's Unix owner into a Windows
  owner (the Security tab, `icacls`, `dir /q`) cannot name another user's
  or SYSTEM's files; it sees uid 65534 for all of them. Measured only for
  root's files in a single-user prefix (same answer inside and outside,
  because that prefix has no account for root either); **not measured on a
  shared prefix**, where today's answer would be the right account and the
  view's answer would not. Access itself is unaffected (the kernel checks
  the real ids).

**Decided 2026-12-28 (owner): the server answers the owner** (option B of
five; mapping more ids and a privileged helper are out). Constraint: the
answer is exactly what a plain `stat()` by that same uid outside the view
would show, and nothing about files the client cannot reach.

Read in the wine-sg 12 source: the owner in a file's security descriptor is
already computed by the server from `fstat()` on its own descriptor
(`server/file.c`, `file_get_sd`). With the server in the login namespace
that answer is already the right one; to be confirmed by the gate. The
client reads an owner itself in two places: `FileStatLxInformation` (LxUid,
LxGid), and SG Defender's "root's file in root's folders" checks, which in
a view fail for every file because root reads as nobody.

wine-sg patch 7910 (built in a private copy of the Wine 12 tree and gated
on the host 2026-12-28; shared-prefix rows are for the VM):

- **Asked by namespace, not by value.** A value cannot be trusted: under a
  map of the user's own making (`unshare -r`) the user's own files read as
  root's. So the client reads its id maps once; only in the initial user
  namespace (both maps the identity over the whole range) is a local
  `stat()` believed. Anywhere else every owner question goes to the server
  and both ids come from its reply.
- The client sends a descriptor it holds (`O_PATH`: what `stat()` needs,
  no more); the server only `fstat()`s it, looks up no path, and also says
  the caller's own uid and whether the server itself is in the initial
  user namespace. A server that is not is not believed.
- **The ids a Windows program then sees are the server's namespace's**:
  the real ones, the same for every client, whatever map the client is
  under.
- **Fails closed**: an owner that cannot be learned is not root's and not
  the user's; only `FileStatLxInformation` keeps the local value.

Measured on the host with it (server in the login namespace, client in a
view): `FileStatLxInformation` gives 0:0 for root's file where the unpatched
Wine gives 65534:65534, the same as a plain `stat` outside; with the server
itself in a view, or under `unshare -r`, the server is not believed and the
local value stays. SG Defender's "Wine's own files, root's, in folders
that are root's" takes the owner from the server too, and an owner that
cannot be learned is not root's (gated: wine-sg `viewdefender-gate.sh`). Cost: Notepad
in a view starts with 396 owner requests among about 14 200 server requests,
710 to 739 ms to its window against 640 to 710 ms outside (a tree of the
user's own files; root's files add a request per parent folder, a VM row).

**In the VM** (released image, the patched build laid over
`/opt/wine-sg`, machine server as SYSTEM, shared prefix, two accounts, real
SG Defender; 2026-12-28):

- `FileStatLxInformation` in a view, asked by one account about root's,
  SYSTEM's and the other account's files: released Wine 65534 for all
  three; patched, the same numbers as a plain `stat` outside.
- The owner in the security descriptor (`dir /q`, `icacls`) is the same in
  a view and outside on the released Wine already (SYSTEM, each account by
  name): the server-side path needed no change.
- Notepad start to its window: released Wine 223 to 250 ms outside and
  **1089 to 1166 ms in a view** (root reads as nobody there, so none of
  Wine's files count as its own and every one is scanned); patched 219 to
  312 ms outside and 234 to 244 ms in a view, with 808 owner requests
  among about 14 300 server requests.
- Elevation from a view: the consent prompt appears as it does outside,
  naming the requesting account; Yes starts the program as SYSTEM in the
  login namespace, No is a refusal. (Observed through the real input
  path; one click at an unmoved pointer was not taken by the prompt, in
  my injection, not in the prompt.)
- `sg-procagent`, which the session starts in the login namespace, reads
  and writes the memory of a program in a view, for a reader outside and
  for one in another view.
- The real session from a view: the Wayland socket and a client on it,
  the X server, the session D-Bus (as the user), PipeWire (`pactl`, and a
  Windows program's sound as a stream), Direct3D on the software renderer
  (llvmpipe): the same answers as outside. A Windows program started in a
  view from a launcher on the real desktop gets its window, taskbar
  button and keyboard input.

The patch's notes list every other owner and uid read found in the client,
the server, the loader and the series. Two matter beyond this patch: the
loader's `/run/wine-sg` redirect to the kept old Wine trusts "root's" from
a local `stat()` before there is a server to ask, so **inside a view the
redirect is ignored**: patch `0002-loader-redirect-inside-a-user-namespace`
(draft, compiles): the loader that runs in the initial user namespace makes
the real test and vouches for the result to its children in the
environment; a loader in a user namespace follows the redirect only if
vouched for and the file still names the same directory. That makes the
loader the one way into the view. And `wpcap`'s "is this the SYSTEM
account" compares `getuid()` with a number, which a user can map themselves
to (the kernel still decides what a capture needs): patch
`0003-wpcap-system-account-from-the-token` asks the process's token instead
(draft, compiles).

Fast user switching needs nothing more: each login starts its own server
and has its own views' user namespace; a session that is switched away
keeps both.

### The elevated path

A program "run as administrator" is started by the broker (root service)
through `sg-elevated-run` as the SYSTEM account, on an Xwayland of its own
(B56). It is therefore outside the requesting user's namespace and views,
under another uid, and nothing here changes that.

- First version: elevated programs get **no view** (the linux identity).
  The elevated path is where mistakes cost most, a view is not a boundary,
  and today's `windows` recipe gives them nothing they lack.
- When the `windows` view starts to carry file servers (clipboard, window
  list), elevated programs need their own, served on the elevated side:
  the elevated clipboard is deliberately not the session's. That is a
  recipe of its own (`elevated`), built by `sg-elevated-run` calling
  `sg-ns` as SYSTEM; SYSTEM then has its own user namespace like any
  account.
- A property worth keeping: a FUSE mount made by a user is not reachable
  by any other account, root and SYSTEM included (the kernel's default
  without `allow_other`; sg-ns never sets it). So a user's file server
  cannot hand files to an elevated program even if a path into the user's
  view leaked. From knowledge of FUSE, not gated here.
- The broker identifies the requester by socket credentials; from inside a
  view those are the real ones. Inferred; to be gated in a VM before any
  build that lets a program in a view ask for elevation.

## 8. The clipboard, and the pattern for file servers

`src/clipd.c` (`sg-clipd`, built, not installed): the clipboard as a 9P2000
file server. **Prototype**: data in memory, no connection to the X or
Wayland clipboard. It is also the second server sg-9pfs is proven against,
and unlike the test server it is synthetic (no directory behind it, files
of no fixed length, several connections, a file that blocks).

    ctl                      write: clear | commit NAME | drop NAME; read: state
    seq                      the content's number, one line
    event                    read waits for content newer than this open has seen
    text                     the content as UTF-8 text; writing it sets the clipboard
    formats/TYPE/SUBTYPE     the content in each format it has (read-only)
    offer/NAME/TYPE/SUBTYPE  a content being put together; "commit NAME" makes it current

- **Formats are MIME types as paths** (`formats/text/html`,
  `formats/image/png`). `text/plain` is always UTF-8. A format only one
  system has keeps its own name under a type of its own
  (`formats/windows/CF_ENHMETAFILE`).
- **Plain text needs nothing but a shell**: `cat text`, `echo hi > text`.
  Each open-for-writing is one new content, committed at close. Opening
  with truncation and writing nothing empties the clipboard (Plan 9's
  "empty write clears" cannot be said through FUSE, which sends no empty
  write).
- **Several formats change at once**: the writer makes `offer/NAME`, fills
  it, and writes `commit NAME` to `ctl`. Readers see the old content until
  then and never a half-made one. A file opened before a change keeps the
  content it opened.
- **Learning of a change**: `seq` for polling; `event` for waiting. A read
  of `event` returns one line, the new number, as soon as the content is
  newer than what that open has been told; so a watcher that reads the
  formats and then waits cannot miss a change in between. The wait is an
  ordinary blocked read: it ends on a signal (sg-9pfs sends `Tflush`).
- **Limits**: a byte limit on a content (`-m`, 16 MiB by default), 64
  formats, 16 open offers. Over the limit is a write error.
- **Not in the prototype**: formats rendered on demand (Windows' delayed
  rendering, X's conversion on request): a format file whose read waits
  for the owner, who watches a `requests` file. The primary selection (a
  second tree). History.

Who may read it. Clipboard contents are passwords often enough:

- the server's own uid only (`SO_PEERCRED`; gated with a real second uid
  and the socket's modes opened up);
- and the server's own login session only: the peer's `/proc/PID/sessionid`
  must equal the server's (gated by telling a second server it belongs to
  another session). This is a courtesy line, not a wall: a process of the
  same user in another session can already trace the first session's
  programs. It stops accidents (an ssh login's script reading the desktop's
  clipboard), not a determined same-user process. To be made race-free with
  `SO_PEERPIDFD` when it leaves the prototype.
- The socket is 0600 in the session's runtime directory; the server is
  mounted only in the views of its own session; a FUSE mount is not
  reachable by any other user, root and SYSTEM included (kernel default,
  sg-ns never sets `allow_other`). The elevated side has its own server.

How the two sides use it:

- **Windows**: Wine keeps the Windows clipboard in its server and has a
  per-desktop clipboard thread (in explorer) that today syncs it with the
  X selection or the Wayland data device. That thread gets a third driver:
  on a Windows-side change it writes an offer (CF_UNICODETEXT as
  `text/plain`, "HTML Format" as `text/html`, CF_DIB as `image/png`,
  CF_HDROP as `text/uri-list`, the rest under `windows/`) and commits; on
  `event` it takes the clipboard with every listed format promised
  (delayed rendering) and reads the file when a program asks. No X, no
  compositor protocol in between.
- **As built** (wine-sg 7914, 7915; text only): the manager's window
  writes a Windows program's text to `text` and takes `text` when `seq`
  changed (looked at twice a second, for the whole session, until the
  `event` file has a thread to wait on). Whole or not at all: 16 MiB is
  the limit on both sides and more is refused, never cut; bytes that are
  not UTF-8 become U+FFFD. Every file operation runs in a thread of its
  own with a 2 s limit, and after three that ran out of time in a row the
  files are left alone for the session: a file server that stalls does not
  freeze the clipboard manager (and the X or Wayland clipboard with it).
  Text a program only promised (delayed rendering) is not asked for at a
  change: the files then say "nothing" until the server can ask when a
  reader comes (the `requests` file above, not built).
- **Wine, against the code** (wine-12.0-rc2): the hook is the user
  driver's `ClipboardWindowProc`/`UpdateClipboard` pair, called in the
  clipboard manager thread that explorer runs once per window station
  (`programs/explorer/desktop.c`, `clipboard_thread`); winex11 and
  winewayland each implement it (`winex11.drv/clipboard.c`,
  `winewayland.drv/wayland_data_device.c`). A file driver is the same
  pair in driver-independent code, chosen when `/run/sg/clipboard/ctl`
  exists: `WM_CLIPBOARDUPDATE` writes an offer, a Unix thread blocked on
  `event` posts to the clipboard window, `WM_RENDERFORMAT` reads the
  format file. One thread per window station also means an elevated
  desktop's thread talks to the elevated server only. Not written.
- **Linux**: anything that can read a file. For toolkits that speak the
  Wayland protocol the compositor (ours) is the client: it mirrors the
  data device into the files and back, as it already proxies between the
  session and the elevated display. Then the file server is the session's
  clipboard and both protocols are views of it.

### The pattern (notifications, windows, settings follow it)

1. One server per subject, per session, speaking plain 9P2000 on
   `$XDG_RUNTIME_DIR/sg/srv/NAME` (0600); started by the session.
2. Mounted by the views' recipes with `mount -q 9p` at `/run/sg/NAME` (empty
   root-owned directories made at boot by the package's tmpfiles.d file:
   the launcher makes no directories). Present only in views that mount
   it; skipped where the session does not run the server. A view is built
   once per session, so the session must start its file servers before
   its first program. The `linux` view mounts nothing (a mount would make
   it a namespace and cost it sudo): Linux programs reach a server through
   whatever speaks its subject's protocol to them (the compositor, for the
   clipboard), or are started in a view that mounts it.
3. Lets in its own uid, and for anything private its own session.
4. State is files of text: UTF-8, one item a line, a newline at the end.
   Binary only where the subject is binary (an image), under a name that
   says what it is.
5. `ctl`: one command a write, as a line of words; a refused command is a
   write error whose text says why. Reading `ctl` gives the state.
6. `event`: a blocking read, one line per change, a cursor per open.
   Nothing else blocks.
7. A collection is a directory, one entry per thing (a window, a
   notification), each a directory of small files, one per attribute. New
   things are made with `mkdir`; removed with `rmdir`.
8. What must change together is staged in a directory and committed
   through `ctl`.
9. Limits on everything a client can make grow.
10. Read-only is the default; each writable file is a decision.

## 9. The experimental packages

Nothing of this reaches the stable suite. The experimental packages are
built by one script into one directory
(with a MANIFEST of versions, commits and
checksums):

| Package | Source | What it is |
|---|---|---|
| `sg-ns` | this repository | the launcher, `sg-9pfs`, recipes, tmpfiles |
| `sg-views` | this repository | the switch (`/etc/sg-ns/views`) and the apt pin; depends on names only the two below provide |
| `sg-views-channel` | this repository | the apt source of `trixie-views` and a pin holding the suite back |
| `wine-sg` | branch `views` of wine-sg (own clone, `wt/wine-sg`) | origin/main plus the patch group `views` (7910 to 7913) |
| `sg-session` | branch `views` of sg-session (own clone, `wt/sg-session`) | origin/main plus the views' server at sign-in |

(sg-darling's packages join later.)

**Which suite a machine follows** is decided by the package `sg-views`,
not by version numbers (the first rule here let stable N+1 replace the
experimental build the day it was released, with the switch still on):

- The experimental suite is `trixie-views` (Suite and Codename of its
  Release file; stable is `trixie`).
- The experimental `wine-sg` and `sg-session` provide `wine-sg-views` and
  `sg-session-views`; `sg-views` depends on those names. No stable build
  provides them, so none can stand in while `sg-views` is installed.
- `sg-views` puts `/etc/apt/preferences.d/sg-views` in place: `wine-sg`,
  `sg-session`, `sg-ns`, `sg-views` (and `sg-darling*`) from `release
  n=trixie-views` at priority 1001. Whatever version stable has, `apt
  upgrade` and `apt full-upgrade` keep the experimental builds.
- The switch file and the pin are made by `sg-views`'s postinst and removed
  by its prerm (as packaged files under `/etc` they would be configuration
  files and outlive `apt remove`). So removing `sg-views` switches views
  off and takes the pin away; the next upgrade moves `wine-sg` and
  `sg-session` to stable as soon as stable has a higher version.
- **A stable Wine with the switch file present does nothing with it**: the
  file is read only by code the experimental builds add (the loader's
  `sg_enter_view`, the session script's test). Stable builds have neither;
  the file is inert for them. True of every stable build to date; a stable
  build must never give that path a meaning.

Gated in the candidate VM with a local repository of two suites (`trixie`
holding stand-ins for a later stable, wine-sg 1370 and sg-session 367;
`trixie-views` holding the real packages), by apt's own simulation and by
real installs (2026-12-29,:

| Machine | What apt does |
|---|---|
| stable, `apt upgrade` / `full-upgrade` | takes stable 1370 and 367 |
| stable, `apt install sg-views` | **refuses**: unmet dependencies (apt 3.0.4, both solvers) |
| stable, `apt install -t trixie-views sg-views` | installs sg-views, sg-ns and the experimental wine-sg and sg-session |
| with sg-views, `apt upgrade` / `full-upgrade` | installs nothing: candidates are the experimental builds |
| the same with the pin file taken away | `upgrade` still keeps them (the dependency holds); `full-upgrade` would move to stable and remove sg-views: the pin is needed |
| after `apt remove sg-views` (switch and pin gone) | next `upgrade` takes stable 1370 and 367 |

The refusal in the second row is apt's: it does not pick a version other
than a package's candidate to satisfy a provided name.

**Enabling the channel** (owner's decision: the source travels in a small
package; tested which pin may travel with it,:

| Stable machine with... | `apt upgrade` / `full-upgrade` | `apt install sg-views` | `apt install -t trixie-views sg-views` |
|---|---|---|---|
| the suite reachable, nothing holding it back, its version above stable's | **takes the experimental builds** | works | works |
| the same, Release says `NotAutomatic: yes` | takes stable | refused | works |
| `sg-views-channel` installed | takes stable | refused | works |
| the same, stable moved on (1370/367) | takes stable | refused | works |
| sg-views's 1001 pin put there without sg-views | **takes the experimental builds** | works | works |

So:

- `sg-views-channel` carries the source
  (`/etc/apt/sources.list.d/stained-glass-views.sources`, suite
  `trixie-views`, the stable suite's key) and a pin that holds the whole
  suite back (`Package: *`, priority 90: below stable's 500 and below an
  installed version's 100). With it alone nothing on a machine changes at
  any upgrade; it could live in the stable suite. Its files are made by
  postinst and removed by prerm.
- The 1001 pin cannot travel with the source: alone it moves a stable
  machine to the experimental builds (last row). It stays in `sg-views`,
  which depends on `sg-views-channel`.
- **Switching on is `apt install -t trixie-views sg-views`.** A plain
  `apt install sg-views` is refused in every arrangement that is safe.
- The suite's Release should say `NotAutomatic: yes` as well: the first
  row is what happens to a machine that reaches the suite without the
  channel package.
- With views on, a real `apt full-upgrade` from exp1 to exp2 while stable
  offered 1370/367 took exp2; afterwards upgrade and full-upgrade install
  nothing. Without the 1001 pin (channel pin still there) `full-upgrade`
  would go to stable and remove sg-views.

**The next upload** (review 1, finding 2). The first pins
could never upgrade `sg-views` on a machine that had it: the channel
package was not in the 1001 pin and sat under the suite's 90, below its
own installed version, while every new `sg-views` depends on the channel
of its own version. Now the 1001 pin names `sg-views-channel` too, and the
channel's own pin file lets the channel package itself follow its suite
(500). With a next upload (0.1.0-99) of sg-ns, sg-views and
sg-views-channel in the experimental suite:

| Machine | `apt upgrade` / `full-upgrade` |
|---|---|
| views on (sg-views 0.1.0-20) | sg-ns, sg-views, sg-views-channel -> 0.1.0-99; wine-sg and sg-session stay experimental |
| channel only (sg-views removed) | sg-views-channel -> 0.1.0-99; wine-sg and sg-session -> stable (1370/367); `apt install sg-views` refused, with `-t trixie-views` it installs |

The real upgrade of the candidate from exp2 to exp4 (0.1.0-16 to -20, with
the old pins in place) went through as well: the pin file is replaced by
the new package's postinst.

**The archive key.** The source names
`/usr/share/keyrings/stained-glass-archive-keyring.gpg`, the path the
stable source uses. On our images no package ships that file (`dpkg -S`
in the candidate: no owner; it is a file of the image), so there is
nothing to depend on: the channel's postinst writes the source only where
the key is, and says so where it is not.

After `apt remove sg-views` the machine returns to stable at the next
upgrade once stable's version is higher than the experimental one
installed; until then it keeps the experimental build, views off.

**Version form.** An experimental build on stable revision N is
(N+1)~expK (`12.0~rc2-1369~exp1` on wine-sg 1368, `0.1.0-366~exp1` on
sg-session 365). It orders experimental builds among themselves and shows
where a package came from; the build script refuses any other form. After
each stable release the two `views` branches are rebased onto the new
origin/main, bumped and rebuilt. `sg-ns` and `sg-views` exist only in the
experimental suite and keep plain versions.

### The statements as a library

A shell that has `bind` and `mount` of its own (hamsh, in the plan9 view)
applies statements to ITSELF, which the launcher cannot do for it from
outside. So that there is one meaning of the statements and not two, the
launcher's own code (`recipe.c`, `view.c`) is also built as a static
library, `libsgns.a`, behind three functions (`src/libsgns.h`):
`sgns_own_userns`, `sgns_own_mountns`, and `sgns_apply(statement)`, which
takes one recipe statement as text. Text, not C arguments: the text is
the one grammar; flags as arguments would be a second one to keep in step.
An error comes back as text; nothing ends the caller or writes to its
streams (the launcher's fatal errors are turned into a return by a hook).
Stated: no promised ABI (a program builds against the sg-ns of the same
upload; `SGNS_LIB_VERSION`); a statement that fails is not undone, and
what it had opened by then is not closed (a shell says the error and goes
on; a long-lived program that expects many failures would want that
tidied); each `sgns_apply` leaves the caller in a fresh copy of its mount
namespace, as the launcher's own build does. GPL-2.0-or-later, which a
shell under AGPL-3.0-or-later may link. Gated: `tests/lib-gate.sh`, each
statement through the library and through `sg-ns -e`, compared.

### The terminal of a command started through the server

A command started through the session server is the server's child, in
another session than its caller. A terminal belongs to one session, and
another can take it only with privilege, so the caller's terminal cannot
be handed over. When the caller's standard input is a terminal the client
therefore makes a pseudo-terminal and relays (as ssh and tmux do): the
far end goes to the command, the client puts its own terminal in raw mode
and carries the bytes both ways, and passes on changes of the window's
size. On the server's side a small process becomes the leader of a new
session with that terminal and stays as the job's parent; the command
runs in its child, in a process group of its own that has the terminal's
foreground. (Were the command the session's leader it could not be
stopped from the keyboard: a leader's group is an orphaned one, for which
the stop signals are dropped.) Ctrl-C and Ctrl-Z are bytes at the caller's
end and signals at the far end. When the job stops, its parent stops
itself; the server sees that and tells the client, which restores its
terminal and stops too, so the caller's shell has its prompt; continued,
the client goes raw again and has the job continued. Streams that were
sent elsewhere (`> file`) stay where they were sent; a standard input
that is no terminal means no relay; `SG_NS_TTY=0` switches it off.
Stated: the command sees a pseudo-terminal, not the caller's terminal
device; a client killed outright (SIGKILL) leaves its terminal raw, as
any such relay does. Gated: `tests/tty-gate.sh`, with a driver that plays
the person at the keyboard.

### An invariant: another account's program and this account's namespaces

A view is a user namespace of the person's own making: inside it they
decide what every path is. So a program of ANOTHER account (a program run
"as administrator" runs as the SYSTEM account) must never be put into one:
it would use its own rights on the person's choice of files. Both sides
refuse: the session's server takes a start only from a peer of its own
uid, and the launcher talks only to a server of its caller's uid; with
`-o` such a program runs where its caller already is. Elevated programs
therefore run outside views, on purpose. Gated (`tests/fallback-gate.sh`,
the last rows: another account handed this session's socket); a build
with both checks taken out fails those rows.

## 10. Notifications as files

`/run/sg/notify`, served by the session's notification server on
`$XDG_RUNTIME_DIR/sg/srv/notify`, after the pattern of section 8. A Linux,
Windows or Mac program posts a notification by writing a file; the
session's toast system shows it. Ruled by the owner's side
(2026-12-29): **the way Windows does it**. A program posts, and can read,
change and withdraw only what it posted itself; it cannot list or read
another program's notifications. Only the notification centre (the shell)
has them all, and it does not get them through these files. No "listener"
access for ordinary programs. Nothing across accounts, ever.

What a program sees (its own, and nothing that tells it others exist):

    new              write: one notification as text; a read on the same open
                     gives its ID. Needs nothing but a shell.
    post/NAME/...    one being put together (mkdir), for what `new` cannot
                     say: title, body, icon (PNG), urgency, actions
                     ("KEY<TAB>label" a line), replaces (an ID of its own)
    ctl              write: commit NAME | drop NAME | close ID; a read on the same
                     open gives the ID of what its commit posted
    ID/              one directory per notification THIS PROGRAM posted:
        title body urgency actions   as posted; writing title or body changes it
        state                        shown | closed REASON
                                     (dismissed, expired, replaced, withdrawn)
        event                        read waits: "action KEY" or "closed REASON"
    event            read waits for the next change of any of its own

`new` takes "Key: value" lines (Title, Urgency, Icon-Name), an empty line,
then the body; a text without such a head is the body and its first line
the title: `printf 'Build finished\n\n214 tests passed\n' >
/run/sg/notify/new`. Withdrawing is `echo close ID > ctl` or `rmdir ID`.
IDs are per program, random, not a count (an ID tells nothing about how
many others posted).

**Whose is it: decided by the server from the peer, never from a name the
client supplies.**

- A program that connects to the socket itself (a Linux program in the
  login namespace, a client library): the peer of the connection
  (`SO_PEERCRED`, held by `SO_PEERPIDFD`).
- A program that uses the files in a view: the kernel tells the bridge
  (sg-9pfs) the calling process with every FUSE request, and 9P2000 has no
  field for it, so the bridge gets a mode (`callers`) in which each calling
  process has an attach of its own, named by the kernel's number
  (`Tattach`, aname `caller=PID`), and every file of that process hangs off
  it. The server takes such an attach only from a connection whose peer it
  has itself found to be the installed bridge (the peer's executable, read
  through the held descriptor, is root's `/usr/bin/sg-9pfs`), and never
  from anyone else.
- Either way the server then looks at that process itself, through a
  descriptor it holds (`pidfd_open`; refused if the process cannot be
  looked at, as the spawn server refuses): its user (must be the
  server's), its login session, and **which program it is**: the
  executable (`/proc/PID/exe`); for a Windows program, whose executable is
  Wine's loader, the prefix and the Windows image Wine started it with
  (the process's command line as Wine set it); for a Mac program the
  bundle Darling started. That, with the view's personality, is the
  owner key: what a program posted is its own again after it is started
  anew, as on Windows a program's toasts are its AppUserModelID's.
- The name and icon shown are looked up from that key by the server (the
  program's Start shortcut, its `.desktop` file, its bundle), as the toast
  host does today for `SG.LinuxApp.<desktop id>`; a program cannot choose
  to appear as another. A program with no shortcut shows its file name.

What this is not: a wall between programs of one user. A program can
rewrite its own command line, or (same user, same user namespace) reach
into the bridge; it then poses as another program of the same user in the
same view. That is the strength Windows has here too (a program declares
its own AppUserModelID), and the strength of everything else in a view
(section 4): stated, not claimed otherwise. Across users nothing can be
done: the server lets in its own uid only and the mount is not reachable
by another (never `allow_other`).

The notification centre: the server feeds the toast host directly, as
sg-notify-bridge does now (its standard input); that host is the only
reader of everything. The D-Bus side (`org.freedesktop.Notifications`,
today's sg-notify-bridge) posts for other processes: the one the bus says
called (`GetConnectionUnixProcessID`). No name can carry that right, so
the server starts the D-Bus side itself and talks to it over a pipe it
made: the right belongs to the pipe.

Limits (rule 9): title 256 bytes, body 16 KiB, icon 256 KiB, 8 actions, 64
notifications alive per program, 20 posts a second per program and 100 per
session (then write errors), 16 being put together per program, 256
programs with something alive. Text is UTF-8; what is not is refused.

Writable: `new`, `ctl`, the files under `post/`, `title` and `body` of
one's own. Everything else read-only (rule 10).

Not in the first build: sounds, progress and badges (the launcher entries
sg-notify-bridge also carries), images in the body, grouping, a listener.

Programs of another account, the two that would have a reason included:
a program run "as administrator" (it runs as the SYSTEM account and has no
session socket) and the SYSTEM account's own services. Ruled by the owner
(2026-12-29): an administrator program may post, post-only and marked; a
SYSTEM service may not. Who the peer is, is decided in one place
(`op_peer_allowed`); how it is built, and that it is switched off until
its socket has a place, is under "As built" below.

Accepted (2026-12-29) as far as programs of one user go, with the limit
above stated: whose a notification is has the strength of an app ID a
program declares for itself, not of a wall.

### Where the session's file servers are posted

`$SG_NS_SRV/NAME`: one socket a server, in a directory of the user's alone
(mode 0700) that belongs to ONE LOGIN: the session makes it
(`$XDG_RUNTIME_DIR/sg/srv-<login>`, named like the views server's socket)
and says where it is in `SG_NS_SRV`, as it says `SG_NS_SOCKET`. Two logins
of one person have one each; neither takes nor removes the other's
(review 4). Outside a session there is none, and a recipe's `mount -q`
line for it is skipped. (The clipboard server, which the session does not
start yet, is still looked for at `$XDG_RUNTIME_DIR/sg/srv/clipboard`.) This is the
session's convention, and the `/srv` of the plan9 view's shell may take it
as such: a recipe names a server there
(`mount -q 9p $SG_NS_SRV/NAME old`), and a program may post a
server of its own there under a name of its own. Names in use by the
session: `clipboard`, `notify`, `settings`. A socket there is reachable by
this user's programs only, in a view or out of one; nothing there is for
another account. What a server lets a peer do is the server's own check
(section 8, rule 3): the place gives no right by itself.

### As built

`sg-notifyd SOCKET [ADMIN-SOCKET]` (`src/notifyd.c`, on the shared 9P core
`src/p9s.h`) and the bridge's `callers` option (`src/9pfs.c`). Gates:
`tests/notify-gate.sh` (clients on the socket), `tests/notify-view-gate.sh`
(through the bridge in a view).

- **Whose.** `op_peer_allowed` is the one place that looks at accounts and
  says what a connection is: this user's bridge (its executable is the
  installed `/usr/bin/sg-9pfs`, root's file) has no tree of its own and
  may attach for a calling process (`caller=PID`); any other process of
  this user is the program it is; everything else is refused, but for the
  administrators' socket below. A program is its executable
  (`linux:PATH`), or for Wine's loader the image Wine started
  (`windows:...`, from the command line as Wine set it), read through a
  descriptor held on the process. Not done yet: the login session, the
  Wine prefix in the key, a Mac program's bundle, the name and icon looked
  up from the key (the host gets the key).
- **The bridge in callers mode** keeps no fid for a file. Every request is
  done by walking the file's names from the CALLER's attach (the process
  the kernel names with the request; thread numbers are turned into the
  process's, and a number that came round again is told from the process
  by its start time), and the kernel is told to keep no names or
  attributes. So a name one program looked up a moment ago is not there
  for the next (gated at one mount, one bridge; the mutant that gives all
  callers the first one's attach fails 11 rows). `cache` and rename are
  refused in this mode. 256 callers have an attach at a time; the least
  recently used is let go.
- **Other accounts (the owner's ruling, 2026-12-29).** A program run "as
  administrator" may post to the signed-in user's notification centre:
  post-only, never read or list, shown with a mark that it came from an
  administrator program. The SYSTEM account's services may not. As built:
  a second socket, connectable by others, on which `op_peer_allowed` lets
  in only a process of the SYSTEM account that descends from the elevation
  runner started for THIS user (`sg-elevated-run --uid UID`, not its
  `--system` or `--as-uid` forms; the parents are the kernel's word). Such
  a connection sees one file, `new`, write-only: no ID comes back, nothing
  can be listed, read, changed or withdrawn, and the line to the host says
  `admin=1`. The peer's uid is checked first, its descent second, and any
  failure to read `/proc` refuses. Stated limit (accepted 2026-12-29): the
  server cannot read another account's executable, so the runner is known
  by its command line. Anything able to imitate it already runs as the
  SYSTEM account, which on this system is administrator-equivalent; what
  it gains is a notification marked as from an administrator program. The
  elevation path and the broker are not changed for this.
  **Off until its place is settled:** the session does not pass a second
  socket, so no other account can connect at all. It is to live where an
  elevated program's display already meets its person's session (the
  per-user directory under the seat directory, whose users check by
  `SO_PEERCRED` whose server they reached, because the path alone proves
  nothing there); no new privileged code. Not built: the poster for an
  elevated Windows program (with Wine's side of notifications).
- **To and from the toast host:** lines on standard output and input (the
  head of `src/notifyd.c`). The hook-up to the host that shows toasts
  (wine-sg's, which today takes sg-notify-bridge's lines) is not built;
  nor is the D-Bus side's move behind the server, nor the icon's way to
  the host (it is taken and checked, and stays in the server).
- **A notification with a toast of its own** (for programs that have
  one: Windows programs through Wine). Two more files in a draft, both
  optional and both the program's own word: `app`, the application's ID
  (256 bytes, one line): under which Start entry it is shown, with the
  strength of a `desktop-entry` hint over D-Bus and of an application ID
  on Windows, no more. It is not who the program is (that stays the
  server's finding, the key), it can never produce the mark of an
  administrator program or a reserved name, and an ID that names no Start
  entry is shown under the name the server established. `toast`, the
  notification as toast XML (16 KiB, UTF-8): hostile input to whoever
  draws it, and treated so there (no entities, unknown elements dropped,
  no picture taken by a path the poster names). The one picture is the
  draft's `icon`, bytes the POSTER's side read: the server writes them
  to a file of its own (`<socket>.icons/`, the user's alone) and gives
  the host that path. What the person types or chooses in a notification
  comes back to its poster alone, as `input NAME VALUE` lines in the
  notification's event file before the `action` line (name 64 bytes
  without spaces, value cut to 256 bytes, one line). The line to the host
  gains three fields at its end (APP, TOAST, ICON); a host that reads
  eight still works.
- **After review 6.**
  - *The ID of what was committed.* `ctl` may be opened for reading and
    writing: a read on the open that wrote `commit NAME` runs the lines
    written so far and gives the new notification's ID (as a read of `new`
    does). Processes of one program share a tree: two that commit at the
    same moment each learn their own ID this way, where "the directory that
    is new" would tell neither which is whose. (Wine's poster did look for
    the new directory; one instance of a program could then withdraw, or
    answer for, another instance's toast.)
  - *"From the go-between only" is a same-user test.* sg-notify-bridge
    takes an application ID, a toast and the `Input` signal's address from
    a sender whose command line is sg-notify-files of the same user. Any
    program of that user can be started so that it passes. It then gets
    what a program gets through the files anyway: its own toast shown under
    an ID of its choosing (cleaned as every toast is), and what the person
    types into THAT toast; nothing of anyone else's. This is the strength
    of everything in a view (section 4), and no later decision may rest on
    that test as if it told programs of one user apart.
  - *The host decodes picture bytes a program wrote.* The server checks the
    eight bytes of the PNG signature and the size (256 KiB), nothing more;
    the bytes then reach the toast host's decoder as a file the server
    wrote. Wine's poster encodes anew what it posts, but a program that
    writes the `icon` file itself hands over whatever it likes behind the
    signature. That is what org.freedesktop.Notifications already allows
    every program of the user (image-data, image-path), with the same
    decoder at the end; the files add no new way in. Re-encoding in the
    go-between, or checking the chunk structure in the server, would
    narrow it and is not done.
  - The picture's file is named by the notification's ID and a count (it
    was named with part of an address of the server's memory). The files
    stay behind if the server is killed; its directory is the user's alone.
- **After review 4.** The bridge lets a caller's attach go when its process
  is gone, holds at most 96, never gives one away while a request is using
  it, and takes a process that did an exec for the program it is now. The
  server keeps how a file was opened (a read-only open is not written
  through), gives one program 8 waiting reads of its own, gives a client
  2 s in all to take an answer, and writes to the host through a bounded
  queue (256 KiB, the oldest lines go) without ever waiting for it; when
  the host is gone the server ends, so that there is no file to post to
  rather than posts into nothing. What the host sends back is escaped as
  what it was sent (one encoding on the pipe). A program's drafts hold 512 KiB of icons
  together, and making drafts counts for the rate as posting does.
- **After review 5.** One owner (one program) has a share of the fids of
  a connection (128), so a program that holds files open uses up its own
  and the mount goes on for the others. There is no limit by executable
  (every Windows program runs the same loader): a program with nothing
  alive, nothing being put together and nobody holding a file of it is
  forgotten when its place in the table is needed. Lines to the host are
  queued and dropped whole; the rest of a line the host already has the
  start of is never dropped (two lines would join into one).
  **The name and icon shown** are the notification service's choice from
  the poster's file name and the Start entries, the user's own included,
  as for any notification sent over D-Bus (where a program names its own
  entry): a file called like another program is shown as that program,
  and the reserved-wording filter covers the go-between's own field only.
  Nothing more is reachable this way than over D-Bus today. The mark of
  an administrator program is therefore NOT something a name can carry:
  it is for the toast host to draw from the server's flag, and until it
  can, flagged lines are not shown.
  **What a program of the same user can still do** (the stated limit: no
  wall between one user's programs): fill the table of 256 programs by
  keeping something alive under 256 names (then a program not yet seen is
  refused until one of them has nothing alive); hold its own 64 notifications and 8 waiting reads; and, being the
  same user, kill the servers.
- Limits as designed, gated: title 256 bytes, UTF-8 only, 20 posts a
  second per program and 100 per session, 64 alive per program, 16 being
  put together, 8 actions, icon 256 KiB and a PNG. 256 programs are
  remembered for the life of the server and not forgotten (an entry that
  could be given to another program is a tree that could change hands).

## 11. The look as files

`/run/sg/settings`: what a program of any personality needs to follow the
session's look. **Read-only**: no file in it can be written and there is
no `ctl`; the look is changed where it is changed today (Settings, which
writes the registry and calls `sg-settingsctl`). **Nothing is there that
the same user cannot read today**: each file is a value the user's own
programs can already get, named below with where from.

    look/dark            1 | 0         what `sg-settingsctl look` prints (it reads the
                                       user's own registry values)
    look/accent          RRGGBB        the same command
    outputs/NAME/scale   1 ... 3       the compositor's output list (`wlr-randr`,
                                       `sg-settingsctl display list`)
    outputs/NAME/mode    WxH@Hz        the same
    outputs/NAME/primary 1 | 0         the same
    look/scale           the primary output's scale
    event                read waits: the name of the file that changed, a line each

Source of truth stays where it is. The server learns of a change from
`sg-settingsctl` (which already runs at every change of look and display)
over a second socket only the session's own tools are given (0600, in the
runtime directory, not mounted anywhere); programs have no path to write.
Who reads it: Darling's side (dark and accent to its preferences), scripts,
Linux programs that are not GTK (GTK and libadwaita keep the settings.ini
and gtk.css sg-settingsctl writes). Wine needs none of it: it has the
registry. Same uid and login session only; no per-program scoping (nothing
in it is a program's own).

Not there on purpose: the wallpaper's path, recent files, account names,
anything from HKLM policy, fonts installed: either private or not needed
to follow the look. Each later addition is a decision of its own (rule 10).

## 12. Open

- wine-sg patches 0001 (gated on host and VM), 0002 and 0003 (compile; not
  run): numbers, gates for 0002 and 0003;
- a 9P server not written here to prove sg-9pfs against (both so far are
  ours: the pass-through test server and the clipboard);
- tmpfiles.d for `/run/sg/*` and the session starting the file servers;
- the clipboard's real ends (Wine's clipboard thread, the compositor);
- server-side paths for a client of the server's own uid (section 7);
- AppArmor profile where user namespaces are restricted.

## 13. Direction (David, 2027-01-01)

Decided in conversation with David; nothing here is built yet. Work starts after the current
security release of the stable suite.

**First job of views: Windows programs do not see the Linux system.**

- Ordinary Windows programs have no Z: and no other view of the Linux tree. Their view is a
  read-only runtime (what Wine needs: libraries, display, sound, GPU), C:, and the person's own
  folders.
- The person's folders (Desktop, Documents, Downloads, Pictures, Music, Videos) are each their own
  mount, the same folder in the Linux home and in the Windows profile: one copy, owned by the person,
  no syncing. Any of them may later come from elsewhere (a sync client, a share, a removable disk).
  Hidden Linux settings (`.ssh`, `.config`, keyrings, browser profiles) are never in the Windows view.
- C: lives in one fixed system place, never inside a home. Each person's Linux programs see only
  their own profile there; services see what their rights allow.
- File Explorer, the trusted shell, shows "Linux files" (Z:) with the person's own rights, no prompt.
  An elevated File Explorer sees the whole system, as administrators do on Windows. Elevation is not
  the way to one's own files: elevated programs act as SYSTEM, and what they made would not be the
  person's.
- A Linux file reaches an ordinary program only when the person chooses it: "Browse Linux files" in
  the open/save dialog opens a picker outside the program, and drag from File Explorer; only the chosen
  files are bound into that program's view. (The dialog runs inside the program, so it cannot itself
  see Z:.)
- `\\linux\` may be offered as a deliberate path for the rare need, in the manner of Windows' `\\wsl$`.
- Isolation between a person's ordinary programs is as on Windows (none by default; they share).
  A sandbox is opt-in: "Run in sandbox" gives a program its own private C: layer and its own server,
  discarded after. Browser sandboxes may use the same mechanism.

**The tree of views.** The machine starts with the whole view; root's text console has all of it;
a person's sign-in gets what that person may see; each environment (Windows desktop, Linux desktop,
a sandbox) is narrowed from that. Nothing is ever wider further down.

**The engine.**

- sg-ns/libsgns builds views from recipe files. It is applied at sign-in (the login step or
  sg-session), for text and graphical sign-ins alike, not by each program for itself, and the same
  library serves the picker, the sandbox and hamsh.
- The permission kernel module makes views hold: the personality tag keeps a Windows-personality
  process from reaching outside its view, including through processes of the same account that
  are outside it. The module enforces; views decide what is seen.
- For the Windows view views fail closed: no view, no program (no fallback design).
- The machine's wineserver resolves a client's paths in that client's view (see section 7,
  "server-side paths").

**hamsh.** A Terminal profile beside cmd and PowerShell, on the same library and recipes: build a
view and start a program in it. It can only narrow or rearrange what its user can already reach; the
module refuses the rest, so it is never the security boundary. Started as a Windows program it is
inside the Windows view; Linux-side view building goes through the broker, as `wsl.exe` does on
Windows. Sign-in and recovery never depend on it (a plain shell stays root's fallback). Saved sandbox
recipes are settings files that hamsh may write and the broker reads, not scripts run at launch.

**Order.** 1. the Windows view without the Linux system, personal folders shared; 2. C: in its fixed
place, Linux pickers to the shared folders; 3. the opt-in sandbox. Each on the experimental suite.
