/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sg-notifyd: notifications as files (DESIGN.md, section 10).
 *
 *   sg-notifyd SOCKET [ADMIN-SOCKET]
 *
 * A program posts by writing a file and can read, change and withdraw only
 * what it posted itself. Whose a notification is, the server decides from
 * the peer: the process that connected, or, on a connection of the bridge
 * (sg-9pfs in its "callers" mode), the process the kernel named to the
 * bridge. Never a name the client supplies.
 *
 * What is posted goes to the toast host as lines on standard output; what
 * the person did comes back as lines on standard input:
 *   out: post<TAB>KEY<TAB>ID<TAB>admin=0|1<TAB>URGENCY<TAB>TITLE<TAB>BODY<TAB>ACTIONS
 *        update<TAB>KEY<TAB>ID<TAB>TITLE<TAB>BODY      close<TAB>KEY<TAB>ID<TAB>REASON
 *   in:  action<TAB>KEY<TAB>ID<TAB>ACTION              closed<TAB>KEY<TAB>ID<TAB>REASON
 * (newline, tab and backslash in a text are written \n, \t, \\).
 *
 * Other accounts (the owner's ruling, 2026-12-29): a program run "as
 * administrator" for this user may POST, and nothing else: it cannot read,
 * list, change or withdraw, and what it posts is marked as an
 * administrator program's. The SYSTEM account's services may not post.
 * Nobody else of another account may do anything. All of it is decided in
 * ONE function, op_peer_allowed.
 */
#define _GNU_SOURCE
#include "p9s.h"
#include <pwd.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <time.h>

#ifndef SG_NOTIFY_BRIDGE
#define SG_NOTIFY_BRIDGE "/usr/bin/sg-9pfs"
#endif
#define SYSTEM_ACCOUNT "sgsystem"
#define ELEVATED_RUNNER "sg-elevated-run"

#define MAXPROG 256
#define ICONS_MAX (512 * 1024) /* icon bytes of one program's drafts together */
#define MAXNOTE 64
#define MAXDRAFT 16
#define TITLE_MAX 256
#define BODY_MAX 16384
#define ICON_MAX 262144
#define APP_MAX 256 /* the application's ID: the program's own word for which Start entry it is shown under */
#define TOAST_MAX 16384 /* the notification as toast XML, for a host that draws such */
#define INPUT_NAME_MAX 64
#define INPUT_VALUE_MAX 256
#define ACTIONS_MAX 1024
#define MAXACTIONS 8
#define KEEP_CLOSED 60 /* seconds a closed one stays, so that its state can be read */
#define RATE_PROG 20
#define RATE_ALL 100

struct text {
    char *p;
    size_t len;
};

struct note {
    int used, closed; /* closed: when (monotonic seconds), 0 while shown */
    char id[9], name[64]; /* a draft has a name, a posted one an id */
    struct text title, body, actions, icon, app, toast;
    char urgency[16], replaces[9], state[40];
    char iconpath[200]; /* the icon's bytes as a file of the server's own, for the host */
    char ev[2048]; /* its own events; a reader keeps a cursor */
    size_t evlen;
};

struct prog {
    int used, post_only, bridge;
    char key[512];
    struct note notes[MAXNOTE], drafts[MAXDRAFT];
    char ev[4096];
    size_t evlen;
    time_t rate_sec;
    int rate_n;
};

/* local node numbers within one program's tree */
enum { N_ROOT, N_NEW, N_CTL, N_EVENT, N_POST };
enum { F_DIR, F_TITLE, F_BODY, F_URGENCY, F_ACTIONS, F_STATE, F_EVENT, F_ICON, F_REPLACES, F_APP, F_TOAST, F_COUNT };
#define NOTE_BASE 0x1000u
#define DRAFT_BASE 0x2000u
static const char *const fname[F_COUNT] = { "", "title", "body", "urgency", "actions", "state", "event", "icon", "replaces", "app", "toast" };

struct handle { /* an open of new or ctl, or of an event file */
    char *buf;
    size_t len, cursor;
    char id[9];
    int err, text; /* text: an open for writing of a title, body... */
    int ran;       /* ctl: its lines were run (by a read of it, or else when it is closed) */
};

static const char *icon_dir; /* where icons' bytes are put for the host; NULL: not handed on */

static int write_whole(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static struct prog *progs[MAXPROG];
static struct prog the_bridge = { .used = 1, .bridge = 1, .key = "(bridge)" };
static const char *admin_socket;
static time_t all_sec;
static int all_n;

static time_t now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + 1;
}

static int utf8_ok(const char *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        size_t more = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 9;

        if (more == 9 || i + more >= n + (more == 0) || (c < 0x20 && c != '\n' && c != '\t'))
            return 0;
        for (size_t k = 1; k <= more; k++)
            if (((unsigned char)s[i + k] & 0xc0) != 0x80)
                return 0;
        i += more + 1;
    }
    return 1;
}

/* What goes to the host is queued here and written when the pipe takes it:
 * a host that does not read must not stop this server (it has one thread,
 * and every program at the mount would wait with it). The queue is bounded;
 * when it is full the OLDEST lines go. A host that is gone ends the server:
 * its socket goes with it, and programs find no file to post to rather
 * than post into nothing. */
#define OUT_MAX (256 * 1024)
#define LINE_MAX_ (72 * 1024) /* one line: a key, a title, a body and actions, escaped */
static char outq[OUT_MAX];
static size_t outlen, out_dropped;
static int out_partial; /* the first line in the queue has been written in part */
static char line_[LINE_MAX_];
static size_t linelen;

static void out_flush(void)
{
    while (outlen) {
        ssize_t n = write(1, outq, outlen);

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN)
            return;
        if (n <= 0)
            exit(1); /* nobody shows what is posted any more */
        out_partial = outq[n - 1] != '\n';
        memmove(outq, outq + n, outlen - (size_t)n);
        outlen -= (size_t)n;
    }
}

