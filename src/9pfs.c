/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sg-9pfs: a 9P file server's tree as a FUSE file system, without privilege.
 *
 *   sg-9pfs /dev/fd/N socket [options]
 *
 * /dev/fd/N is a /dev/fuse descriptor that is already mounted (sg-ns does
 * that: "mount 9p socket old"); socket is the Unix socket of a server that
 * speaks plain 9P2000. Options, comma separated: aname=NAME, uname=NAME,
 * cache (let the kernel cache names, attributes and file contents for a
 * second; the default is to ask the server every time, which is what a
 * server of live, synthetic files needs).
 *
 * No library: the FUSE protocol is spoken directly (linux/fuse.h is all it
 * takes, and the descriptor arrives mounted, so nothing of libfuse's mount
 * machinery would be used), and 9P2000 is thirteen messages.
 *
 * Every FUSE request is served by a thread of its own choosing from a pool
 * that grows on demand, so a read that the server answers late (an event
 * file) blocks nobody else. An interrupted request (a signal to the
 * reader) becomes a Tflush.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum {
    Tversion = 100, Tauth = 102, Tattach = 104, Rerror = 107, Tflush = 108, Twalk = 110,
    Topen = 112, Tcreate = 114, Tread = 116, Twrite = 118, Tclunk = 120, Tremove = 122,
    Tstat = 124, Twstat = 126
};
#define NOTAG 0xffffu
#define NOFID 0xffffffffu
#define DMDIR 0x80000000u
#define OREAD 0
#define OWRITE 1
#define ORDWR 2
#define OTRUNC 0x10
#define IOHDRSZ 24u
#define MAXDATA 131072u
#define MSIZE (MAXDATA + IOHDRSZ)
#define REQSIZE (MAXDATA + 8192u)
#define MAXWORKERS 256
#define MAXDIRENTS 262144u /* entries of one directory */
#define FLUSHTAG 0x4000u

static int dev = -1, sock = -1;
static uint32_t msize = MSIZE;
static int opt_cache;
static uid_t my_uid;
static gid_t my_gid;

