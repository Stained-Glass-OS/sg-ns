/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Building a view: a mount namespace of our own (inside a user namespace of
 * our own when the caller may not make mount namespaces), then the recipe's
 * operations in order. Nothing here can show the caller a file they could not
 * already open: every source is looked up with the caller's own rights, and
 * the user namespace maps exactly one user and one group, the caller's, to
 * themselves.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "sgns.h"

static int write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    int rc;

    if (fd < 0)
        return -1;
    rc = write_all(fd, text, strlen(text));
    close(fd);
    return rc;
}

int sgns_userns_fd = -1;
int sgns_daemon_stderr = -1;

/* A user namespace in which the caller is who they were: one user, one group. */
int view_own_userns(void)
{
    uid_t uid = geteuid();
    gid_t gid = getegid();
    char map[64];

    if (unshare(CLONE_NEWUSER) < 0)
        return -1;
    /* Must be "deny" before an unprivileged process may write gid_map. The
     * caller's other groups stay in force for access checks. */
    if (write_file("/proc/self/setgroups", "deny") < 0 && errno != ENOENT && sgns_verbose)
        warnx_("setgroups: %s", strerror(errno));
    snprintf(map, sizeof(map), "%u %u 1", (unsigned)uid, (unsigned)uid);
    if (write_file("/proc/self/uid_map", map) < 0)
        return -1;
    snprintf(map, sizeof(map), "%u %u 1", (unsigned)gid, (unsigned)gid);
    if (write_file("/proc/self/gid_map", map) < 0)
        return -1;
    return 0;
}

/* The mount namespace, a slave of the one it was copied from: what is
 * mounted there later (a drive) appears here, nothing done here reaches
 * any other namespace. */
static int own_mountns(void)
{
    if (unshare(CLONE_NEWNS) < 0)
        return -1;
    return mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL);
}

static int in_child(int userns)
{
    pid_t pid = fork();
    int st;

    if (pid < 0)
        return 0;
    if (pid == 0)
        _exit((userns && view_own_userns() < 0) || own_mountns() < 0);
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            return 0;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int may_unshare_mounts(void)
{
    return in_child(0);
}

int view_possible(void)
{
    return in_child(0) || in_child(1);
}

static int plain_path(const char *s)
{
    return !strpbrk(s, ":,\\");
}

static int do_bind(const struct op *op)
{
    char *data = NULL;
    int rc;

    if (!op->before && !op->after)
        return mount(op->a, op->b, NULL, MS_BIND | MS_REC, NULL);

    /* A union directory is an overlay here. It is read at mount time: it
     * does not follow mounts below either directory, and files are created
     * (-c) in the 'new' directory only. */
    if (!plain_path(op->a) || !plain_path(op->b)) {
        errno = EINVAL;
        return -1;
    }
    if (op->create) {
        char *copy1 = xstrdup(op->a), *copy2 = xstrdup(op->a);
        char *work = xasprintf("%s/.sg-ns-work.%s", dirname(copy1), basename(copy2));

        if (mkdir(work, 0700) < 0 && errno != EEXIST) {
            free(copy1);
            free(copy2);
            free(work);
            return -1;
        }
        data = xasprintf("lowerdir=%s,upperdir=%s,workdir=%s,userxattr", op->b, op->a, work);
        free(copy1);
        free(copy2);
        free(work);
    } else if (op->before) {
        data = xasprintf("lowerdir=%s:%s", op->a, op->b);
    } else {
        data = xasprintf("lowerdir=%s:%s", op->b, op->a);
    }
    rc = mount("sg-ns", op->b, "overlay", op->create ? 0 : MS_RDONLY, data);
    free(data);
    return rc;
}

/* Is path the root of a mount (so its flags can be set as they are)? */
static int is_mount_point(const char *path)
{
    struct stat st, up;
    char *parent;
    int rc;

    if (!strcmp(path, "/"))
        return 1;
    if (lstat(path, &st) < 0 || !S_ISDIR(st.st_mode))
        return 0;
    parent = xasprintf("%s/..", path);
    rc = lstat(parent, &up);
    free(parent);
    return rc == 0 && (st.st_dev != up.st_dev || st.st_ino == up.st_ino);
}

static int set_readonly(const struct op *op, int readonly)
{
    struct mount_attr attr;

    /* A mount of its own first, unless it is one: "ro /" is the whole
     * view as it stands, and what is bound or mounted afterwards is new
     * and writable again only if "rw" says so. */
    if (!is_mount_point(op->a) && mount(op->a, op->a, NULL, MS_BIND | MS_REC, NULL) < 0)
        return -1;
    memset(&attr, 0, sizeof(attr));
    if (readonly)
        attr.attr_set = MOUNT_ATTR_RDONLY;
    else
        attr.attr_clr = MOUNT_ATTR_RDONLY;
    return mount_setattr(AT_FDCWD, op->a, AT_RECURSIVE, &attr, sizeof(attr));
}

/* The tmpfs mounts this recipe made: the only places it may make
 * directories and files in (nothing appears on a real file system). */
static dev_t made_tmpfs[64];
static int nmade_tmpfs;

static int in_made_tmpfs(dev_t dev)
{
    for (int i = 0; i < nmade_tmpfs; i++)
        if (made_tmpfs[i] == dev)
            return 1;
    return 0;
}

static int do_make(const struct op *op)
{
    char *path = xstrdup(op->a), *p;
    struct stat st;
    int rc = -1;

    if (lstat(path, &st) == 0) { /* there already */
        free(path);
        return 0;
    }
    /* component by component: each one made must lie in a tmpfs of ours */
    for (p = path + 1;; p++) {
        char c;

        if (*p && *p != '/')
            continue;
        c = *p;
        *p = 0;
        if (lstat(path, &st) < 0) {
            char *slash = strrchr(path, '/'), *parent;
            struct stat up;

            parent = slash == path ? xstrdup("/") : strndup(path, (size_t)(slash - path));
            if (!parent || lstat(parent, &up) < 0 || !S_ISDIR(up.st_mode) || !in_made_tmpfs(up.st_dev)) {
                free(parent);
                errno = EPERM;
                goto out;
            }
            free(parent);
            if (!c && op->kind == OP_TOUCH) {
                int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);

                if (fd < 0)
                    goto out;
                close(fd);
            } else if (mkdir(path, 0755) < 0) {
                goto out;
            }
        }
        if (!c)
            break;
        *p = c;
    }
    rc = 0;
out:
    free(path);
    return rc;
}

