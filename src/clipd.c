/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sg-clipd: the clipboard as a 9P2000 file server. PROTOTYPE: it holds the
 * data in memory and is not connected to any X or Wayland clipboard.
 *
 *   sg-clipd [-m maxbytes] socket
 *
 *   ctl                   write: "clear", "commit NAME", "drop NAME"; read: status
 *   seq                   the number of the present content, as a line of text
 *   event                 read: waits for content newer than this open has
 *                         seen, then gives its number as a line
 *   text                  the content as plain text (UTF-8). Writing it
 *                         (open with truncation, write, close) sets the
 *                         clipboard to that text alone.
 *   formats/TYPE/SUBTYPE  the content in each format it has (read-only),
 *                         e.g. formats/text/plain, formats/image/png
 *   offer/NAME/TYPE/SUBTYPE
 *                         a new content being put together by a writer:
 *                         mkdir offer/NAME, make the format files, then
 *                         write "commit NAME" to ctl; all formats replace
 *                         the old content at once.
 *
 * Only the server's own user is served, and only from the server's own
 * login session (see DESIGN.md, "The clipboard").
 */
#define _GNU_SOURCE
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

enum {
    Tversion = 100, Tauth = 102, Tattach = 104, Rerror = 107, Tflush = 108, Twalk = 110,
    Topen = 112, Tcreate = 114, Tread = 116, Twrite = 118, Tclunk = 120, Tremove = 122,
    Tstat = 124, Twstat = 126
};
#define DMDIR 0x80000000u
#define MSIZE (65536u + 24u)
#define MAXNAME 64
#define MAXFORMATS 64
#define MAXOFFERS 16
#define MAXCONNS 32
#define MAXWAIT 64

/* ---- the clipboard ---- */

struct blob {
    unsigned refs;
    uint8_t *data;
    size_t len;
    uint64_t path; /* qid */
};

struct format {
    char type[MAXNAME], sub[MAXNAME];
    struct blob *blob;
};

struct content {
    struct format f[MAXFORMATS];
    int n;
    char name[MAXNAME]; /* offers only */
    uint64_t path;      /* offers only: the directory's qid */
    int used;
};

static struct content current, offers[MAXOFFERS];
static uint64_t seq = 1, next_path = 100;
static size_t max_bytes = 16u << 20;
static time_t changed;

static struct blob *blob_new(void)
{
    struct blob *b = calloc(1, sizeof(*b));

    if (!b)
        exit(1);
    b->refs = 1;
    b->path = next_path++;
    return b;
}

static void blob_put(struct blob *b)
{
    if (b && --b->refs == 0) {
        free(b->data);
        free(b);
    }
}

static void content_clear(struct content *c)
{
    for (int i = 0; i < c->n; i++)
        blob_put(c->f[i].blob);
    memset(c, 0, sizeof(*c));
}

static struct format *find_format(struct content *c, const char *type, const char *sub)
{
    for (int i = 0; i < c->n; i++)
        if (!strcmp(c->f[i].type, type) && (!sub || !strcmp(c->f[i].sub, sub)))
            return &c->f[i];
    return NULL;
}

static struct content *find_offer(const char *name)
{
    for (int i = 0; i < MAXOFFERS; i++)
        if (offers[i].used && !strcmp(offers[i].name, name))
            return &offers[i];
    return NULL;
}

static size_t content_bytes(const struct content *c)
{
    size_t n = 0;

    for (int i = 0; i < c->n; i++)
        n += c->f[i].blob->len;
    return n;
}

/* ---- connections and fids ---- */

enum kind { ROOT, CTL, SEQ, EVENT, TEXT, FORMATS, FTYPE, FFILE, OFFERS, OFFER, OTYPE, OFILE };

struct fid {
    uint32_t id;
    enum kind kind;
    char name[MAXNAME], type[MAXNAME], sub[MAXNAME];
    int open, wrote;
    unsigned mode;
    uint64_t seen;     /* EVENT: the number this open has been told */
    int dirnext;       /* directories: the entry the next read starts with */
    uint64_t diroff;   /* ...and the offset that read must name */
    struct blob *blob; /* FFILE, TEXT (read): what was there at open; TEXT (write), OFILE: being written */
    struct fid *next;
};

struct conn {
    int fd;
    uint8_t *in;
    size_t inlen, incap;
    struct fid *fids;
    struct {
        unsigned tag;
        uint32_t fid;
    } wait[MAXWAIT];
    int nwait;
};