/* One whole line into the queue. When there is no room the OLDEST whole
 * line goes; never the rest of a line the host has already been given the
 * start of (that would join two lines into one at the host). If only such
 * a rest is left and there is still no room, the new line is the one that
 * is not sent. */
static void out_line(void)
{
    while (outlen + linelen > OUT_MAX) {
        char *from = outq, *nl;

#ifndef SG_MUTANT_NOTIFY_SPLICE
        if (out_partial) {
            nl = memchr(outq, '\n', outlen);
            from = nl ? nl + 1 : outq + outlen;
        }
#endif
        nl = memchr(from, '\n', outlen - (size_t)(from - outq));
        out_dropped++;
        if (!nl) {
            linelen = 0;
            return;
        }
        memmove(from, nl + 1, outlen - (size_t)(nl + 1 - outq));
        outlen -= (size_t)(nl + 1 - from);
    }
    memcpy(outq + outlen, line_, linelen);
    outlen += linelen;
    linelen = 0;
}

static void out_bytes(const char *s, size_t n)
{
    if (linelen + n > LINE_MAX_ - 1)
        n = LINE_MAX_ - 1 - linelen; /* (cannot be: the limits on a notification are far below) */
    memcpy(line_ + linelen, s, n);
    linelen += n;
}

static void out_str(const char *s)
{
    out_bytes(s, strlen(s));
}

static void put_escaped(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (s[i] == '\n')
            out_str("\\n");
        else if (s[i] == '\t')
            out_str("\\t");
        else if (s[i] == '\\')
            out_str("\\\\");
        else
            out_bytes(s + i, 1);
}

/* The other way: what the host sends back is escaped the same (ONE encoding
 * on the pipe, both ways); undone in place. */
static void unescape(char *s)
{
    char *w = s;

    for (; *s; s++) {
        if (*s == '\\' && s[1]) {
            s++;
            *w++ = *s == 'n' ? '\n' : *s == 't' ? '\t' : *s;
        } else {
            *w++ = *s;
        }
    }
    *w = 0;
}

static void sink(const char *what, const struct prog *p, const struct note *n, const char *reason)
{
    out_str(what);
    out_str("\t");
    put_escaped(p->key, strlen(p->key));
    out_str("\t");
    out_str(n->id);
    if (!strcmp(what, "post")) {
        out_str(p->post_only ? "\tadmin=1\t" : "\tadmin=0\t");
        out_str(n->urgency);
    }
    if (strcmp(what, "close")) {
        out_str("\t");
        put_escaped(n->title.p ? n->title.p : "", n->title.len);
        out_str("\t");
        put_escaped(n->body.p ? n->body.p : "", n->body.len);
    } else {
        out_str("\t");
        out_str(reason);
    }
    if (!strcmp(what, "post")) {
        out_str("\t");
        put_escaped(n->actions.p ? n->actions.p : "", n->actions.len);
        /* (three more fields, after the ones a host from before reads) */
        out_str("\t");
        put_escaped(n->app.p ? n->app.p : "", n->app.len);
        out_str("\t");
        put_escaped(n->toast.p ? n->toast.p : "", n->toast.len);
        out_str("\t");
        put_escaped(n->iconpath, strlen(n->iconpath));
    }
    line_[linelen++] = '\n';
    out_line();
    out_flush();
}

static void event(struct prog *p, struct note *n, const char *what, const char *arg)
{
    char line[INPUT_NAME_MAX + INPUT_VALUE_MAX * 2 + 64];
    size_t len = (size_t)snprintf(line, sizeof(line), "%s %s\n", what, arg);

    if (n->evlen + len < sizeof(n->ev)) {
        memcpy(n->ev + n->evlen, line, len);
        n->evlen += len;
    }
    len = (size_t)snprintf(line, sizeof(line), "%s %s %s\n", n->id, what, arg);
    if (p->evlen + len >= sizeof(p->ev))
        p->evlen = 0; /* readers start over (their cursor is past the end) */
    memcpy(p->ev + p->evlen, line, len);
    p->evlen += len;
    p9s_wake();
}

static void note_free(struct note *n)
{
    free(n->title.p);
    free(n->body.p);
    free(n->actions.p);
    free(n->icon.p);
    free(n->app.p);
    free(n->toast.p);
    if (n->iconpath[0])
        unlink(n->iconpath);
    memset(n, 0, sizeof(*n));
}

static void note_close(struct prog *p, struct note *n, const char *reason, int tell_host)
{
    if (!n->used || n->closed)
        return;
    n->closed = (int)now();
    snprintf(n->state, sizeof(n->state), "closed %s", reason);
    event(p, n, "closed", reason);
    if (tell_host)
        sink("close", p, n, reason);
}

static struct note *note_by_id(struct prog *p, const char *id)
{
    for (int i = 0; i < MAXNOTE; i++)
        if (p->notes[i].used && !strcmp(p->notes[i].id, id))
            return &p->notes[i];
    return NULL;
}

static int set_text(struct text *t, const char *s, size_t n, size_t max, int text)
{
    char *copy;

    if (n > max)
        return -EFBIG;
    if (text && !utf8_ok(s, n))
        return -EILSEQ;
    if (!(copy = malloc(n + 1)))
        return -ENOMEM;
    memcpy(copy, s, n);
    copy[n] = 0;
    free(t->p);
    t->p = copy;
    t->len = n;
    return 0;
}

static int actions_ok(const char *s, size_t n)
{
    int lines = 0;

    for (size_t i = 0; i < n; i++)
        if (s[i] == '\n')
            lines++;
    return lines + (n && s[n - 1] != '\n') <= MAXACTIONS;
}