static int do_ro(const struct op *op)
{
    struct mount_attr attr;

    if (is_mount_point(op->a))
        return set_readonly(op, 1);
    if (mount(op->a, op->a, NULL, MS_BIND | MS_REC, NULL) < 0)
        return -1;
    memset(&attr, 0, sizeof(attr));
    attr.attr_set = MOUNT_ATTR_RDONLY;
    return mount_setattr(AT_FDCWD, op->a, AT_RECURSIVE, &attr, sizeof(attr));
}

static int do_hide(const struct op *op)
{
    struct stat st;

    if (lstat(op->a, &st) < 0)
        return errno == ENOENT ? 0 : -1;
    if (S_ISDIR(st.st_mode))
        return mount("sg-ns", op->a, "tmpfs", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC,
                     "mode=555,size=4k,nr_inodes=2");
    return mount("/dev/null", op->a, NULL, MS_BIND, NULL);
}

static int do_tmpfs(const struct op *op)
{
    struct stat st;
    char *data;
    int rc;

    if (stat(op->a, &st) < 0)
        return -1;
    if (op->opts)
        data = xstrdup(op->opts);
    else
        data = xasprintf("mode=%o", (unsigned)(st.st_mode & 07777));
    rc = mount("sg-ns", op->a, "tmpfs", MS_NOSUID | MS_NODEV, data);
    free(data);
    if (rc == 0 && nmade_tmpfs < 64 && stat(op->a, &st) == 0)
        made_tmpfs[nmade_tmpfs++] = st.st_dev;
    return rc;
}

/*
 * Until the server has told the kernel who owns the root directory, it
 * belongs to user 0 of the user namespace, who does not exist there, and the
 * kernel refuses every create, remove and rename in it. One stat asks the
 * server. It is done by a child with a time limit, so that a server that
 * never answers cannot hold up the start for ever.
 */
static void prime_root(const char *path)
{
    pid_t pid = fork();
    struct stat st;
    int status;

    if (pid < 0)
        return;
    if (pid == 0)
        _exit(stat(path, &st) < 0);
    for (int i = 0; i < 1000; i++) {
        struct timespec ts = { 0, 10 * 1000 * 1000 };

        if (waitpid(pid, &status, WNOHANG) != 0)
            return;
        nanosleep(&ts, NULL);
    }
    if (sgns_verbose)
        warnx_("%s: the file server does not answer", path);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
}