static struct conn conns[MAXCONNS];
static uint8_t tx[MSIZE];
static size_t txlen;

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

static void drop_conn(struct conn *c);

static void send_msg(struct conn *c)
{
    size_t off = 0;

    tx[0] = (uint8_t)txlen;
    tx[1] = (uint8_t)(txlen >> 8);
    tx[2] = (uint8_t)(txlen >> 16);
    tx[3] = (uint8_t)(txlen >> 24);
    while (c->fd >= 0 && off < txlen) {
        ssize_t w = send(c->fd, tx + off, txlen - off, MSG_NOSIGNAL);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            drop_conn(c);
            return;
        }
        off += (size_t)w;
    }
}

static void error(struct conn *c, unsigned tag, const char *text)
{
    begin(Rerror, tag);
    pstr(text);
    send_msg(c);
}

static struct fid *get_fid(struct conn *c, uint32_t id)
{
    for (struct fid *f = c->fids; f; f = f->next)
        if (f->id == id)
            return f;
    return NULL;
}

/* A text written through "text" becomes the whole content when its fid goes. */
static void commit_text(struct fid *f);

static void free_fid(struct conn *c, struct fid *f, int commit)
{
    struct fid **pp;

    if (commit && f->kind == TEXT && f->open && (f->mode & 3) != 0 && (f->wrote || (f->mode & 0x10)))
        commit_text(f);
    else if (f->kind != OFILE)
        blob_put(f->blob);
    for (pp = &c->fids; *pp; pp = &(*pp)->next) {
        if (*pp == f) {
            *pp = f->next;
            break;
        }
    }
    for (int i = 0; i < c->nwait; i++)
        if (c->wait[i].fid == f->id)
            c->wait[i--] = c->wait[--c->nwait];
    free(f);
}

static void drop_conn(struct conn *c)
{
    if (c->fd < 0)
        return;
    close(c->fd);
    c->fd = -1;
    while (c->fids)
        free_fid(c, c->fids, 0); /* a writer that vanished set nothing */
    free(c->in);
    c->in = NULL;
    c->inlen = c->incap = 0;
    c->nwait = 0;
}

/* ---- what the files look like ---- */

static int is_dir(enum kind k)
{
    return k == ROOT || k == FORMATS || k == FTYPE || k == OFFERS || k == OFFER || k == OTYPE;
}

static uint64_t hash(const char *a, const char *b)
{
    uint64_t h = 1469598103934665603ull;

    for (; *a; a++)
        h = (h ^ (uint8_t)*a) * 1099511628211ull;
    h = (h ^ 0x2f) * 1099511628211ull;
    for (; b && *b; b++)
        h = (h ^ (uint8_t)*b) * 1099511628211ull;
    return h | ((uint64_t)1 << 63);
}

/* The file a fid names, now: 0 if it is no longer there. */
static int resolve(const struct fid *f, uint64_t *path, uint32_t *vers, uint64_t *len, uint32_t *perm,
                   const char **name)
{
    struct content *o;
    struct format *fm;

    *vers = 0;
    *len = 0;
    *perm = is_dir(f->kind) ? 0500 : 0400;
    switch (f->kind) {
    case ROOT: *path = 1; *name = "/"; return 1;
    case CTL: *path = 2; *name = "ctl"; *perm = 0600; return 1;
    case SEQ: *path = 3; *name = "seq"; *vers = (uint32_t)seq; return 1;
    case EVENT: *path = 4; *name = "event"; return 1;
    case TEXT:
        *path = 5;
        *name = "text";
        *perm = 0600;
        *vers = (uint32_t)seq;
        fm = find_format(&current, "text", "plain");
        *len = fm ? fm->blob->len : 0;
        return 1;
    case FORMATS: *path = 6; *name = "formats"; *vers = (uint32_t)seq; return 1;
    case OFFERS: *path = 7; *name = "offer"; *perm = 0700; return 1;
    case FTYPE:
        if (!find_format(&current, f->type, NULL))
            return 0;
        *path = hash("f", f->type) ^ seq;
        *name = f->type;
        return 1;
    case FFILE:
        /* A fid opened before the content changed keeps what it opened. */
        if (!f->blob && !(fm = find_format(&current, f->type, f->sub)))
            return 0;
        *path = f->blob ? f->blob->path : fm->blob->path;
        *len = f->blob ? f->blob->len : fm->blob->len;
        *name = f->sub;
        return 1;
    case OFFER:
        if (!(o = find_offer(f->name)))
            return 0;
        *path = o->path;
        *name = f->name;
        *perm = 0700;
        return 1;
    case OTYPE:
        if (!(o = find_offer(f->name)) || !find_format(o, f->type, NULL))
            return 0;
        *path = hash(f->name, f->type) ^ o->path;
        *name = f->type;
        *perm = 0700;
        return 1;
    case OFILE:
        if (!(o = find_offer(f->name)) || !(fm = find_format(o, f->type, f->sub)))
            return 0;
        *path = fm->blob->path;
        *len = fm->blob->len;
        *name = f->sub;
        *perm = 0600;
        return 1;
    }
    return 0;
}