/* A draft (or what "new" was given, made a draft) becomes a notification. */
static int post(struct prog *p, struct note *d, char *id_out)
{
    struct note *n = NULL, *old;
    int alive = 0;
    time_t t = now();
    unsigned char rnd[4];

    if (!d->title.len && !d->body.len)
        return -EINVAL;
    if (d->icon.len && (d->icon.len < 8 || memcmp(d->icon.p, "\x89PNG\r\n\x1a\n", 8)))
        return -EINVAL;
    if (p->rate_sec != t)
        p->rate_sec = t, p->rate_n = 0;
    if (all_sec != t)
        all_sec = t, all_n = 0;
    if (++p->rate_n > RATE_PROG || ++all_n > RATE_ALL)
        return -EAGAIN;
    old = d->replaces[0] ? note_by_id(p, d->replaces) : NULL; /* only one of its own */
    for (int i = 0; i < MAXNOTE; i++) {
        if (p->notes[i].used && !p->notes[i].closed)
            alive++;
        if (!p->notes[i].used && !n)
            n = &p->notes[i];
    }
    if (!n && alive - (old && !old->closed) < MAXNOTE) {
        /* no free place, but some are closed ones kept for their state to be read: the one closed longest ago goes */
        for (int i = 0; i < MAXNOTE; i++)
            if (p->notes[i].closed && &p->notes[i] != old && (!n || p->notes[i].closed < n->closed))
                n = &p->notes[i];
        if (n)
            note_free(n);
    }
    if (!n || alive - (old && !old->closed) >= MAXNOTE)
        return -ENOSPC;
    if (old)
        note_close(p, old, "replaced", 1);
    *n = *d;
    memset(d, 0, sizeof(*d)); /* the texts are the notification's now */
    n->name[0] = 0;
    do {
        if (getrandom(rnd, sizeof(rnd), 0) != (ssize_t)sizeof(rnd))
            rnd[0] = (unsigned char)rand(), rnd[1] = (unsigned char)rand(), rnd[2] = (unsigned char)rand(), rnd[3] = (unsigned char)rand();
        snprintf(n->id, sizeof(n->id), "%02x%02x%02x%02x", rnd[0], rnd[1], rnd[2], rnd[3]);
        n->used = 0;
    } while (note_by_id(p, n->id));
    n->used = 1;
    if (!n->urgency[0])
        strcpy(n->urgency, "normal");
    strcpy(n->state, "shown");
    n->iconpath[0] = 0;
    if (n->icon.len && icon_dir) {
        /* The picture goes to the host as bytes the SERVER wrote, in a
         * directory of its own: never a path of the poster's choosing. */
        int fd;

        static unsigned long icon_count; /* (IDs are a program's own: two programs may have the same) */

        snprintf(n->iconpath, sizeof(n->iconpath), "%s/%s-%lu.png", icon_dir, n->id, ++icon_count);
        fd = open(n->iconpath, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0 || write_whole(fd, n->icon.p, n->icon.len) < 0) {
            if (fd >= 0)
                unlink(n->iconpath);
            n->iconpath[0] = 0;
        }
        if (fd >= 0)
            close(fd);
    }
    if (id_out)
        strcpy(id_out, n->id);
    sink("post", p, n, NULL);
    return 0;
}

/* "new": Key: value lines, an empty line, the body; or just a text, whose
 * first line is the title. */
static int post_text(struct prog *p, const char *s, size_t len, char *id_out)
{
    struct note d;
    const char *nl = memchr(s, '\n', len), *body = s;
    int rc = 0, head = 0;

    memset(&d, 0, sizeof(d));
    d.used = 1;
    if (nl && memchr(s, ':', (size_t)(nl - s))) { /* a head, if every line up to an empty one is "Key: value" */
        const char *q = s;

        head = 1;
        while (q < s + len && *q != '\n') {
            const char *e = memchr(q, '\n', (size_t)(s + len - q)), *c = e ? memchr(q, ':', (size_t)(e - q)) : NULL;

            if (!e || !c || (strncmp(q, "Title:", 6) && strncmp(q, "Urgency:", 8) && strncmp(q, "Icon-Name:", 10))) {
                head = 0;
                break;
            }
            q = e + 1;
        }
        if (head && q < s + len) {
            for (const char *l = s; l < q;) {
                const char *e = memchr(l, '\n', (size_t)(q - l)), *v = (const char *)memchr(l, 0x3a, (size_t)(e - l)) + 1;

                while (v < e && *v == ' ')
                    v++;
                if (!strncmp(l, "Title:", 6))
                    rc = set_text(&d.title, v, (size_t)(e - v), TITLE_MAX, 1);
                else if (!strncmp(l, "Urgency:", 8))
                    snprintf(d.urgency, sizeof(d.urgency), "%.*s", (int)(e - v < 15 ? e - v : 15), v);
                if (rc < 0)
                    goto out;
                l = e + 1;
            }
            body = q + 1;
        } else {
            head = 0;
        }
    }
    if (!head) {
        const char *e = nl ? nl : s + len;

        if ((rc = set_text(&d.title, s, (size_t)(e - s), TITLE_MAX, 1)) < 0)
            goto out;
        body = nl ? nl + 1 : s + len;
        while (body < s + len && *body == '\n')
            body++;
    }
    {
        size_t blen = (size_t)(s + len - body);

        while (blen && body[blen - 1] == '\n')
            blen--;
        if ((rc = set_text(&d.body, body, blen, BODY_MAX, 1)) < 0)
            goto out;
    }
    if (strcmp(d.urgency, "low") && strcmp(d.urgency, "normal") && strcmp(d.urgency, "critical") && d.urgency[0]) {
        rc = -EINVAL;
        goto out;
    }
    rc = post(p, &d, id_out);
out:
    if (rc < 0)
        note_free(&d);
    return rc;
}

static struct note *draft_by_name(struct prog *p, const char *name)
{
    for (int i = 0; i < MAXDRAFT; i++)
        if (p->drafts[i].used && !strcmp(p->drafts[i].name, name))
            return &p->drafts[i];
    return NULL;
}

