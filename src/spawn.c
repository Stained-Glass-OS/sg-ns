/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The session's server: views that are shared, and starts from one view
 * into another.
 *
 * "sg-ns -s" is run once per session, by the session's user, in the
 * session's own namespace. It keeps:
 *
 *  - one user namespace for the session, which every view joins (programs
 *    in different user namespaces cannot trace or read each other);
 *  - one mount namespace per view (per recipe as evaluated), built the
 *    first time the view is asked for and joined by every later start, so
 *    a view's file servers exist once and its programs share one namespace
 *    as a Plan 9 process group does. The namespaces are held by descriptor
 *    and go away with the server and their last program.
 *
 * A process cannot leave its user namespace, so from inside a view the way
 * to another view is to ask: the client hands over recipe, command,
 * environment, working directory and standard streams; the server starts
 * the command from its own namespace; the client stays, passes signals on
 * and ends with the command's status.
 *
 * The server only serves its own user (SO_PEERCRED), and starts programs as
 * that user with that user's rights: nothing is gained by asking it.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "sgns.h"

#ifndef SO_PEERPIDFD
#define SO_PEERPIDFD 77
#endif

extern char **environ;

struct hello {
    char proto[8];
    uint64_t userns;
};

struct request {
    uint32_t len;  /* bytes of strings that follow */
    uint32_t kind; /* 'V': the shared namespace of a view; 'S': start a command */
    uint32_t nlines, nextra, argc, envc;
    uint32_t mask;
    uint32_t nfds; /* 'S': descriptors above 2 that follow, their numbers at the end of the strings */
};

static const char *socket_override;

uint64_t userns_id(void)
{
    struct stat st;

    if (stat("/proc/self/ns/user", &st) < 0)
        return 0;
    return (uint64_t)st.st_ino;
}

char *spawn_socket_path(void)
{
    const char *s = getenv("SG_NS_SOCKET"), *run = getenv("XDG_RUNTIME_DIR");

    if (socket_override)
        return xstrdup(socket_override);
    if (s && *s == '/')
        return xstrdup(s);
    if (run && *run == '/')
        return xasprintf("%s/sg-ns/spawn", run);
    return NULL;
}

static int unix_addr(struct sockaddr_un *sa, const char *path)
{
    memset(sa, 0, sizeof(*sa));
    sa->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa->sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(sa->sun_path, path);
    return 0;
}

#define MAXPASS 32 /* descriptors in one message */
#define MAXEXTRA 224 /* descriptors above 2 handed over with a start */

/* One message, with up to MAXPASS descriptors. */
static int send_fds_fl(int s, const void *buf, size_t len, const int *fds, int nfds, int flags)
{
    union {
        struct cmsghdr h;
        char space[CMSG_SPACE(MAXPASS * sizeof(int))];
    } ctl;
    struct msghdr msg;
    struct iovec iov;

    memset(&msg, 0, sizeof(msg));
    memset(&ctl, 0, sizeof(ctl));
    iov.iov_base = (void *)(uintptr_t)buf;
    iov.iov_len = len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (nfds > 0) {
        struct cmsghdr *c;

        msg.msg_control = ctl.space;
        msg.msg_controllen = CMSG_SPACE((size_t)nfds * sizeof(int));
        c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN((size_t)nfds * sizeof(int));
        memcpy(CMSG_DATA(c), fds, (size_t)nfds * sizeof(int));
    }
    return sendmsg(s, &msg, MSG_NOSIGNAL | flags) == (ssize_t)len ? 0 : -1;
}

static int send_fds(int s, const void *buf, size_t len, const int *fds, int nfds)
{
    return send_fds_fl(s, buf, len, fds, nfds, 0);
}

/* Returns the number of descriptors received, -1 when the message is short. */
static int recv_fds(int s, void *buf, size_t len, int *fds, int maxfds)
{
    union {
        struct cmsghdr h;
        char space[CMSG_SPACE(MAXPASS * sizeof(int))];
    } ctl;
    struct msghdr msg;
    struct iovec iov;
    ssize_t n;
    int got = 0;

    memset(&msg, 0, sizeof(msg));
    memset(&ctl, 0, sizeof(ctl));
    iov.iov_base = buf;
    iov.iov_len = len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctl.space;
    msg.msg_controllen = sizeof(ctl.space);
    do
        n = recvmsg(s, &msg, MSG_CMSG_CLOEXEC | MSG_WAITALL);
    while (n < 0 && errno == EINTR);
    if (n < 0)
        return -1; /* nothing was received: the control buffer says nothing */
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            int all = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));

            for (int i = 0; i < all; i++) {
                int fd;

                memcpy(&fd, CMSG_DATA(c) + (size_t)i * sizeof(int), sizeof(int));
                if (got < maxfds)
                    fds[got++] = fd;
                else
                    close(fd);
            }
        }
    }
    if (n != (ssize_t)len) {
        while (got > 0)
            close(fds[--got]);
        return -1;
    }
    return got;
}

/* ---- client ---- */

struct buf {
    char *s;
    size_t len;
};

