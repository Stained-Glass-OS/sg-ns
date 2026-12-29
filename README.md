# sg-ns: per-process views for Stained Glass OS (experimental)

`sg-ns` builds a view of the system for a program and starts the program in it, in the manner of
Plan 9's per-process namespaces: a recipe of `bind`, `mount`, `hide` and `ro` statements, made with
the user's own user and mount namespaces. It is not set-user-id, has no service running as root, and
needs no kernel change. In Stained Glass OS each personality gets a view: Linux programs the system
as it is (`linux`), Windows programs the `windows` view, which Wine (wine-sg) enters by itself.

- `sg-ns` the launcher and the session's server (`sg-ns -s`); see `sg-ns(1)`
- `sg-9pfs` mounts a 9P2000 file server through FUSE, for file servers in a view; see `sg-9pfs(1)`
- `recipes/` the views; `DESIGN.md` the design record: what was decided, measured and left open
- `tests/` the gates (`make check`); `make lint`

A view is a view, **not a security boundary**: `hide` and `ro` change names, they protect nothing
(DESIGN.md, sections 1 and 4).

## This is the experimental channel

Views are published on a suite of their own, `trixie-views`, beside the stable suite of Stained Glass
OS. A machine that does not ask for it is not changed by it. With views on, wine-sg and sg-session come
from that suite, in builds that are newer in some ways and less tried in all. Expect faults; do not use
it on a machine you depend on.

Known limits are listed in DESIGN.md ("Open", and "Limits that hold, stated"). Two worth knowing first:
a sign-in whose trial start of a view takes longer than 5 seconds comes up **without views** (said in
`journalctl -t sg-session` and in `$XDG_RUNTIME_DIR/sg-ns/status`), and when a view cannot be had later a
program runs outside it (said once in `journalctl -t sg-ns`, reason in
`$XDG_RUNTIME_DIR/sg-ns/failed.windows`).

### Switch views on

On an installed Stained Glass OS (Debian trixie based), as an administrator:

    sudo tee /etc/apt/sources.list.d/stained-glass-views.sources >/dev/null <<'EOF'
    Types: deb
    URIs: https://freesoft.page/apt
    Suites: trixie-views
    Components: main
    Signed-By: /usr/share/keyrings/stained-glass-archive-keyring.gpg
    EOF
    sudo apt update
    sudo apt install -t trixie-views sg-views

Then sign out and in. `cat $XDG_RUNTIME_DIR/sg-ns/status` says `views: on in this session`.

Adding the source alone changes nothing: the suite is marked so that apt takes nothing from it unasked.
`sg-views` brings the switch (`/etc/sg-ns/views`), the packages it needs, and the apt settings that keep
them on this suite while it is installed.

### Switch views off, and go back to stable

    sudo apt remove sg-views

Views are off from the next sign-in: the switch and its apt pin are gone. The machine still has the
experimental builds of wine-sg and sg-session, which without the switch behave as the stable ones; apt
moves them to stable by itself once stable has passed their versions. To go back to the stable builds at
once and remove the channel:

    sudo apt install --allow-downgrades wine-sg/trixie sg-session/trixie
    sudo apt remove sg-views-channel sg-ns
    sudo apt update

To keep views installed but start one program outside them: `SG_WINE_VIEWS=0 wine program.exe`.

## Building

    make            # C11, libc only, warnings are errors
    make check      # the gates; 77 from a gate means "cannot run here"
    make lint
    dpkg-buildpackage -b -us -uc

## Licence

GPL-2.0-or-later; see `LICENSE`. Copyright 2026 Stained Glass OS contributors.

Stained Glass OS is not affiliated with Microsoft. Windows is a trademark of the Microsoft group of
companies.