static int pqid(const struct fid *f)
{
    uint64_t path, len;
    uint32_t vers, perm;
    const char *name;

    if (!resolve(f, &path, &vers, &len, &perm, &name))
        return 0;
    p1(is_dir(f->kind) ? 0x80 : 0);
    p4(vers);
    p8(path);
    return 1;
}

static int pstat(const struct fid *f)
{
    uint64_t path, len;
    uint32_t vers, perm;
    const char *name;
    size_t at = txlen;

    if (!resolve(f, &path, &vers, &len, &perm, &name))
        return 0;
    p2(0);
    p2(0);
    p4(0);
    p1(is_dir(f->kind) ? 0x80 : 0);
    p4(vers);
    p8(path);
    p4(perm | (is_dir(f->kind) ? DMDIR : 0));
    p4((uint32_t)changed);
    p4((uint32_t)changed);
    p8(len);
    pstr(name);
    pstr("me");
    pstr("me");
    pstr("me");
    tx[at] = (uint8_t)(txlen - at - 2);
    tx[at + 1] = (uint8_t)((txlen - at - 2) >> 8);
    return 1;
}

static int good_name(const char *s)
{
    size_t n = strlen(s);

    if (n == 0 || n >= MAXNAME || s[0] == '.')
        return 0;
    for (; *s; s++)
        if ((uint8_t)*s <= ' ' || *s == '/' || *s == 0x7f)
            return 0;
    return 1;
}

/* One step from a directory; 0 if there is no such file. */
static int step(struct fid *f, const char *name)
{
    struct content *o;

    if (!strcmp(name, "..")) {
        switch (f->kind) {
        case FTYPE: f->kind = FORMATS; break;
        case FFILE: f->kind = FTYPE; break;
        case OFFER: f->kind = OFFERS; break;
        case OTYPE: f->kind = OFFER; break;
        case OFILE: f->kind = OTYPE; break;
        default: f->kind = ROOT;
        }
        return 1;
    }
    if (!good_name(name))
        return 0;
    switch (f->kind) {
    case ROOT:
        if (!strcmp(name, "ctl")) f->kind = CTL;
        else if (!strcmp(name, "seq")) f->kind = SEQ;
        else if (!strcmp(name, "event")) f->kind = EVENT;
        else if (!strcmp(name, "text")) f->kind = TEXT;
        else if (!strcmp(name, "formats")) f->kind = FORMATS;
        else if (!strcmp(name, "offer")) f->kind = OFFERS;
        else return 0;
        return 1;
    case FORMATS:
        if (!find_format(&current, name, NULL))
            return 0;
        strcpy(f->type, name);
        f->kind = FTYPE;
        return 1;
    case FTYPE:
        if (!find_format(&current, f->type, name))
            return 0;
        strcpy(f->sub, name);
        f->kind = FFILE;
        return 1;
    case OFFERS:
        if (!find_offer(name))
            return 0;
        strcpy(f->name, name);
        f->kind = OFFER;
        return 1;
    case OFFER:
        if (!(o = find_offer(f->name)) || !find_format(o, name, NULL))
            return 0;
        strcpy(f->type, name);
        f->kind = OTYPE;
        return 1;
    case OTYPE:
        if (!(o = find_offer(f->name)) || !find_format(o, f->type, name))
            return 0;
        strcpy(f->sub, name);
        f->kind = OFILE;
        return 1;
    default:
        return 0;
    }
}

/* ---- changes ---- */

static void answer_event(struct conn *c, unsigned tag, struct fid *f)
{
    char line[32];
    int n = snprintf(line, sizeof(line), "%llu\n", (unsigned long long)seq);

    f->seen = seq;
    begin(Tread + 1, tag);
    p4((uint32_t)n);
    memcpy(tx + txlen, line, (size_t)n);
    txlen += (size_t)n;
    send_msg(c);
}

