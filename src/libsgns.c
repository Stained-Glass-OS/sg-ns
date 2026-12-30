/* SPDX-License-Identifier: GPL-2.0-or-later */
/* libsgns: see libsgns.h. A thin door to recipe.c and view.c. */
#define _GNU_SOURCE
#include "libsgns.h"
#include "sgns.h"
#include <errno.h>
#include <sched.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>

/* what the launcher's main.c defines; a library's caller has no options */
int sgns_dry, sgns_past_view, sgns_must_join;

/* (view.c asks where the session's server would listen, for the launcher's own use: a library's caller has none) */
char *spawn_socket_path(void)
{
    return NULL;
}

static char *lib_err;
static size_t lib_errlen;
static jmp_buf lib_jmp;

static void lib_message(const char *msg)
{
    if (lib_err && lib_errlen)
        snprintf(lib_err, lib_errlen, "%s", msg); /* the last one said is the reason */
}

static void lib_fatal(void)
{
    longjmp(lib_jmp, 1);
}

static void lib_begin(char *err, size_t errlen)
{
    lib_err = err;
    lib_errlen = errlen;
    if (err && errlen)
        err[0] = 0;
    sgns_message_hook = lib_message;
    sgns_fatal_hook = lib_fatal;
}

static int lib_end(int rc)
{
    if (rc < 0 && lib_err && lib_errlen && !lib_err[0])
        snprintf(lib_err, lib_errlen, "%s", strerror(errno));
    sgns_message_hook = NULL;
    sgns_fatal_hook = NULL;
    return rc < 0 ? -1 : 0;
}

int sgns_own_userns(char *err, size_t errlen)
{
    int rc;

    lib_begin(err, errlen);
    if (setjmp(lib_jmp))
        return lib_end(-1);
    rc = view_own_userns();
    return lib_end(rc);
}

int sgns_own_mountns(char *err, size_t errlen)
{
    int rc;

    lib_begin(err, errlen);
    if (setjmp(lib_jmp))
        return lib_end(-1);
    rc = unshare(CLONE_NEWNS);
    if (rc == 0)
        rc = mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL);
    return lib_end(rc);
}

int sgns_apply(const char *statement, char *err, size_t errlen)
{
    struct recipe r;
    struct plan p;
    int rc;

    lib_begin(err, errlen);
    if (setjmp(lib_jmp))
        return lib_end(-1);
    memset(&r, 0, sizeof(r));
    memset(&p, 0, sizeof(p));
    recipe_add_line(&r, "(statement)", 1, statement);
    rc = recipe_eval(&r, &p);
    if (rc == 0)
        rc = view_build(&p, 1); /* in the namespaces the caller has: no user namespace is made here */
    return lib_end(rc);
}
