/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sg-settingsd: the session's look as files (DESIGN.md section 11).
 *
 *   sg-settingsd SOCKET FEED
 *
 * Read-only for every client: no file can be written, there is no ctl.
 * What it serves is what FEED says, a file the session's own settings
 * tool writes (one "path value" a line: "look/dark 1", "look/accent
 * 6B2FBF", "outputs/Virtual-1/scale 1.25"); it is read again when it
 * changes. A path's last part is a file, the parts before it directories.
 * "event" is a read that waits: the path of each file that changed, a line
 * each, from the moment it was opened.
 *
 * Its own uid only; nothing in it is private, so no further test of the
 * peer (the one place that would make one is peer_allowed).
 */
#define _GNU_SOURCE
#include "p9s.h"

#define MAXNODES 512
#define MAXVALUE 256
#define MAXPATH 128
#define EVENT_NODE 1 /* 0 is the root */

struct node {
    char path[MAXPATH]; /* "look", "look/dark" */
    char value[MAXVALUE];
    int dir, there;
    uint32_t vers;
};

static struct node nodes[MAXNODES]; /* index + 2 is the node's number */
static int nnodes;
static const char *feed;
static struct timespec feed_time;
static off_t feed_size = -1;
static char *events;      /* every change so far, a path a line */
static size_t events_len; /* a reader's cursor is an offset into it */

static struct node *node_of(uint64_t n)
{
    return n >= 2 && n - 2 < (uint64_t)nnodes && nodes[n - 2].there ? &nodes[n - 2] : NULL;
}

static int find(const char *path)
{
    for (int i = 0; i < nnodes; i++)
        if (!strcmp(nodes[i].path, path))
            return i;
    return -1;
}

static const char *leaf(const char *path)
{
    const char *s = strrchr(path, '/');

    return s ? s + 1 : path;
}

static int good_path(const char *p)
{
    size_t n = strlen(p);

    if (!n || n >= MAXPATH || p[0] == '/' || p[n - 1] == '/' || strstr(p, "//") || !strcmp(p, "event"))
        return 0;
    for (const char *s = p; *s; s++)
        if (!(*s == '/' || *s == '.' || *s == '_' || *s == '-' || (*s >= '0' && *s <= '9') ||
              (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z')))
            return 0;
    for (const char *s = p; s; s = strchr(s, '/'), s = s ? s + 1 : NULL)
        if (s[0] == '.') /* no ".", "..", hidden names */
            return 0;
    return 1;
}

static int add(const char *path, int dir)
{
    int i = find(path);

    if (i < 0) {
        if (nnodes == MAXNODES)
            return -1;
        i = nnodes++;
        memset(&nodes[i], 0, sizeof(nodes[i]));
        snprintf(nodes[i].path, sizeof(nodes[i].path), "%s", path);
    }
    nodes[i].dir = dir;
    return i;
}

static void event(const char *path)
{
    size_t n = strlen(path) + 1;
    char *grown;

    if (events_len > (1u << 20)) /* a session's worth; readers that old start anew */
        events_len = 0;
    if (!(grown = realloc(events, events_len + n)))
        return;
    events = grown;
    memcpy(events + events_len, path, n - 1);
    events[events_len + n - 1] = '\n';
    events_len += n;
}

/* Reads the feed again if it changed. Files that are gone from it are gone. */
static void reload(void)
{
    struct stat st;
    char line[MAXPATH + MAXVALUE + 8];
    int seen[MAXNODES] = { 0 }, changed = 0;
    FILE *f;
    int fd = open(feed, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);

    if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        if (fd >= 0)
            close(fd);
        return; /* not there (yet), or not the user's own regular file: what was served stays */
    }
    if (st.st_size == feed_size && st.st_mtim.tv_sec == feed_time.tv_sec && st.st_mtim.tv_nsec == feed_time.tv_nsec) {
        close(fd);
        return;
    }
    feed_size = st.st_size;
    feed_time = st.st_mtim;
    if (!(f = fdopen(fd, "r"))) {
        close(fd);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char *value = strchr(line, ' '), *slash;
        char dir[MAXPATH];
        int i;

        if (!strchr(line, '\n') && !feof(f)) { /* longer than a line may be: all of it is passed over, not its tail read as a line */
            int ch;

            while ((ch = fgetc(f)) != EOF && ch != '\n')
                ;
            continue;
        }
        line[strcspn(line, "\r\n")] = 0;
        if (!value)
            continue;
        *value++ = 0;
        if (!good_path(line) || strlen(value) >= MAXVALUE - 1)
            continue;
        snprintf(dir, sizeof(dir), "%s", line);
        for (slash = strchr(dir, '/'); slash; slash = strchr(slash + 1, '/')) {
            *slash = 0;
            if ((i = add(dir, 1)) >= 0) {
                seen[i] = 1;
                nodes[i].there = 1;
            }
            *slash = '/';
        }
        if ((i = add(line, 0)) < 0)
            continue;
        seen[i] = 1;
        if (!nodes[i].there || strcmp(nodes[i].value, value)) {
            snprintf(nodes[i].value, sizeof(nodes[i].value), "%s", value);
            nodes[i].there = 1;
            nodes[i].vers++;
            event(nodes[i].path);
            changed = 1;
        }
    }
    fclose(f);
    for (int i = 0; i < nnodes; i++)
        if (nodes[i].there && !seen[i]) {
            nodes[i].there = 0;
            if (!nodes[i].dir)
                event(nodes[i].path);
            changed = 1;
        }
    if (changed)
        p9s_wake();
}

static int parent_is(const struct node *n, uint64_t dir)
{
    const char *slash = strrchr(n->path, '/');
    const struct node *d = node_of(dir);

    if (dir == 0)
        return !slash;
    return d && d->dir && slash && strlen(d->path) == (size_t)(slash - n->path) &&
           !strncmp(d->path, n->path, (size_t)(slash - n->path));
}

/* Who may connect: the server's own user, and nobody else. Nothing in the
 * tree is anyone's own, so there is no further test. */
static int op_peer_allowed(int fd, uid_t uid, pid_t pid, void **owner)
{
    (void)fd;
    (void)pid;
    *owner = NULL;
#ifdef SG_MUTANT_SETTINGS_ANYUID
    return 1;
#endif
    return uid == geteuid();
}

static int op_walk(void *o, uint64_t dir, const char *name, uint64_t *out)
{
    (void)o;
    if (dir == 0 && !strcmp(name, "event")) {
        *out = EVENT_NODE;
        return 0;
    }
    for (int i = 0; i < nnodes; i++)
        if (nodes[i].there && parent_is(&nodes[i], dir) && !strcmp(leaf(nodes[i].path), name)) {
            *out = (uint64_t)i + 2;
            return 0;
        }
    return -ENOENT;
}

static int op_stat(void *o, uint64_t n, struct p9s_stat *st)
{
    const struct node *nd = node_of(n);

    (void)o;
    st->node = n;
    if (n == 0) {
        st->mode = P9S_DIR | 0555;
        st->name = "/";
    } else if (n == EVENT_NODE) {
        st->mode = 0444;
        st->name = "event";
    } else if (nd) {
#ifdef SG_MUTANT_SETTINGS_WRITABLE
        st->mode = nd->dir ? P9S_DIR | 0777 : 0666;
#else
        st->mode = nd->dir ? P9S_DIR | 0555 : 0444;
#endif
        st->name = leaf(nd->path);
        st->vers = nd->vers;
        st->length = nd->dir ? 0 : strlen(nd->value) + 1;
    } else {
        return -ENOENT;
    }
    return 0;
}

static int op_entry(void *o, uint64_t dir, int i, uint64_t *out)
{
    (void)o;
    if (dir == 0 && i-- == 0) {
        *out = EVENT_NODE;
        return 0;
    }
    for (int k = 0; k < nnodes; k++)
        if (nodes[k].there && parent_is(&nodes[k], dir) && i-- == 0) {
            *out = (uint64_t)k + 2;
            return 0;
        }
    return -ENOENT;
}

static int op_open(void *o, uint64_t n, int write, int trunc, void **handle)
{
    (void)o;
    (void)trunc;
#ifndef SG_MUTANT_SETTINGS_WRITABLE
    if (write)
        return -EACCES; /* (the modes say so already; said twice) */
#endif
    if (n == EVENT_NODE) {
        size_t *cursor = malloc(sizeof(*cursor));

        if (!cursor)
            return -ENOMEM;
        *cursor = events_len; /* from now on */
        *handle = cursor;
    }
    return 0;
}

static long op_read(void *o, uint64_t n, void *handle, uint64_t off, uint32_t count, uint8_t *buf)
{
    const struct node *nd = node_of(n);
    size_t len;

    (void)o;
    if (n == EVENT_NODE) {
        size_t *cursor = handle;

        if (*cursor > events_len)
            *cursor = 0;
        if (*cursor == events_len)
            return P9S_BLOCK;
        len = events_len - *cursor < count ? events_len - *cursor : count;
        /* whole lines only */
        while (len && events[*cursor + len - 1] != '\n')
            len--;
        memcpy(buf, events + *cursor, len);
        *cursor += len;
        return (long)len;
    }
    if (!nd || nd->dir)
        return -ENOENT;
    len = strlen(nd->value);
    if (off > len)
        return 0;
    {
        char text[MAXVALUE + 1];
        size_t n2 = (size_t)snprintf(text, sizeof(text), "%s\n", nd->value);

        if (off >= n2)
            return 0;
        len = n2 - off < count ? n2 - off : count;
        memcpy(buf, text + off, len);
    }
    return (long)len;
}

static int op_close(void *o, uint64_t n, void *handle)
{
    (void)o;
    if (n == EVENT_NODE)
        free(handle);
    return 0;
}

#ifdef SG_MUTANT_SETTINGS_WRITABLE
static long op_write(void *o, uint64_t n, void *h, uint64_t off, uint32_t count, const uint8_t *buf)
{
    struct node *nd = (struct node *)(uintptr_t)node_of(n);

    (void)o; (void)h; (void)off;
    if (nd && count < MAXVALUE) { memcpy(nd->value, buf, count); nd->value[count] = 0; nd->value[strcspn(nd->value, "\n")] = 0; }
    return (long)count;
}
#endif

int main(int argc, char **argv)
{
    static struct p9s_ops ops = {
        .peer_allowed = op_peer_allowed, .walk = op_walk, .stat = op_stat, .entry = op_entry,
        .open = op_open, .read = op_read, .close = op_close, .user = "sg",
#ifdef SG_MUTANT_SETTINGS_WRITABLE
        .write = op_write,
#endif
    };

    if (argc != 3) {
        fputs("usage: sg-settingsd SOCKET FEED\n", stderr);
        return 2;
    }
    feed = argv[2];
    reload();
    return p9s_serve(argv[1], &ops, reload);
}