/* The content changed: every reader waiting on "event" is told. */
static void changed_now(void)
{
    seq++;
    changed = time(NULL);
    for (int i = 0; i < MAXCONNS; i++) {
        struct conn *c = &conns[i];

        while (c->fd >= 0 && c->nwait > 0) {
            struct fid *f = get_fid(c, c->wait[c->nwait - 1].fid);
            unsigned tag = c->wait[--c->nwait].tag;

            if (f)
                answer_event(c, tag, f);
        }
    }
}

static void commit_text(struct fid *f)
{
    struct blob *b = f->blob ? f->blob : blob_new();

    f->blob = NULL;
    content_clear(&current);
    if (b->len) {
        strcpy(current.f[0].type, "text");
        strcpy(current.f[0].sub, "plain");
        current.f[0].blob = b;
        current.n = 1;
    } else {
        blob_put(b); /* an empty text is an empty clipboard */
    }
    changed_now();
}

static const char *ctl_command(char *line)
{
    char *arg = strchr(line, ' ');
    struct content *o;

    if (arg)
        *arg++ = 0;
    if (!strcmp(line, "clear") && !arg) {
        content_clear(&current);
        changed_now();
        return NULL;
    }
    if (!strcmp(line, "commit") && arg) {
        if (!(o = find_offer(arg)))
            return "no such offer";
        for (int i = 0; i < o->n; i++) {
            if (!o->f[i].sub[0]) { /* a type directory nothing was put in */
                blob_put(o->f[i].blob);
                o->f[i--] = o->f[--o->n];
            }
        }
        if (o->n == 0)
            return "the offer is empty";
        content_clear(&current);
        current = *o;
        current.used = 0;
        memset(o, 0, sizeof(*o));
        changed_now();
        return NULL;
    }
    if (!strcmp(line, "drop") && arg) {
        if (!(o = find_offer(arg)))
            return "no such offer";
        content_clear(o);
        return NULL;
    }
    return "unknown command (clear, commit NAME, drop NAME)";
}

static const char *blob_write(struct blob *b, const struct content *in, uint64_t off, const uint8_t *data,
                              uint32_t count)
{
    size_t others = in ? content_bytes(in) - b->len : 0;

    if (off > max_bytes || off + count > max_bytes || others + off + count > max_bytes)
        return "file too large";
    if (off + count > b->len) {
        b->data = realloc(b->data, (size_t)off + count);
        if (!b->data)
            exit(1);
        if (off > b->len)
            memset(b->data + b->len, 0, (size_t)off - b->len);
        b->len = (size_t)off + count;
    }
    memcpy(b->data + off, data, count);
    return NULL;
}

/* ---- directories ---- */

/* Entry number i of directory f as a fid-like description; 0 past the end. */
static int dir_entry(const struct fid *f, int i, struct fid *e)
{
    static const enum kind top[] = { CTL, SEQ, EVENT, TEXT, FORMATS, OFFERS };
    struct content *c = &current;
    int seen = 0;

    *e = *f;
    e->blob = NULL;
    switch (f->kind) {
    case ROOT:
        if (i >= 6)
            return 0;
        e->kind = top[i];
        return 1;
    case OFFERS:
        for (int k = 0; k < MAXOFFERS; k++) {
            if (offers[k].used && seen++ == i) {
                strcpy(e->name, offers[k].name);
                e->kind = OFFER;
                return 1;
            }
        }
        return 0;
    case OFFER:
    case FORMATS:
        if (f->kind == OFFER && !(c = find_offer(f->name)))
            return 0;
        for (int k = 0; k < c->n; k++) {
            int dup = 0;

            for (int j = 0; j < k; j++)
                dup |= !strcmp(c->f[j].type, c->f[k].type);
            if (!dup && seen++ == i) {
                strcpy(e->type, c->f[k].type);
                e->kind = f->kind == OFFER ? OTYPE : FTYPE;
                return 1;
            }
        }
        return 0;
    case OTYPE:
    case FTYPE:
        if (f->kind == OTYPE && !(c = find_offer(f->name)))
            return 0;
        for (int k = 0; k < c->n; k++) {
            if (!strcmp(c->f[k].type, f->type) && seen++ == i) {
                strcpy(e->sub, c->f[k].sub);
                e->kind = f->kind == OTYPE ? OFILE : FFILE;
                return 1;
            }
        }
        return 0;
    default:
        return 0;
    }
}

/* ---- requests ---- */

