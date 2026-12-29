/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Test 9P2000 file server: serves a directory on a Unix socket, one process
 * per connection. Plain 9P2000 as in Plan 9's section 5 (no .u, no .L).
 *
 *   p9serve socket directory
 *
 * Two names are special, for the gates: a read of a file called
 * "sg-9p-block" is not answered until it is flushed, or until something is
 * written to a file called "sg-9p-kick" or the serving process gets SIGUSR1
 * (then it returns "kicked\n"). A
 * held read and its flush are noted in the file $P9SERVE_LOG names.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum {
    Tversion = 100, Tauth = 102, Tattach = 104, Rerror = 107, Tflush = 108, Twalk = 110,
    Topen = 112, Tcreate = 114, Tread = 116, Twrite = 118, Tclunk = 120, Tremove = 122,
    Tstat = 124, Twstat = 126
};
#define DMDIR 0x80000000u
#define MSIZE (131072u + 24u)
#define MAXFID 65536u
#define MAXHELD 512

struct fid {
    char *path;
    int fd;
    DIR *dir;
    uint64_t diroff;
    char pending[256]; /* a directory entry that did not fit last time */
};

static struct fid *fids[MAXFID];
static const char *rootdir;
static int conn;
static uint32_t msize = MSIZE;
static uint8_t rx[MSIZE], tx[MSIZE];
static size_t txlen;
static unsigned held[MAXHELD];
static int nheld;

static unsigned g2(const uint8_t *p) { return (unsigned)p[0] | ((unsigned)p[1] << 8); }
static uint32_t g4(const uint8_t *p) { return (uint32_t)g2(p) | ((uint32_t)g2(p + 2) << 16); }
static uint64_t g8(const uint8_t *p) { return (uint64_t)g4(p) | ((uint64_t)g4(p + 4) << 32); }
static void p1(unsigned v) { tx[txlen++] = (uint8_t)v; }
static void p2(unsigned v) { p1(v & 0xff); p1((v >> 8) & 0xff); }
static void p4(uint32_t v) { p2(v & 0xffff); p2(v >> 16); }
static void p8(uint64_t v) { p4((uint32_t)v); p4((uint32_t)(v >> 32)); }

static void pstr(const char *s)
{
    size_t n = strlen(s);

    p2((unsigned)n);
    memcpy(tx + txlen, s, n);
    txlen += n;
}

static void begin(unsigned type, unsigned tag)
{
    txlen = 4;
    p1(type);
    p2(tag);
}

static void send_msg(void)
{
    size_t off = 0;

    tx[0] = (uint8_t)txlen;
    tx[1] = (uint8_t)(txlen >> 8);
    tx[2] = (uint8_t)(txlen >> 16);
    tx[3] = (uint8_t)(txlen >> 24);
    while (off < txlen) {
        ssize_t w = write(conn, tx + off, txlen - off);

        if (w <= 0)
            _exit(0);
        off += (size_t)w;
    }
}

static void note(const char *text)
{
    const char *log = getenv("P9SERVE_LOG");
    FILE *lf = log ? fopen(log, "a") : NULL;

    if (lf) {
        fprintf(lf, "%s\n", text);
        fclose(lf);
    }
}

static void error(unsigned tag, const char *text)
{
    begin(Rerror, tag);
    pstr(text);
    send_msg();
}

static void pqid(const struct stat *st)
{
    p1(S_ISDIR(st->st_mode) ? 0x80 : 0);
    p4((uint32_t)st->st_mtime);
    p8((uint64_t)st->st_ino);
}

static void pstat(const char *name, const struct stat *st)
{
    size_t at = txlen;

    p2(0);
    p2(0);
    p4(0);
    pqid(st);
    p4((uint32_t)(st->st_mode & 0777) | (S_ISDIR(st->st_mode) ? DMDIR : 0));
    p4((uint32_t)st->st_atime);
    p4((uint32_t)st->st_mtime);
    p8(S_ISDIR(st->st_mode) ? 0 : (uint64_t)st->st_size);
    pstr(name);
    pstr("none");
    pstr("none");
    pstr("none");
    tx[at] = (uint8_t)(txlen - at - 2);
    tx[at + 1] = (uint8_t)((txlen - at - 2) >> 8);
}

