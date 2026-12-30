# SPDX-License-Identifier: GPL-2.0-or-later
VERSION := $(shell sed -n '1s/.*(\(.*\)).*/\1/p' debian/changelog)
CC ?= cc
CFLAGS ?= -O2 -g
WARN = -std=c11 -Wall -Wextra -Werror -pedantic -Wshadow -Wconversion -Wstrict-prototypes \
       -Wmissing-prototypes -Wformat=2
CPPFLAGS += -DSGNS_VERSION='"$(VERSION)"'
PREFIX ?= /usr
DESTDIR ?=

SRC = src/main.c src/recipe.c src/view.c src/spawn.c src/util.c
OBJ = $(SRC:.c=.o)
RECIPES = recipes/linux recipes/windows recipes/plan9
TESTS = tests/recipe-gate.sh tests/view-gate.sh tests/slave-gate.sh tests/fuse-gate.sh tests/9p-gate.sh tests/spawn-gate.sh tests/shared-gate.sh tests/fallback-gate.sh tests/clip-gate.sh tests/settings-gate.sh tests/notify-gate.sh tests/notify-view-gate.sh tests/tty-gate.sh tests/lib-gate.sh

all: sg-ns sg-9pfs sg-clipd sg-settingsd sg-notifyd libsgns.a tests/libtest tests/fusehello tests/p9serve

sg-ns: $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ)

src/%.o: src/%.c src/sgns.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c -o $@ $<

sg-9pfs: src/9pfs.c Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ src/9pfs.c -lpthread

# Prototype (not installed): the clipboard as a file server.
sg-clipd: src/clipd.c Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ src/clipd.c

# The session's look as files (read-only).
# The statements as a library, for a program that applies them to itself (static; no promised ABI).
LIBOBJ = src/libsgns.o src/recipe.o src/view.o src/util.o
libsgns.a: $(LIBOBJ)
	rm -f $@
	ar rcs $@ $(LIBOBJ)

src/libsgns.o: src/libsgns.c src/libsgns.h src/sgns.h Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c -o $@ src/libsgns.c

tests/libtest: tests/libtest.c libsgns.a src/libsgns.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -Isrc -o $@ tests/libtest.c libsgns.a

sg-settingsd: src/settingsd.c src/p9s.h Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ src/settingsd.c

sg-notifyd: src/notifyd.c src/p9s.h Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ src/notifyd.c

tests/p9serve: tests/p9serve.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $<

tests/fusehello: tests/fusehello.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $<

# Every gate has its own time limit; 77 means "cannot run here" (no user
# namespaces: a build chroot), which is not a failure.
check: all
	@rc=0; for t in $(TESTS); do \
	    timeout 120 sh $$t; s=$$?; \
	    if [ $$s = 0 ]; then echo "PASS $$t"; \
	    elif [ $$s = 77 ]; then echo "SKIP $$t"; \
	    else echo "FAIL $$t ($$s)"; rc=1; fi; \
	done; exit $$rc

# Wine inside the windows view (see tests/wine-gate.sh for what it needs).
check-wine: all
	timeout -s KILL 900 sh tests/wine-gate.sh

lint:
	@for f in $(SRC) src/sgns.h src/9pfs.c src/clipd.c src/p9s.h src/settingsd.c src/notifyd.c src/libsgns.c src/libsgns.h tests/libtest.c tests/p9serve.c tests/fusehello.c $(TESTS) tests/wine-gate.sh tests/rpm.c tests/lib.sh $(RECIPES) Makefile DESIGN.md; do \
	    [ -f $$f ] || { echo "lint: $$f missing"; exit 1; }; \
	    if grep -n -P '\t' $$f >/dev/null && [ $$f != Makefile ]; then echo "lint: tab in $$f"; exit 1; fi; \
	    if grep -n ' $$' $$f; then echo "lint: trailing space in $$f"; exit 1; fi; \
	    if grep -L SPDX-License-Identifier $$f | grep -v -e recipes/ -e DESIGN.md | grep .; then echo "lint: no SPDX line"; exit 1; fi; \
	done
	@for t in $(TESTS) tests/wine-gate.sh; do \
	    [ "$$(git ls-files -s $$t | cut -c1-6)" = 100755 ] || { echo "lint: $$t is not mode 100755 in git"; exit 1; }; \
	    grep -q timeout $$t || { echo "lint: $$t has no time limit"; exit 1; }; \
	done
	@if command -v shellcheck >/dev/null; then shellcheck -S warning -x -P tests $(TESTS) tests/wine-gate.sh tests/lib.sh; fi
	@$(CC) $(CPPFLAGS) $(WARN) -fanalyzer -fsyntax-only $(SRC) src/9pfs.c src/clipd.c tests/p9serve.c tests/fusehello.c
	@for r in $(RECIPES); do ./sg-ns -p ./$$r >/dev/null || exit 1; done
	@echo "lint OK"

install: all
	install -D -m 755 sg-ns $(DESTDIR)$(PREFIX)/bin/sg-ns
	install -m 755 sg-9pfs $(DESTDIR)$(PREFIX)/bin/sg-9pfs
	install -D -m 755 sg-settingsd $(DESTDIR)$(PREFIX)/libexec/sg-ns/sg-settingsd
	install -D -m 755 sg-notifyd $(DESTDIR)$(PREFIX)/libexec/sg-ns/sg-notifyd
	install -D -m 644 libsgns.a $(DESTDIR)$(PREFIX)/lib/sg-ns/libsgns.a
	install -D -m 644 src/libsgns.h $(DESTDIR)$(PREFIX)/include/sg-ns/libsgns.h
	install -d $(DESTDIR)$(PREFIX)/share/sg-ns
	install -m 644 $(RECIPES) $(DESTDIR)$(PREFIX)/share/sg-ns/
	install -D -m 644 sg-ns.1 $(DESTDIR)$(PREFIX)/share/man/man1/sg-ns.1
	install -m 644 sg-9pfs.1 $(DESTDIR)$(PREFIX)/share/man/man1/sg-9pfs.1

clean:
	rm -f sg-ns sg-9pfs sg-clipd sg-settingsd sg-notifyd libsgns.a src/libsgns.o tests/libtest $(OBJ) tests/fusehello tests/p9serve

$(OBJ): Makefile debian/changelog

.PHONY: all check check-wine lint install clean