static int do_fuse(struct op *op)
{
    struct stat st;
    char *data;
    int rc;

    if (op->fuse_fd < 0) {
        errno = ENODEV;
        return -1;
    }
    if (stat(op->a, &st) < 0)
        return -1;
    data = xasprintf("fd=%d,rootmode=%o,user_id=%u,group_id=%u", op->fuse_fd,
                     (unsigned)(st.st_mode & S_IFMT), (unsigned)geteuid(), (unsigned)getegid());
    rc = mount("sg-ns", op->a, "fuse", MS_NOSUID | MS_NODEV, data);
    free(data);
    if (rc == 0 && write(op->go_fd, "g", 1) != 1)
        rc = -1;
    /* Ours is closed now: if the server does not start, nothing holds the
     * connection and every access fails at once instead of waiting. */
    close(op->fuse_fd);
    op->fuse_fd = -1;
    if (rc == 0)
        prime_root(op->a);
    return rc;
}

static int do_9p(const struct op *op)
{
    char *data = xasprintf("trans=unix%s%s", op->opts ? "," : "", op->opts ? op->opts : "");
    int rc = mount(op->a, op->b, "9p", MS_NOSUID | MS_NODEV, data);

    free(data);
    return rc;
}

/*
 * A file server is started before the mount namespace is made, so it is not
 * a member of the view it serves (it would keep that view alive for ever),
 * and it waits for the mount: reading /dev/fuse before that is an error.
 * It ends when the view's last process has gone: the kernel then closes its
 * connection.
 */
static int fuse_prepare(struct plan *p, struct op *op)
{
    int go[2];
    pid_t pid;
    int st;

    op->fuse_fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (op->fuse_fd < 0)
        return -1;
    if (pipe2(go, O_CLOEXEC) < 0) {
        close(op->fuse_fd);
        op->fuse_fd = -1;
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        close(go[0]);
        close(go[1]);
        close(op->fuse_fd);
        op->fuse_fd = -1;
        return -1;
    }
    if (pid == 0) {
        char c, fdname[32];
        int nul;

        if (fork() != 0)
            _exit(0);
        close(go[1]);
        for (size_t i = 0; i < p->n; i++) {
            if (&p->ops[i] == op)
                continue;
            if (p->ops[i].fuse_fd >= 0)
                close(p->ops[i].fuse_fd);
            if (p->ops[i].go_fd >= 0)
                close(p->ops[i].go_fd);
        }
        if (read(go[0], &c, 1) != 1)
            _exit(0);
        close(go[0]);
        fcntl(op->fuse_fd, F_SETFD, 0);
        if (sgns_daemon_stderr >= 0)
            dup2(sgns_daemon_stderr, 2);
        nul = open("/dev/null", O_RDONLY);
        if (nul >= 0)
            dup2(nul, 0);
        if (nul > 0)
            close(nul);
        if (chdir("/") < 0)
            _exit(126);
        snprintf(fdname, sizeof(fdname), "/dev/fd/%d", op->fuse_fd);
        for (char **v = op->argv; *v; v++)
            if (!strcmp(*v, "%f"))
                *v = fdname;
        execvp(op->argv[0], op->argv);
        fprintf(stderr, "sg-ns: %s: %s\n", op->argv[0], strerror(errno));
        _exit(127);
    }
    close(go[0]);
    op->go_fd = go[1];
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return 0;
}

static int enter_userns(void)
{
    /* Whoever may already make mount namespaces (root, or a process that
     * holds the right in its user namespace) needs no further user
     * namespace. Everyone else gets one: the session's when the session
     * server handed it out (programs in different user namespaces cannot
     * debug or read each other, and Wine's server must reach all its
     * clients), else one of their own. */
    int rc = 0;

    if (!may_unshare_mounts()) {
        if (sgns_userns_fd >= 0 && setns(sgns_userns_fd, CLONE_NEWUSER) < 0) {
            /* never silently: its programs and the session's other views'
             * cannot reach each other, Wine's server included */
            warnx_("the session's user namespace cannot be entered (%s): this view gets one of its own",
                   strerror(errno));
            rc = view_own_userns();
        } else if (sgns_userns_fd < 0) {
            if (view_socket_expected())
                warnx_("no session server answers: this view gets a user namespace of its own");
            rc = view_own_userns();
        }
    }
    if (sgns_userns_fd >= 0) {
        close(sgns_userns_fd);
        sgns_userns_fd = -1;
    }
    return rc;
}

int view_join_userns(void)
{
    int rc = 0;

    if (!may_unshare_mounts())
        rc = sgns_userns_fd < 0 ? -1 : setns(sgns_userns_fd, CLONE_NEWUSER);
    if (sgns_userns_fd >= 0) {
        close(sgns_userns_fd);
        sgns_userns_fd = -1;
    }
    return rc;
}