static char *str(const uint8_t *p, const uint8_t *end, const uint8_t **next, char *buf, size_t size)
{
    unsigned n;

    if (p + 2 > end || p + 2 + (n = g2(p)) > end || n >= size)
        return NULL;
    memcpy(buf, p + 2, n);
    buf[n] = 0;
    *next = p + 2 + n;
    return buf;
}

static void request(struct conn *c, const uint8_t *m, uint32_t size)
{
    unsigned type = m[4], tag = g2(m + 5);
    const uint8_t *p = m + 7, *end = m + size;
    uint32_t id = size >= 11 ? g4(p) : 0xffffffffu;
    struct fid *f = get_fid(c, id);
    char name[256];

    switch (type) {
    case Tversion: {
        uint32_t ms = size >= 13 ? g4(p) : 0;
        char *v = size >= 13 ? str(p + 4, end, &p, name, sizeof(name)) : NULL;

        while (c->fids)
            free_fid(c, c->fids, 0);
        begin(Tversion + 1, tag);
        p4(ms < MSIZE ? ms : MSIZE);
        pstr(v && !strncmp(v, "9P2000", 6) && ms >= 256 ? "9P2000" : "unknown");
        send_msg(c);
        break;
    }
    case Tauth:
        error(c, tag, "authentication not required");
        break;
    case Tattach:
        if (f) {
            error(c, tag, "fid in use");
            break;
        }
        f = calloc(1, sizeof(*f));
        if (!f)
            exit(1);
        f->id = id;
        f->kind = ROOT;
        f->next = c->fids;
        c->fids = f;
        begin(Tattach + 1, tag);
        pqid(f);
        send_msg(c);
        break;
    case Tflush: {
        unsigned old = size >= 9 ? g2(p) : 0xffff;

        for (int i = 0; i < c->nwait; i++)
            if (c->wait[i].tag == old)
                c->wait[i--] = c->wait[--c->nwait];
        begin(Tflush + 1, tag);
        send_msg(c);
        break;
    }
    case Twalk: {
        uint32_t newid;
        unsigned n, done = 0;
        struct fid w, *nf;
        uint8_t qids[16 * 13];
        size_t ql = 0;

        if (!f || size < 17 || (n = g2(p + 8)) > 16 || f->open) {
            error(c, tag, f ? "bad walk" : "unknown fid");
            break;
        }
        newid = g4(p + 4);
        p += 10;
        w = *f;
        w.blob = NULL;
        for (; done < n; done++) {
            size_t save = txlen;

            if (!str(p, end, &p, name, sizeof(name)) || !is_dir(w.kind) || !step(&w, name))
                break;
            txlen = 0;
            pqid(&w);
            memcpy(qids + ql, tx, 13);
            ql += 13;
            txlen = save;
        }
        if (done < n && done == 0) {
            error(c, tag, "file not found");
            break;
        }
        if (done == n) {
            nf = newid == id ? f : get_fid(c, newid);
            if (nf && nf != f) {
                error(c, tag, "fid in use");
                break;
            }
            if (!nf) {
                nf = calloc(1, sizeof(*nf));
                if (!nf)
                    exit(1);
                nf->next = c->fids;
                c->fids = nf;
            }
            w.next = nf->next;
            *nf = w;
            nf->id = newid;
            nf->open = 0;
        }
        begin(Twalk + 1, tag);
        p2(done);
        memcpy(tx + txlen, qids, ql);
        txlen += ql;
        send_msg(c);
        break;
    }
    case Topen: {
        unsigned mode = size >= 12 ? p[4] : 0, acc;
        struct format *fm;
        uint64_t path, len;
        uint32_t vers, perm;
        const char *nm;

        acc = mode & 3;
        if (!f || f->open || !resolve(f, &path, &vers, &len, &perm, &nm)) {
            error(c, tag, f ? "file not found" : "unknown fid");
            break;
        }
        /* what may be written: ctl, text, and an offer's files */
        if ((acc != 0 || (mode & 0x10)) && f->kind != CTL && f->kind != TEXT && f->kind != OFILE) {
            error(c, tag, "permission denied");
            break;
        }
        if (f->kind == FFILE || (f->kind == TEXT && acc == 0)) {
            fm = find_format(&current, f->kind == TEXT ? "text" : f->type,
                             f->kind == TEXT ? "plain" : f->sub);
            if (fm) {
                f->blob = fm->blob;
                f->blob->refs++;
            }
        } else if (f->kind == TEXT) {
            f->blob = blob_new(); /* a new text; the old one stays until close */
        } else if (f->kind == OFILE) {
            f->blob = find_format(find_offer(f->name), f->type, f->sub)->blob;
            if (mode & 0x10)
                f->blob->len = 0;
        } else if (f->kind == EVENT) {
            f->seen = seq;
        }
        f->open = 1;
        f->mode = mode;
        begin(Topen + 1, tag);
        pqid(f);
        p4(0);
        send_msg(c);
        break;
    }
    case Tcreate: {
        uint32_t perm;
        struct content *o;

        if (!f || f->open || !str(p + 4, end, &p, name, sizeof(name)) || p + 5 > end) {
            error(c, tag, "bad create");
            break;
        }
        perm = g4(p);
        if (!good_name(name)) {
            error(c, tag, "bad name");
            break;
        }
        if (f->kind == OFFERS && (perm & DMDIR)) {
            if (find_offer(name)) {
                error(c, tag, "file exists");
                break;
            }
            o = NULL;
            for (int i = 0; i < MAXOFFERS && !o; i++)
                if (!offers[i].used)
                    o = &offers[i];
            if (!o) {
                error(c, tag, "too many offers");
                break;
            }
            memset(o, 0, sizeof(*o));
            o->used = 1;
            o->path = next_path++;
            strcpy(o->name, name);
            strcpy(f->name, name);
            f->kind = OFFER;
        } else if (f->kind == OFFER && (perm & DMDIR)) {
            /* a type directory exists once it has a file: remember the wish */
            if (!find_offer(f->name)) {
                error(c, tag, "file not found");
                break;
            }
            strcpy(f->type, name);
            o = find_offer(f->name);
            if (find_format(o, name, NULL)) {
                error(c, tag, "file exists");
                break;
            }
            if (o->n == MAXFORMATS) {
                error(c, tag, "too many formats");
                break;
            }
            /* held by an empty placeholder until a real file is made */
            strcpy(o->f[o->n].type, name);
            o->f[o->n].sub[0] = 0;
            o->f[o->n++].blob = blob_new();
            f->kind = OTYPE;
        } else if (f->kind == OTYPE && !(perm & DMDIR)) {
            struct format *fm;

            o = find_offer(f->name);
            if (!o || !find_format(o, f->type, NULL)) {
                error(c, tag, "file not found");
                break;
            }
            if (find_format(o, f->type, name)) {
                error(c, tag, "file exists");
                break;
            }
            fm = find_format(o, f->type, "");
            if (!fm) {
                if (o->n == MAXFORMATS) {
                    error(c, tag, "too many formats");
                    break;
                }
                fm = &o->f[o->n++];
                strcpy(fm->type, f->type);
                fm->blob = blob_new();
            }
            strcpy(fm->sub, name);
            strcpy(f->sub, name);
            f->kind = OFILE;
            f->blob = fm->blob;
        } else {
            error(c, tag, "permission denied");
            break;
        }
        f->open = 1;
        f->mode = p[4];
        begin(Tcreate + 1, tag);
        pqid(f);
        p4(0);
        send_msg(c);
        break;
    }
    case Tread: {
        uint64_t off;
        uint32_t count;
        char text[256];
        const uint8_t *src = NULL;
        size_t len = 0;

        if (!f || !f->open || size < 23) {
            error(c, tag, "fid not open");
            break;
        }
        off = g8(p + 4);
        count = g4(p + 12);
        if (count > MSIZE - 24)
            count = MSIZE - 24;
        if (is_dir(f->kind)) {
            /* whole entries; offset 0 or where the last read ended */
            int i = 0;
            size_t start;
            struct fid e;

            if (off != 0 && off != f->diroff) {
                error(c, tag, "bad offset in directory read");
                break;
            }
            if (off != 0)
                i = f->dirnext;
            begin(Tread + 1, tag);
            p4(0);
            start = txlen;
            for (; dir_entry(f, i, &e); i++) {
                size_t before = txlen;

                /* a type directory that has no file yet is not listed */
                if ((e.kind == OFILE || e.kind == FFILE) && !e.sub[0])
                    continue;
                if (txlen + 400 > MSIZE)
                    break;
                if (!pstat(&e)) {
                    txlen = before;
                    continue;
                }
                if (txlen - start > count) {
                    txlen = before;
                    break;
                }
            }
            tx[7] = (uint8_t)(txlen - start);
            tx[8] = (uint8_t)((txlen - start) >> 8);
            tx[9] = (uint8_t)((txlen - start) >> 16);
            tx[10] = (uint8_t)((txlen - start) >> 24);
            f->dirnext = i;
            f->diroff = off + (txlen - start);
            send_msg(c);
            break;
        }
        switch (f->kind) {
        case EVENT:
            if (f->seen < seq) {
                answer_event(c, tag, f);
            } else if (c->nwait < MAXWAIT) {
                c->wait[c->nwait].tag = tag;
                c->wait[c->nwait++].fid = f->id;
            } else {
                error(c, tag, "too many waiting readers");
            }
            return;
        case SEQ:
            len = (size_t)snprintf(text, sizeof(text), "%llu\n", (unsigned long long)seq);
            src = (const uint8_t *)text;
            break;
        case CTL:
            len = (size_t)snprintf(text, sizeof(text), "seq %llu\nformats %d\nbytes %zu\nmax %zu\n",
                                   (unsigned long long)seq, current.n, content_bytes(&current), max_bytes);
            src = (const uint8_t *)text;
            break;
        default:
            if (f->blob) {
                src = f->blob->data;
                len = f->blob->len;
            }
        }
        begin(Tread + 1, tag);
        if (off >= len)
            count = 0;
        else if (count > len - off)
            count = (uint32_t)(len - off);
        p4(count);
        if (count)
            memcpy(tx + txlen, src + off, count);
        txlen += count;
        send_msg(c);
        break;
    }
    case Twrite: {
        uint64_t off;
        uint32_t count;
        const char *err = NULL;

        if (!f || !f->open || (f->mode & 3) == 0 || size < 23 || p + 16 + (count = g4(p + 12)) > end) {
            error(c, tag, "fid not open for writing");
            break;
        }
        off = g8(p + 4);
        if (f->kind == CTL) {
            char line[128];

            if (count >= sizeof(line)) {
                error(c, tag, "command too long");
                break;
            }
            memcpy(line, p + 16, count);
            line[count] = 0;
            line[strcspn(line, "\r\n")] = 0;
            err = ctl_command(line);
        } else if (f->kind == TEXT) {
            err = blob_write(f->blob, NULL, off, p + 16, count);
            f->wrote = 1;
        } else if (f->kind == OFILE) {
            struct content *o = find_offer(f->name);

            if (!o || !find_format(o, f->type, f->sub) || find_format(o, f->type, f->sub)->blob != f->blob)
                err = "the offer is gone";
            else
                err = blob_write(f->blob, o, off, p + 16, count);
        } else {
            err = "permission denied";
        }
        if (err) {
            error(c, tag, err);
            break;
        }
        begin(Twrite + 1, tag);
        p4(count);
        send_msg(c);
        break;
    }
    case Tclunk:
        if (!f) {
            error(c, tag, "unknown fid");
            break;
        }
        free_fid(c, f, 1);
        begin(Tclunk + 1, tag);
        send_msg(c);
        break;
    case Tremove: {
        struct content *o;
        const char *err = "permission denied";

        if (!f) {
            error(c, tag, "unknown fid");
            break;
        }
        if (f->kind == OFFER && (o = find_offer(f->name))) {
            content_clear(o);
            err = NULL;
        }
        free_fid(c, f, 0);
        if (err) {
            error(c, tag, err);
            break;
        }
        begin(Tremove + 1, tag);
        send_msg(c);
        break;
    }
    case Tstat:
        begin(Tstat + 1, tag);
        p2(0);
        if (!f || !pstat(f)) {
            error(c, tag, f ? "file not found" : "unknown fid");
            break;
        }
        tx[7] = (uint8_t)(txlen - 9);
        tx[8] = (uint8_t)((txlen - 9) >> 8);
        send_msg(c);
        break;
    case Twstat: {
        /* Only "make it empty" means anything here; the rest is accepted
         * when it changes nothing we keep (times, modes). */
        const uint8_t *s = p + 8;
        uint64_t length = s + 39 <= end ? g8(s + 31) : ~(uint64_t)0;
        char nm[256];
        const uint8_t *q;

        if (!f || s + 41 > end) {
            error(c, tag, "bad wstat");
            break;
        }
        if (str(s + 39, end, &q, nm, sizeof(nm)) && nm[0]) {
            error(c, tag, "permission denied"); /* no renames */
            break;
        }
        if (length != ~(uint64_t)0) {
            if (length != 0 || (f->kind != TEXT && f->kind != OFILE)) {
                error(c, tag, "permission denied");
                break;
            }
            if (f->kind == OFILE && find_offer(f->name) && find_format(find_offer(f->name), f->type, f->sub))
                find_format(find_offer(f->name), f->type, f->sub)->blob->len = 0;
            /* text: truncation is said again by the open that follows */
        }
        begin(Twstat + 1, tag);
        send_msg(c);
        break;
    }
    default:
        error(c, tag, "unknown message");
    }
}