static int ctl(struct prog *p, char *line, char *id_out)
{
    char *arg = strchr(line, ' ');
    struct note *n;

    if (!arg)
        return -EINVAL;
    *arg++ = 0;
    if (!strcmp(line, "commit")) {
        if (!(n = draft_by_name(p, arg)))
            return -ENOENT;
        return post(p, n, id_out);
    }
    if (!strcmp(line, "drop")) {
        if (!(n = draft_by_name(p, arg)))
            return -ENOENT;
        note_free(n);
        return 0;
    }
    if (!strcmp(line, "close")) {
        if (!(n = note_by_id(p, arg)) || n->closed)
            return -ENOENT;
        note_close(p, n, "withdrawn", 1);
        return 0;
    }
    return -EINVAL;
}

/* Runs the lines written to an open of ctl, once; the ID of what a "commit" among them posted stays in the
 * open for its reader. */
static int ctl_run(struct prog *p, struct handle *h)
{
    char *save = NULL;
    int rc = 0;

    if (h->ran)
        return h->err;
    h->ran = 1;
    if (!h->len)
        return 0;
    for (char *l = strtok_r(h->buf, "\n", &save); l && rc == 0; l = strtok_r(NULL, "\n", &save))
        rc = ctl(p, l, h->id);
    return h->err = rc;
}

/* ---- whose: the process, looked at by the server itself ---- */

static int read_file(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, buf, size - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = 0;
    return (int)n;
}

static int pid_alive(int pidfd)
{
    struct pollfd pf = { pidfd, POLLIN, 0 };

    return poll(&pf, 1, 0) == 0;
}

/* Has this program nothing alive and nobody holding it? (No notification or
 * draft, and no connection or open file of any client that is its.) */
static int prog_idle(const struct prog *p)
{
    if (!p)
        return 0;
    for (int i = 0; i < MAXNOTE; i++)
        if (p->notes[i].used)
            return 0;
    for (int i = 0; i < MAXDRAFT; i++)
        if (p->drafts[i].used)
            return 0;
    for (int c = 0; c < P9S_MAXCONN; c++) {
        if (p9s_conns[c].fd < 0)
            continue;
        if (p9s_conns[c].owner == p)
            return 0;
        for (int f = 0; f < P9S_MAXFID; f++)
            if (p9s_conns[c].fids[f].used && p9s_conns[c].fids[f].owner == p)
                return 0;
    }
    return 1;
}

/* The program a process of this user is: its executable; for Wine's
 * loader, the Windows program Wine was started with. Looked at through a
 * descriptor held on the process, so that the answer is about it and not
 * about another that got its number. */
static struct prog *prog_for_pid(pid_t pid)
{
    char path[64], exe[400], cmd[400], key[512];
    struct stat st;
    const char *base;
    struct prog *p = NULL;
    int pidfd = (int)syscall(SYS_pidfd_open, pid, 0), n, slot = -1;
    ssize_t len;

    if (pidfd < 0)
        return NULL;
    snprintf(path, sizeof(path), "/proc/%d", (int)pid);
    if (stat(path, &st) < 0 || st.st_uid != geteuid())
        goto out;
    snprintf(path, sizeof(path), "/proc/%d/exe", (int)pid);
    if ((len = readlink(path, exe, sizeof(exe) - 1)) <= 0)
        goto out; /* a process that cannot be looked at is refused */
    exe[len] = 0;
    base = strrchr(exe, '/') ? strrchr(exe, '/') + 1 : exe;
    snprintf(key, sizeof(key), "linux:%s", exe);
    if (!strncmp(base, "wine", 4)) {
        snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
        if ((n = read_file(path, cmd, sizeof(cmd))) > 0)
            snprintf(key, sizeof(key), "windows:%s", cmd); /* (the first argument: the image as Wine set it) */
    }
#ifdef SG_MUTANT_NOTIFY_ONE_TREE
    strcpy(key, "all");
#endif
    for (char *k = key; *k; k++)
        if ((unsigned char)*k < 0x20 || *k == 0x7f)
            *k = '?'; /* (a name is shown to a person: no control characters) */
    if (!pid_alive(pidfd))
        goto out;
    for (int i = 0; i < MAXPROG; i++) {
        if (progs[i] && !progs[i]->post_only && !strcmp(progs[i]->key, key)) {
            p = progs[i];
            goto out;
        }
        if (!progs[i] && slot < 0)
            slot = i;
    }
    /* The table is full: a program that has nothing alive, nothing being put
     * together and nobody holding a file of it is forgotten, and its place
     * taken. (So the 256 are programs with something alive, as designed; a
     * program that names itself anew each time uses up nothing for long.) */
#ifndef SG_MUTANT_NOTIFY_NEVER_FORGET
    for (int i = 0; slot < 0 && i < MAXPROG; i++)
        if (prog_idle(progs[i])) {
            free(progs[i]);
            progs[i] = NULL;
            slot = i;
        }
#endif
    if (slot >= 0 && (p = calloc(1, sizeof(*p)))) {
        p->used = 1;
        snprintf(p->key, sizeof(p->key), "%s", key);
        progs[slot] = p;
    }
out:
    close(pidfd);
    return p;
}

/* Is this process of the SYSTEM account a program run "as administrator"
 * for this user? It is if an ancestor is the elevation runner started for
 * this user's uid (and not its --system or --as-uid forms, which run
 * services' helpers and other accounts' programs). The parents are the
 * kernel's word; the runner's command line is its own. A SYSTEM process
 * that set out to look like the runner could pass: the SYSTEM account is
 * not walled off from itself here, and it stands above the user anyway. */