int view_in_initial_userns(void)
{
    char buf[64];
    unsigned long a, b, c;
    int fd = open("/proc/self/uid_map", O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0)
        return 1;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 1;
    buf[n] = 0;
    return sscanf(buf, "%lu %lu %lu", &a, &b, &c) == 3 && a == 0 && b == 0 && c == 4294967295UL;
}

int view_socket_expected(void)
{
    char *path = spawn_socket_path();
    struct stat st;
    int rc = path && lstat(path, &st) == 0;

    free(path);
    return rc;
}

int view_join(int mntfd)
{
    if (!may_unshare_mounts()) {
        if (sgns_userns_fd < 0 || setns(sgns_userns_fd, CLONE_NEWUSER) < 0)
            return -1;
    }
    if (sgns_userns_fd >= 0) {
        close(sgns_userns_fd);
        sgns_userns_fd = -1;
    }
    return setns(mntfd, CLONE_NEWNS);
}

/*
 * A view that exists, looked over again: a file server's mount that was
 * skipped when the view was built (-q, the server was not up yet), or whose
 * server has died since, is made now. Called in a process of its own, in
 * the session's namespace; it ends in the view. The view's programs see
 * the mount appear: they share the one mount namespace.
 *
 * As at the first build, a file server is started before this process
 * enters the view's mount namespace, so that it is not a member of the
 * view it serves. What a look inside needs is done by a child.
 */
#define FUSE_MAGIC 0x65735546
#define LOOK_MS 2000 /* a file server that says nothing for this long, asked what it is, is dead */
int view_has_late(const struct plan *p)
{
    for (size_t i = 0; i < p->n; i++)
        if (p->ops[i].kind == OP_FUSE)
            return 1;
    return 0;
}

