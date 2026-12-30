/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * libsgns: the recipe statements of sg-ns, for a program that applies them to
 * ITSELF (a shell with bind and mount of its own). One meaning of the
 * statements, in one place: this is the launcher's own code (recipe.c, view.c),
 * not a second writing of it.
 *
 * No stable ABI: a static library, built from the sg-ns source of the same
 * upload. SGNS_LIB_VERSION changes when a signature does.
 *
 * Every function returns 0, or -1 with the reason as text in err (when err is
 * given). Nothing here ends the calling process or writes to its streams.
 * After an error the namespaces are as far as the statement got: a statement is
 * not undone.
 *
 * NOT THREAD-SAFE. The library keeps its error text and its way back from a
 * failure in static storage: call it from one thread at a time (a shell's main
 * thread), and not from a signal handler.
 *
 * What a FAILED statement leaves, and what the caller must then assume:
 *  - "hide PATH" or "ro PATH" that failed: PATH is NOT hidden, or NOT
 *    read-only. A caller that says the error and goes on runs what follows
 *    with the path as it was; if what follows relies on the path being hidden
 *    or read-only, the caller must stop instead. ("ro" has two steps: after a
 *    failure at the second, PATH is bound onto itself and still writable.)
 *  - "bind -b" or "bind -a" (a union) that failed: possibly a work directory
 *    of the overlay under the user's runtime directory.
 *  - "mount fuse" or "mount 9p" that failed: nothing. The descriptors got
 *    ready for it are closed and the file server that waited for the mount
 *    has ended (before 0.1.0-36 both stayed for the life of the caller).
 * None of these gives the caller or anyone else more than it had.
 */
#ifndef LIBSGNS_H
#define LIBSGNS_H

#include <stddef.h>

#define SGNS_LIB_VERSION 1

/* A user namespace of the caller's own (its uid mapped to itself), as a view
 * has. Once per process; a second call is an error. */
int sgns_own_userns(char *err, size_t errlen);

/* A mount namespace of the caller's own: a copy of the one it is in, in which
 * later mounts of the host still arrive and none of its own leave. */
int sgns_own_mountns(char *err, size_t errlen);

/* One recipe statement, as text, applied to the calling process:
 *   "bind -b /new /old", "mount 9p /run/x/sock /mnt/x aname=a", "hide /path",
 *   "ro /path", "mount tmpfs /path size=1m", "env NAME=value", ...
 * exactly as a line of a recipe (sg-ns(1), RECIPES): the same words, flags as
 * one word, $NAME from the environment, -q for "skip when the source is not
 * there". The caller must be able to mount (sgns_own_userns first, or be in a
 * view). */
int sgns_apply(const char *statement, char *err, size_t errlen);

#endif