static int elevated_for_me(pid_t pid)
{
    char path[64], buf[2048], want[24];
    int n;

    snprintf(want, sizeof(want), "%u", (unsigned)geteuid());
    for (int depth = 0; depth < 32 && pid > 1; depth++) {
        const char *end, *a, *base;
        int uid_ok = 0, other = 0, runner;
        char *paren;

        snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
        if ((n = read_file(path, buf, sizeof(buf))) <= 0)
            return 0;
        end = buf + n;
        base = strrchr(buf, '/') ? strrchr(buf, '/') + 1 : buf;
        runner = !strcmp(base, ELEVATED_RUNNER);
        for (a = buf + strlen(buf) + 1; runner && a < end && strcmp(a, "--"); a += strlen(a) + 1) {
            if (!strcmp(a, "--system") || !strcmp(a, "--as-uid"))
                other = 1;
            if (!strcmp(a, "--uid") && a + 6 < end && !strcmp(a + 6, want))
                uid_ok = 1;
        }
        if (runner)
            return uid_ok && !other;
        snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
        if (read_file(path, buf, sizeof(buf)) <= 0 || !(paren = strrchr(buf, ')')) || sscanf(paren + 1, " %*c %d", &n) != 1)
            return 0;
        pid = n;
    }
    return 0;
}

#ifdef SG_MUTANT_NOTIFY_ADMIN_FULL
static struct prog admin_prog = { .used = 1, .post_only = 0, .key = "administrator" };
#else
static struct prog admin_prog = { .used = 1, .post_only = 1, .key = "administrator" };
#endif

/* THE one place that says who may connect, and as what.
 *  - this user's bridge (the installed sg-9pfs, root's file): no tree of
 *    its own; each calling process gets its own by an attach (op_attach);
 *  - any other process of this user: the program it is;
 *  - on the administrators' socket only: a process of the SYSTEM account
 *    that is a program run as administrator for this user: post-only,
 *    marked. A SYSTEM service is not one and is refused;
 *  - anyone else: refused. */
static int op_peer_allowed(int fd, uid_t uid, pid_t pid, void **owner)
{
    struct sockaddr_un sa;
    socklen_t len = sizeof(sa);
    int admin_side;
    struct passwd *pw;

    memset(&sa, 0, sizeof(sa));
    admin_side = admin_socket && getsockname(fd, (struct sockaddr *)&sa, &len) == 0 && !strcmp(sa.sun_path, admin_socket);
#ifdef SG_MUTANT_NOTIFY_ANYUID
    if (uid != geteuid() && !admin_side) {
        *owner = prog_for_pid(getpid());
        return 1;
    }
#endif
    if (admin_side) {
#ifdef SG_NOTIFY_GATE /* gates only: the SYSTEM account is played by this user */
        uid_t system_uid = geteuid();
        (void)pw;
#else
        uid_t system_uid = (pw = getpwnam(SYSTEM_ACCOUNT)) ? pw->pw_uid : (uid_t)-1;
#endif
        if (system_uid == (uid_t)-1 || uid != system_uid)
            return 0;
#ifndef SG_MUTANT_NOTIFY_SERVICES_POST
        if (!elevated_for_me(pid))
            return 0;
#endif
        *owner = &admin_prog;
        return 1;
    }
    if (uid != geteuid())
        return 0;
    {
        char path[64], exe[400];
        struct stat st;
        ssize_t n;

        snprintf(path, sizeof(path), "/proc/%d/exe", (int)pid);
        n = readlink(path, exe, sizeof(exe) - 1);
        exe[n > 0 ? n : 0] = 0;
        if (!strcmp(exe, SG_NOTIFY_BRIDGE) && stat(path, &st) == 0
#ifndef SG_NOTIFY_GATE
            && st.st_uid == 0
#endif
        ) {
            *owner = &the_bridge;
            return 1;
        }
    }
    return (*owner = prog_for_pid(pid)) != NULL;
}

/* "caller=PID" on a connection of the bridge, and on no other. */
static int op_attach(void *conn_owner, const char *aname, void **owner)
{
    struct prog *p;
    char *end;
    long pid;

#ifndef SG_MUTANT_NOTIFY_ATTACH_ANY
    if (conn_owner != &the_bridge)
        return -EACCES;
#endif
    (void)conn_owner;
    if (strncmp(aname, "caller=", 7) || (pid = strtol(aname + 7, &end, 10)) <= 0 || *end)
        return -EINVAL;
    if (!(p = prog_for_pid((pid_t)pid)))
        return -EACCES;
    *owner = p;
    return 0;
}

/* ---- the tree ---- */

static struct note *node_note(struct prog *p, uint64_t n, int *field, int *draft)
{
    struct note *nt;

    if (n >= DRAFT_BASE && n < DRAFT_BASE + MAXDRAFT * 16) {
        nt = &p->drafts[(n - DRAFT_BASE) / 16];
        *draft = 1;
    } else if (n >= NOTE_BASE && n < NOTE_BASE + MAXNOTE * 16) {
        nt = &p->notes[(n - NOTE_BASE) / 16];
        *draft = 0;
    } else {
        return NULL;
    }
    *field = (int)(n % 16);
    if (!nt->used || *field >= F_COUNT)
        return NULL;
    /* a draft has no state or event; a posted one shows no icon or replaces */
    if (*draft ? (*field == F_STATE || *field == F_EVENT) : (*field == F_ICON || *field == F_REPLACES || *field == F_APP || *field == F_TOAST))
        return NULL;
    return nt;
}

static int op_walk(void *o, uint64_t dir, const char *name, uint64_t *out)
{
    struct prog *p = o;
    int field, draft;
    struct note *nt;

    if (p->bridge)
        return -ENOENT;
    if (dir == N_ROOT) {
        if (!strcmp(name, "new"))
            return *out = N_NEW, 0;
        if (p->post_only)
            return -ENOENT;
        if (!strcmp(name, "ctl"))
            return *out = N_CTL, 0;
        if (!strcmp(name, "event"))
            return *out = N_EVENT, 0;
        if (!strcmp(name, "post"))
            return *out = N_POST, 0;
        for (int i = 0; i < MAXNOTE; i++)
            if (p->notes[i].used && !strcmp(p->notes[i].id, name))
                return *out = NOTE_BASE + (uint64_t)i * 16, 0;
        return -ENOENT;
    }
    if (p->post_only)
        return -ENOENT;
    if (dir == N_POST) {
        for (int i = 0; i < MAXDRAFT; i++)
            if (p->drafts[i].used && !strcmp(p->drafts[i].name, name))
                return *out = DRAFT_BASE + (uint64_t)i * 16, 0;
        return -ENOENT;
    }
    if (!(nt = node_note(p, dir, &field, &draft)) || field != F_DIR)
        return -ENOENT;
    for (int f = 1; f < F_COUNT; f++)
        if (!strcmp(fname[f], name) && node_note(p, dir + (uint64_t)f, &field, &draft))
            return *out = dir + (uint64_t)f, 0;
    return -ENOENT;
}