int view_repair(struct plan *p, int mntfd)
{
    int look[2], st, todo = 0;
    char *state;
    pid_t pid;

    if (p->n == 0 || !view_has_late(p))
        return 0;
    if (!may_unshare_mounts()) {
        if (sgns_userns_fd < 0 || setns(sgns_userns_fd, CLONE_NEWUSER) < 0)
            return -1;
        close(sgns_userns_fd);
        sgns_userns_fd = -1;
    }
    state = xmalloc(p->n);
    memset(state, 0, p->n);
    if (pipe2(look, O_CLOEXEC) < 0)
        return -1;
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        close(look[0]);
#ifdef SGNS_TEST_LOOKER_SILENT /* gates only: a looker that ends without a word */
        _exit(1);
#endif
        if (setns(mntfd, CLONE_NEWNS) < 0)
            _exit(1);
        /* One byte per statement as it is known: a file server that is
         * alive but does not answer holds this child at its statement, and
         * the parent, which waits two seconds, knows which one. */
        for (size_t i = 0; i < p->n; i++) {
            struct statfs sf;
            char c = 'k';

            if (p->ops[i].kind == OP_FUSE) {
                if (statfs(p->ops[i].a, &sf) < 0)
                    c = errno == ENOTCONN ? 'd' : 'k'; /* dead; or a place that is not there: left */
                else if (sf.f_type != FUSE_MAGIC)
                    /* absent -- unless the recipe has since put something
                     * else there (a mount point of another kind): left */
                    c = is_mount_point(p->ops[i].a) ? 'k' : 'a';
            }
            if (write(look[1], &c, 1) != 1)
                _exit(1);
        }
        _exit(0);
    }
    close(look[1]);
    {
        struct timespec t0, t1;
        size_t got = 0;
        int timed_out = 0;

        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (got < p->n) {
            struct pollfd pf = { look[0], POLLIN, 0 };
            long left;
            ssize_t n;

            clock_gettime(CLOCK_MONOTONIC, &t1);
            left = LOOK_MS - ((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
            if (left <= 0 || poll(&pf, 1, (int)left) <= 0) {
                timed_out = 1;
                break;
            }
            n = read(look[0], state + got, p->n - got);
            if (n <= 0)
                break; /* the looker ended without a word: nothing is known */
            got += (size_t)n;
            clock_gettime(CLOCK_MONOTONIC, &t0); /* the limit is per statement */
        }
        /* The statement it stopped at when its time ran out: a server that
         * does not answer is a dead one. A looker that ended by itself
         * without saying (it could not enter the view, it was killed) has
         * told nothing: a mount is taken for dead only on the time limit
         * or on the file system's own word, never for want of a word.
         * What comes after is left for the next look. */
        if (timed_out && got < p->n && p->ops[got].kind == OP_FUSE)
            state[got++] = 'd';
        while (got < p->n)
            state[got++] = 'k';
    }
    close(look[0]);
    /* The looker is told to end and is not waited for: one that hangs where
     * no signal reaches it must not hold this start past its limit. It is
     * this process's child and is collected by whoever inherits it when
     * this process ends, which is at once. */
    kill(pid, SIGKILL);
    (void)waitpid(pid, &st, WNOHANG);
    for (size_t i = 0; i < p->n; i++) {
        struct op *op = &p->ops[i];

        if (state[i] == 'k')
            continue;
        if ((op->b && access(op->b, F_OK) < 0) || fuse_prepare(p, op) < 0) {
            state[i] = 'k'; /* its server is (still) not there */
            continue;
        }
        todo++;
    }
    if (!todo) {
        free(state);
        return 0;
    }
    if (setns(mntfd, CLONE_NEWNS) < 0)
        return -1;
    for (size_t i = 0; i < p->n; i++) {
        struct op *op = &p->ops[i];

        if (state[i] == 'k')
            continue;
        /* a dead server's mount is in the way: taken off in this view's
         * namespace (lazily if a program still holds a file of it) */
        if (state[i] == 'd' && umount2(op->a, 0) < 0 && umount2(op->a, MNT_DETACH) < 0)
            continue;
        if (do_fuse(op) < 0)
            warnx_("%s:%d: %s: %s", op->src->file, op->src->no, op->src->text, strerror(errno));
        else if (sgns_verbose)
            warnx_("%s:%d: %s: mounted now", op->src->file, op->src->no, op->src->text);
    }
    free(state);
    return 0;
}

int view_build(struct plan *p, int joined)
{
    if (p->mounts == 0)
        return 0;
    if (!joined && enter_userns() < 0) {
        warnx_("cannot make a user namespace: %s", strerror(errno));
        return -1;
    }
    for (size_t i = 0; i < p->n; i++) {
        struct op *op = &p->ops[i];

        if (op->kind != OP_FUSE)
            continue;
        /* A 9P server that is not there is a statement that fails, not a
         * mount that answers every access with an error. */
        if (op->b && access(op->b, F_OK) < 0) {
            if (!op->optional || sgns_verbose)
                warnx_("%s:%d: %s: %s%s", op->src->file, op->src->no, op->src->text,
                       strerror(errno), op->optional ? " (skipped)" : "");
            if (!op->optional)
                return -1;
            op->skip = 1;
            continue;
        }
        if (fuse_prepare(p, op) < 0 && !op->optional) {
            warnx_("%s:%d: %s: %s", op->src->file, op->src->no, op->src->text, strerror(errno));
            return -1;
        }
    }
    if (own_mountns() < 0) {
        warnx_("cannot make a mount namespace: %s", strerror(errno));
        return -1;
    }
    for (size_t i = 0; i < p->n; i++) {
        struct op *op = &p->ops[i];
        int rc = -1;

        if (op->skip)
            continue;
        switch (op->kind) {
        case OP_BIND:
            rc = do_bind(op);
            break;
        case OP_RO:
            rc = do_ro(op);
            break;
        case OP_HIDE:
            rc = do_hide(op);
            break;
        case OP_TMPFS:
            rc = do_tmpfs(op);
            break;
        case OP_FUSE:
            rc = do_fuse(op);
            break;
        case OP_9P:
            rc = do_9p(op);
            break;
        case OP_MKDIR:
        case OP_TOUCH:
            rc = do_make(op);
            break;
        case OP_RW:
            rc = set_readonly(op, 0);
            break;
        }
        if (rc < 0) {
            if (!op->optional || sgns_verbose)
                warnx_("%s:%d: %s: %s%s", op->src->file, op->src->no, op->src->text,
                       strerror(errno), op->optional ? " (skipped)" : "");
            if (!op->optional) {
                /* What was got ready for this statement and the ones after it is let go: the
                 * descriptors closed here, and with them each file server that waits for its mount
                 * ends (its read of the "go" pipe ends; it was made nobody's child, so nothing is
                 * left to reap). A caller that goes on living (libsgns) keeps nothing of them. */
                int keep = errno;

                for (size_t j = i; j < p->n; j++) {
                    if (p->ops[j].fuse_fd >= 0)
                        close(p->ops[j].fuse_fd);
                    if (p->ops[j].go_fd >= 0)
                        close(p->ops[j].go_fd);
                    p->ops[j].fuse_fd = p->ops[j].go_fd = -1;
                }
                errno = keep;
                return -1;
            }
        }
        if (op->fuse_fd >= 0)
            close(op->fuse_fd);
        if (op->go_fd >= 0)
            close(op->go_fd);
        op->fuse_fd = op->go_fd = -1;
    }
    return 0;
}