static void put(struct buf *b, const char *s)
{
    size_t n = strlen(s) + 1;

    b->s = xrealloc(b->s, b->len + n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
}

static uint32_t put_lines(struct buf *b, const struct recipe *r)
{
    char num[16];

    for (size_t i = 0; r && i < r->n; i++) {
        snprintf(num, sizeof(num), "%d", r->lines[i].no);
        put(b, r->lines[i].file);
        put(b, num);
        put(b, r->lines[i].text);
    }
    return r ? (uint32_t)r->n : 0;
}

#define RQ_REFRESH 0x20000u /* in mask ('V'): look over the view's file-server mounts now */
#define RQ_MUST_JOIN 0x40000u /* in mask ('S'): -u, a view without mounts still joins the session's user namespace */
#define RQ_TTY 0x80000u /* in mask ('S'): stream 0 is a terminal made for this command: take it as the controlling terminal */
#define RQ_OR_HERE 0x10000u /* in mask: tell me ('F') when the command could not be started in the view */

/* Returns -1, with nothing sent, when the caller has more open descriptors
 * than can be handed over (the command would lose some without a word). */
/* ---- the terminal of a command started through the server ----
 *
 * The command is the server's child, in a session of its own: it cannot have
 * the caller's terminal as its controlling terminal (a terminal belongs to
 * one session, and another can take it only with privilege). So when the
 * caller's standard input is a terminal the client makes a pseudo-terminal,
 * gives its far end to the command (which takes it as controlling terminal:
 * job control, /dev/tty, the window's size all work there), puts its own
 * terminal in raw mode and carries the bytes both ways. Keys that mean a
 * signal (Ctrl-C, Ctrl-Z) are bytes here and become signals at the far
 * end, in the command's own foreground group. As ssh and tmux do.
 * SG_NS_TTY=0 switches it off (the command then has no terminal, as before).
 */
static int relay_master = -1, relay_slave = -1;
static struct termios relay_saved;
static int relay_raw;

static void relay_restore(void)
{
    if (relay_raw) {
        tcsetattr(0, TCSADRAIN, &relay_saved);
        relay_raw = 0;
    }
}

static void relay_enter_raw(void)
{
    struct termios raw = relay_saved;

    cfmakeraw(&raw);
    if (tcsetattr(0, TCSADRAIN, &raw) == 0)
        relay_raw = 1;
}

static void relay_size(void)
{
    struct winsize ws;

    if (ioctl(0, TIOCGWINSZ, &ws) == 0)
        ioctl(relay_master, TIOCSWINSZ, &ws);
}

static int relay_open(void)
{
    const char *off = getenv("SG_NS_TTY");
    char name[64];

    if ((off && !strcmp(off, "0")) || !isatty(0) || tcgetattr(0, &relay_saved) < 0)
        return 0;
    relay_master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (relay_master < 0 || grantpt(relay_master) < 0 || unlockpt(relay_master) < 0 ||
        ptsname_r(relay_master, name, sizeof(name)) != 0 ||
        (relay_slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) {
        if (relay_master >= 0)
            close(relay_master);
        relay_master = relay_slave = -1;
        return 0;
    }
    tcsetattr(relay_slave, TCSANOW, &relay_saved); /* the far end starts as the caller's terminal is */
    relay_size();
    return 1;
}

static int send_request(int s, uint32_t kind, const char *view, const struct recipe *base,
                        const struct recipe *extra, char **argv, uint32_t flags)
{
    struct request rq;
    struct buf b = { NULL, 0 };
    int fds[3] = { 0, 1, 2 };
    int xfds[MAXEXTRA], nx = 0;

    for (int i = 0; i < 3; i++)
        if (relay_slave >= 0 && isatty(i))
            fds[i] = relay_slave; /* (a stream that was sent elsewhere stays where it was sent) */
    char *cwd = getcwd(NULL, 0);

    memset(&rq, 0, sizeof(rq));
    rq.kind = kind;
    put(&b, view);
    put(&b, cwd ? cwd : "/");
    free(cwd);
    rq.nlines = put_lines(&b, base);
    rq.nextra = put_lines(&b, extra);
    for (char **v = argv; v && *v; v++, rq.argc++)
        put(&b, *v);
    for (char **v = environ; *v; v++, rq.envc++)
        put(&b, *v);
    /* What the command would have inherited besides its standard streams:
     * every open descriptor not marked close-on-exec (a pipe a Windows
     * program handed its Linux child, a lock file a script holds). */
    if (kind == 'S') {
        DIR *d = opendir("/proc/self/fd");
        struct dirent *e;

        while (d && (e = readdir(d))) {
            int fd = atoi(e->d_name), fl;

            if (e->d_name[0] == '.' || fd <= 2 || fd == s || fd == dirfd(d))
                continue;
            fl = fcntl(fd, F_GETFD);
            if (fl < 0 || (fl & FD_CLOEXEC))
                continue;
            if (nx == MAXEXTRA) {
                closedir(d);
                free(b.s);
                warnx_("more than %d open descriptors to hand over: not started through the session's server",
                       MAXEXTRA);
                return -1;
            }
            xfds[nx++] = fd;
            put(&b, e->d_name);
        }
        if (d)
            closedir(d);
        rq.nfds = (uint32_t)nx;
    }
    if (b.len > SGNS_MAX_REQUEST)
        die("request too large for the session server");
    rq.len = (uint32_t)b.len;
    rq.mask = (uint32_t)umask(0);
    umask((mode_t)rq.mask);
    rq.mask |= flags;
    if (send_fds(s, &rq, sizeof(rq), fds, 3) < 0 || write_all(s, b.s, b.len) < 0)
        die("session server: %s", strerror(errno));
    for (int i = 0; i < nx; i += MAXPASS)
        if (send_fds(s, "F", 1, xfds + i, nx - i < MAXPASS ? nx - i : MAXPASS) < 0)
            die("session server: %s", strerror(errno));
    free(b.s);
    return 0;
}

/* A uid that is not mapped in this user namespace reads as the overflow id,
 * and so does every foreign peer: "the same uid" would mean nothing. Told
 * by the map, not by the number: the overflow id is also a real account's
 * (nobody, 65534), which is mapped wherever it is real. */
static int uid_unmapped(void)
{
    char buf[4096], *line, *save = NULL;
    unsigned long me = (unsigned long)geteuid();
    int fd = open("/proc/self/uid_map", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);

    if (fd >= 0)
        close(fd);
    if (fd < 0 || n < 0)
        return 0; /* no /proc: nothing says so */
    buf[n] = 0;   /* (an empty map: nobody is mapped) */
    for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        unsigned long inside, outside, count;

        if (sscanf(line, "%lu %lu %lu", &inside, &outside, &count) == 3 && me >= inside && me - inside < count)
            return 0;
    }
    return 1;
}

int server_open(int *in_base)
{
    char *path = spawn_socket_path();
    struct sockaddr_un sa;
    struct hello hi;
    struct timeval tv = { 5, 0 };
    struct ucred cr;
    socklen_t crlen = sizeof(cr);
    int nsfd = -1, s;

    if (!path || unix_addr(&sa, path) < 0) {
        free(path);
        return -1;
    }
    free(path);
    s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        return -1;
    /* Only a server of our own: anyone else would get our streams, our
     * environment and a command to run as themselves. */
    if (uid_unmapped())
        goto none;
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        if (errno != ENOENT && errno != ENOTDIR)
            warnx_("the session server's socket is there but nobody answers (%s)", strerror(errno));
        goto none;
    }
    if (getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) < 0 || cr.uid != geteuid())
        goto none;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (recv_fds(s, &hi, sizeof(hi), &nsfd, 1) < 0 ||
        memcmp(hi.proto, SGNS_PROTO, sizeof(SGNS_PROTO))) {
        warnx_("the session server does not answer (refused, or stalled)");
        goto none;
    }
    tv.tv_sec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    /* Where the server is, a view is entered directly, in the session's
     * user namespace. */
    *in_base = hi.userns == userns_id();
    if (*in_base)
        sgns_userns_fd = nsfd;
    else if (nsfd >= 0)
        close(nsfd);
    return s;