static struct text *field_text(struct note *nt, int field)
{
    return field == F_TITLE ? &nt->title : field == F_BODY ? &nt->body : field == F_ACTIONS ? &nt->actions : field == F_ICON ? &nt->icon :
           field == F_APP ? &nt->app : field == F_TOAST ? &nt->toast : NULL;
}

static size_t field_read(struct note *nt, int field, char *small, const char **data)
{
    struct text *t = field_text(nt, field);

    if (t) {
        *data = t->p ? t->p : "";
        return t->len;
    }
    snprintf(small, 64, "%s\n", field == F_URGENCY ? (nt->urgency[0] ? nt->urgency : "normal") : field == F_STATE ? nt->state : nt->replaces);
    *data = small;
    return strlen(small);
}

static int op_stat(void *o, uint64_t n, struct p9s_stat *st)
{
    struct prog *p = o;
    int field, draft, idx = 0;
    struct note *nt;
    char small[64];
    const char *data;

    for (int i = 0; i < MAXPROG; i++)
        if (progs[i] == p)
            idx = i + 2;
    st->node = n | ((uint64_t)(p == &admin_prog ? 1 : idx) << 32); /* no two programs' files share a number */
    if (n == N_ROOT) {
        st->mode = P9S_DIR | (p->post_only ? 0300 : 0700);
        st->name = "/";
    } else if (p->bridge) {
        return -ENOENT;
    } else if (n == N_NEW) {
#ifdef SG_MUTANT_NOTIFY_ADMIN_READS
        st->mode = 0600;
#else
        st->mode = p->post_only ? 0200 : 0600; /* (said three times: here, at the open, at the read) */
#endif
        st->name = "new";
    } else if (p->post_only) {
        return -ENOENT;
    } else if (n == N_CTL) {
        st->mode = 0600;
        st->name = "ctl";
    } else if (n == N_EVENT) {
        st->mode = 0400;
        st->name = "event";
    } else if (n == N_POST) {
        st->mode = P9S_DIR | 0700;
        st->name = "post";
    } else if ((nt = node_note(p, n, &field, &draft))) {
        if (field == F_DIR) {
            st->mode = P9S_DIR | 0700;
            st->name = draft ? nt->name : nt->id;
        } else {
            st->mode = draft || field == F_TITLE || field == F_BODY ? 0600 : 0400;
            st->name = fname[field];
            st->length = field == F_EVENT ? 0 : field_read(nt, field, small, &data);
        }
    } else {
        return -ENOENT;
    }
    return 0;
}

static int op_entry(void *o, uint64_t dir, int i, uint64_t *out)
{
    struct prog *p = o;
    int field, draft;

    if (p->bridge)
        return -ENOENT;
    if (dir == N_ROOT) {
        if (p->post_only)
            return i == 0 ? (*out = N_NEW, 0) : -ENOENT;
        if (i < 4)
            return *out = (uint64_t)(N_NEW + i), 0;
        i -= 4;
        for (int k = 0; k < MAXNOTE; k++)
            if (p->notes[k].used && i-- == 0)
                return *out = NOTE_BASE + (uint64_t)k * 16, 0;
        return -ENOENT;
    }
    if (dir == N_POST) {
        for (int k = 0; k < MAXDRAFT; k++)
            if (p->drafts[k].used && i-- == 0)
                return *out = DRAFT_BASE + (uint64_t)k * 16, 0;
        return -ENOENT;
    }
    if (!node_note(p, dir, &field, &draft) || field != F_DIR)
        return -ENOENT;
    for (int f = 1; f < F_COUNT; f++)
        if (node_note(p, dir + (uint64_t)f, &field, &draft) && i-- == 0)
            return *out = dir + (uint64_t)f, 0;
    return -ENOENT;
}

static int op_open(void *o, uint64_t n, int write, int trunc, void **handle)
{
    struct prog *p = o;
    struct handle *h;
    int field, draft;
    struct note *nt = node_note(p, n, &field, &draft);
    struct text *t;

    *handle = NULL;
    if (n == N_NEW || n == N_CTL || n == N_EVENT || (nt && field == F_EVENT)) {
        if (n == N_EVENT || nt ? write : !write && n == N_CTL) /* (ctl: for writing, or for both) */
            return -EACCES;
#ifndef SG_MUTANT_NOTIFY_ADMIN_READS
        if (p->post_only && !write)
            return -EACCES; /* post-only: nothing is read, not even the ID */
#endif
        if (!(h = calloc(1, sizeof(*h))))
            return -ENOMEM;
        h->cursor = n == N_EVENT ? p->evlen : nt ? nt->evlen : 0; /* events: from now on */
        *handle = h;
        return 0;
    }
    if (write) {
        if (!nt || field == F_DIR || (!draft && field != F_TITLE && field != F_BODY) || nt->closed)
            return -EACCES;
        if (trunc && (t = field_text(nt, field))) {
            t->len = 0;
            if (t->p)
                t->p[0] = 0;
        }
        if (!(h = calloc(1, sizeof(*h))))
            return -ENOMEM;
        h->text = 1;
        *handle = h;
    }
    return 0;
}

