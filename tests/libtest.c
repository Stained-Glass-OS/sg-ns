/* SPDX-License-Identifier: GPL-2.0-or-later */
/* libtest STATEMENT... [-- COMMAND...]: a program of its own that links libsgns: a user and a mount namespace of
 * its own, each statement applied to itself, then the command run (or nothing). Says each error and goes on,
 * as a shell would. For tests/lib-gate.sh. */
#define _GNU_SOURCE
#include "libsgns.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* LIBTEST_LEFT=1: after each statement, what it left with this process: how many descriptors are open, and
 * how many other processes are copies of this one (a file server that waits for a mount is one until it
 * starts). */
static int entries(const char *dir)
{
    DIR *d = opendir(dir);
    int n = 0;

    while (d && readdir(d))
        n++;
    if (d)
        closedir(d);
    return n;
}

static int copies(void)
{
    char own[512], other[512], path[300];
    ssize_t len = readlink("/proc/self/exe", own, sizeof(own) - 1), l;
    struct dirent *de;
    DIR *d = opendir("/proc");
    int n = 0;

    own[len > 0 ? len : 0] = 0;
    while (d && (de = readdir(d))) {
        if (de->d_name[0] < '1' || de->d_name[0] > '9' || atoi(de->d_name) == (int)getpid())
            continue;
        snprintf(path, sizeof(path), "/proc/%s/exe", de->d_name);
        if ((l = readlink(path, other, sizeof(other) - 1)) > 0 && (other[l] = 0, !strcmp(own, other)))
            n++;
    }
    if (d)
        closedir(d);
    return n;
}

int main(int argc, char **argv)
{
    char err[512];
    int i, left = getenv("LIBTEST_LEFT") != NULL, fds = 0;

    if (sgns_own_userns(err, sizeof(err)) < 0) {
        printf("userns: %s\n", err);
        return 3;
    }
    if (sgns_own_mountns(err, sizeof(err)) < 0) {
        printf("mountns: %s\n", err);
        return 3;
    }
    if (left)
        fds = entries("/proc/self/fd");
    for (i = 1; i < argc && strcmp(argv[i], "--"); i++) {
        if (sgns_apply(argv[i], err, sizeof(err)) < 0)
            printf("error: %s\n", err);
        else
            printf("applied: %s\n", argv[i]);
        if (left) {
            struct timespec ts = { 0, 300 * 1000 * 1000 };

            nanosleep(&ts, NULL); /* (a server whose wait has ended needs a moment to go) */
            printf("left: %d descriptors more, %d waiting\n", entries("/proc/self/fd") - fds, copies());
        }
        fflush(stdout);
    }
    if (i + 1 < argc) {
        execvp(argv[i + 1], argv + i + 1);
        return 127;
    }
    return 0;
}