none:
    if (nsfd >= 0)
        close(nsfd);
    close(s);
    return -1;
}

int server_view(int s, const char *view, const struct recipe *base)
{
    int32_t status;
    int fd = -1;

    send_request(s, 'V', view, base, NULL, NULL, 0);
    if (recv_fds(s, &status, sizeof(status), &fd, 1) < 0)
        die("the session server went away");
    close(s);
    if (status != 0 || fd < 0)
        exit(125); /* the server's builder said why, on our stderr */
    return fd;
}

int server_refresh(int s, const char *view, const struct recipe *base)
{
    int32_t status;
    int fd = -1;

    send_request(s, 'V', view, base, NULL, NULL, RQ_REFRESH);
    if (recv_fds(s, &status, sizeof(status), &fd, 1) < 0)
        die("the session server went away");
    close(s);
    if (fd >= 0)
        close(fd);
    return status == 0 ? 0 : -1;
}

void server_spawn(int s, const char *view, const struct recipe *base, const struct recipe *extra,
                  char **argv, int or_here)
{
    sigset_t set, old;
    int sfd, tty = relay_open(), done = 0, status = 0;

    if (send_request(s, 'S', view, base, extra, argv, (or_here ? RQ_OR_HERE : 0) | (sgns_must_join ? RQ_MUST_JOIN : 0) | (tty ? RQ_TTY : 0)) < 0) {
        if (or_here)
            return;
        exit(125);
    }
    if (tty) {
        close(relay_slave); /* the command's now; when it and its children are gone the near end says so */
        relay_slave = -1;
        atexit(relay_restore);
        relay_enter_raw();
    }
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGHUP);
    sigaddset(&set, SIGQUIT);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    if (tty)
        sigaddset(&set, SIGWINCH);
    sigprocmask(SIG_BLOCK, &set, &old);
    signal(SIGPIPE, SIG_IGN);
    sfd = signalfd(-1, &set, SFD_CLOEXEC);
    if (sfd < 0)
        die("signalfd: %s", strerror(errno));
    for (;;) {
        struct pollfd pf[4] = { { done ? -1 : s, POLLIN, 0 }, { sfd, POLLIN, 0 },
                                { tty ? relay_master : -1, POLLIN, 0 }, { tty && !done ? 0 : -1, POLLIN, 0 } };
        int n = poll(pf, 4, done ? 200 : -1);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            die("poll: %s", strerror(errno));
        }
        if (done && (n == 0 || !tty))
            break; /* the command is gone and nothing more comes from its terminal */
        if (pf[1].revents & POLLIN) {
            struct signalfd_siginfo si;

            if (read(sfd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
                unsigned char m[2] = { 'S', (unsigned char)si.ssi_signo };

                if (si.ssi_signo == SIGWINCH)
                    relay_size(); /* the window changed: the far end is told, and tells the command */
                else if (!done && write_all(s, m, 2) < 0)
                    exit(125);
            }
        }
        if (pf[2].revents & (POLLIN | POLLHUP | POLLERR)) { /* what the command writes */
            char buf[4096];
            ssize_t got = read(relay_master, buf, sizeof(buf));

            if (got > 0) {
                (void)write_all(1, buf, (size_t)got);
            } else if (got == 0 || (errno != EINTR && errno != EAGAIN)) {
                close(relay_master); /* everything that had the terminal is gone */
                relay_master = -1;
                tty = 0;
                if (done)
                    break;
            }
        }
        if (pf[3].revents & (POLLIN | POLLHUP | POLLERR)) { /* what is typed */
            char buf[1024];
            ssize_t got = read(0, buf, sizeof(buf));

            if (got > 0 && relay_master >= 0)
                (void)write_all(relay_master, buf, (size_t)got);
            else if (got <= 0 && errno != EINTR)
                pf[3].fd = -1;
        }
        if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char t;
            int32_t st;

            if (read_all(s, &t, 1) == 0 && t == 'F' && or_here) {
                /* nothing was started: the caller runs it where it is */
                relay_restore();
                if (relay_master >= 0)
                    close(relay_master);
                relay_master = -1;
                close(sfd);
                close(s);
                signal(SIGPIPE, SIG_DFL);
                sigprocmask(SIG_SETMASK, &old, NULL);
                return;
            }
            if (t == 'Z') {
                /* The command stopped (Ctrl-Z at its terminal): so does this
                 * client, with its own terminal as it was, and the caller's
                 * shell has its prompt. Continued, both go on. */
                unsigned char m[2] = { 'S', SIGCONT };

                relay_restore();
                raise(SIGSTOP);
                relay_enter_raw();
                relay_size();
                if (write_all(s, m, 2) < 0)
                    exit(125);
                continue;
            }
            if (t != 'X' || read_all(s, &st, sizeof(st)) < 0) {
                relay_restore();
                die("the session server went away");
            }
            status = st;
            done = 1;
            if (!tty)
                break;
        }
    }
    relay_restore();
    if (WIFEXITED(status))
        exit(WEXITSTATUS(status));
    exit(128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0));
}

/* ---- server ---- */

static volatile sig_atomic_t stop;
static int session_userns = -1;
static char *own_socket;
static int lockfd = -1; /* the server's alone: closed in every child */

static void on_stop(int sig)
{
    (void)sig;
    stop = 1;
}

static char *next(char **p, char *end)
{
    char *s = *p, *z;

    if (s >= end || !(z = memchr(s, 0, (size_t)(end - s))))
        return NULL;
    *p = z + 1;
    return s;
}

/* A request as it came: everything points into data. */
struct incoming {
    struct request rq;
    int fds[3];
    char *data, *view, *cwd;
    struct recipe base, extra;
    char **argv, **envv;
    int xnum[MAXEXTRA], xfd[MAXEXTRA]; /* descriptors above 2: their numbers, and what arrived */
};