static long op_read(void *o, uint64_t n, void *handle, uint64_t off, uint32_t count, uint8_t *buf)
{
    struct prog *p = o;
    struct handle *h = handle;
    int field, draft;
    struct note *nt = node_note(p, n, &field, &draft);
    const char *data;
    char small[64];
    size_t len;

    if (n == N_EVENT || (nt && field == F_EVENT)) {
        const char *log = nt ? nt->ev : p->ev;
        size_t loglen = nt ? nt->evlen : p->evlen;

        if (h->cursor > loglen)
            h->cursor = 0;
        if (h->cursor == loglen)
            return nt && nt->closed ? 0 : P9S_BLOCK; /* nothing more will come of a closed one */
        len = loglen - h->cursor < count ? loglen - h->cursor : count;
        while (len && log[h->cursor + len - 1] != '\n')
            len--;
        memcpy(buf, log + h->cursor, len);
        h->cursor += len;
        return (long)len;
    }
    if (n == N_CTL) {
        /* The ID of what THIS open committed: asking for it runs the lines written so far (as a read of
         * "new" posts). Two processes of one program share a tree and may commit at the same moment: each
         * learns its own ID here, from its own open, and not by looking which directory is new. */
#ifndef SG_MUTANT_NOTIFY_ADMIN_READS
        if (p->post_only)
            return -EACCES;
#endif
        if ((h->err = ctl_run(p, h)) < 0)
            return h->err;
#ifdef SG_MUTANT_NOTIFY_CTL_NO_ID
        h->id[0] = 0;
#endif
        len = strlen(h->id);
        if (!len || off > len)
            return 0;
        snprintf(small, sizeof(small), "%s\n", h->id);
        len = strlen(small) - off < count ? strlen(small) - off : count;
        memcpy(buf, small + off, len);
        return (long)len;
    }
    if (n == N_NEW) { /* the ID of what this open posted; asking for it posts */
#ifndef SG_MUTANT_NOTIFY_ADMIN_READS
        if (p->post_only)
            return -EACCES;
#endif
        if (!h->id[0] && h->len && !h->err && (h->err = post_text(p, h->buf, h->len, h->id)) < 0)
            return h->err;
        len = strlen(h->id);
        if (!len || off > len)
            return 0;
        snprintf(small, sizeof(small), "%s\n", h->id);
        len = strlen(small) - off < count ? strlen(small) - off : count;
        memcpy(buf, small + off, len);
        return (long)len;
    }
    if (!nt || field == F_DIR)
        return -ENOENT;
    len = field_read(nt, field, small, &data);
    if (off >= len)
        return 0;
    len = len - off < count ? len - off : count;
    memcpy(buf, data + off, len);
    return (long)len;
}

static long op_write(void *o, uint64_t n, void *handle, uint64_t off, uint32_t count, const uint8_t *buf)
{
    struct prog *p = o;
    struct handle *h = handle;
    int field, draft;
    struct note *nt = node_note(p, n, &field, &draft);
    struct text *t;
    size_t max;

    if (n == N_NEW || n == N_CTL) {
        char *nb;

        if (h->id[0] || h->ran || h->len + count > BODY_MAX + TITLE_MAX + 256)
            return -EFBIG;
        if (!(nb = realloc(h->buf, h->len + count + 1)))
            return -ENOMEM;
        memcpy(nb + h->len, buf, count);
        h->buf = nb;
        h->len += count;
        h->buf[h->len] = 0;
        return (long)count;
    }
    if (!nt || field == F_DIR || nt->closed)
        return -EACCES;
    if ((t = field_text(nt, field))) {
        char *nb;

        max = field == F_TITLE ? TITLE_MAX : field == F_BODY ? BODY_MAX : field == F_ICON ? ICON_MAX : field == F_APP ? APP_MAX :
              field == F_TOAST ? TOAST_MAX : ACTIONS_MAX;
        if (off > t->len || off + count > max)
            return -EFBIG;
        if (field == F_ICON) { /* one program's drafts hold so many icon bytes together */
            size_t all = off + count;

            for (int i = 0; i < MAXDRAFT; i++)
                if (p->drafts[i].used && &p->drafts[i] != nt)
                    all += p->drafts[i].icon.len;
            if (all > ICONS_MAX)
                return -ENOSPC;
        }
        if (!(nb = realloc(t->p, off + count + 1)))
            return -ENOMEM;
        memcpy(nb + off, buf, count);
        t->p = nb;
        t->len = off + count;
        t->p[t->len] = 0;
        return (long)count;
    }
    if (!draft || off || count >= 16)
        return -EINVAL;
    {
        char v[16];

        memcpy(v, buf, count);
        v[count] = 0;
        v[strcspn(v, "\n")] = 0;
        if (field == F_URGENCY && (!strcmp(v, "low") || !strcmp(v, "normal") || !strcmp(v, "critical")))
            strcpy(nt->urgency, v);
        else if (field == F_REPLACES && strlen(v) == 8)
            strcpy(nt->replaces, v);
        else
            return -EINVAL;
    }
    return (long)count;
}

static int op_close(void *o, uint64_t n, void *handle)
{
    struct prog *p = o;
    struct handle *h = handle;
    int field, draft, rc = 0;
    struct note *nt = node_note(p, n, &field, &draft);
    struct text *t;

    if (h && !h->text) {
        if (n == N_NEW && h->len && !h->id[0] && !h->err)
            rc = post_text(p, h->buf, h->len, h->id);
        else if (n == N_NEW && h->err)
            rc = h->err;
        if (n == N_CTL)
            rc = ctl_run(p, h);
        free(h->buf);
        free(h);
        return rc;
    }
    free(h);
    /* a text that was open for writing: checked now; a posted one's is told to the host */
    if (h && nt && (t = field_text(nt, field))) {
        while (field != F_ICON && t->len && t->p[t->len - 1] == '\n')
            t->p[--t->len] = 0;
        if ((field != F_ICON && !utf8_ok(t->p ? t->p : "", t->len)) || (field == F_ACTIONS && !actions_ok(t->p ? t->p : "", t->len)) ||
            (field == F_APP && t->p && strpbrk(t->p, "\n\t"))) { /* (an ID is one line) */
            t->len = 0;
            return -EILSEQ;
        }
        if (!draft && !nt->closed)
            sink("update", p, nt, NULL);
    }
    return 0;
}

