/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sgns.h"

int sgns_verbose;

/* Where a message goes instead of standard error, and what a fatal error
 * does instead of ending the process: set by the library (libsgns.c), whose
 * caller is a program of its own and must get an error back. NULL: as the
 * launcher does it. A fatal hook does not return. */
void (*sgns_message_hook)(const char *msg);
void (*sgns_fatal_hook)(void);

static int hooked(const char *fmt, va_list ap)
{
    char msg[1024];

    if (!sgns_message_hook)
        return 0;
    vsnprintf(msg, sizeof(msg), fmt, ap);
    sgns_message_hook(msg);
    return 1;
}

void die(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    if (hooked(fmt, ap) && sgns_fatal_hook)
        sgns_fatal_hook();
    va_end(ap);
    fputs("sg-ns: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(125);
}

void warnx_(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    if (hooked(fmt, ap)) {
        va_end(ap);
        return;
    }
    va_end(ap);
    fputs("sg-ns: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);

    if (!p)
        die("out of memory");
    return p;
}

void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p)
        die("out of memory");
    return p;
}

char *xstrdup(const char *s)
{
    char *p = strdup(s);

    if (!p)
        die("out of memory");
    return p;
}

char *xasprintf(const char *fmt, ...)
{
    va_list ap;
    char *s;

    va_start(ap, fmt);
    if (vasprintf(&s, fmt, ap) < 0)
        die("out of memory");
    va_end(ap);
    return s;
}

int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;

    while (len) {
        ssize_t n = write(fd, p, len);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int read_all(int fd, void *buf, size_t len)
{
    char *p = buf;

    while (len) {
        ssize_t n = read(fd, p, len);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = ECONNRESET;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}