static void fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void fatal(const char *fmt, ...)
{
    va_list ap;

    fputs("sg-9pfs: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static void *xalloc(size_t n)
{
    void *p = calloc(1, n ? n : 1);

    if (!p)
        fatal("out of memory");
    return p;
}

/* ---- 9P messages ---- */

struct call {
    uint16_t tag;
    uint8_t *tx, *rx;
    size_t txlen;
    uint32_t rxlen;
    int waiting, done, flushed;
    int bad;              /* a string that does not fit: the request is not sent */
    unsigned gen;
    uint64_t unique;      /* the FUSE request this call is made for */
    struct call *target;  /* Tflush: the call to give up */
    unsigned target_gen;
    pthread_cond_t cv;
};

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;  /* calls' state */
static pthread_mutex_t wlk = PTHREAD_MUTEX_INITIALIZER; /* writes to the socket */
static pthread_mutex_t tlk = PTHREAD_MUTEX_INITIALIZER; /* nodes, fids, workers */
static struct call *calls[MAXWORKERS], *flushes[MAXWORKERS];

static void p1(struct call *c, unsigned v)
{
    c->tx[c->txlen++] = (uint8_t)v;
}

static void p2(struct call *c, unsigned v)
{
    p1(c, v & 0xff);
    p1(c, (v >> 8) & 0xff);
}

static void p4(struct call *c, uint32_t v)
{
    p2(c, v & 0xffff);
    p2(c, v >> 16);
}

static void p8(struct call *c, uint64_t v)
{
    p4(c, (uint32_t)v);
    p4(c, (uint32_t)(v >> 32));
}

static void pstr(struct call *c, const char *s)
{
    size_t n = strlen(s);

    /* Never sent shortened or empty: an empty name means "keep the name"
     * in Twstat, and the rename would report success. */
    if (n > 0xffff || c->txlen + 2 + n > msize) {
        c->bad = 1;
        n = 0;
    }
    p2(c, (unsigned)n);
    memcpy(c->tx + c->txlen, s, n);
    c->txlen += n;
}

static void begin(struct call *c, unsigned type)
{
    c->txlen = 4;
    c->bad = 0;
    p1(c, type);
    p2(c, c->tag);
}

static unsigned g2(const uint8_t *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static uint32_t g4(const uint8_t *p)
{
    return (uint32_t)g2(p) | ((uint32_t)g2(p + 2) << 16);
}

static uint64_t g8(const uint8_t *p)
{
    return (uint64_t)g4(p) | ((uint64_t)g4(p + 4) << 32);
}

static int full_read(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;

    while (n) {
        ssize_t r = read(fd, p, n);

        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* What a server says went wrong, as an errno. Servers on Unix send
 * strerror() texts; Plan 9's have their own few. */
static int error_number(const char *s, size_t n)
{
    static const struct {
        const char *text;
        int err;
    } plan9[] = {
        { "file not found", ENOENT }, { "does not exist", ENOENT }, { "not found", ENOENT },
        { "permission denied", EACCES }, { "file exists", EEXIST }, { "already exists", EEXIST },
        { "not a directory", ENOTDIR }, { "is a directory", EISDIR },
        { "directory not empty", ENOTEMPTY }, { "not empty", ENOTEMPTY },
        { "interrupted", EINTR }, { "read-only", EROFS }, { "read only", EROFS },
        { "no space", ENOSPC }, { "bad offset", EINVAL }, { "illegal", EINVAL },
        { "unknown fid", EBADF }, { "not open", EBADF }, { "in use", EBUSY },
        { "too long", ENAMETOOLONG }, { "not supported", EOPNOTSUPP },
    };
    char text[128];

    if (n >= sizeof(text))
        n = sizeof(text) - 1;
    memcpy(text, s, n);
    text[n] = 0;
    for (int e = 1; e < 134; e++)
        if (!strcasecmp(text, strerror(e)))
            return e;
    for (size_t i = 0; i < sizeof(plan9) / sizeof(plan9[0]); i++)
        if (strcasestr(text, plan9[i].text))
            return plan9[i].err;
    return EIO;
}

/* Sends the call (with data, if any, after it) and waits for its answer.
 * Returns 0 or a negative errno; the answer is in c->rx, c->rxlen bytes. */
static int rpc(struct call *c, const void *data, size_t datalen)
{
    struct iovec iov[2];
    uint32_t size = (uint32_t)(c->txlen + datalen);
    unsigned type = c->tx[4];
    ssize_t w;

    if (c->bad)
        return -ENAMETOOLONG;
    c->tx[0] = (uint8_t)size;
    c->tx[1] = (uint8_t)(size >> 8);
    c->tx[2] = (uint8_t)(size >> 16);
    c->tx[3] = (uint8_t)(size >> 24);
    pthread_mutex_lock(&lk);
    c->done = c->flushed = 0;
    c->waiting = 1;
    c->gen++;
    pthread_mutex_unlock(&lk);

    iov[0].iov_base = c->tx;
    iov[0].iov_len = c->txlen;
    iov[1].iov_base = (void *)(uintptr_t)data;
    iov[1].iov_len = datalen;
    pthread_mutex_lock(&wlk);
    for (int i = 0; i < 2;) {
        if (iov[i].iov_len == 0) {
            i++;
            continue;
        }
        w = write(sock, iov[i].iov_base, iov[i].iov_len);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            fatal("the 9P server is gone");
        iov[i].iov_base = (char *)iov[i].iov_base + w;
        iov[i].iov_len -= (size_t)w;
    }
    pthread_mutex_unlock(&wlk);

    pthread_mutex_lock(&lk);
    while (!c->done)
        pthread_cond_wait(&c->cv, &lk);
    c->waiting = 0;
    pthread_mutex_unlock(&lk);
    if (c->flushed)
        return -EINTR;
    if (c->rxlen < 7)
        return -EPROTO;
    if (c->rx[4] == Rerror) {
        unsigned n = c->rxlen >= 9 ? g2(c->rx + 7) : 0;

        if (9 + n > c->rxlen)
            return -EPROTO;
        return -error_number((const char *)c->rx + 9, n);
    }
    if (c->rx[4] != type + 1)
        return -EPROTO;
    return 0;
}

/* The one reader of the socket: hands each answer to the call that waits. */
static void *reader(void *arg)
{
    static uint8_t scratch[MSIZE];
    uint8_t hdr[7];

    (void)arg;
    for (;;) {
        struct call *c = NULL;
        uint32_t size;
        unsigned tag;
        uint8_t *into = scratch;

        if (full_read(sock, hdr, 7) < 0)
            fatal("the 9P server is gone");
        size = g4(hdr);
        tag = g2(hdr + 5);
        if (size < 7 || size > msize)
            fatal("bad message size %u from the 9P server", size);
        pthread_mutex_lock(&lk);
        if (tag < MAXWORKERS)
            c = calls[tag];
        else if (tag >= FLUSHTAG && tag < FLUSHTAG + MAXWORKERS)
            c = flushes[tag - FLUSHTAG];
        if (c && (!c->waiting || c->done))
            c = NULL;
        if (c)
            into = c->rx;
        pthread_mutex_unlock(&lk);
        /* A waiting call does not touch its buffer until it is done. */
        memcpy(into, hdr, 7);
        if (full_read(sock, into + 7, size - 7) < 0)
            fatal("the 9P server is gone");
        if (!c)
            continue;
        pthread_mutex_lock(&lk);
        if (c->done) {
            /* Given up meanwhile (flushed): the answer is dropped. */
            pthread_mutex_unlock(&lk);
            continue;
        }
        if (c->target) {
            struct call *t = c->target;

            if (t->waiting && !t->done && t->gen == c->target_gen) {
                t->flushed = 1;
                t->done = 1;
                pthread_cond_signal(&t->cv);
            }
        }
        c->rxlen = size;
        c->done = 1;
        pthread_cond_signal(&c->cv);
        pthread_mutex_unlock(&lk);
    }
    return NULL;
}

/* ---- fids and nodes ---- */

static uint32_t *free_fids;
static size_t nfree_fids, cap_free_fids;
static uint32_t next_fid = 1; /* 0 is the root */

static uint32_t new_fid(void)
{
    uint32_t f;

    pthread_mutex_lock(&tlk);
    f = nfree_fids ? free_fids[--nfree_fids] : next_fid++;
    pthread_mutex_unlock(&tlk);
    return f;
}

static void put_fid(uint32_t f)
{
    pthread_mutex_lock(&tlk);
    if (nfree_fids == cap_free_fids) {
        cap_free_fids = cap_free_fids ? cap_free_fids * 2 : 256;
        free_fids = realloc(free_fids, cap_free_fids * sizeof(uint32_t));
        if (!free_fids)
            fatal("out of memory");
    }
    free_fids[nfree_fids++] = f;
    pthread_mutex_unlock(&tlk);
}

struct node {
    uint64_t qpath, nlookup;
    uint32_t fid;
    int dir, hashed;
    char *path; /* callers mode: its names from the root, "a/b" */
    struct node *next; /* same hash bucket */
};

#define NBUCKET 4096
static struct node *buckets[NBUCKET];
static struct node root;

static struct node *node_of(uint64_t nodeid)
{
    return nodeid == FUSE_ROOT_ID ? &root : (struct node *)(uintptr_t)nodeid;
}

static uint64_t id_of(struct node *n)
{
    return n == &root ? FUSE_ROOT_ID : (uint64_t)(uintptr_t)n;
}

/*
 * "callers" mode (DESIGN.md, section 10): the server gives every calling
 * process a tree of its own, so nothing is done through a fid that hangs off
 * another caller's tree. Each calling process (the kernel's number for it,
 * with every request) has an attach of its own, named "caller=PID"; a file
 * is reached by walking its names from the CALLER's root, each time. The
 * kernel is told to keep no names and no attributes (it asks again, for
 * whoever asks), so what one program looked up is not another's to use.
 */
static int opt_callers;
static const char *opt_uname;
static __thread uint32_t cur_pid; /* the request being served: who asks */
/* How many calling processes have an attach at a time. Far fewer than the
 * fids a server gives one connection: each attach is a fid held. An entry
 * goes when its process is gone (looked for whenever a new one is needed),
 * and the least recently used goes when the table is full. An entry that a
 * request is using at the moment (refs) is never given away: its fid goes
 * only when the last request with it is done. */
#define MAXCALLERS 96
static struct caller {
    uint32_t tgid, fid; /* fid 0: the slot is free */
    unsigned long long start, used, exe; /* exe: which program it is running (an exec is another program) */
    int refs, doomed; /* doomed: not to be found any more; let go when refs is 0 */
} callers[MAXCALLERS];
static pthread_mutex_t callers_lk = PTHREAD_MUTEX_INITIALIZER;
static unsigned long long callers_clock;

static int do_clunk(struct call *c, uint32_t fid);

/* The calling process (not thread), when it started and what it runs: a
 * number that came round again is another process, a process that did an
 * exec is another program; each gets another attach. */
static int caller_identity(uint32_t pid, uint32_t *tgid, unsigned long long *start, unsigned long long *exe)
{
    char path[64], buf[1024], *q;
    struct stat st;
    FILE *f;
    int ok = 0;

    snprintf(path, sizeof(path), "/proc/%u/status", pid);
    if (!(f = fopen(path, "re")))
        return -1;
    while (fgets(buf, sizeof(buf), f))
        if (sscanf(buf, "Tgid: %u", tgid) == 1)
            ok = 1;
    fclose(f);
    if (!ok)
        return -1;
    snprintf(path, sizeof(path), "/proc/%u/stat", *tgid);
    if (!(f = fopen(path, "re")))
        return -1;
    ok = fgets(buf, sizeof(buf), f) && (q = strrchr(buf, ')')) &&
         sscanf(q + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu", start) == 1;
    fclose(f);
    snprintf(path, sizeof(path), "/proc/%u/exe", *tgid);
    *exe = stat(path, &st) == 0 ? ((unsigned long long)st.st_dev << 40) ^ (unsigned long long)st.st_ino : 0;
    return ok ? 0 : -1;
}

static int caller_gone(const struct caller *e)
{
    uint32_t tgid;
    unsigned long long start, exe;

    return caller_identity(e->tgid, &tgid, &start, &exe) < 0 || start != e->start;
}

/* Takes the caller's entry for the length of one walk (caller_put after).
 * Fids to clunk are collected and clunked with the lock let go. */
static int caller_get(struct call *c, struct caller **out)
{
    uint32_t tgid, old[MAXCALLERS];
    unsigned long long start, exe;
    struct caller *e = NULL, *slot = NULL, *lru = NULL;
    char aname[32];
    int rc = 0, nold = 0;

    if (!cur_pid || caller_identity(cur_pid, &tgid, &start, &exe) < 0)
        return -EACCES; /* nobody the kernel names: nobody's tree */
#ifdef SG_MUTANT_9PFS_ONE_CALLER
    {
        static uint32_t tgid0;
        static unsigned long long start0, exe0;

        if (!tgid0)
            tgid0 = tgid, start0 = start, exe0 = exe;
        tgid = tgid0, start = start0, exe = exe0;
    }
#endif
    pthread_mutex_lock(&callers_lk);
    for (int i = 0; i < MAXCALLERS; i++)
        if (callers[i].fid && !callers[i].doomed && callers[i].tgid == tgid) {
#ifdef SG_MUTANT_9PFS_EXEC_SAME
            if (callers[i].start == start)
#else
            if (callers[i].start == start && callers[i].exe == exe)
#endif
                e = &callers[i];
            else
                callers[i].doomed = 1; /* the number, or the process after an exec: not that program */
        }
    if (!e) {
        /* a new one is needed: first, whoever is gone goes */
        for (int i = 0; i < MAXCALLERS; i++)
            if (callers[i].fid && !callers[i].doomed && caller_gone(&callers[i]))
                callers[i].doomed = 1;
        for (int i = 0; i < MAXCALLERS; i++) {
            if (callers[i].fid && callers[i].doomed && callers[i].refs == 0) {
                old[nold++] = callers[i].fid;
                memset(&callers[i], 0, sizeof(callers[i]));
            }
            if (!callers[i].fid && !slot)
                slot = &callers[i];
            if (callers[i].fid && !callers[i].doomed && callers[i].refs == 0 && (!lru || callers[i].used < lru->used))
                lru = &callers[i];
        }
        if (!slot && lru) { /* full of the living: the one used longest ago, if nobody is using it now */
            old[nold++] = lru->fid;
            memset(lru, 0, sizeof(*lru));
            slot = lru;
        }
        if (!slot) {
            rc = -EAGAIN;
        } else {
            uint32_t fid = new_fid();

            snprintf(aname, sizeof(aname), "caller=%u", tgid);
            begin(c, Tattach);
            p4(c, fid);
            p4(c, NOFID);
            pstr(c, opt_uname && *opt_uname ? opt_uname : "none");
            pstr(c, aname);
            rc = rpc(c, NULL, 0);
            if (rc < 0) {
                put_fid(fid);
            } else {
                e = slot;
                e->tgid = tgid;
                e->start = start;
                e->exe = exe;
                e->fid = fid;
            }
        }
    }
    if (e) {
        e->used = ++callers_clock;
        e->refs++;
        *out = e;
    }
    pthread_mutex_unlock(&callers_lk);
    for (int i = 0; i < nold; i++)
        do_clunk(c, old[i]);
    return rc;
}

static void caller_put(struct call *c, struct caller *e)
{
    uint32_t old = 0;

    pthread_mutex_lock(&callers_lk);
    e->refs--;
    if (e->doomed && e->refs == 0) {
        old = e->fid;
        memset(e, 0, sizeof(*e));
    }
    pthread_mutex_unlock(&callers_lk);
    if (old)
        do_clunk(c, old);
}

/* The fid to do something to a node through: the node's own, or in callers
 * mode one walked for this caller (1 is returned: clunk it after). */
static int base_fid(struct call *c, struct node *n, uint32_t *out)
{
    struct caller *who = NULL;
    uint32_t fid;
    const char *q = n->path ? n->path : "";
    int rc, names = 0;

    if (!opt_callers) {
        *out = n->fid;
        return 0;
    }
    for (const char *e = q; *e; e++)
        if (e == q || e[-1] == '/')
            names++;
    if (names > 16)
        return -ENAMETOOLONG;
    if ((rc = caller_get(c, &who)) < 0)
        return rc;
    fid = new_fid();
    begin(c, Twalk);
    p4(c, who->fid);
    p4(c, fid);
    p2(c, (unsigned)names);
    while (*q) {
        char name[256];
        size_t len = strcspn(q, "/");

        snprintf(name, sizeof(name), "%.*s", (int)(len < 255 ? len : 255), q);
        pstr(c, name);
        q += len + (q[len] == '/');
    }
    rc = rpc(c, NULL, 0);
    if (rc == 0 && (c->rxlen < 9 || g2(c->rx + 7) != (unsigned)names))
        rc = -ENOENT; /* not in THIS caller's tree */
    caller_put(c, who); /* the walk is done: the new fid stands by itself */
    if (rc < 0) {
        put_fid(fid);
        return rc;
    }
    *out = fid;
    return 1;
}

static void base_done(struct call *c, int temp, uint32_t fid)
{
    if (temp > 0)
        do_clunk(c, fid);
}

struct p9stat {
    uint8_t qtype;
    uint64_t qpath, length;
    uint32_t mode, atime, mtime;
    const uint8_t *name;
    unsigned namelen;
};

/* One stat record at p (after its own size[2]); 0 if it does not fit. */
static int parse_stat(const uint8_t *p, size_t len, struct p9stat *st)
{
    if (len < 41)
        return 0;
    st->qtype = p[6];
    st->qpath = g8(p + 11);
    st->mode = g4(p + 19);
    st->atime = g4(p + 23);
    st->mtime = g4(p + 27);
    st->length = g8(p + 31);
    st->namelen = g2(p + 39);
    st->name = p + 41;
    return 41 + st->namelen <= len;
}

static void fill_attr(struct fuse_attr *a, const struct p9stat *st)
{
    memset(a, 0, sizeof(*a));
    a->ino = st->qpath;
    a->mode = (st->mode & 0777) | ((st->mode & DMDIR) ? S_IFDIR : S_IFREG);
    a->nlink = (st->mode & DMDIR) ? 2 : 1;
    a->size = (st->mode & DMDIR) ? 0 : st->length;
    a->blocks = (a->size + 511) / 512;
    a->blksize = 4096;
    a->atime = st->atime;
    a->mtime = a->ctime = st->mtime;
    a->uid = (uint32_t)my_uid;
    a->gid = (uint32_t)my_gid;
}

/* ---- 9P operations ---- */

static int do_clunk(struct call *c, uint32_t fid)
{
    int rc;

    begin(c, Tclunk);
    p4(c, fid);
    rc = rpc(c, NULL, 0);
    put_fid(fid);
    return rc;
}

/* newfid becomes fid's file, or the file "name" in directory fid. */
static int do_walk(struct call *c, uint32_t fid, uint32_t newfid, const char *name)
{
    int rc;

    begin(c, Twalk);
    p4(c, fid);
    p4(c, newfid);
    p2(c, name ? 1 : 0);
    if (name)
        pstr(c, name);
    rc = rpc(c, NULL, 0);
    if (rc < 0)
        return rc;
    if (c->rxlen < 9 || g2(c->rx + 7) != (name ? 1u : 0u))
        return -ENOENT;
    return 0;
}

static int do_stat(struct call *c, uint32_t fid, struct p9stat *st)
{
    int rc;

    begin(c, Tstat);
    p4(c, fid);
    rc = rpc(c, NULL, 0);
    if (rc < 0)
        return rc;
    /* size[4] Rstat tag[2] n[2] then the record with its own size[2] */
    if (c->rxlen < 11 || !parse_stat(c->rx + 11, c->rxlen - 11, st))
        return -EPROTO;
    return 0;
}

struct wstat {
    uint32_t mode, mtime, atime;
    uint64_t length;
    const char *name;
};

static int do_wstat(struct call *c, uint32_t fid, const struct wstat *w)
{
    size_t at;

    begin(c, Twstat);
    p4(c, fid);
    at = c->txlen;
    p2(c, 0);           /* n */
    p2(c, 0);           /* the record's size */
    p2(c, 0xffff);      /* type */
    p4(c, 0xffffffffu); /* dev */
    p1(c, 0xff);
    p4(c, 0xffffffffu);
    p8(c, ~(uint64_t)0); /* qid */
    p4(c, w->mode);
    p4(c, w->atime);
    p4(c, w->mtime);
    p8(c, w->length);
    pstr(c, w->name ? w->name : "");
    pstr(c, "");
    pstr(c, "");
    pstr(c, "");
    c->tx[at] = (uint8_t)(c->txlen - at - 2);
    c->tx[at + 1] = (uint8_t)((c->txlen - at - 2) >> 8);
    c->tx[at + 2] = (uint8_t)(c->txlen - at - 4);
    c->tx[at + 3] = (uint8_t)((c->txlen - at - 4) >> 8);
    return rpc(c, NULL, 0);
}

static const struct wstat keep = { 0xffffffffu, 0xffffffffu, 0xffffffffu, ~(uint64_t)0, NULL };

/* Callers mode: a node is a NAME from the root, walked anew in each caller's
 * own tree; so it is found by that name, not by the server's number for the
 * file. A server gives the number of a file that is gone to the next one
 * made (sg-notifyd: the next draft has the last one's), and the same number
 * to different files in different callers' trees: found by number, the node
 * of "post/a" was handed out for "post/b", and everything in the new
 * directory was looked for under the old name and not found. */
static char *child_path(const struct node *parent, const char *name)
{
    size_t len = (parent->path ? strlen(parent->path) : 0) + strlen(name) + 2;
    char *path = xalloc(len);

    snprintf(path, len, "%s%s%s", parent->path && *parent->path ? parent->path : "",
             parent->path && *parent->path ? "/" : "", name);
    return path;
}

static uint64_t path_key(const char *path)
{
    uint64_t h = 1469598103934665603ull;

    for (; *path; path++)
        h = (h ^ (unsigned char)*path) * 1099511628211ull;
    return h;
}

/* Finds or makes the node for "name" in parent, counted once more. */
static int lookup(struct call *c, struct node *parent, const char *name, struct node **out,
                  struct p9stat *st)
{
    uint32_t fid, base;
    struct node *n;
    int rc, temp;
    char *path = NULL;
    uint64_t key;

    if ((temp = base_fid(c, parent, &base)) < 0)
        return temp;
    fid = new_fid();
    rc = do_walk(c, base, fid, name);
    base_done(c, temp, base);
    if (rc < 0) {
        put_fid(fid);
        return rc;
    }
    rc = do_stat(c, fid, st);
    if (rc < 0) {
        do_clunk(c, fid);
        return rc;
    }
#ifdef SG_MUTANT_9PFS_NODE_BY_NUMBER
    key = st->qpath;
#else
    if (opt_callers)
        path = child_path(parent, name);
    key = path ? path_key(path) : st->qpath;
#endif
    pthread_mutex_lock(&tlk);
    for (n = buckets[key % NBUCKET]; n; n = n->next)
        if (n->qpath == key && (!path || (n->path && !strcmp(n->path, path) && n->dir == !!(st->mode & DMDIR))))
            break;
    if (n) {
        n->nlookup++;
    } else {
        n = xalloc(sizeof(*n));
        n->qpath = key; /* (callers mode: the name's key, see child_path) */
        n->fid = opt_callers ? NOFID : fid; /* callers mode: a node keeps no fid, it is walked to each time */
        if (opt_callers) {
            n->path = path ? path : child_path(parent, name);
            path = NULL;
        } else {
            fid = NOFID;
        }
        n->dir = !!(st->mode & DMDIR);
        n->nlookup = 1;
        n->hashed = 1;
        n->next = buckets[key % NBUCKET];
        buckets[key % NBUCKET] = n;
    }
    pthread_mutex_unlock(&tlk);
    free(path);
    if (fid != NOFID)
        do_clunk(c, fid);
    *out = n;
    return 0;
}

static void forget(struct call *c, uint64_t nodeid, uint64_t count)
{
    struct node *n = node_of(nodeid), **pp;
    uint32_t fid = NOFID;

    if (n == &root)
        return;
    pthread_mutex_lock(&tlk);
    n->nlookup = n->nlookup > count ? n->nlookup - count : 0;
    if (n->nlookup == 0) {
        for (pp = &buckets[n->qpath % NBUCKET]; n->hashed && *pp; pp = &(*pp)->next) {
            if (*pp == n) {
                *pp = n->next;
                break;
            }
        }
        fid = n->fid;
        free(n->path);
        free(n);
    }
    pthread_mutex_unlock(&tlk);
    if (fid != NOFID)
        do_clunk(c, fid);
}

struct dirent9 {
    uint64_t qpath;
    int dir;
    unsigned namelen;
    char name[256];
};

struct handle {
    uint32_t fid;
    int dir;
    pthread_mutex_t lock;
    struct dirent9 *ents;
    size_t nents;
    struct handle *later; /* in the list of closes that met "busy" */
    struct handle *prev, *next; /* every open handle, for the end (opened) */
    int tracked;
};

/* Every open handle. The kernel tells a close by a RELEASE that it sends in
 * its own time, and drops the ones not yet answered when the mount goes (a
 * view ending right after a program closed a file). 9P commits at the
 * close: so when the mount is gone, what is still open here is closed in
 * order before this program ends, or a write that was finished would be
 * lost. */
static struct handle *opened;

static void track(struct handle *h)
{
    pthread_mutex_lock(&tlk);
    h->next = opened;
    h->prev = NULL;
    if (opened)
        opened->prev = h;
    opened = h;
    h->tracked = 1;
    pthread_mutex_unlock(&tlk);
}

static int untrack(struct handle *h)
{
    int was;

    pthread_mutex_lock(&tlk);
    was = h->tracked;
    if (was) {
        if (h->prev)
            h->prev->next = h->next;
        else
            opened = h->next;
        if (h->next)
            h->next->prev = h->prev;
        h->tracked = 0;
    }
    pthread_mutex_unlock(&tlk);
    return was;
}

static int open_fid(struct call *c, struct node *n, unsigned omode, struct handle **out)
{
    uint32_t fid, base;
    struct handle *h;
    int rc, temp;

    if ((temp = base_fid(c, n, &base)) < 0)
        return temp;
    fid = new_fid();
    rc = do_walk(c, base, fid, NULL);
    base_done(c, temp, base);
    if (rc < 0) {
        put_fid(fid);
        return rc;
    }
    begin(c, Topen);
    p4(c, fid);
    p1(c, omode);
    rc = rpc(c, NULL, 0);
    if (rc < 0) {
        do_clunk(c, fid);
        return rc;
    }
    h = xalloc(sizeof(*h));
    h->fid = fid;
    h->dir = n->dir;
    pthread_mutex_init(&h->lock, NULL);
    track(h);
    *out = h;
    return 0;
}

static unsigned open_mode(uint32_t flags)
{
    unsigned m = (flags & O_ACCMODE) == O_WRONLY ? OWRITE : (flags & O_ACCMODE) == O_RDWR ? ORDWR : OREAD;

    if (flags & O_TRUNC)
        m |= OTRUNC;
    return m;
}

/* Reads the whole directory: 9P gives it only in order, FUSE asks by position. */
static int load_dir(struct call *c, struct handle *h)
{
    uint64_t off = 0;

    free(h->ents);
    h->ents = NULL;
    h->nents = 0;
    for (;;) {
        uint32_t count, at = 0;
        const uint8_t *d;
        int rc;

        begin(c, Tread);
        p4(c, h->fid);
        p8(c, off);
        p4(c, msize - IOHDRSZ);
        rc = rpc(c, NULL, 0);
        if (rc < 0)
            return rc;
        if (c->rxlen < 11)
            return -EPROTO;
        count = g4(c->rx + 7);
        if (count > c->rxlen - 11)
            return -EPROTO;
        if (count == 0)
            return 0;
        d = c->rx + 11;
        while (at + 2 <= count) {
            unsigned size = g2(d + at);
            struct p9stat st;
            struct dirent9 *e;

            if (at + 2 + size > count || !parse_stat(d + at + 2, size, &st))
                return -EPROTO;
            at += 2 + size;
            if (st.namelen == 0 || st.namelen > 255)
                continue;
            if (h->nents >= MAXDIRENTS)
                return -EOVERFLOW; /* a server that never ends a directory */
            h->ents = realloc(h->ents, (h->nents + 1) * sizeof(*h->ents));
            if (!h->ents)
                fatal("out of memory");
            e = &h->ents[h->nents++];
            e->qpath = st.qpath;
            e->dir = !!(st.mode & DMDIR);
            e->namelen = st.namelen;
            memcpy(e->name, st.name, st.namelen);
            e->name[st.namelen] = 0;
        }
        off += count;
    }
}

/* ---- FUSE requests ---- */

struct worker {
    int index;
    struct call c, fc;
    uint8_t *req, *gather; /* gather: a read put together from short answers (cache) */
};

static void reply(const struct fuse_in_header *in, int err, const void *a, size_t alen, const void *b,
                  size_t blen)
{
    struct fuse_out_header out;
    struct iovec iov[3];
    int n = 1;

    memset(&out, 0, sizeof(out));
    out.unique = in->unique;
    out.error = err;
    if (err) {
        alen = blen = 0;
    }
    out.len = (uint32_t)(sizeof(out) + alen + blen);
    iov[0].iov_base = &out;
    iov[0].iov_len = sizeof(out);
    if (alen) {
        iov[n].iov_base = (void *)(uintptr_t)a;
        iov[n++].iov_len = alen;
    }
    if (blen) {
        iov[n].iov_base = (void *)(uintptr_t)b;
        iov[n++].iov_len = blen;
    }
    /* ENOENT: the request was interrupted and is gone; nothing to do. */
    if (writev(dev, iov, n) < 0 && errno != ENOENT && errno != ENODEV)
        perror("sg-9pfs: reply");
}

static void fill_entry(struct fuse_entry_out *e, struct node *n, const struct p9stat *st)
{
    memset(e, 0, sizeof(*e));
    e->nodeid = id_of(n);
    e->entry_valid = e->attr_valid = opt_cache ? 1 : 0;
    fill_attr(&e->attr, st);
}

static void fill_open(struct fuse_open_out *o, struct handle *h)
{
    memset(o, 0, sizeof(*o));
    o->fh = (uint64_t)(uintptr_t)h;
    if (!h->dir)
        o->open_flags = opt_cache ? FOPEN_KEEP_CACHE : FOPEN_DIRECT_IO;
}

static int remove_name(struct call *c, struct node *parent, const char *name)
{
    uint32_t fid, base;
    int rc, temp;
    uint64_t qpath;

    if ((temp = base_fid(c, parent, &base)) < 0)
        return temp;
    fid = new_fid();
    rc = do_walk(c, base, fid, name);
    base_done(c, temp, base);
    if (rc < 0) {
        put_fid(fid);
        return rc;
    }
    qpath = c->rxlen >= 22 ? g8(c->rx + 14) : 0;
    begin(c, Tremove);
    p4(c, fid);
    rc = rpc(c, NULL, 0);
    put_fid(fid); /* gone either way */
    if (rc == 0) {
        /* The file is gone; a server may give its number to the next file
         * made. That one must not be taken for this one. */
        struct node **pp;
        char *path = opt_callers ? child_path(parent, name) : NULL;

        if (path)
            qpath = path_key(path);
        pthread_mutex_lock(&tlk);
        for (pp = &buckets[qpath % NBUCKET]; *pp; pp = &(*pp)->next) {
            if ((*pp)->qpath == qpath && (!path || ((*pp)->path && !strcmp((*pp)->path, path)))) {
                (*pp)->hashed = 0;
                *pp = (*pp)->next;
                break;
            }
        }
        pthread_mutex_unlock(&tlk);
        free(path);
    }
    return rc;
}

/* Creates "name" in parent. With h, the new file stays open in *h. */
static int create(struct call *c, struct node *parent, const char *name, uint32_t perm, unsigned omode,
                  struct handle **h)
{
    uint32_t fid, base;
    int rc, temp;

    if ((temp = base_fid(c, parent, &base)) < 0)
        return temp;
    fid = new_fid();
    rc = do_walk(c, base, fid, NULL);
    base_done(c, temp, base);
    if (rc < 0) {
        put_fid(fid);
        return rc;
    }
    begin(c, Tcreate);
    p4(c, fid);
    pstr(c, name);
    p4(c, perm);
    p1(c, omode);
    rc = rpc(c, NULL, 0);
    if (rc < 0 || !h) {
        do_clunk(c, fid);
        return rc;
    }
    *h = xalloc(sizeof(**h));
    (*h)->fid = fid;
    (*h)->dir = !!(perm & DMDIR);
    pthread_mutex_init(&(*h)->lock, NULL);
    track(*h);
    return 0;
}

static void release(struct call *c, struct handle *h)
{
#ifdef SGNS_TEST_SLOW_RELEASE /* gates only: a close the kernel tells late */
    usleep(700000);
#endif
    if (!untrack(h))
        return; /* closed at the end already (end_of_mount) */
    do_clunk(c, h->fid);
    pthread_mutex_destroy(&h->lock);
    free(h->ents);
    free(h);
}

/* The mount is gone: close what is open, then end. Once; a server that does
 * not answer does not keep this program. */
static void end_of_mount(struct call *c)
{
    static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;
    struct handle *h;

    pthread_mutex_lock(&once); /* (never unlocked: the others wait here for the exit) */
    alarm(5);
#ifndef SG_MUTANT_9PFS_END_DROPS
    for (;;) {
        pthread_mutex_lock(&tlk);
        h = opened;
        pthread_mutex_unlock(&tlk);
        if (!h)
            break;
        if (untrack(h))
            do_clunk(c, h->fid);
    }
#endif
    exit(0);
}

static void interrupt(struct worker *w, const struct fuse_in_header *in, uint64_t unique)
{
    struct call *t = NULL;
    unsigned gen = 0, tag = 0;

    pthread_mutex_lock(&lk);
    for (int i = 0; i < MAXWORKERS; i++) {
        if (calls[i] && calls[i]->unique == unique && calls[i]->waiting && !calls[i]->done) {
            t = calls[i];
            gen = t->gen;
            tag = t->tag;
            break;
        }
    }
    pthread_mutex_unlock(&lk);
    if (!t) {
        /* Not at the server right now: the kernel asks again if the
         * request is still under way. */
        int busy = 0;

        pthread_mutex_lock(&lk);
        for (int i = 0; i < MAXWORKERS; i++)
            if (calls[i] && calls[i]->unique == unique)
                busy = 1;
        pthread_mutex_unlock(&lk);
        if (busy)
            reply(in, -EAGAIN, NULL, 0, NULL, 0);
        return;
    }
    begin(&w->fc, Tflush);
    p2(&w->fc, tag);
    w->fc.target = t;
    w->fc.target_gen = gen;
    rpc(&w->fc, NULL, 0);
}

static void serve(struct worker *w, size_t len)
{
    struct fuse_in_header *in = (struct fuse_in_header *)(void *)w->req;
    void *arg = w->req + sizeof(*in);
    struct call *c = &w->c;
    struct node *n = node_of(in->nodeid), *child;
    struct p9stat st;
    struct handle *h;
    int rc;

    (void)len;
    cur_pid = in->pid;
    if (opt_callers && (in->opcode == FUSE_RENAME || in->opcode == FUSE_RENAME2)) {
        reply(in, -EPERM, NULL, 0, NULL, 0);
        return;
    }
    switch (in->opcode) {
    case FUSE_LOOKUP: {
        struct fuse_entry_out e;

        rc = lookup(c, n, arg, &child, &st);
        if (rc == 0)
            fill_entry(&e, child, &st);
        reply(in, rc, &e, sizeof(e), NULL, 0);
        break;
    }
    case FUSE_FORGET:
        forget(c, in->nodeid, ((struct fuse_forget_in *)arg)->nlookup);
        break;
    case FUSE_BATCH_FORGET: {
        struct fuse_batch_forget_in *bf = arg;
        struct fuse_forget_one *one = (struct fuse_forget_one *)(void *)((char *)arg + sizeof(*bf));

        for (uint32_t i = 0; i < bf->count; i++)
            forget(c, one[i].nodeid, one[i].nlookup);
        break;
    }
    case FUSE_GETATTR: {
        struct fuse_attr_out ao;
        uint32_t base;
        int temp = base_fid(c, n, &base);

        rc = temp < 0 ? temp : do_stat(c, base, &st);
        base_done(c, temp, base);
        memset(&ao, 0, sizeof(ao));
        ao.attr_valid = opt_cache ? 1 : 0;
        if (rc == 0)
            fill_attr(&ao.attr, &st);
        reply(in, rc, &ao, sizeof(ao), NULL, 0);
        break;
    }
    case FUSE_SETATTR: {
        struct fuse_setattr_in *sa = arg;
        struct fuse_attr_out ao;
        struct wstat ws = keep;
        int any = 0;

        rc = 0;
        if ((sa->valid & FATTR_UID) && sa->uid != my_uid)
            rc = -EPERM;
        if ((sa->valid & FATTR_GID) && sa->gid != my_gid)
            rc = -EPERM;
        if (sa->valid & FATTR_MODE) {
            ws.mode = (sa->mode & 0777) | (n->dir ? DMDIR : 0);
            any = 1;
        }
        if (sa->valid & FATTR_SIZE) {
            ws.length = sa->size;
            any = 1;
        }
        if (sa->valid & FATTR_MTIME) {
            ws.mtime = (sa->valid & FATTR_MTIME_NOW) ? (uint32_t)time(NULL) : (uint32_t)sa->mtime;
            any = 1;
        }
        if (sa->valid & FATTR_ATIME) {
            ws.atime = (sa->valid & FATTR_ATIME_NOW) ? (uint32_t)time(NULL) : (uint32_t)sa->atime;
            any = 1;
        }
        if (rc == 0) {
            uint32_t base;
            int temp = base_fid(c, n, &base);

            rc = temp < 0 ? temp : 0;
            if (rc == 0 && any)
                rc = do_wstat(c, base, &ws);
            if (rc == 0)
                rc = do_stat(c, base, &st);
            base_done(c, temp, base);
        }
        memset(&ao, 0, sizeof(ao));
        ao.attr_valid = opt_cache ? 1 : 0;
        if (rc == 0)
            fill_attr(&ao.attr, &st);
        reply(in, rc, &ao, sizeof(ao), NULL, 0);
        break;
    }
    case FUSE_OPEN:
    case FUSE_OPENDIR: {
        struct fuse_open_in *oi = arg;
        struct fuse_open_out oo;

        rc = open_fid(c, n, in->opcode == FUSE_OPENDIR ? OREAD : open_mode(oi->flags), &h);
        if (rc == 0)
            fill_open(&oo, h);
        reply(in, rc, &oo, sizeof(oo), NULL, 0);
        break;
    }
    case FUSE_READ: {
        struct fuse_read_in *ri = arg;
        uint32_t want = ri->size < msize - IOHDRSZ ? ri->size : msize - IOHDRSZ, count, have = 0;

        h = (struct handle *)(uintptr_t)ri->fh;
        /* With the kernel's cache a short answer is the end of the file to
         * it, and a 9P server may answer short anywhere: read on until the
         * request is full or the server says nothing more (a count of 0).
         * Without the cache (the default) the first answer goes back as it
         * is: a file that blocks or has no length is read as the server
         * gives it. */
        for (;;) {
            begin(c, Tread);
            p4(c, h->fid);
            p8(c, ri->offset + have);
            p4(c, want - have);
            rc = rpc(c, NULL, 0);
            if (rc == 0 && (c->rxlen < 11 || (count = g4(c->rx + 7)) > c->rxlen - 11 || count > want - have))
                rc = -EPROTO;
            if (rc < 0)
                break;
            count = g4(c->rx + 7);
            if (!opt_cache || (have == 0 && (count == want || count == 0))) {
                reply(in, 0, c->rx + 11, count, NULL, 0);
                have = UINT32_MAX;
                break;
            }
            memcpy(w->gather + have, c->rx + 11, count);
            have += count;
            if (count == 0 || have == want)
                break;
        }
        if (rc < 0)
            reply(in, rc, NULL, 0, NULL, 0);
        else if (have != UINT32_MAX)
            reply(in, 0, w->gather, have, NULL, 0);
        break;
    }
    case FUSE_WRITE: {
        struct fuse_write_in *wi = arg;
        const uint8_t *data = (const uint8_t *)arg + sizeof(*wi);
        struct fuse_write_out wo;
        uint32_t done = 0;

        h = (struct handle *)(uintptr_t)wi->fh;
        rc = 0;
        while (done < wi->size) {
            uint32_t chunk = wi->size - done, count;

            if (chunk > msize - IOHDRSZ)
                chunk = msize - IOHDRSZ;
            begin(c, Twrite);
            p4(c, h->fid);
            p8(c, wi->offset + done);
            p4(c, chunk);
            rc = rpc(c, data + done, chunk);
            if (rc < 0)
                break;
            count = c->rxlen >= 11 ? g4(c->rx + 7) : 0;
            if (count == 0 || count > chunk) {
                rc = -EIO;
                break;
            }
            done += count;
        }
        memset(&wo, 0, sizeof(wo));
        wo.size = done;
        reply(in, done ? 0 : rc, &wo, sizeof(wo), NULL, 0);
        break;
    }
    case FUSE_READDIR: {
        struct fuse_read_in *ri = arg;
        static _Thread_local char out[65536];
        size_t used = 0, max = ri->size < sizeof(out) ? ri->size : sizeof(out);

        h = (struct handle *)(uintptr_t)ri->fh;
        pthread_mutex_lock(&h->lock);
        rc = ri->offset == 0 ? load_dir(c, h) : 0;
        for (size_t i = (size_t)ri->offset; rc == 0 && i < h->nents; i++) {
            struct dirent9 *e = &h->ents[i];
            size_t need = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + e->namelen);
            struct fuse_dirent d;

            if (used + need > max)
                break;
            memset(&d, 0, sizeof(d));
            d.ino = e->qpath;
            d.off = i + 1;
            d.namelen = e->namelen;
            d.type = (e->dir ? S_IFDIR : S_IFREG) >> 12;
            memset(out + used, 0, need);
            memcpy(out + used, &d, FUSE_NAME_OFFSET);
            memcpy(out + used + FUSE_NAME_OFFSET, e->name, e->namelen);
            used += need;
        }
        pthread_mutex_unlock(&h->lock);
        reply(in, rc, out, used, NULL, 0);
        break;
    }
    case FUSE_RELEASE:
    case FUSE_RELEASEDIR:
        release(c, (struct handle *)(uintptr_t)((struct fuse_release_in *)arg)->fh);
        reply(in, 0, NULL, 0, NULL, 0);
        break;
    case FUSE_CREATE: {
        struct fuse_create_in *ci = arg;
        const char *name = (const char *)arg + sizeof(*ci);
        struct {
            struct fuse_entry_out e;
            struct fuse_open_out o;
        } out;

        rc = create(c, n, name, ci->mode & 0777, open_mode(ci->flags) & ~(unsigned)OTRUNC, &h);
        if (rc == -EEXIST && !(ci->flags & O_EXCL)) {
            /* Made by someone else since the kernel looked: open it. */
            rc = lookup(c, n, name, &child, &st);
            if (rc == 0) {
                rc = open_fid(c, child, open_mode(ci->flags), &h);
                if (rc < 0)
                    forget(c, id_of(child), 1);
            }
        } else if (rc == 0) {
            rc = lookup(c, n, name, &child, &st);
            if (rc < 0)
                release(c, h);
        }
        if (rc == 0) {
            fill_entry(&out.e, child, &st);
            fill_open(&out.o, h);
        }
        reply(in, rc, &out, sizeof(out), NULL, 0);
        break;
    }
    case FUSE_MKNOD:
    case FUSE_MKDIR: {
        struct fuse_entry_out e;
        const char *name;
        uint32_t perm;

        if (in->opcode == FUSE_MKDIR) {
            struct fuse_mkdir_in *mi = arg;

            name = (const char *)arg + sizeof(*mi);
            perm = (mi->mode & 0777) | DMDIR;
        } else {
            struct fuse_mknod_in *mi = arg;

            name = (const char *)arg + sizeof(*mi);
            perm = mi->mode & 0777;
            if (!S_ISREG(mi->mode)) {
                reply(in, -EPERM, NULL, 0, NULL, 0);
                break;
            }
        }
        rc = create(c, n, name, perm, OREAD, NULL);
        if (rc == 0)
            rc = lookup(c, n, name, &child, &st);
        if (rc == 0)
            fill_entry(&e, child, &st);
        reply(in, rc, &e, sizeof(e), NULL, 0);
        break;
    }
    case FUSE_UNLINK:
    case FUSE_RMDIR:
        reply(in, remove_name(c, n, arg), NULL, 0, NULL, 0);
        break;
    case FUSE_RENAME:
    case FUSE_RENAME2: {
        uint64_t newdir;
        const char *oldname, *newname;
        uint32_t fid;
        unsigned noreplace = 0;
        struct wstat ws = keep;

        if (in->opcode == FUSE_RENAME) {
            newdir = ((struct fuse_rename_in *)arg)->newdir;
            oldname = (const char *)arg + sizeof(struct fuse_rename_in);
        } else {
            struct fuse_rename2_in *r2 = arg;

            newdir = r2->newdir;
            oldname = (const char *)arg + sizeof(*r2);
            /* RENAME_NOREPLACE is what 9P does by itself. */
            if (r2->flags & ~1u) {
                reply(in, -EINVAL, NULL, 0, NULL, 0);
                break;
            }
            noreplace = r2->flags & 1u;
        }
        newname = oldname + strlen(oldname) + 1;
        /* 9P2000 renames within a directory only (wstat of the name). */
        if (newdir != in->nodeid) {
            reply(in, -EXDEV, NULL, 0, NULL, 0);
            break;
        }
        fid = new_fid();
        rc = do_walk(c, n->fid, fid, oldname);
        if (rc < 0) {
            put_fid(fid);
            reply(in, rc, NULL, 0, NULL, 0);
            break;
        }
        ws.name = newname;
        rc = do_wstat(c, fid, &ws);
        if (rc < 0 && !noreplace && remove_name(c, n, newname) == 0)
            rc = do_wstat(c, fid, &ws); /* rename(2) replaces; 9P does not */
        do_clunk(c, fid);
        reply(in, rc, NULL, 0, NULL, 0);
        break;
    }
    case FUSE_STATFS: {
        struct fuse_statfs_out so;

        memset(&so, 0, sizeof(so));
        so.st.bsize = so.st.frsize = 4096;
        so.st.namelen = 255;
        reply(in, 0, &so, sizeof(so), NULL, 0);
        break;
    }
    case FUSE_FLUSH:
    case FUSE_FSYNC:
    case FUSE_FSYNCDIR:
        reply(in, 0, NULL, 0, NULL, 0);
        break;
    case FUSE_INTERRUPT:
        interrupt(w, in, ((struct fuse_interrupt_in *)arg)->unique);
        break;
    case FUSE_IOCTL:
        reply(in, -ENOTTY, NULL, 0, NULL, 0);
        break;
    case FUSE_DESTROY:
        reply(in, 0, NULL, 0, NULL, 0);
        end_of_mount(c);
        break;
    default:
        /* symlinks, hard links, extended attributes, locks: not in 9P2000 */
        reply(in, -ENOSYS, NULL, 0, NULL, 0);
    }
}

static int nworkers, idle, serving;
static struct handle *to_release; /* closed while every worker was busy (tlk) */
static void *work(void *arg);

static struct worker *new_worker(void)
{
    struct worker *w = xalloc(sizeof(*w));

    w->index = nworkers++;
    w->req = xalloc(REQSIZE);
    w->gather = xalloc(MSIZE);
    w->c.tag = (uint16_t)w->index;
    w->c.tx = xalloc(MSIZE);
    w->c.rx = xalloc(MSIZE);
    pthread_cond_init(&w->c.cv, NULL);
    w->fc.tag = (uint16_t)(FLUSHTAG + (unsigned)w->index);
    w->fc.tx = xalloc(64);
    w->fc.rx = xalloc(MSIZE);
    pthread_cond_init(&w->fc.cv, NULL);
    pthread_mutex_lock(&lk);
    calls[w->index] = &w->c;
    flushes[w->index] = &w->fc;
    pthread_mutex_unlock(&lk);
    return w;
}

static void *work(void *arg)
{
    struct worker *w = arg;

    for (;;) {
        ssize_t n = read(dev, w->req, REQSIZE);
        struct fuse_in_header *in = (struct fuse_in_header *)(void *)w->req;
        struct worker *more = NULL;
        pthread_t t;
        int full, counted = 0;

        if (n < 0) {
            if (errno == EINTR || errno == ENOENT)
                continue;
            if (errno == ENODEV || errno == ECONNABORTED)
                end_of_mount(&w->c); /* unmounted (or the connection ended with requests waiting): the view is gone */
            fatal("/dev/fuse: %s", strerror(errno));
        }
        if ((size_t)n < sizeof(*in))
            fatal("short request from the kernel");
        pthread_mutex_lock(&tlk);
        if (--idle == 0 && nworkers < MAXWORKERS) {
            more = new_worker();
            idle++;
        }
        pthread_mutex_unlock(&tlk);
        if (more && pthread_create(&t, NULL, work, more) != 0) {
            pthread_mutex_lock(&tlk);
            idle--;
            pthread_mutex_unlock(&tlk);
        }
        /* One worker is always left to read the device: with every worker
         * waiting for the server (as many readers of a file that blocks) nobody
         * would read the interrupt that ends one of them, and the mount
         * would be stuck. The request that would take the last worker is
         * answered "busy" unless it is one that never waits for the server. */
        full = 0;
        pthread_mutex_lock(&tlk);
        if (in->opcode != FUSE_INTERRUPT && in->opcode != FUSE_FORGET && in->opcode != FUSE_BATCH_FORGET) {
            if (serving >= MAXWORKERS - 1)
                full = 1;
            else
                serving++, counted = 1;
        }
        pthread_mutex_unlock(&tlk);
        if (full && (in->opcode == FUSE_RELEASE || in->opcode == FUSE_RELEASEDIR)) {
            /* A close cannot be refused (the kernel forgets the file either
             * way): the server is told by the next worker that is free. */
            struct handle *h = (struct handle *)(uintptr_t)((struct fuse_release_in *)(void *)(w->req + sizeof(*in)))->fh;

            pthread_mutex_lock(&tlk);
            h->later = to_release;
            to_release = h;
            pthread_mutex_unlock(&tlk);
            reply(in, 0, NULL, 0, NULL, 0);
        } else if (full) {
            reply(in, -EBUSY, NULL, 0, NULL, 0);
        } else {
            /* closes that met "busy" */
            for (;;) {
                struct handle *h;

                pthread_mutex_lock(&tlk);
                if ((h = to_release))
                    to_release = h->later;
                pthread_mutex_unlock(&tlk);
                if (!h)
                    break;
                release(&w->c, h);
            }
            pthread_mutex_lock(&lk);
            w->c.unique = in->unique;
            pthread_mutex_unlock(&lk);
            serve(w, (size_t)n);
            pthread_mutex_lock(&lk);
            w->c.unique = 0;
            pthread_mutex_unlock(&lk);
        }
        pthread_mutex_lock(&tlk);
        if (counted)
            serving--;
        idle++;
        pthread_mutex_unlock(&tlk);
    }
    return NULL;
}

/* The first request is FUSE_INIT; nothing else is served before it. */
static void fuse_init(struct worker *w)
{
    struct fuse_in_header *in = (struct fuse_in_header *)(void *)w->req;
    struct fuse_init_in *ii = (struct fuse_init_in *)(void *)(w->req + sizeof(*in));
    struct fuse_init_out io;
    ssize_t n;

    do
        n = read(dev, w->req, REQSIZE);
    while (n < 0 && (errno == EINTR || errno == ENOENT));
    if (n < 0)
        fatal("/dev/fuse: %s (is it mounted?)", strerror(errno));
    if ((size_t)n < sizeof(*in) + 8 || in->opcode != FUSE_INIT)
        fatal("the kernel did not start with FUSE_INIT");
    memset(&io, 0, sizeof(io));
    io.major = FUSE_KERNEL_VERSION;
    io.minor = ii->minor < FUSE_KERNEL_MINOR_VERSION ? ii->minor : FUSE_KERNEL_MINOR_VERSION;
    io.max_readahead = ii->max_readahead;
    io.flags = ii->flags & (FUSE_ATOMIC_O_TRUNC | FUSE_BIG_WRITES | FUSE_ASYNC_READ | FUSE_MAX_PAGES |
                           (opt_cache ? FUSE_AUTO_INVAL_DATA : 0u));
    io.max_write = msize - IOHDRSZ;
    io.max_pages = (uint16_t)((msize - IOHDRSZ) / 4096);
    io.max_background = 16;
    io.congestion_threshold = 12;
    io.time_gran = 1000000000;
    if (ii->major != FUSE_KERNEL_VERSION)
        fatal("FUSE protocol %u is not ours", ii->major);
    reply(in, 0, &io, sizeof(io), NULL, 0);
}

int main(int argc, char **argv)
{
    const char *uname = getenv("USER"), *aname = "";
    struct sockaddr_un sa;
    struct worker *w;
    struct call *c;
    struct p9stat st;
    pthread_t t;
    char *opts, *o, *save = NULL;
    int rc;

    if (argc < 3 || argc > 4 || sscanf(argv[1], "/dev/fd/%d", &dev) != 1) {
        fprintf(stderr, "usage: sg-9pfs /dev/fd/N socket [aname=NAME,uname=NAME,cache,callers]\n");
        return 2;
    }
    opts = strdup(argc == 4 ? argv[3] : "");
    for (o = strtok_r(opts, ",", &save); o; o = strtok_r(NULL, ",", &save)) {
        if (!strcmp(o, "cache"))
            opt_cache = 1;
        else if (!strcmp(o, "callers"))
            opt_callers = 1;
        else if (!strncmp(o, "aname=", 6))
            aname = o + 6;
        else if (!strncmp(o, "uname=", 6))
            uname = o + 6;
        else
            fatal("unknown option '%s'", o);
    }
    if (opt_callers && opt_cache)
        fatal("callers and cache do not go together (what one program looked up is not another's)");
    opt_uname = uname;
    my_uid = getuid();
    my_gid = getgid();
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(argv[2]) >= sizeof(sa.sun_path))
        fatal("%s: name too long", argv[2]);
    strcpy(sa.sun_path, argv[2]);
    sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sock < 0 || connect(sock, (struct sockaddr *)&sa, sizeof(sa)) < 0)
        fatal("%s: %s", argv[2], strerror(errno));

    idle = 1;
    w = new_worker();
    c = &w->c;

    /* Tversion, alone on the connection, before the reader thread exists. */
    begin(c, Tversion);
    c->tx[5] = c->tx[6] = 0xff; /* NOTAG */
    p4(c, MSIZE);
    pstr(c, "9P2000");
    c->tx[0] = (uint8_t)c->txlen;
    c->tx[1] = c->tx[2] = c->tx[3] = 0;
    if (write(sock, c->tx, c->txlen) != (ssize_t)c->txlen || full_read(sock, c->rx, 7) < 0)
        fatal("version: the server does not answer");
    c->rxlen = g4(c->rx);
    if (c->rxlen < 19 || c->rxlen > MSIZE || full_read(sock, c->rx + 7, c->rxlen - 7) < 0)
        fatal("version: bad answer");
    if (c->rx[4] != Tversion + 1 || g2(c->rx + 11) < 6 || memcmp(c->rx + 13, "9P2000", 6) ||
        (g2(c->rx + 11) > 6 && c->rx[19] == '.'))
        fatal("the server does not speak 9P2000");
    if (g4(c->rx + 7) < msize)
        msize = g4(c->rx + 7);
    if (msize < 4096 + IOHDRSZ)
        fatal("the server's message size (%u) is too small", msize);
    if (pthread_create(&t, NULL, reader, NULL) != 0)
        fatal("cannot start a thread");

    begin(c, Tattach);
    p4(c, 0);
    p4(c, NOFID);
    pstr(c, uname && *uname ? uname : "none");
    pstr(c, aname);
    rc = rpc(c, NULL, 0);
    if (rc < 0)
        fatal("attach: %s", strerror(-rc));
    rc = do_stat(c, 0, &st);
    if (rc < 0)
        fatal("stat of the root: %s", strerror(-rc));
    root.fid = 0;
    root.qpath = st.qpath;
    root.dir = 1;
    root.nlookup = 1;

    fuse_init(w);
    work(w);
    return 0;
}