static int op_create(void *o, uint64_t dir, const char *name, int isdir, uint64_t *out)
{
    struct prog *p = o;

    if (p->post_only || p->bridge || dir != N_POST || !isdir || strlen(name) >= sizeof(p->drafts[0].name))
        return -EACCES;
    if (draft_by_name(p, name))
        return -EEXIST;
    if (p->rate_sec != now())
        p->rate_sec = now(), p->rate_n = 0;
    if (++p->rate_n > RATE_PROG)
        return -EAGAIN; /* (making drafts counts as posting does) */
    for (int i = 0; i < MAXDRAFT; i++)
        if (!p->drafts[i].used) {
            p->drafts[i].used = 1;
            snprintf(p->drafts[i].name, sizeof(p->drafts[i].name), "%s", name);
            *out = DRAFT_BASE + (uint64_t)i * 16;
            return 0;
        }
    return -ENOSPC;
}

static int op_remove(void *o, uint64_t n)
{
    struct prog *p = o;
    int field, draft;
    struct note *nt = node_note(p, n, &field, &draft);

    if (!nt || field != F_DIR || p->post_only)
        return -EACCES;
    if (draft)
        note_free(nt);
    else
        note_close(p, nt, "withdrawn", 1);
    return 0;
}

static char *unescape_field(char **s)
{
    char *f = *s, *tab = f ? strchr(f, '\t') : NULL;

    if (tab)
        *tab++ = 0;
    *s = tab;
    return f;
}

/* Every second or so: what the host says the person did; closed ones go
 * after a while. */
static void tick(void)
{
    static char in[4096];
    static size_t inlen;
    static int in_done;
    struct pollfd pf = { 0, POLLIN, 0 };
    time_t t = now();
    char *nl;

    out_flush();
    for (int reads = 0; reads < 16 && !in_done && poll(&pf, 1, 0) > 0; reads++) { /* (a host that sends without end does not hold the loop) */
        ssize_t got = read(0, in + inlen, sizeof(in) - 1 - inlen);

        if (got <= 0) {
            in_done = 1;
            break;
        }
        inlen += (size_t)got;
        in[inlen] = 0;
        while ((nl = memchr(in, '\n', inlen))) {
            char *s = in, *what, *key, *id, *arg, *val;
            struct note *n;

            *nl = 0;
            what = unescape_field(&s), key = unescape_field(&s), id = unescape_field(&s), arg = unescape_field(&s);
#ifndef SG_MUTANT_NOTIFY_KEY_RAW
            if (key)
                unescape(key);
#endif
            if (arg)
                unescape(arg);
            val = unescape_field(&s);
            if (val)
                unescape(val);
            for (int i = -1; i < MAXPROG && what && key && id && arg; i++) {
                struct prog *p = i < 0 ? &admin_prog : progs[i];

                if (p && !strcmp(p->key, key) && (n = note_by_id(p, id)) && !n->closed) {
                    if (!strcmp(what, "action") && strlen(arg) < 64) {
                        event(p, n, "action", arg);
                    } else if (!strcmp(what, "input") && val && strlen(arg) <= INPUT_NAME_MAX && !strpbrk(arg, " \n\t")) {
                        /* what the person typed or chose in the notification, for its poster alone:
                         * "input NAME VALUE", the value cut to its limit and kept on one line */
                        char both[INPUT_NAME_MAX + INPUT_VALUE_MAX * 2 + 8];
                        size_t w = (size_t)snprintf(both, sizeof(both), "%s ", arg);

                        for (size_t k = 0; val[k] && k < INPUT_VALUE_MAX && w + 3 < sizeof(both); k++) {
                            if (val[k] == '\n' || val[k] == '\\') {
                                both[w++] = '\\';
                                both[w++] = val[k] == '\n' ? 'n' : '\\';
                            } else if ((unsigned char)val[k] >= 0x20) {
                                both[w++] = val[k];
                            }
                        }
                        both[w] = 0;
                        event(p, n, "input", both);
                    }
                    else if (!strcmp(what, "closed") && (!strcmp(arg, "dismissed") || !strcmp(arg, "expired")))
                        note_close(p, n, arg, 0);
                }
            }
            inlen -= (size_t)(nl + 1 - in);
            memmove(in, nl + 1, inlen);
        }
        if (inlen == sizeof(in) - 1)
            inlen = 0; /* a line longer than any we send: dropped */
    }
    for (int i = -1; i < MAXPROG; i++) {
        struct prog *p = i < 0 ? &admin_prog : progs[i];

        for (int k = 0; p && k < MAXNOTE; k++)
            if (p->notes[k].used && p->notes[k].closed && t - p->notes[k].closed > KEEP_CLOSED)
                note_free(&p->notes[k]);
    }
}

int main(int argc, char **argv)
{
    static struct p9s_ops ops = {
        .peer_allowed = op_peer_allowed, .attach = op_attach, .walk = op_walk, .stat = op_stat, .entry = op_entry,
        .open = op_open, .read = op_read, .write = op_write, .close = op_close, .create = op_create,
        .remove = op_remove, .user = "sg",
    };

    if (argc != 2 && argc != 3) {
        fputs("usage: sg-notifyd SOCKET [ADMIN-SOCKET]\n", stderr);
        return 2;
    }
    fcntl(1, F_SETFL, fcntl(1, F_GETFL) | O_NONBLOCK);
    {
        static char dir[160];

        /* icons' bytes for the host: a directory of the server's own beside its socket */
        if ((size_t)snprintf(dir, sizeof(dir), "%s.icons", argv[1]) < sizeof(dir) && (mkdir(dir, 0700) == 0 || errno == EEXIST)) {
            struct stat st;

            if (lstat(dir, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077))
                icon_dir = dir;
        }
    }
    if (argc == 3) {
        admin_socket = argv[2];
        p9s_second = admin_socket; /* connectable by others: who may is op_peer_allowed's */
    }
    return p9s_serve(argv[1], &ops, tick);
}