static const char *base(const char *path)
{
    const char *s = strrchr(path, '/');

    return !strcmp(path, rootdir) ? "/" : s ? s + 1 : path;
}

static char *str(const uint8_t *p, const uint8_t *end, const uint8_t **next)
{
    unsigned n;
    char *s;

    if (p + 2 > end || p + 2 + (n = g2(p)) > end)
        return NULL;
    s = malloc(n + 1);
    if (!s)
        _exit(1);
    memcpy(s, p + 2, n);
    s[n] = 0;
    *next = p + 2 + n;
    return s;
}

static void drop(uint32_t f)
{
    if (f >= MAXFID || !fids[f])
        return;
    if (fids[f]->dir)
        closedir(fids[f]->dir);
    else if (fids[f]->fd >= 0)
        close(fids[f]->fd);
    free(fids[f]->path);
    free(fids[f]);
    fids[f] = NULL;
}

static struct fid *set(uint32_t f, const char *path)
{
    if (f >= MAXFID)
        return NULL;
    drop(f);
    fids[f] = calloc(1, sizeof(struct fid));
    if (!fids[f] || !(fids[f]->path = strdup(path)))
        _exit(1);
    fids[f]->fd = -1;
    return fids[f];
}

static int dirread(struct fid *f, unsigned tag, uint64_t off, uint32_t count)
{
    size_t start;

    if (off == 0) {
        rewinddir(f->dir);
        f->diroff = 0;
        f->pending[0] = 0;
    } else if (off != f->diroff) {
        error(tag, "bad offset in directory read");
        return 0;
    }
    begin(Tread + 1, tag);
    p4(0);
    start = txlen;
    for (;;) {
        char name[256], *path;
        struct stat st;

        if (f->pending[0]) {
            strcpy(name, f->pending);
            f->pending[0] = 0;
        } else {
            struct dirent *de = readdir(f->dir);

            if (!de)
                break;
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || strlen(de->d_name) > 255)
                continue;
            strcpy(name, de->d_name);
        }
        if (asprintf(&path, "%s/%s", f->path, name) < 0)
            _exit(1);
        if (stat(path, &st) < 0) {
            free(path);
            continue;
        }
        free(path);
        if (txlen + 49 + strlen(name) + 3 * 6 > msize || txlen - start + 49 + strlen(name) + 18 > count) {
            strcpy(f->pending, name);
            break;
        }
        pstat(name, &st);
    }
    tx[7] = (uint8_t)(txlen - start);
    tx[8] = (uint8_t)((txlen - start) >> 8);
    tx[9] = (uint8_t)((txlen - start) >> 16);
    tx[10] = (uint8_t)((txlen - start) >> 24);
    f->diroff += txlen - start;
    send_msg();
    return 0;
}

static volatile sig_atomic_t release;

static void on_usr1(int sig)
{
    (void)sig;
    release = 1;
}

/* Answers every held read with "kicked\n". */
static void kick(void)
{
    while (nheld > 0) {
        begin(Tread + 1, held[--nheld]);
        p4(7);
        memcpy(tx + txlen, "kicked\n", 7);
        txlen += 7;
        send_msg();
    }
}

/* Reads from the connection; SIGUSR1 while waiting releases held reads. */
static ssize_t conn_read(void *buf, size_t n)
{
    for (;;) {
        ssize_t r = read(conn, buf, n);

        if (r < 0 && errno == EINTR) {
            if (release) {
                release = 0;
                kick();
            }
            continue;
        }
        return r;
    }
}

