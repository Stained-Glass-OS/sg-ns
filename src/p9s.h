/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * p9s: the small 9P2000 server the session's file servers share (settings,
 * notifications). One thread, one poll loop; a server gives the tree as a
 * handful of functions over node numbers of its own. No library.
 *
 * What it does for every server (section 8's pattern): who may connect is
 * ONE function of the server's (peer_allowed), given the kernel's word for
 * the peer (SO_PEERCRED); limits on message size, fids and connections;
 * reads that wait (an "event" file) without holding the loop, ended by
 * Tflush; no authentication file; names are checked before the server sees
 * them (no "/", no "..", no empty name).
 */
#ifndef P9S_H
#define P9S_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define P9S_MSIZE 65560u
#define P9S_MAXCONN 64
#define P9S_MAXFID 1024 /* per connection (a bridge's one connection carries every program of a view) */
#define P9S_OWNERFID 128 /* fids of one owner on a connection: a program that holds files open uses up its own */
#define P9S_MAXWAIT 256 /* reads that wait, per connection */
#define P9S_OWNERWAIT 8 /* ...and of one owner (one program): its own to use up, nobody else's */
#define P9S_SENDMS 2000 /* a client has this long to take one answer, in all */
#define P9S_BLOCK (-2) /* a read that waits */
#define P9S_DIR 0x80000000u

struct p9s_stat {
    uint64_t node;   /* the server's number for the file: its qid path */
    uint32_t mode;   /* permission bits, P9S_DIR for a directory */
    uint32_t vers;
    uint64_t length;
    const char *name;
};

struct p9s_conn; /* per connection; ->owner is the server's */

struct p9s_ops {
    /* THE one place that says who may connect: the peer's uid, pid (the
     * kernel's word, SO_PEERCRED) and its socket. owner is set for the
     * connection. 0: refused. Nothing else in a server looks at accounts. */
    int (*peer_allowed)(int fd, uid_t uid, pid_t pid, void **owner);
    /* An attach with a name ("caller=PID" from the bridge): whose the tree
     * hanging off it is. NULL: the connection's owner. 0 or -errno. */
    int (*attach)(void *conn_owner, const char *aname, void **owner);
    void (*gone)(void *owner);
    /* 0 or -errno */
    int (*walk)(void *owner, uint64_t dir, const char *name, uint64_t *out);
    int (*stat)(void *owner, uint64_t node, struct p9s_stat *st);
    int (*entry)(void *owner, uint64_t dir, int i, uint64_t *out); /* -ENOENT past the last */
    int (*open)(void *owner, uint64_t node, int write, int trunc, void **handle);
    /* bytes, -errno, or P9S_BLOCK */
    long (*read)(void *owner, uint64_t node, void *handle, uint64_t off, uint32_t count, uint8_t *buf);
    long (*write)(void *owner, uint64_t node, void *handle, uint64_t off, uint32_t count, const uint8_t *buf);
    int (*close)(void *owner, uint64_t node, void *handle); /* -errno: reported at close */
    int (*create)(void *owner, uint64_t dir, const char *name, int isdir, uint64_t *out);
    int (*remove)(void *owner, uint64_t node);
    const char *user;
};

struct p9s_fid {
    uint32_t id;
    uint64_t node;
    void *owner; /* whose it is: the connection's, or the caller's the bridge attached for */
    int used, open;
    int omode; /* how it was opened: 0 read, 1 write, 2 both (kept: a read-only open is not written through) */
    void *handle;
    uint64_t diroff; /* directory reads: the offset the next entry is at */
    int dirnext;
};

struct p9s_wait {
    int used;
    unsigned tag;
    uint32_t fid, count;
    uint64_t off;
};

struct p9s_conn {
    int fd;
    void *owner;
    uint8_t *rx;
    size_t rxlen;
    uint32_t msize;
    struct p9s_fid fids[P9S_MAXFID];
    struct p9s_wait waits[P9S_MAXWAIT];
};

static struct p9s_conn p9s_conns[P9S_MAXCONN];
static const struct p9s_ops *p9s_ops;
static uint8_t p9s_tx[P9S_MSIZE];
static size_t p9s_txlen;
static volatile sig_atomic_t p9s_stop;
/* A second socket to listen on, connectable by a group (mode 0660; the directory it is in says which):
 * for a server whose peer_allowed lets some of them in. NULL: none. */
static const char *p9s_second;

static unsigned p9s_g2(const uint8_t *p) { return (unsigned)p[0] | ((unsigned)p[1] << 8); }
static uint32_t p9s_g4(const uint8_t *p) { return (uint32_t)p9s_g2(p) | ((uint32_t)p9s_g2(p + 2) << 16); }
static uint64_t p9s_g8(const uint8_t *p) { return (uint64_t)p9s_g4(p) | ((uint64_t)p9s_g4(p + 4) << 32); }
static void p9s_p1(unsigned v) { p9s_tx[p9s_txlen++] = (uint8_t)v; }
static void p9s_p2(unsigned v) { p9s_p1(v & 0xff); p9s_p1((v >> 8) & 0xff); }
static void p9s_p4(uint32_t v) { p9s_p2(v & 0xffff); p9s_p2(v >> 16); }
static void p9s_p8(uint64_t v) { p9s_p4((uint32_t)v); p9s_p4((uint32_t)(v >> 32)); }
static void p9s_pstr(const char *s)
{
    size_t n = strlen(s);

    if (n > 255)
        n = 255;
    p9s_p2((unsigned)n);
    memcpy(p9s_tx + p9s_txlen, s, n);
    p9s_txlen += n;
}

static void p9s_begin(unsigned type, unsigned tag)
{
    p9s_txlen = 4;
    p9s_p1(type);
    p9s_p2(tag);
}

static void p9s_drop(struct p9s_conn *c)
{
    if (c->fd < 0)
        return;
    for (int i = 0; i < P9S_MAXFID; i++)
        if (c->fids[i].used && c->fids[i].open && p9s_ops->close)
            p9s_ops->close(c->fids[i].owner, c->fids[i].node, c->fids[i].handle);
    if (p9s_ops->gone)
        p9s_ops->gone(c->owner);
    close(c->fd);
    free(c->rx);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static void p9s_send(struct p9s_conn *c)
{
    size_t off = 0;

    p9s_tx[0] = (uint8_t)p9s_txlen;
    p9s_tx[1] = (uint8_t)(p9s_txlen >> 8);
    p9s_tx[2] = (uint8_t)(p9s_txlen >> 16);
    p9s_tx[3] = (uint8_t)(p9s_txlen >> 24);
    struct timespec t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (off < p9s_txlen) {
        ssize_t n = send(c->fd, p9s_tx + off, p9s_txlen - off, MSG_NOSIGNAL);

        if (n < 0 && errno == EINTR)
            continue;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        /* a client that does not take its answers is let go: also one that takes them a byte at a
         * time (the limit is for the whole answer, not for each piece: this server has one thread) */
        if (n <= 0 || (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 > P9S_SENDMS) {
            p9s_drop(c);
            return;
        }
        off += (size_t)n;
    }
}

static void p9s_error(struct p9s_conn *c, unsigned tag, int err)
{
    p9s_begin(107, tag);
    p9s_pstr(strerror(err < 0 ? -err : err));
    p9s_send(c);
}

static struct p9s_fid *p9s_fid(struct p9s_conn *c, uint32_t id, int make)
{
    struct p9s_fid *free_one = NULL;

    for (int i = 0; i < P9S_MAXFID; i++) {
        if (c->fids[i].used && c->fids[i].id == id)
            return make ? NULL : &c->fids[i];
        if (!c->fids[i].used && !free_one)
            free_one = &c->fids[i];
    }
    if (!make || !free_one)
        return NULL;
    memset(free_one, 0, sizeof(*free_one));
    free_one->used = 1;
    free_one->id = id;
    return free_one;
}

static void p9s_qid(const struct p9s_stat *st)
{
    p9s_p1(st->mode & P9S_DIR ? 0x80 : 0);
    p9s_p4(st->vers);
    p9s_p8(st->node);
}

static int p9s_putstat(void *owner, uint64_t node)
{
    struct p9s_stat st;
    size_t at = p9s_txlen, end;
    int rc;

    memset(&st, 0, sizeof(st));
    if ((rc = p9s_ops->stat(owner, node, &st)) < 0)
        return rc;
    p9s_p2(0); /* size, filled below */
    p9s_p2(0);
    p9s_p4(0);
    p9s_qid(&st);
    p9s_p4(st.mode);
    p9s_p4(0);
    p9s_p4(0);
    p9s_p8(st.mode & P9S_DIR ? 0 : st.length);
    p9s_pstr(st.name ? st.name : "");
    p9s_pstr(p9s_ops->user);
    p9s_pstr(p9s_ops->user);
    p9s_pstr(p9s_ops->user);
    end = p9s_txlen;
    p9s_tx[at] = (uint8_t)(end - at - 2);
    p9s_tx[at + 1] = (uint8_t)((end - at - 2) >> 8);
    return 0;
}

static int p9s_name_ok(const char *s)
{
    return *s && strcmp(s, ".") && strcmp(s, "..") && !strchr(s, '/') && strlen(s) < 200;
}

/* A string of the message; NULL when it does not fit or holds a 0 byte. */
static char *p9s_str(const uint8_t **p, const uint8_t *end, char *buf, size_t size)
{
    unsigned n;

    if (end - *p < 2)
        return NULL;
    n = p9s_g2(*p);
    if ((size_t)(end - *p - 2) < n || n >= size || memchr(*p + 2, 0, n))
        return NULL;
    memcpy(buf, *p + 2, n);
    buf[n] = 0;
    *p += 2 + n;
    return buf;
}

/* A read is answered from the ONE message buffer (p9s_tx), and a read that waits is tried again by
 * p9s_wake. A server's read may itself change something others wait for (sg-notifyd: a read of ctl
 * commits, and the commit closes the notification it replaces, which a reader of "event" waits for).
 * Waking from inside a read would write that reader's answer over the one being made, send it, and then
 * send it once more under the wrong number in place of this read's answer: the reader of ctl waited for
 * ever. So while a read is being answered a wake is only noted, and made when the answer has gone. */
static int p9s_answering, p9s_wake_noted;
static void p9s_wake(void);

static int p9s_read1(struct p9s_conn *c, unsigned tag, struct p9s_fid *f, uint64_t off, uint32_t count);

/* One Tread answered, or kept waiting. 1: answered (or failed), 0: waits. */
static int p9s_read(struct p9s_conn *c, unsigned tag, struct p9s_fid *f, uint64_t off, uint32_t count)
{
    int outer = !p9s_answering, rc;

#ifdef SG_MUTANT_P9S_WAKE_IN_READ
    outer = 0;
#endif
    if (outer)
        p9s_answering = 1;
    rc = p9s_read1(c, tag, f, off, count);
    if (outer) {
        p9s_answering = 0;
        if (p9s_wake_noted)
            p9s_wake();
    }
    return rc;
}

static int p9s_read1(struct p9s_conn *c, unsigned tag, struct p9s_fid *f, uint64_t off, uint32_t count)
{
    struct p9s_stat st;
    long n;

    if (count > c->msize - 24)
        count = c->msize - 24;
    memset(&st, 0, sizeof(st));
    if (p9s_ops->stat(f->owner, f->node, &st) < 0) {
        p9s_error(c, tag, ENOENT);
        return 1;
    }
    p9s_begin(117, tag);
    p9s_p4(0);
    if (st.mode & P9S_DIR) {
        /* entries in order; the offset is the one the last read ended at, or 0 */
        if (off == 0) {
            f->diroff = 0;
            f->dirnext = 0;
        } else if (off != f->diroff) {
            p9s_error(c, tag, EINVAL);
            return 1;
        }
        for (;;) {
            uint64_t child;
            size_t before = p9s_txlen;

            if (p9s_ops->entry(f->owner, f->node, f->dirnext, &child) < 0)
                break;
            if (p9s_txlen + 600 > P9S_MSIZE || p9s_putstat(f->owner, child) < 0) {
                p9s_txlen = before;
                if (p9s_txlen + 600 > P9S_MSIZE)
                    break;
                f->dirnext++; /* gone meanwhile */
                continue;
            }
            if (p9s_txlen - 11 > count) {
                p9s_txlen = before;
                break;
            }
            f->dirnext++;
        }
        n = (long)(p9s_txlen - 11);
        f->diroff += (uint64_t)n;
    } else {
        n = p9s_ops->read(f->owner, f->node, f->handle, off, count, p9s_tx + 11);
        if (n == P9S_BLOCK)
            return 0;
        if (n < 0) {
            p9s_error(c, tag, (int)-n);
            return 1;
        }
        p9s_txlen = 11 + (size_t)n;
    }
    p9s_tx[7] = (uint8_t)n;
    p9s_tx[8] = (uint8_t)(n >> 8);
    p9s_tx[9] = (uint8_t)(n >> 16);
    p9s_tx[10] = (uint8_t)(n >> 24);
    p9s_send(c);
    return 1;
}

/* Something changed: the reads that wait are tried again. */
static void p9s_wake(void)
{
    if (p9s_answering) { /* (from inside a read's answer: after it, see p9s_read) */
        p9s_wake_noted = 1;
        return;
    }
    p9s_wake_noted = 0;
    for (int i = 0; i < P9S_MAXCONN; i++) {
        struct p9s_conn *c = &p9s_conns[i];

        for (int w = 0; c->fd >= 0 && w < P9S_MAXWAIT; w++) {
            struct p9s_fid *f;

            if (!c->waits[w].used)
                continue;
            f = p9s_fid(c, c->waits[w].fid, 0);
            if (!f || p9s_read(c, c->waits[w].tag, f, c->waits[w].off, c->waits[w].count))
                if (c->fd >= 0)
                    c->waits[w].used = 0;
        }
    }
}

static void p9s_request(struct p9s_conn *c, const uint8_t *m, uint32_t size)
{
    const uint8_t *p = m + 7, *end = m + size;
    unsigned type = m[4], tag = p9s_g2(m + 5);
    struct p9s_fid *f, *nf;
    struct p9s_stat st;
    char name[256], more[256];
    int rc;

    memset(&st, 0, sizeof(st));
    switch (type) {
    case 100: /* Tversion */
        if (end - p < 4)
            goto bad;
        c->msize = p9s_g4(p);
        if (c->msize > P9S_MSIZE)
            c->msize = P9S_MSIZE;
        if (c->msize < 1024)
            goto bad;
        p9s_begin(101, tag);
        p9s_p4(c->msize);
        p9s_pstr("9P2000");
        p9s_send(c);
        return;
    case 102: /* Tauth: there is none; who the peer is, the kernel says */
        p9s_error(c, tag, ECONNREFUSED);
        return;
    case 104: /* Tattach */
        if (end - p < 8 || !(nf = p9s_fid(c, p9s_g4(p), 1)))
            goto bad;
        nf->node = 0;
        nf->owner = c->owner;
        p += 8;
        if (!p9s_str(&p, end, name, sizeof(name)) || !p9s_str(&p, end, more, sizeof(more)))
            more[0] = 0;
        if (more[0] && p9s_ops->attach && (rc = p9s_ops->attach(c->owner, more, &nf->owner)) < 0) {
            nf->used = 0;
            p9s_error(c, tag, -rc);
            return;
        }
        if (p9s_ops->stat(nf->owner, 0, &st) < 0) {
            nf->used = 0;
            goto bad;
        }
        p9s_begin(105, tag);
        p9s_qid(&st);
        p9s_send(c);
        return;
    case 108: /* Tflush */
        if (end - p < 2)
            goto bad;
        for (int w = 0; w < P9S_MAXWAIT; w++)
            if (c->waits[w].used && c->waits[w].tag == p9s_g2(p))
                c->waits[w].used = 0;
        p9s_begin(109, tag);
        p9s_send(c);
        return;
    case 110: { /* Twalk */
        uint64_t node;
        unsigned n, i;
        uint8_t qids[16 * 13];
        size_t ql = 0;

        if (end - p < 10 || !(f = p9s_fid(c, p9s_g4(p), 0)) || f->open)
            goto bad;
#ifndef SG_MUTANT_P9S_NO_FID_SHARE
        if (p9s_g4(p + 4) != f->id) { /* a new fid: of this owner's share */
            int mine = 0;

            for (int k = 0; k < P9S_MAXFID; k++)
                if (c->fids[k].used && c->fids[k].owner == f->owner)
                    mine++;
            if (mine >= P9S_OWNERFID) {
                p9s_error(c, tag, EMFILE);
                return;
            }
        }
#endif
        n = p9s_g2(p + 8);
        node = f->node;
        if (n > 16)
            goto bad;
        p += 10;
        for (i = 0; i < n; i++) {
            if (!p9s_str(&p, end, name, sizeof(name)))
                goto bad;
            if (!strcmp(name, "..")) {
                rc = -ENOENT; /* nobody needs it: the kernel knows the parents */
            } else if (!p9s_name_ok(name)) {
                rc = -ENOENT;
            } else {
                rc = p9s_ops->walk(f->owner, node, name, &node);
            }
            if (rc < 0 || p9s_ops->stat(f->owner, node, &st) < 0)
                break;
            qids[ql++] = (uint8_t)(st.mode & P9S_DIR ? 0x80 : 0);
            memcpy(qids + ql, &(uint32_t){ st.vers }, 4);
            ql += 4;
            memcpy(qids + ql, &(uint64_t){ st.node }, 8);
            ql += 8;
        }
        if (i < n && i == 0) {
            p9s_error(c, tag, ENOENT);
            return;
        }
        if (i == n) {
            uint32_t newid = p9s_g4(m + 7 + 4);

            if (newid == f->id) {
                f->node = node;
            } else {
                if (!(nf = p9s_fid(c, newid, 1)))
                    goto bad;
                nf->node = node;
                nf->owner = f->owner;
            }
        }
        p9s_begin(111, tag);
        p9s_p2(i);
        for (unsigned k = 0; k < i; k++) { /* (little-endian hosts only, as the rest of sg-ns) */
            p9s_p1(qids[k * 13]);
            memcpy(p9s_tx + p9s_txlen, qids + k * 13 + 1, 12);
            p9s_txlen += 12;
        }
        p9s_send(c);
        return;
    }
    case 112: /* Topen */
        if (end - p < 5 || !(f = p9s_fid(c, p9s_g4(p), 0)) || f->open)
            goto bad;
        if (p9s_ops->stat(f->owner, f->node, &st) < 0) {
            p9s_error(c, tag, ENOENT);
            return;
        }
        if (!(st.mode & P9S_DIR)) {
            int mode = p[4] & 3, wr = mode == 1 || mode == 2;

            if ((wr && !(st.mode & 0200)) || (mode != 1 && !(st.mode & 0400)) || mode == 3) {
                p9s_error(c, tag, EACCES);
                return;
            }
            rc = p9s_ops->open ? p9s_ops->open(f->owner, f->node, wr, !!(p[4] & 0x10), &f->handle) : 0;
            if (rc < 0) {
                p9s_error(c, tag, -rc);
                return;
            }
            f->omode = mode;
        } else if (p[4] & 3) {
            p9s_error(c, tag, EISDIR);
            return;
        }
        f->open = 1;
        p9s_begin(113, tag);
        p9s_qid(&st);
        p9s_p4(0);
        p9s_send(c);
        return;
    case 114: { /* Tcreate */
        uint64_t node;
        uint32_t perm;

        if (end - p < 4 || !(f = p9s_fid(c, p9s_g4(p), 0)) || f->open)
            goto bad;
        p += 4;
        if (!p9s_str(&p, end, name, sizeof(name)) || end - p < 5)
            goto bad;
        perm = p9s_g4(p);
        if (!p9s_name_ok(name) || !p9s_ops->create) {
            p9s_error(c, tag, EPERM);
            return;
        }
        if ((rc = p9s_ops->create(f->owner, f->node, name, !!(perm & P9S_DIR), &node)) < 0 ||
            (rc = p9s_ops->stat(f->owner, node, &st)) < 0) {
            p9s_error(c, tag, -rc);
            return;
        }
        f->node = node;
        if (!(st.mode & P9S_DIR) && p9s_ops->open &&
            (rc = p9s_ops->open(f->owner, node, 1, 1, &f->handle)) < 0) {
            p9s_error(c, tag, -rc);
            return;
        }
        f->omode = (st.mode & P9S_DIR) ? 0 : 1;
        f->open = 1;
        p9s_begin(115, tag);
        p9s_qid(&st);
        p9s_p4(0);
        p9s_send(c);
        return;
    }
    case 116: /* Tread */
        if (end - p < 16 || !(f = p9s_fid(c, p9s_g4(p), 0)) || !f->open)
            goto bad;
#ifndef SG_MUTANT_P9S_MODE_FORGOTTEN
        if (f->omode == 1) { /* opened for writing only */
            p9s_error(c, tag, EBADF);
            return;
        }
#endif
        if (!p9s_read(c, tag, f, p9s_g8(p + 4), p9s_g4(p + 12)) && c->fd >= 0) {
            int mine = 0;

            /* one owner's waiting reads are its own to use up */
            for (int w = 0; w < P9S_MAXWAIT; w++) {
                struct p9s_fid *wf = c->waits[w].used ? p9s_fid(c, c->waits[w].fid, 0) : NULL;

                if (wf && wf->owner == f->owner)
                    mine++;
            }
            for (int w = 0; w < P9S_MAXWAIT && mine < P9S_OWNERWAIT; w++)
                if (!c->waits[w].used) {
                    c->waits[w] = (struct p9s_wait){ 1, tag, f->id, p9s_g4(p + 12), p9s_g8(p + 4) };
                    return;
                }
            p9s_error(c, tag, EAGAIN); /* more readers waiting than one connection may have */
        }
        return;
    case 118: { /* Twrite */
        uint32_t count;
        long n;

        if (end - p < 16 || !(f = p9s_fid(c, p9s_g4(p), 0)) || !f->open)
            goto bad;
#ifndef SG_MUTANT_P9S_MODE_FORGOTTEN
        if (f->omode == 0) { /* opened for reading: not written through */
            p9s_error(c, tag, EBADF);
            return;
        }
#endif
        count = p9s_g4(p + 12);
        if ((size_t)(end - p - 16) < count || !p9s_ops->write)
            goto bad;
        n = p9s_ops->write(f->owner, f->node, f->handle, p9s_g8(p + 4), count, p + 16);
        if (n < 0) {
            p9s_error(c, tag, (int)-n);
            return;
        }
        p9s_begin(119, tag);
        p9s_p4((uint32_t)n);
        p9s_send(c);
        return;
    }
    case 120: /* Tclunk */
    case 122: /* Tremove */
        if (end - p < 4 || !(f = p9s_fid(c, p9s_g4(p), 0)))
            goto bad;
        rc = 0;
        if (f->open && p9s_ops->close)
            rc = p9s_ops->close(f->owner, f->node, f->handle);
        if (type == 122)
            rc = p9s_ops->remove ? p9s_ops->remove(f->owner, f->node) : -EPERM;
        for (int w = 0; w < P9S_MAXWAIT; w++)
            if (c->waits[w].used && c->waits[w].fid == f->id)
                c->waits[w].used = 0;
        f->used = 0;
        if (rc < 0) {
            p9s_error(c, tag, -rc);
            return;
        }
        p9s_begin(type + 1, tag);
        p9s_send(c);
        return;
    case 124: /* Tstat */
        if (end - p < 4 || !(f = p9s_fid(c, p9s_g4(p), 0)))
            goto bad;
        p9s_begin(125, tag);
        p9s_p2(0);
        if ((rc = p9s_putstat(f->owner, f->node)) < 0) {
            p9s_error(c, tag, -rc);
            return;
        }
        p9s_tx[7] = (uint8_t)(p9s_txlen - 9);
        p9s_tx[8] = (uint8_t)((p9s_txlen - 9) >> 8);
        p9s_send(c);
        return;
    case 126: /* Twstat: nothing can be changed that way (a truncate is the open's) */
        p9s_begin(127, tag);
        p9s_send(c);
        return;
    default:
        break;
    }
bad:
    p9s_error(c, tag, EINVAL);
}

static void p9s_on_stop(int sig)
{
    (void)sig;
    p9s_stop = 1;
}

/* Serves on the socket until a stop signal. tick, if given, runs about
 * every second (expiry). */
static int p9s_serve(const char *path, const struct p9s_ops *ops, void (*tick)(void))
{
    struct sockaddr_un sa;
    struct sigaction act;
    int l, l2 = -1;

    p9s_ops = ops;
    for (int i = 0; i < P9S_MAXCONN; i++)
        p9s_conns[i].fd = -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) {
        fprintf(stderr, "%s: name too long\n", path);
        return 1;
    }
    strcpy(sa.sun_path, path);
    unlink(path);
    l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) < 0 || chmod(path, 0600) < 0 || listen(l, 16) < 0) {
        perror(path);
        return 1;
    }
    if (p9s_second) {
        struct sockaddr_un sb;

        memset(&sb, 0, sizeof(sb));
        sb.sun_family = AF_UNIX;
        if (strlen(p9s_second) >= sizeof(sb.sun_path)) {
            fprintf(stderr, "%s: name too long\n", p9s_second);
            return 1;
        }
        strcpy(sb.sun_path, p9s_second);
        unlink(p9s_second);
        l2 = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (l2 < 0 || bind(l2, (struct sockaddr *)&sb, sizeof(sb)) < 0 || chmod(p9s_second, 0660) < 0 || listen(l2, 16) < 0) {
            perror(p9s_second);
            return 1;
        }
    }
    memset(&act, 0, sizeof(act));
    act.sa_handler = p9s_on_stop;
    sigaction(SIGTERM, &act, NULL);
    sigaction(SIGINT, &act, NULL);
    signal(SIGPIPE, SIG_IGN);
    while (!p9s_stop) {
        struct pollfd pf[P9S_MAXCONN + 2];
        int n = 2;

        pf[0] = (struct pollfd){ l, POLLIN, 0 };
        pf[1] = (struct pollfd){ l2, POLLIN, 0 }; /* (-1: not looked at) */
        for (int i = 0; i < P9S_MAXCONN; i++)
            if (p9s_conns[i].fd >= 0)
                pf[n++] = (struct pollfd){ p9s_conns[i].fd, POLLIN, 0 };
        if (poll(pf, (nfds_t)n, 1000) < 0 && errno != EINTR)
            break;
        if (tick)
            tick();
        for (int which = 0; which < 2; which++) {
            int fd;

            if (!(pf[which].revents & POLLIN))
                continue;
            fd = accept4(which ? l2 : l, NULL, NULL, SOCK_CLOEXEC);
            {
            struct ucred cr;
            socklen_t len = sizeof(cr);
            struct timeval tv = { 2, 0 };
            void *owner = NULL;
            int slot = -1;

            for (int i = 0; i < P9S_MAXCONN && slot < 0; i++)
                if (p9s_conns[i].fd < 0)
                    slot = i;
            /* who the peer is, by the kernel's word; whether it may: the server's one check */
            if (fd >= 0 && (slot < 0 || getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0 ||
                            !ops->peer_allowed(fd, cr.uid, cr.pid, &owner))) {
                close(fd);
            } else if (fd >= 0) {
                setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)); /* a client that does not read */
                p9s_conns[slot].fd = fd;
                p9s_conns[slot].owner = owner;
                p9s_conns[slot].msize = 8192;
                p9s_conns[slot].rx = malloc(P9S_MSIZE);
                p9s_conns[slot].rxlen = 0;
                if (!p9s_conns[slot].rx)
                    p9s_drop(&p9s_conns[slot]);
            }
            }
        }
        for (int k = 2; k < n; k++) {
            struct p9s_conn *c = NULL;
            ssize_t got;

            if (!(pf[k].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            for (int i = 0; i < P9S_MAXCONN; i++)
                if (p9s_conns[i].fd == pf[k].fd)
                    c = &p9s_conns[i];
            if (!c)
                continue;
            got = recv(c->fd, c->rx + c->rxlen, P9S_MSIZE - c->rxlen, MSG_DONTWAIT);
            if (got <= 0) {
                if (got < 0 && (errno == EAGAIN || errno == EINTR))
                    continue;
                p9s_drop(c);
                continue;
            }
            c->rxlen += (size_t)got;
            while (c->fd >= 0 && c->rxlen >= 7) {
                uint32_t size = p9s_g4(c->rx);

                if (size < 7 || size > P9S_MSIZE) {
                    p9s_drop(c);
                    break;
                }
                if (c->rxlen < size)
                    break;
                p9s_request(c, c->rx, size);
                if (c->fd < 0)
                    break;
                memmove(c->rx, c->rx + size, c->rxlen - size);
                c->rxlen -= size;
            }
        }
    }
    for (int i = 0; i < P9S_MAXCONN; i++)
        p9s_drop(&p9s_conns[i]);
    close(l);
    unlink(path);
    if (l2 >= 0) {
        close(l2);
        unlink(p9s_second);
    }
    return 0;
}

#endif