/* ---- who may connect ---- */

static long session_of(pid_t pid)
{
    char path[64], buf[32];
    int fd;
    ssize_t n;

    snprintf(path, sizeof(path), "/proc/%d/sessionid", (int)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -2;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -2;
    buf[n] = 0;
    return strtol(buf, NULL, 10);
}

/* The clipboard is the user's and the session's: the same uid (the kernel's
 * word for the peer), and the same login session as this server. */
static int allowed(int fd, long own_session)
{
    struct ucred cr;
    socklen_t len = sizeof(cr);

    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0 || cr.uid != geteuid())
        return 0;
    return session_of(cr.pid) == own_session;
}

int main(int argc, char **argv)
{
    struct sockaddr_un sa;
    const char *pretend = getenv("SG_CLIPD_SESSION"); /* for the gate: be of another session */
    long own_session;
    int l, opt;

    while ((opt = getopt(argc, argv, "m:")) != -1) {
        if (opt != 'm') {
            fprintf(stderr, "usage: sg-clipd [-m maxbytes] socket\n");
            return 2;
        }
        max_bytes = (size_t)strtoull(optarg, NULL, 10);
    }
    if (optind + 1 != argc) {
        fprintf(stderr, "usage: sg-clipd [-m maxbytes] socket\n");
        return 2;
    }
    own_session = pretend ? strtol(pretend, NULL, 10) : session_of(getpid());
    changed = time(NULL);
    for (int i = 0; i < MAXCONNS; i++)
        conns[i].fd = -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(argv[optind]) >= sizeof(sa.sun_path)) {
        fprintf(stderr, "sg-clipd: socket name too long\n");
        return 1;
    }
    strcpy(sa.sun_path, argv[optind]);
    unlink(argv[optind]);
    umask(077);
    l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) < 0 || chmod(argv[optind], 0600) < 0 ||
        listen(l, 16) < 0) {
        perror(argv[optind]);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        struct pollfd pf[MAXCONNS + 1];
        int n = 1;

        pf[0].fd = l;
        pf[0].events = POLLIN;
        for (int i = 0; i < MAXCONNS; i++) {
            pf[i + 1].fd = conns[i].fd; /* negative: ignored */
            pf[i + 1].events = POLLIN;
            pf[i + 1].revents = 0;
            n = MAXCONNS + 1;
        }
        if (poll(pf, (nfds_t)n, -1) < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (pf[0].revents & POLLIN) {
            int fd = accept4(l, NULL, NULL, SOCK_CLOEXEC);
            struct conn *c = NULL;

            for (int i = 0; fd >= 0 && i < MAXCONNS && !c; i++)
                if (conns[i].fd < 0)
                    c = &conns[i];
            if (fd >= 0 && (!c || !allowed(fd, own_session)))
                close(fd);
            else if (fd >= 0)
                c->fd = fd;
        }
        for (int i = 0; i < MAXCONNS; i++) {
            struct conn *c = &conns[i];
            ssize_t r;

            if (c->fd < 0 || !(pf[i + 1].revents & (POLLIN | POLLHUP | POLLERR)) || pf[i + 1].fd != c->fd)
                continue;
            if (c->incap - c->inlen < 65536) {
                c->incap += 2 * MSIZE;
                c->in = realloc(c->in, c->incap);
                if (!c->in)
                    return 1;
            }
            r = read(c->fd, c->in + c->inlen, c->incap - c->inlen);
            if (r <= 0) {
                if (r < 0 && errno == EINTR)
                    continue;
                drop_conn(c);
                continue;
            }
            c->inlen += (size_t)r;
            while (c->fd >= 0 && c->inlen >= 7) {
                uint32_t size = g4(c->in);

                if (size < 7 || size > MSIZE) {
                    drop_conn(c);
                    break;
                }
                if (c->inlen < size)
                    break;
                request(c, c->in, size);
                if (c->fd < 0)
                    break;
                memmove(c->in, c->in + size, c->inlen - size);
                c->inlen -= size;
            }
        }
    }
}