static void serve(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_usr1; /* no SA_RESTART: the read must return */
    sigaction(SIGUSR1, &sa, NULL);
    for (;;) {
        uint32_t size, f;
        unsigned type, tag;
        const uint8_t *p, *end;
        struct fid *fid;
        struct stat st;
        size_t got = 0;

        while (got < 4) {
            ssize_t r = conn_read(rx + got, 4 - got);

            if (r <= 0)
                _exit(0);
            got += (size_t)r;
        }
        size = g4(rx);
        if (size < 7 || size > MSIZE)
            _exit(1);
        while (got < size) {
            ssize_t r = conn_read(rx + got, size - got);

            if (r <= 0)
                _exit(0);
            got += (size_t)r;
        }
        type = rx[4];
        tag = g2(rx + 5);
        p = rx + 7;
        end = rx + size;
        f = size >= 11 ? g4(p) : 0xffffffffu;
        fid = f < MAXFID ? fids[f] : NULL;
        switch (type) {
        case Tversion: {
            char *v = str(p + 4, end, &p);

            if (g4(rx + 7) < msize)
                msize = g4(rx + 7);
            for (uint32_t i = 0; i < MAXFID; i++)
                drop(i);
            begin(Tversion + 1, tag);
            p4(msize);
            pstr(v && !strncmp(v, "9P2000", 6) ? "9P2000" : "unknown");
            free(v);
            send_msg();
            break;
        }
        case Tauth:
            error(tag, "authentication not required");
            break;
        case Tattach:
            if (stat(rootdir, &st) < 0 || !set(f, rootdir)) {
                error(tag, strerror(errno));
                break;
            }
            begin(Tattach + 1, tag);
            pqid(&st);
            send_msg();
            break;
        case Tflush: {
            unsigned old = g2(p);

            for (int i = 0; i < nheld; i++) {
                if (held[i] == old) {
                    note("flushed a held read");
                    held[i--] = held[--nheld];
                }
            }
            begin(Tflush + 1, tag);
            send_msg();
            break;
        }
        case Twalk: {
            uint32_t newfid = g4(p + 4);
            unsigned n = g2(p + 8), done = 0;
            char *path;
            struct stat qs[16];

            if (!fid || n > 16) {
                error(tag, "unknown fid");
                break;
            }
            path = strdup(fid->path);
            p += 10;
            for (; done < n; done++) {
                char *name = str(p, end, &p), *next;

                if (!name || !path)
                    _exit(1);
                if (!strcmp(name, "..")) {
                    next = strdup(path);
                    if (strcmp(path, rootdir))
                        *strrchr(next, '/') = 0;
                } else if (strchr(name, '/') || asprintf(&next, "%s/%s", path, name) < 0) {
                    free(name);
                    break;
                }
                free(name);
                if (stat(next, &qs[done]) < 0) {
                    free(next);
                    break;
                }
                free(path);
                path = next;
            }
            if (done < n && done == 0) {
                error(tag, "file not found");
            } else {
                if (done == n)
                    set(newfid, path);
                begin(Twalk + 1, tag);
                p2(done);
                for (unsigned i = 0; i < done; i++)
                    pqid(&qs[i]);
                send_msg();
            }
            free(path);
            break;
        }
        case Topen: {
            unsigned mode = p[4];

            if (!fid || stat(fid->path, &st) < 0) {
                error(tag, fid ? strerror(errno) : "unknown fid");
                break;
            }
            if (S_ISDIR(st.st_mode))
                fid->dir = opendir(fid->path);
            else
                fid->fd = open(fid->path, (int)(mode & 3) | ((mode & 0x10) ? O_TRUNC : 0) | O_CLOEXEC);
            if (!fid->dir && fid->fd < 0) {
                error(tag, strerror(errno));
                break;
            }
            stat(fid->path, &st);
            begin(Topen + 1, tag);
            pqid(&st);
            p4(0);
            send_msg();
            break;
        }
        case Tcreate: {
            char *name = str(p + 4, end, &p), *path;
            uint32_t perm;
            unsigned mode;

            if (!fid || !name || strchr(name, '/') || p + 5 > end) {
                error(tag, "bad create");
                free(name);
                break;
            }
            perm = g4(p);
            mode = p[4];
            if (asprintf(&path, "%s/%s", fid->path, name) < 0)
                _exit(1);
            free(name);
            if (perm & DMDIR) {
                if (mkdir(path, perm & 0777) < 0 || !(fid = set(f, path)) || !(fid->dir = opendir(path))) {
                    error(tag, strerror(errno));
                    free(path);
                    break;
                }
            } else {
                int fd = open(path, (int)(mode & 3) | O_CREAT | O_EXCL | O_CLOEXEC, perm & 0777);

                if (fd < 0) {
                    error(tag, strerror(errno));
                    free(path);
                    break;
                }
                fid = set(f, path);
                fid->fd = fd;
            }
            stat(path, &st);
            free(path);
            begin(Tcreate + 1, tag);
            pqid(&st);
            p4(0);
            send_msg();
            break;
        }
        case Tread: {
            uint64_t off = g8(p + 4);
            uint32_t count = g4(p + 12);
            ssize_t n;

            if (!fid || (!fid->dir && fid->fd < 0)) {
                error(tag, "fid not open");
                break;
            }
            if (fid->dir) {
                dirread(fid, tag, off, count);
                break;
            }
            if (!strcmp(base(fid->path), "sg-9p-block")) {
                if (nheld < MAXHELD)
                    held[nheld++] = tag;
                note("holding a read");
                break; /* answered by a kick, or never */
            }
            /* Files that make this server answer short, or wrongly (the
             * bridge must stand a server that does). */
            if (!strcmp(base(fid->path), "sg-9p-short") && count > 3)
                count = 3; /* allowed: a server may answer short anywhere */
            if (!strcmp(base(fid->path), "sg-9p-wrongtag")) {
                begin(Tread + 1, (uint16_t)(tag ^ 0x1234)); /* a tag nobody waits for */
                p4(0);
                send_msg();
                break;
            }
            if (!strcmp(base(fid->path), "sg-9p-bigcount")) {
                begin(Tread + 1, tag);
                p4(100000); /* says more bytes than the message has */
                txlen += 4;
                send_msg();
                break;
            }
            if (!strcmp(base(fid->path), "sg-9p-shortmsg")) {
                static const uint8_t bad[7] = { 5, 0, 0, 0, Tread + 1, 0, 0 }; /* says it is shorter than a header */

                if (write(conn, bad, sizeof(bad)) < 0)
                    exit(1);
                break;
            }
            if (!strcmp(base(fid->path), "sg-9p-over") && count < 1000)
                count += 50; /* more bytes than were asked for */
            /* a short answer first, then more than was asked for: what a
             * reader that gathers short answers must not add up */
            if (!strcmp(base(fid->path), "sg-9p-over2"))
                count = off == 0 ? 3 : count + 50;
            if (count > msize - 24)
                count = msize - 24;
            n = pread(fid->fd, tx + 11, count, (off_t)off);
            if (n < 0) {
                error(tag, strerror(errno));
                break;
            }
            begin(Tread + 1, tag);
            p4((uint32_t)n);
            txlen += (size_t)n;
            send_msg();
            break;
        }
        case Twrite: {
            uint64_t off = g8(p + 4);
            uint32_t count = g4(p + 12);
            ssize_t n;

            if (!fid || fid->fd < 0 || p + 16 + count > end) {
                error(tag, "fid not open");
                break;
            }
            if (!strcmp(base(fid->path), "sg-9p-kick"))
                kick();
            n = pwrite(fid->fd, p + 16, count, (off_t)off);
            if (n < 0) {
                error(tag, strerror(errno));
                break;
            }
            begin(Twrite + 1, tag);
            p4((uint32_t)n);
            send_msg();
            break;
        }
        case Tclunk:
            if (!fid) {
                error(tag, "unknown fid");
                break;
            }
            drop(f);
            begin(Tclunk + 1, tag);
            send_msg();
            break;
        case Tremove: {
            int rc;

            if (!fid) {
                error(tag, "unknown fid");
                break;
            }
            rc = remove(fid->path);
            if (rc < 0)
                error(tag, strerror(errno));
            drop(f);
            if (rc == 0) {
                begin(Tremove + 1, tag);
                send_msg();
            }
            break;
        }
        case Tstat:
            if (!fid || stat(fid->path, &st) < 0) {
                error(tag, fid ? strerror(errno) : "unknown fid");
                break;
            }
            begin(Tstat + 1, tag);
            p2(0);
            pstat(base(fid->path), &st);
            tx[7] = (uint8_t)(txlen - 9);
            tx[8] = (uint8_t)((txlen - 9) >> 8);
            send_msg();
            break;
        case Twstat: {
            /* fid[4] n[2] size[2] type[2] dev[4] qid[13] mode[4] atime[4] mtime[4] length[8] name[s] */
            const uint8_t *s = p + 8;
            uint32_t mode, mtime;
            uint64_t length;
            char *name;
            int rc = 0;

            if (!fid || s + 39 > end) {
                error(tag, "bad wstat");
                break;
            }
            mode = g4(s + 19);
            mtime = g4(s + 27);
            length = g8(s + 31);
            name = str(s + 39, end, &s);
            if (mode != 0xffffffffu)
                rc = chmod(fid->path, mode & 0777);
            if (rc == 0 && length != ~(uint64_t)0)
                rc = truncate(fid->path, (off_t)length);
            if (rc == 0 && mtime != 0xffffffffu) {
                struct timespec ts[2] = { { 0, UTIME_OMIT }, { (time_t)mtime, 0 } };

                rc = utimensat(AT_FDCWD, fid->path, ts, 0);
            }
            if (rc == 0 && name && *name) {
                char *dir = strdup(fid->path), *to;

                *strrchr(dir, '/') = 0;
                if (strchr(name, '/') || asprintf(&to, "%s/%s", dir, name) < 0)
                    _exit(1);
                if (access(to, F_OK) == 0) {
                    errno = EEXIST; /* 9P: a rename never replaces */
                    rc = -1;
                } else {
                    rc = rename(fid->path, to);
                }
                if (rc == 0) {
                    /* Fids name files, not paths: every fid on the file,
                     * or below it, follows. */
                    char *from = strdup(fid->path);
                    size_t fl = strlen(from);

                    for (uint32_t i = 0; i < MAXFID; i++) {
                        char *np;

                        if (!fids[i] || strncmp(fids[i]->path, from, fl) ||
                            (fids[i]->path[fl] && fids[i]->path[fl] != '/'))
                            continue;
                        if (asprintf(&np, "%s%s", to, fids[i]->path + fl) < 0)
                            _exit(1);
                        free(fids[i]->path);
                        fids[i]->path = np;
                    }
                    free(from);
                    free(to);
                } else {
                    free(to);
                }
                free(dir);
            }
            free(name);
            if (rc < 0) {
                error(tag, strerror(errno));
                break;
            }
            begin(Twstat + 1, tag);
            send_msg();
            break;
        }
        default:
            error(tag, "unknown message");
        }
    }
}

int main(int argc, char **argv)
{
    struct sockaddr_un sa;
    int l;

    if (argc != 3) {
        fprintf(stderr, "usage: p9serve socket directory\n");
        return 2;
    }
    rootdir = argv[2];
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, argv[1], sizeof(sa.sun_path) - 1);
    unlink(argv[1]);
    l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(l, 16) < 0) {
        perror(argv[1]);
        return 1;
    }
    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        conn = accept(l, NULL, NULL);
        if (conn < 0)
            continue;
        if (fork() == 0) {
            close(l);
            serve();
            _exit(0);
        }
        close(conn);
    }
}