static int get_lines(struct recipe *r, uint32_t n, char **p, char *end)
{
    for (uint32_t i = 0; i < n; i++) {
        char *file = next(p, end), *no = next(p, end), *text = next(p, end);

        if (!text)
            return -1;
        recipe_add_line(r, file, atoi(no), text);
    }
    return 0;
}

static int receive(int s, struct incoming *in)
{
    char *p, *end;

    memset(in, 0, sizeof(*in));
    if (recv_fds(s, &in->rq, sizeof(in->rq), in->fds, 3) != 3)
        return -1; /* also: the client only wanted to know where we are */
    if (in->rq.len == 0 || in->rq.len > SGNS_MAX_REQUEST || in->rq.argc > in->rq.len ||
        in->rq.envc > in->rq.len)
        return -1;
    in->data = xmalloc(in->rq.len);
    if (read_all(s, in->data, in->rq.len) < 0)
        return -1;
    p = in->data;
    end = in->data + in->rq.len;
    in->view = next(&p, end);
    in->cwd = next(&p, end);
    if (!in->view || !in->cwd || get_lines(&in->base, in->rq.nlines, &p, end) < 0 ||
        get_lines(&in->extra, in->rq.nextra, &p, end) < 0)
        return -1;
    in->argv = xmalloc(((size_t)in->rq.argc + 1) * sizeof(char *));
    for (uint32_t i = 0; i < in->rq.argc; i++)
        if (!(in->argv[i] = next(&p, end)))
            return -1;
    in->argv[in->rq.argc] = NULL;
    in->envv = xmalloc(((size_t)in->rq.envc + 1) * sizeof(char *));
    for (uint32_t i = 0; i < in->rq.envc; i++)
        if (!(in->envv[i] = next(&p, end)))
            return -1;
    in->envv[in->rq.envc] = NULL;
    if (in->rq.nfds > MAXEXTRA)
        return -1;
    for (uint32_t i = 0; i < in->rq.nfds; i++) {
        char *num = next(&p, end);

        if (!num || (in->xnum[i] = atoi(num)) <= 2)
            return -1;
        in->xfd[i] = -1;
    }
    return 0;
}

/* The client's environment, streams (stderr only for a builder) and umask. */
static void become_client(const struct incoming *in, int all_streams)
{
    signal(SIGPIPE, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);
    for (int i = all_streams ? 0 : 2; i < 3; i++)
        if (dup2(in->fds[i], i) < 0)
            _exit(125);
    clearenv();
    for (uint32_t i = 0; i < in->rq.envc; i++)
        if (strchr(in->envv[i], '='))
            putenv(in->envv[i]);
    umask((mode_t)(in->rq.mask & 0777));
}

/* ---- shared views ---- */

struct shared {
    char *key;
    size_t keylen;
    int mntfd;
    time_t looked; /* when its file-server mounts were last looked over */
    int repairing; /* a connection's child is looking it over now: never two at once */
};

static struct shared *views;
static size_t nviews;

/* What a plan does, as bytes: two starts share a namespace when this is equal. */
static char *plan_key(const struct plan *p, size_t *len)
{
    struct buf b = { NULL, 0 };
    char num[32];

    for (size_t i = 0; i < p->n; i++) {
        const struct op *op = &p->ops[i];

        snprintf(num, sizeof(num), "%d%d%d%d%d", (int)op->kind, op->before, op->after, op->create,
                 op->optional);
        put(&b, num);
        put(&b, op->a ? op->a : "");
        put(&b, op->b ? op->b : "");
        put(&b, op->opts ? op->opts : "");
        for (char **v = op->argv; v && *v; v++)
            put(&b, *v);
        put(&b, "\x1e");
    }
    *len = b.len;
    return b.s ? b.s : xstrdup("");
}

/* ---- starts from other views ---- */

static int not_started_fd = -1;
static pid_t not_started_pid;

static void say_not_started(void)
{
    /* not in a helper this process forked on its way (they exit too) */
    if (!sgns_past_view && not_started_fd >= 0 && getpid() == not_started_pid)
        (void)!write(not_started_fd, "f", 1);
}

/* A command with a terminal made for it (the client's relay). This process
 * becomes the leader of a new session whose controlling terminal that is,
 * and stays as the job's parent; the command runs in a child, in a process
 * group of its own that has the terminal's foreground. (A session leader's
 * own group cannot be stopped from the keyboard: it is an orphaned group, and
 * the stop signals are dropped for those. So the command must not be the
 * leader, exactly as a program is not its shell.) When the job stops, this
 * process stops itself, which is what the server sees and tells the client;
 * continued, it gives the job the terminal again and continues it. Signals
 * the client sends on are passed to the job. Returns only in the child. */
static pid_t tty_job_pid;

static void tty_job_signal(int sig)
{
    if (tty_job_pid > 0)
        kill(-tty_job_pid, sig);
}

static void tty_job(int tty, int started_fd)
{
    static const int pass[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2 };
    int st;

    setsid();
    ioctl(tty, TIOCSCTTY, 0);
    tty_job_pid = fork();
    if (tty_job_pid < 0)
        _exit(125);
    if (tty_job_pid == 0) {
        setpgid(0, 0);
        signal(SIGTTOU, SIG_IGN);
        tcsetpgrp(tty, getpgrp());
        /* A program at a terminal starts with the keyboard's signals as they
         * are by default, whatever the server was started with (a server
         * started by something that ignores them would hand that on, and
         * Ctrl-Z or Ctrl-C would do nothing). */
        signal(SIGTTOU, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        return;
    }
    setpgid(tty_job_pid, tty_job_pid); /* (both sides set it: whoever runs first) */
    close(started_fd);
    signal(SIGTTOU, SIG_IGN);
    for (size_t i = 0; i < sizeof(pass) / sizeof(pass[0]); i++)
        signal(pass[i], tty_job_signal);
    for (;;) {
        pid_t w = waitpid(tty_job_pid, &st, WUNTRACED);

        if (w < 0 && errno == EINTR)
            continue;
        if (w < 0)
            _exit(125);
        if (WIFSTOPPED(st)) {
            raise(SIGSTOP); /* seen by the server; the client stops too */
            tcsetpgrp(tty, tty_job_pid);
            kill(-tty_job_pid, SIGCONT);
            continue;
        }
        if (WIFSIGNALED(st)) {
            signal(WTERMSIG(st), SIG_DFL);
            raise(WTERMSIG(st));
            _exit(128 + WTERMSIG(st));
        }
        _exit(WEXITSTATUS(st));
    }
}

static void serve_spawn(int s, struct incoming *in)
{
    pid_t pid;
    int pidfd, st = 0, started[2];
    int32_t st32;
    char flag = 0;

    /* the descriptors above 2, as the client sent them */
    for (uint32_t got = 0; got < in->rq.nfds;) {
        char f;
        int n = recv_fds(s, &f, 1, in->xfd + got, (int)(in->rq.nfds - got) < MAXPASS ? (int)(in->rq.nfds - got) : MAXPASS);

        if (n <= 0 || f != 'F')
            _exit(1);
        got += (uint32_t)n;
    }
    if (pipe2(started, O_CLOEXEC) < 0)
        _exit(1);
    pid = fork();
    if (pid < 0)
        _exit(1);
    if (pid == 0) {
        int in_base = 0, srv;

#ifndef SG_MUTANT_TTY_NOT_TAKEN
        if (in->rq.mask & RQ_TTY)
            tty_job(in->fds[0], started[1]); /* (returns in the process that will be the command) */
#endif
        /* Says 'f' when this process ends before the view is had and the
         * command about to be executed; closes without a word on exec. */
        close(started[0]);
        not_started_fd = started[1];
        not_started_pid = getpid();
        atexit(say_not_started);
        become_client(in, 1);
        sgns_must_join = !!(in->rq.mask & RQ_MUST_JOIN);
        sgns_inherit(in->xfd, in->xnum, (int)in->rq.nfds);
        /* The view is the session's shared one: asked for like anyone
         * in the session's namespace would, on the server's own socket. */
        socket_override = own_socket;
        srv = server_open(&in_base);
        run_here(in->view, &in->base, &in->extra, in->argv, in->cwd, in_base ? srv : -1);
    }
    for (int i = 0; i < 3; i++)
        close(in->fds[i]);
    for (uint32_t i = 0; i < in->rq.nfds; i++)
        close(in->xfd[i]);
    close(started[1]);
    if (read(started[0], &flag, 1) == 1 && flag == 'f' && (in->rq.mask & RQ_OR_HERE)) {
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
            ;
        (void)write_all(s, "F", 1);
        _exit(0);
    }
    close(started[0]);
    pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pidfd < 0) {
        kill(pid, SIGKILL);
        _exit(1);
    }
    for (;;) {
        struct pollfd pf[2] = { { pidfd, POLLIN, 0 }, { s, POLLIN, 0 } };
        int ttyjob = !!(in->rq.mask & RQ_TTY);

        if (poll(pf, 2, ttyjob ? 150 : -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pf[0].revents & POLLIN)
            break;
        if (ttyjob) {
            /* stopped at its terminal (Ctrl-Z)? The client is told once, and stops too. */
            static int told;
            siginfo_t si;

            si.si_pid = 0;
            if (waitid(P_PID, (id_t)pid, &si, WSTOPPED | WCONTINUED | WNOHANG | WNOWAIT) == 0 && si.si_pid == pid) {
                if (si.si_code == CLD_STOPPED && !told) {
                    told = 1;
                    (void)waitid(P_PID, (id_t)pid, &si, WSTOPPED | WNOHANG); /* (taken: not reported again) */
                    (void)write_all(s, "Z", 1);
                } else if (si.si_code == CLD_CONTINUED) {
                    told = 0;
                    (void)waitid(P_PID, (id_t)pid, &si, WCONTINUED | WNOHANG);
                }
            }
        }
        if (pf[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            unsigned char m[2];

            if (read_all(s, m, 2) < 0) {
                /* The client is gone: so is the reason for the command. */
                kill(pid, SIGTERM);
                break;
            }
            if (m[0] == 'S' && m[1] == SIGCONT && ttyjob)
                kill(pid, SIGCONT); /* the job's parent, which continues the job */
            else if (m[0] == 'S' && m[1] > 0 && m[1] < 65)
                kill(pid, m[1]);
        }
    }
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            _exit(1);
    st32 = st;
    if (write_all(s, "X", 1) == 0)
        (void)write_all(s, &st32, sizeof(st32));
    _exit(0);
}

/* ---- connections ---- */

/*
 * The server itself never reads a request and never receives a descriptor:
 * a client that stalls, or breaks off midway, costs the server nothing and
 * delays nobody. Each connection gets a child (conn_child) that reads the
 * request, with a time limit. For a start ('S') the child is the start's
 * handler and the server is done with the connection. For a view ('V') the
 * child evaluates the recipe as the client and tells the server the view's
 * key over a pipe; the server, which keeps the views, answers at once when
 * it has that view, and else tells the child to build it and takes the
 * child's mount namespace by descriptor. The server only ever polls.
 */
#define MAXCONN 64 /* connections being read or built; more wait in the listen queue */
#define KEY_HAS_LATE 0x80000000u /* with the key's length: the plan has file-server mounts */
#define KEY_REFRESH 0x40000000u  /* ...and the client asked for a look now */
#define REPAIR_SECONDS 30 /* a look, with the mounts it makes, at the longest */
#define LOOK_SECONDS 2 /* a view's file-server mounts are looked over at most this often */
#define CONN_SECONDS 120 /* a connection that has no answer by then is given up */

struct conn {
    int s, up, down, pidfd; /* the client; from and to the child; the child */
    pid_t pid;
    time_t since;
    enum { C_KEY, C_WAIT, C_BUILD, C_REPAIR, C_RWAIT } state; /* C_RWAIT: asked for a look (-r) while one is under way */
    int mntfd; /* C_REPAIR: the view being looked over (the server's own descriptor) */
    uint32_t klen, flags;
    size_t got; /* bytes read of the length and the key */
    char *key;
};

static struct conn conns[MAXCONN];
static int nconns;

static time_t now_mono(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static void conn_child(int l, int s, int up, int down)
{
    struct timeval tv = { 5, 0 };
    struct incoming in;
    struct plan p;
    size_t len;
    uint32_t l32;
    int32_t failed = 1;
    sigset_t none;
    int viewfd = -1;
    char *k, c;

    close(l);
    if (lockfd >= 0)
        close(lockfd); /* a command that outlives a killed server must not hold its lock */
    for (int i = 0; i < nconns; i++) {
        close(conns[i].s);
        close(conns[i].up);
        close(conns[i].down);
        close(conns[i].pidfd);
    }
    for (size_t i = 0; i < nviews; i++)
        close(views[i].mntfd);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (receive(s, &in) < 0)
        _exit(1); /* descriptors that did arrive go with this process */
    if (in.rq.kind == 'S' && in.rq.argc > 0) {
        close(up);
        close(down);
        signal(SIGCHLD, SIG_DFL);
        tv.tv_sec = 0;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        serve_spawn(s, &in);
        _exit(0);
    }
    if (in.rq.kind != 'V')
        _exit(1);
    /* With the client's environment, complaining on the client's stderr. */
    sgns_daemon_stderr = fcntl(2, F_DUPFD_CLOEXEC, 3);
    become_client(&in, 0);
    if (recipe_eval(&in.base, &p) < 0 || p.mounts == 0) {
        send_fds(s, &failed, sizeof(failed), NULL, 0); /* said why on the client's stderr */
        _exit(1);
    }
    k = plan_key(&p, &len);
    l32 = (uint32_t)len | (view_has_late(&p) ? KEY_HAS_LATE : 0) | ((in.rq.mask & RQ_REFRESH) ? KEY_REFRESH : 0);
    if (write_all(up, &l32, sizeof(l32)) < 0 || write_all(up, k, len) < 0)
        _exit(1);
    if (recv_fds(down, &c, 1, &viewfd, 1) < 0)
        _exit(0); /* the server had the view, or gave us up */
    if (c == 'r' && viewfd >= 0) {
        /* the view exists: its late and dead file-server mounts */
        sgns_userns_fd = session_userns;
        alarm(REPAIR_SECONDS); /* whatever holds it: the look ends, and the client is answered */
        view_repair(&p, viewfd);
        (void)!write(up, "d", 1);
        _exit(0);
    }
    if (c != 'b')
        _exit(0);
    sgns_userns_fd = session_userns;
    c = view_build(&p, 0) < 0 ? 'f' : 'k';
    if (write(up, &c, 1) != 1)
        _exit(1);
    _exit(read(down, &c, 1) < 0); /* until the server has our namespace */
}

static void conn_close(int i)
{
    close(conns[i].s);
    close(conns[i].up);
    close(conns[i].down); /* lets the child go */
    close(conns[i].pidfd);
    free(conns[i].key);
    conns[i] = conns[--nconns];
}

/* The answer to a view's client: its namespace, or that there is none. */
static void conn_answer(int i, int mntfd)
{
    int32_t status = mntfd >= 0 ? 0 : 1;

    send_fds_fl(conns[i].s, &status, sizeof(status), &mntfd, mntfd >= 0, MSG_DONTWAIT);
    conn_close(i);
}

static int same_key(const struct conn *a, const char *key, uint32_t klen)
{
    return a->key && a->klen == klen && !memcmp(a->key, key, klen);
}

/* The key is known: answer, wait for the one who builds it, or build. */
static void conn_decide(int i)
{
    struct conn *c = &conns[i];

    for (size_t v = 0; v < nviews; v++)
        if (views[v].keylen == c->klen && !memcmp(views[v].key, c->key, c->klen)) {
            time_t now = now_mono();

            /* A file server that was not up when the view was built, or has
             * died since: the connection's child looks and mounts, then the
             * client is answered. Not at every start. */
            if (views[v].repairing) {
                /* one look at a time (two would each start the missing
                 * file server and mount it): who asked for a look waits
                 * for the one under way, a plain start goes on */
                if (c->flags & KEY_REFRESH) {
                    c->mntfd = views[v].mntfd;
                    c->state = C_RWAIT;
                    return;
                }
            } else if ((c->flags & KEY_HAS_LATE) &&
                       ((c->flags & KEY_REFRESH) || now - views[v].looked >= LOOK_SECONDS) &&
                       send_fds_fl(c->down, "r", 1, &views[v].mntfd, 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 0) {
                views[v].looked = now;
                views[v].repairing = 1;
                c->mntfd = views[v].mntfd;
                c->state = C_REPAIR;
                return;
            }
            conn_answer(i, views[v].mntfd);
            return;
        }
    for (int j = 0; j < nconns; j++)
        if (j != i && conns[j].state == C_BUILD && same_key(&conns[j], c->key, c->klen)) {
            c->state = C_WAIT;
            return;
        }
    if (send_fds_fl(c->down, "b", 1, NULL, 0, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
        conn_answer(i, -1);
        return;
    }
    c->state = C_BUILD;
}

/* A build is over (mntfd < 0: it failed, with its reason on its client's
 * stderr). Whoever waited for the same view gets it, or the next one tries. */
static void build_over(int i, int mntfd)
{
    uint32_t klen = conns[i].klen;
    char *key = conns[i].key;

    conns[i].key = NULL;
    conn_answer(i, mntfd);
    for (int j = 0; j < nconns;) {
        if (conns[j].state != C_WAIT || !same_key(&conns[j], key, klen)) {
            j++;
        } else if (mntfd >= 0) {
            conn_answer(j, mntfd); /* another connection is at j now */
        } else {
            int building = 0;

            conns[j].state = C_KEY; /* decided anew: it builds, or is answered */
            conn_decide(j);
            for (int k = 0; k < nconns; k++)
                if (conns[k].state == C_BUILD && same_key(&conns[k], key, klen))
                    building = 1;
            if (building)
                break; /* the others wait for that one */
            j = 0;     /* it could not be told to build: the next one is tried */
        }
    }
    free(key);
}

/* The look at a view is over (or its child is gone): whoever waited for it
 * is answered too. */
static void repair_over(int i)
{
    int mntfd = conns[i].mntfd;

    for (size_t v = 0; v < nviews; v++)
        if (views[v].mntfd == mntfd) {
            views[v].repairing = 0;
            views[v].looked = now_mono();
        }
    conn_answer(i, mntfd);
    for (int j = 0; j < nconns;) {
        if (conns[j].state == C_RWAIT && conns[j].mntfd == mntfd)
            conn_answer(j, mntfd);
        else
            j++;
    }
}

static void conn_fail(int i)
{
    if (conns[i].state == C_REPAIR)
        repair_over(i); /* the view is there, looked over or not */
    else if (conns[i].state == C_RWAIT)
        conn_answer(i, conns[i].mntfd);
    else if (conns[i].state == C_BUILD)
        build_over(i, -1);
    else if (conns[i].state == C_WAIT)
        conn_answer(i, -1);
    else
        conn_close(i); /* a start (its handler has the client), or a broken request */
}

/* Something from connection i's child, or its end. Never blocks. */
static void conn_event(int i)
{
    struct conn *c = &conns[i];
    char b, path[64];
    ssize_t n;
    int mntfd;

    if (c->state == C_KEY) {
        for (;;) {
            if (c->got < sizeof(c->klen)) {
                n = read(c->up, (char *)&c->klen + c->got, sizeof(c->klen) - c->got);
            } else {
                if (c->got == sizeof(c->klen) && !c->key) {
                    c->flags = c->klen & (KEY_HAS_LATE | KEY_REFRESH);
                    c->klen &= ~(KEY_HAS_LATE | KEY_REFRESH);
                }
                if (c->klen > SGNS_MAX_REQUEST) {
                    conn_fail(i);
                    return;
                }
                if (!c->key)
                    c->key = xmalloc(c->klen + 1);
                if (c->got == sizeof(c->klen) + c->klen) {
                    conn_decide(i);
                    return;
                }
                n = read(c->up, c->key + (c->got - sizeof(c->klen)), sizeof(c->klen) + c->klen - c->got);
            }
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && errno == EAGAIN)
                return;
            if (n <= 0) {
                conn_fail(i);
                return;
            }
            c->got += (size_t)n;
        }
    }
    do
        n = read(c->up, &b, 1);
    while (n < 0 && errno == EINTR);
    if (n < 0 && errno == EAGAIN)
        return;
    if (c->state == C_REPAIR) {
        repair_over(i);
        return;
    }
    if (c->state == C_RWAIT) {
        conn_answer(i, c->mntfd); /* its own child is gone: nothing to wait with */
        return;
    }
    if (c->state != C_BUILD || n != 1 || b != 'k') {
        conn_fail(i);
        return;
    }
    snprintf(path, sizeof(path), "/proc/%d/ns/mnt", (int)c->pid);
    mntfd = open(path, O_RDONLY | O_CLOEXEC);
    if (mntfd < 0) {
        conn_fail(i);
        return;
    }
    views = xrealloc(views, (nviews + 1) * sizeof(*views));
    views[nviews].key = xmalloc(c->klen + 1);
    memcpy(views[nviews].key, c->key, c->klen);
    views[nviews].keylen = c->klen;
    views[nviews].looked = now_mono();
    views[nviews++].mntfd = mntfd;
    if (sgns_verbose)
        warnx_("a view built (%zu kept)", nviews);
    build_over(i, mntfd);
}

static void conn_new(int l, int s)
{
    struct ucred cr;
    socklen_t len = sizeof(cr);
    struct hello hi;
    struct conn *c;
    int up[2], down[2], peerfd = -1;
    socklen_t plen = sizeof(peerfd);
    char mark[64];
    pid_t pid;

    /* Only the user this server runs as. The kernel reports the peer's uid
     * as this process sees it, whatever user namespace the peer is in. */
    if (getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0 || cr.uid != geteuid())
        goto no;
    /* Not a program in a Flatpak sandbox, should one have been given the
     * socket's directory (it is not by default): a start through this server
     * runs outside the sandbox. Flatpak marks a sandbox's root with
     * /.flatpak-info, which the sandboxed program cannot take away. Closed
     * unless the peer's root can be looked at and has no such mark: a peer
     * that is gone (a connection made by a child that ended), that has made
     * itself unreadable, or that is in a pid namespace not below ours is
     * refused. The process is held by descriptor where the kernel gives one
     * (SO_PEERPIDFD, 6.5), so that the number cannot have come to mean
     * another process between the looks. */
    if (cr.pid <= 0)
        goto no;
    if (getsockopt(s, SOL_SOCKET, SO_PEERPIDFD, &peerfd, &plen) < 0) {
        /* Only a kernel without the call (before 6.5) is gone on without
         * it. Any other failure is a peer that has ended already (EINVAL
         * once it is reaped): what its number means now is not it. */
        if (errno != ENOPROTOOPT)
            goto no;
        peerfd = -1;
    }
    snprintf(mark, sizeof(mark), "/proc/%d/root/.", (int)cr.pid);
    if (faccessat(AT_FDCWD, mark, F_OK, 0) < 0)
        goto no;
#ifdef SGNS_TEST_LOOK_PAUSE_MS /* gates only: time for a peer to change between the two looks */
    {
        struct timespec pause = { SGNS_TEST_LOOK_PAUSE_MS / 1000, (SGNS_TEST_LOOK_PAUSE_MS % 1000) * 1000000L };

        nanosleep(&pause, NULL);
    }
#endif
    snprintf(mark, sizeof(mark), "/proc/%d/root/.flatpak-info", (int)cr.pid);
    if (faccessat(AT_FDCWD, mark, F_OK, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
        goto no;
    if (peerfd >= 0 && syscall(SYS_pidfd_send_signal, peerfd, 0, NULL, 0) < 0)
        goto no; /* it ended meanwhile: what was looked at may have been another */
    if (peerfd >= 0)
        close(peerfd);
    peerfd = -1;
    memset(&hi, 0, sizeof(hi));
    memcpy(hi.proto, SGNS_PROTO, sizeof(SGNS_PROTO));
    hi.userns = userns_id();
    if (send_fds_fl(s, &hi, sizeof(hi), &session_userns, session_userns >= 0, MSG_DONTWAIT) < 0)
        goto no;
    if (pipe2(up, O_CLOEXEC) < 0)
        goto no;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, down) < 0) {
        close(up[0]);
        close(up[1]);
        goto no;
    }
    pid = fork();
    if (pid == 0) {
        close(up[0]);
        close(down[1]);
        conn_child(l, s, up[1], down[0]);
        _exit(1);
    }
    close(up[1]);
    close(down[0]);
    if (pid < 0) {
        close(up[0]);
        close(down[1]);
        goto no;
    }
    c = &conns[nconns++];
    memset(c, 0, sizeof(*c));
    c->s = s;
    c->up = up[0];
    c->down = down[1];
    c->pid = pid;
    c->pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    c->since = now_mono();
    c->state = C_KEY;
    fcntl(c->up, F_SETFL, O_NONBLOCK);
    return;
no:
    if (peerfd >= 0)
        close(peerfd);
    close(s);
}

/*
 * The session's user namespace: made once, kept by descriptor (it has no
 * process of its own), joined by every view of the session.
 */
static int make_session_userns(void)
{
    int up[2], down[2], fd = -1, st;
    char c, path[64];
    pid_t pid;

    if (pipe2(up, O_CLOEXEC) < 0 || pipe2(down, O_CLOEXEC) < 0)
        return -1;
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        close(up[0]);
        close(down[1]);
        if (view_own_userns() < 0 || write(up[1], "k", 1) != 1)
            _exit(1);
        _exit(read(down[0], &c, 1) < 0);
    }
    close(up[1]);
    close(down[0]);
    if (read(up[0], &c, 1) == 1) {
        snprintf(path, sizeof(path), "/proc/%d/ns/user", (int)pid);
        fd = open(path, O_RDONLY | O_CLOEXEC);
    }
    close(up[0]);
    close(down[1]);
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return fd;
}

int spawn_serve(void)
{
    char *path = spawn_socket_path(), *dir, *slash;
    struct sockaddr_un sa;
    struct sigaction act;
    struct stat st;
    sigset_t blocked, unblocked;
    char *lock;
    int l, probe;

    if (!path)
        die("no place for the socket: set XDG_RUNTIME_DIR or SG_NS_SOCKET");
    if (uid_unmapped())
        die("this user is not mapped in its user namespace: a server here could not tell its own user from others");
    /* The server keeps nothing of whoever started it but its stderr (for
     * what it has to say): its standard input and output are /dev/null,
     * and every other descriptor it inherited is closed. Else each command
     * and file server it starts for the whole session would have them, and
     * a pipe its starter reads from would never end. (0-2 are also taken
     * so that a client's streams never land on them.) */
    {
        int nul = open("/dev/null", O_RDWR);

        if (nul < 0)
            die("/dev/null: %s", strerror(errno));
        dup2(nul, 0);
        dup2(nul, 1);
        if (fcntl(2, F_GETFD) < 0)
            dup2(nul, 2);
        if (nul > 2)
            close(nul);
        if (syscall(SYS_close_range, 3u, ~0u, 0u) < 0) {
            struct rlimit rl;

            if (getrlimit(RLIMIT_NOFILE, &rl) == 0)
                for (int fd = 3; fd < (int)rl.rlim_cur && fd < 65536; fd++)
                    close(fd);
        }
    }
    if (unix_addr(&sa, path) < 0)
        die("%s: %s", path, strerror(errno));
    dir = xstrdup(path);
    slash = strrchr(dir, '/');
    *slash = 0;
    if (mkdir(dir, 0700) < 0 && errno != EEXIST)
        die("%s: %s", dir, strerror(errno));
    if (stat(dir, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077))
        die("%s: must be a directory of yours that nobody else can enter", dir);
    /* One server per socket: two started at once would each find nobody
     * listening and take the name from each other. The lock is held for
     * life (and let go by the kernel however this process ends). */
    lock = xasprintf("%s.lock", path);
    lockfd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lockfd < 0 || flock(lockfd, LOCK_EX | LOCK_NB) < 0)
        die("%s: a spawn server is already running", path);
    probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (probe < 0)
        die("socket: %s", strerror(errno));
    if (connect(probe, (struct sockaddr *)&sa, sizeof(sa)) == 0)
        die("%s: a spawn server is already running", path);
    close(probe);
    unlink(path);
    l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) < 0 || chmod(path, 0600) < 0 ||
        listen(l, 64) < 0)
        die("%s: %s", path, strerror(errno));
    fcntl(l, F_SETFL, O_NONBLOCK); /* a client gone between poll and accept must not hold the loop */

    session_userns = make_session_userns();
    if (session_userns < 0 && sgns_verbose)
        warnx_("no session user namespace: each view makes its own");

    /* Stop signals are let in only while the loop waits (ppoll): one that
     * comes between the test and the wait is not lost. */
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGHUP);
    sigprocmask(SIG_BLOCK, &blocked, &unblocked);
    sigdelset(&unblocked, SIGTERM);
    sigdelset(&unblocked, SIGINT);
    sigdelset(&unblocked, SIGHUP);
    memset(&act, 0, sizeof(act));
    act.sa_handler = on_stop;
    sigaction(SIGTERM, &act, NULL);
    sigaction(SIGINT, &act, NULL);
    sigaction(SIGHUP, &act, NULL);
    signal(SIGCHLD, SIG_IGN); /* handlers are never waited for */
    signal(SIGPIPE, SIG_IGN);
    if (sgns_verbose)
        warnx_("serving on %s", path);
    own_socket = path;
    while (!stop) {
        struct pollfd pf[MAXCONN + 1];
        struct timespec ts;
        int n = nconns, r;
        time_t now;

        pf[0].fd = l;
        pf[0].events = nconns < MAXCONN ? POLLIN : 0;
        pf[0].revents = 0;
        for (int i = 0; i < n; i++) {
            pf[i + 1].fd = conns[i].up;
            pf[i + 1].events = POLLIN;
            pf[i + 1].revents = 0;
        }
        ts.tv_sec = 1;
        ts.tv_nsec = 0;
        r = ppoll(pf, (nfds_t)n + 1, n ? &ts : NULL, &unblocked);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            warnx_("ppoll: %s", strerror(errno));
            break;
        }
        /* The table changes while it is walked: by descriptor, not by index. */
        for (int k = 1; k <= n; k++) {
            if (!(pf[k].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            for (int i = 0; i < nconns; i++)
                if (conns[i].up == pf[k].fd) {
                    conn_event(i);
                    break;
                }
        }
        now = now_mono();
        for (int i = 0; i < nconns;) {
            if (now - conns[i].since <= CONN_SECONDS) {
                i++;
                continue;
            }
            if (conns[i].pidfd >= 0)
                syscall(SYS_pidfd_send_signal, conns[i].pidfd, SIGKILL, NULL, 0);
            conn_fail(i);
            i = 0;
        }
        if (pf[0].revents & POLLIN) {
            int s = accept4(l, NULL, NULL, SOCK_CLOEXEC);

            if (s < 0) {
                if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN)
                    continue;
                warnx_("accept: %s", strerror(errno));
                break;
            }
            conn_new(l, s);
        }
    }
    /* The views' namespaces are let go with this process: each ends, and
     * its file servers with it, when its last program has. */
    unlink(path);
    /* (the lock file stays: taken away, a third server could lock a new
     * file of that name while a second still holds this one) */
    free(lock);
    free(dir);
    free(path);
    return 0;
}
