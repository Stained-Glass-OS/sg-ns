/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Recipes: plain text, one statement a line, after Plan 9's namespace(6).
 *
 *   bind [-abcq] new old       new appears at old (-b/-a: union, before/after)
 *   mount [-q] tmpfs old [options]
 *   mount [-q] fuse old command [args...]      %f in args: the /dev/fuse fd
 *   mount [-q] 9p socket old [options]     a 9P2000 server, through sg-9pfs
 *   mount [-q] v9fs socket old [options]   the kernel's 9P client
 *   ro [-q] path               path becomes read-only (ro / : everything)
 *   rw [-q] path               path becomes writable again
 *   hide path                  path looks empty
 *   mkdir [-q] path            make a directory, touch [-q] path an empty file:
 *                              only inside a tmpfs this recipe mounted
 *   env NAME=VALUE             unset NAME
 *   env -f[q] file             NAME=VALUE lines from a file (user-dirs.dirs)
 *   cd dir
 *   . file                     include
 *
 * '#' starts a comment, 'single quotes' keep spaces and dollars, $NAME and
 * ${NAME} are taken from the environment.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <fcntl.h>
#include <sys/stat.h>
#include "sgns.h"

void recipe_add_line(struct recipe *r, const char *file, int no, const char *text)
{
    r->lines = xrealloc(r->lines, (r->n + 1) * sizeof(*r->lines));
    r->lines[r->n].file = xstrdup(file);
    r->lines[r->n].no = no;
    r->lines[r->n].text = xstrdup(text);
    r->n++;
}

struct words {
    char **w;
    size_t n;
};

static void words_push(struct words *ws, char *s)
{
    ws->w = xrealloc(ws->w, (ws->n + 2) * sizeof(char *));
    ws->w[ws->n++] = s;
    ws->w[ws->n] = NULL;
}

static void words_free(struct words *ws)
{
    for (size_t i = 0; i < ws->n; i++)
        free(ws->w[i]);
    free(ws->w);
    ws->w = NULL;
    ws->n = 0;
}

struct buf {
    char *s;
    size_t len;
};

static void buf_add(struct buf *b, const char *s, size_t n)
{
    b->s = xrealloc(b->s, b->len + n + 1);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

static int name_char(int c)
{
    return isalnum(c) || c == '_';
}

/* Splits one line into words. Returns -1 with a message in *err. */
static int split(const char *text, struct words *ws, const char **err)
{
    const char *p = text;
    static char msg[160];

    ws->w = NULL;
    ws->n = 0;
    for (;;) {
        struct buf b = { NULL, 0 };
        int have = 0;

        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            p++;
        if (!*p || *p == '#')
            return 0;
        while (*p && !strchr(" \t\r\n", *p)) {
            have = 1;
            if (*p == '\'') {
                p++;
                for (;;) {
                    if (!*p) {
                        *err = "unterminated quote";
                        free(b.s);
                        goto fail;
                    }
                    if (*p == '\'') {
                        if (p[1] != '\'')
                            break;
                        p++;
                    }
                    buf_add(&b, p++, 1);
                }
                p++;
                buf_add(&b, "", 0);
            } else if (*p == '$') {
                const char *s, *e, *v;
                char *name;

                p++;
                if (*p == '{') {
                    s = ++p;
                    while (name_char((unsigned char)*p))
                        p++;
                    e = p;
                    if (*p != '}' || e == s) {
                        *err = "bad ${NAME}";
                        free(b.s);
                        goto fail;
                    }
                    p++;
                } else {
                    s = p;
                    while (name_char((unsigned char)*p))
                        p++;
                    e = p;
                    if (e == s) {
                        *err = "bad $NAME";
                        free(b.s);
                        goto fail;
                    }
                }
                name = strndup(s, (size_t)(e - s));
                if (!name)
                    die("out of memory");
                v = getenv(name);
                /* An empty value in a path is as wrong as none: "hide $X/secret"
                 * would become "hide /secret". (env may copy an empty value.) */
                if (!v || (!*v && !(ws->n > 0 && !strcmp(ws->w[0], "env")))) {
                    snprintf(msg, sizeof(msg), v ? "$%s is empty" : "$%s is not set", name);
                    *err = msg;
                    free(name);
                    free(b.s);
                    goto fail;
                }
                free(name);
                buf_add(&b, v, strlen(v));
            } else {
                buf_add(&b, p++, 1);
            }
        }
        if (have)
            words_push(ws, b.s ? b.s : xstrdup(""));
    }
fail:
    words_free(ws);
    return -1;
}

/* A recipe, an include or an env file is a regular file: a FIFO, a device
 * or a socket under such a name would hold whoever reads it (the session
 * at sign-in, every start) for as long as it likes. */
static FILE *open_regular(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    FILE *f;

    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    f = fdopen(fd, "r");
    if (!f)
        close(fd);
    return f;
}

int recipe_load_file(struct recipe *r, const char *path, int depth)
{
    FILE *f;
    char *text = NULL;
    size_t cap = 0;
    int no = 0, rc = 0;

    if (depth > SGNS_MAX_INCLUDE) {
        warnx_("%s: includes nested too deep", path);
        return -1;
    }
    f = open_regular(path);
    if (!f) {
        warnx_("%s: %s", path, strerror(errno));
        return -1;
    }
    while (getline(&text, &cap, f) >= 0) {
        const char *p = text;

        no++;
        text[strcspn(text, "\n")] = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (p[0] == '.' && (p[1] == ' ' || p[1] == '\t')) {
            struct words ws;
            const char *err = NULL;
            char *inc;

            if (split(p + 1, &ws, &err) < 0 || ws.n != 1) {
                warnx_("%s:%d: %s", path, no, err ? err : "usage: . file");
                rc = -1;
                break;
            }
            if (ws.w[0][0] == '/') {
                inc = xstrdup(ws.w[0]);
            } else {
                char *copy = xstrdup(path);

                inc = xasprintf("%s/%s", dirname(copy), ws.w[0]);
                free(copy);
            }
            words_free(&ws);
            rc = recipe_load_file(r, inc, depth + 1);
            free(inc);
            if (rc < 0)
                break;
            continue;
        }
        if (*p && *p != '#')
            recipe_add_line(r, path, no, p);
    }
    free(text);
    fclose(f);
    return rc;
}

static int good_name(const char *s)
{
    if (!*s || *s == '.')
        return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && !strchr("_.-", *s))
            return 0;
    return 1;
}

/* Set by recipe_load when there is no recipe of that name at all (not: one
 * that cannot be read). recipe_quiet: that case is not written about. */
int recipe_missing, recipe_quiet;

int recipe_load(struct recipe *r, const char *view)
{
    const char *path = getenv("SG_NS_PATH");
    char *own = NULL, *dirs, *save = NULL;
    int rc = -1;

    if (!strcmp(view, "."))
        return 0;
    if (strchr(view, '/'))
        return recipe_load_file(r, view, 0);
    if (!good_name(view)) {
        warnx_("%s: not a view name", view);
        return -1;
    }
    if (!path || !*path) {
        const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");

        if (cfg && *cfg == '/')
            own = xasprintf("%s/sg-ns:/etc/sg-ns:/usr/share/sg-ns", cfg);
        else if (home && *home == '/')
            own = xasprintf("%s/.config/sg-ns:/etc/sg-ns:/usr/share/sg-ns", home);
        else
            own = xstrdup("/etc/sg-ns:/usr/share/sg-ns");
        path = own;
    }
    dirs = xstrdup(path);
    for (char *d = strtok_r(dirs, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        char *file = xasprintf("%s/%s", d, view);

        if (access(file, R_OK) == 0) {
            rc = recipe_load_file(r, file, 0);
            free(file);
            goto found;
        }
        free(file);
    }
    recipe_missing = 1;
    if (!recipe_quiet)
        warnx_("no recipe for view '%s' in %s", view, path);
    goto out;
found:
    /* What other packages (and the user) add to this view: the files of NAME.d in
     * every directory of the search path, the last directory first (the
     * system's before the administrator's before the user's), each in
     * name order. A package that serves files for a personality drops its
     * mount there instead of editing the recipe. */
    free(dirs);
    dirs = xstrdup(path);
    {
        char *list[64];
        int nlist = 0;

        save = NULL;
        for (char *d = strtok_r(dirs, ":", &save); d && nlist < 64; d = strtok_r(NULL, ":", &save))
            list[nlist++] = d;
        while (rc == 0 && nlist-- > 0) {
            char *dd = xasprintf("%s/%s.d", list[nlist], view);
            struct dirent **names = NULL;
            int n = scandir(dd, &names, NULL, alphasort);

            for (int i = 0; i < n; i++) {
                /* run-parts' rule for names: letters, digits, _ and - only, so that
                 * what dpkg and editors leave beside a file (.dpkg-old, .dpkg-dist,
                 * .bak, ~) is not read as a recipe */
                if (rc == 0 && names[i]->d_name[0] &&
                    strspn(names[i]->d_name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
                        strlen(names[i]->d_name)) {
                    char *file = xasprintf("%s/%s", dd, names[i]->d_name);
                    struct stat st;

                    /* only regular files are drop-ins: a directory someone
                     * made there (or anything else) is passed over, not an
                     * error that would switch the view off */
                    if (stat(file, &st) == 0 && S_ISREG(st.st_mode))
                        rc = recipe_load_file(r, file, 0);
                    free(file);
                }
                free(names[i]);
            }
            free(names);
            free(dd);
        }
    }
out:
    free(dirs);
    free(own);
    return rc;
}

static struct op *plan_add(struct plan *p, enum opkind kind, const struct line *src)
{
    struct op *op;

    p->ops = xrealloc(p->ops, (p->n + 1) * sizeof(*p->ops));
    op = &p->ops[p->n++];
    memset(op, 0, sizeof(*op));
    op->kind = kind;
    op->src = src;
    op->fuse_fd = -1;
    op->go_fd = -1;
    p->mounts++;
    return op;
}

/* sg-9pfs: $SG_NS_9PFS, else beside this program, else on PATH. */
static char *bridge_path(void)
{
    const char *env = getenv("SG_NS_9PFS");
    char exe[4096], *slash, *path;
    ssize_t n;

    if (env && *env)
        return xstrdup(env);
    n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = 0;
        slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            path = xasprintf("%s/sg-9pfs", exe);
            if (access(path, X_OK) == 0)
                return path;
            free(path);
        }
    }
    return xstrdup("sg-9pfs");
}

static int absolute(const char *s)
{
    return s[0] == '/';
}

/* NAME=VALUE lines as desktop files of settings have them (user-dirs.dirs,
 * os-release): an optional pair of double quotes around the value, $NAME
 * inside it taken from the environment, '#' lines skipped. */
static int env_file(const char *path)
{
    FILE *f = open_regular(path);
    char *text = NULL;
    size_t cap = 0;

    if (!f)
        return -1;
    while (getline(&text, &cap, f) >= 0) {
        char *p = text + strspn(text, " \t"), *eq, *v;
        struct buf b = { NULL, 0 };
        size_t len;

        p[strcspn(p, "\r\n")] = 0;
        if (!*p || *p == '#' || !(eq = strchr(p, '=')) || eq == p)
            continue;
        *eq = 0;
        v = eq + 1;
        len = strlen(v);
        if (len >= 2 && v[0] == '"' && v[len - 1] == '"') {
            v[len - 1] = 0;
            v++;
        }
        while (*v) {
            if (*v == '$' && name_char((unsigned char)v[1])) {
                const char *s = ++v, *val;
                char *name;

                while (name_char((unsigned char)*v))
                    v++;
                name = strndup(s, (size_t)(v - s));
                if (!name)
                    die("out of memory");
                val = getenv(name);
                free(name);
                if (val)
                    buf_add(&b, val, strlen(val));
            } else {
                if (*v == '\\' && v[1])
                    v++;
                buf_add(&b, v++, 1);
            }
        }
        setenv(p, b.s ? b.s : "", 1);
        free(b.s);
    }
    free(text);
    fclose(f);
    return 0;
}

static int eval_line(const struct line *ln, struct plan *p)
{
    struct words ws;
    const char *err = NULL;
    const char *flags = "";
    char **a;
    size_t n;
    struct op *op;

    if (split(ln->text, &ws, &err) < 0) {
        /* -q also covers a variable that is not set: the statement is about
         * something this session does not have. */
        const char *t = ln->text + strcspn(ln->text, " \t");

        t += strspn(t, " \t");
        if (t[0] == '-' && strchr(t, 'q') && strchr(t, 'q') < t + strcspn(t, " \t") &&
            err && strstr(err, "is not set")) {
            if (sgns_verbose)
                warnx_("%s:%d: %s: %s (skipped)", ln->file, ln->no, ln->text, err);
            return 0;
        }
        goto bad;
    }
    if (ws.n == 0)
        return 0;
    a = ws.w + 1;
    n = ws.n - 1;
    if (n && a[0][0] == '-' && a[0][1]) {
        flags = a[0] + 1;
        a++;
        n--;
    }
    err = "bad statement";
    if (!strcmp(ws.w[0], "bind")) {
        if (n != 2 || strspn(flags, "abcq") != strlen(flags)) {
            err = "usage: bind [-abcq] new old";
            goto bad;
        }
        if (!absolute(a[0]) || !absolute(a[1])) {
            err = "paths must be absolute";
            goto bad;
        }
        op = plan_add(p, OP_BIND, ln);
        op->before = !!strchr(flags, 'b');
        op->after = !!strchr(flags, 'a');
        op->create = !!strchr(flags, 'c');
        op->optional = !!strchr(flags, 'q');
        if (op->before && op->after) {
            err = "bind: -a and -b exclude each other";
            goto bad;
        }
        if (op->create && !op->before) {
            err = "bind: -c is only possible with -b on Linux (see DESIGN.md)";
            goto bad;
        }
        op->a = xstrdup(a[0]);
        op->b = xstrdup(a[1]);
    } else if (!strcmp(ws.w[0], "ro") || !strcmp(ws.w[0], "hide") || !strcmp(ws.w[0], "rw") ||
               !strcmp(ws.w[0], "mkdir") || !strcmp(ws.w[0], "touch")) {
        static const struct {
            const char *word;
            enum opkind kind;
        } one[] = { { "ro", OP_RO }, { "hide", OP_HIDE }, { "rw", OP_RW }, { "mkdir", OP_MKDIR },
                    { "touch", OP_TOUCH } };

        if (n != 1 || strspn(flags, "q") != strlen(flags) || !absolute(a[0])) {
            err = "usage: ro|rw|hide|mkdir|touch [-q] /path";
            goto bad;
        }
        op = NULL;
        for (size_t i = 0; i < sizeof(one) / sizeof(one[0]) && !op; i++)
            if (!strcmp(ws.w[0], one[i].word))
                op = plan_add(p, one[i].kind, ln);
        if (!op)
            goto bad;
        op->optional = !!*flags;
        op->a = xstrdup(a[0]);
    } else if (!strcmp(ws.w[0], "mount")) {
        if (strspn(flags, "q") != strlen(flags) || n < 2) {
            err = "usage: mount [-q] tmpfs|fuse|9p|v9fs ...";
            goto bad;
        }
        if (!strcmp(a[0], "tmpfs")) {
            if (n > 3 || !absolute(a[1])) {
                err = "usage: mount tmpfs /old [options]";
                goto bad;
            }
            op = plan_add(p, OP_TMPFS, ln);
            op->a = xstrdup(a[1]);
            op->opts = n == 3 ? xstrdup(a[2]) : NULL;
        } else if (!strcmp(a[0], "fuse")) {
            if (n < 3 || !absolute(a[1])) {
                err = "usage: mount fuse /old command [args...]";
                goto bad;
            }
            op = plan_add(p, OP_FUSE, ln);
            op->a = xstrdup(a[1]);
            op->argv = xmalloc((n - 1) * sizeof(char *));
            for (size_t i = 2; i < n; i++)
                op->argv[i - 2] = xstrdup(a[i]);
            op->argv[n - 2] = NULL;
        } else if (!strcmp(a[0], "9p")) {
            /* The 9P bridge: a FUSE server that is a 9P client. */
            if (n < 3 || n > 4 || !absolute(a[1]) || !absolute(a[2])) {
                err = "usage: mount 9p /socket /old [options]";
                goto bad;
            }
            op = plan_add(p, OP_FUSE, ln);
            op->a = xstrdup(a[2]);
            op->b = xstrdup(a[1]);
            op->opts = n == 4 ? xstrdup(a[3]) : NULL;
            op->argv = xmalloc(5 * sizeof(char *));
            op->argv[0] = bridge_path();
            op->argv[1] = xstrdup("%f");
            op->argv[2] = xstrdup(a[1]);
            op->argv[3] = n == 4 ? xstrdup(a[3]) : NULL;
            op->argv[4] = NULL;
        } else if (!strcmp(a[0], "v9fs")) {
            /* The kernel's own 9P client. */
            if (n < 3 || n > 4 || !absolute(a[1]) || !absolute(a[2])) {
                err = "usage: mount v9fs /socket /old [options]";
                goto bad;
            }
            op = plan_add(p, OP_9P, ln);
            op->a = xstrdup(a[1]);
            op->b = xstrdup(a[2]);
            op->opts = n == 4 ? xstrdup(a[3]) : NULL;
        } else {
            err = "mount: unknown kind (tmpfs, fuse, 9p, v9fs)";
            goto bad;
        }
        op->optional = !!*flags;
    } else if (!strcmp(ws.w[0], "env") && strchr(flags, 'f')) {
        if (n != 1 || strspn(flags, "fq") != strlen(flags)) {
            err = "usage: env -f[q] file";
            goto bad;
        }
        if (env_file(a[0]) < 0 && !strchr(flags, 'q')) {
            err = strerror(errno);
            goto bad;
        }
    } else if (!strcmp(ws.w[0], "env")) {
        char *eq;

        if (*flags || n != 1 || !(eq = strchr(a[0], '=')) || eq == a[0]) {
            err = "usage: env NAME=VALUE";
            goto bad;
        }
        *eq = 0;
        if (setenv(a[0], eq + 1, 1) < 0) {
            err = strerror(errno);
            goto bad;
        }
    } else if (!strcmp(ws.w[0], "unset")) {
        if (*flags || n != 1) {
            err = "usage: unset NAME";
            goto bad;
        }
        unsetenv(a[0]);
    } else if (!strcmp(ws.w[0], "cd")) {
        if (*flags || n != 1) {
            err = "usage: cd dir";
            goto bad;
        }
        free(p->cd);
        p->cd = xstrdup(a[0]);
    } else {
        goto bad;
    }
    words_free(&ws);
    return 0;
bad:
    warnx_("%s:%d: %s: %s", ln->file, ln->no, ln->text, err);
    words_free(&ws);
    return -1;
}

int recipe_eval(const struct recipe *r, struct plan *p)
{
    memset(p, 0, sizeof(*p));
    for (size_t i = 0; i < r->n; i++)
        if (eval_line(&r->lines[i], p) < 0)
            return -1;
    return 0;
}

void plan_print(const struct plan *p)
{
    for (size_t i = 0; i < p->n; i++) {
        const struct op *op = &p->ops[i];
        const char *q = op->optional ? " (optional)" : "";

        switch (op->kind) {
        case OP_BIND:
            printf("bind%s%s %s -> %s%s\n", op->before ? " before" : op->after ? " after" : "",
                   op->create ? " create" : "", op->a, op->b, q);
            break;
        case OP_RO:
            printf("ro %s%s\n", op->a, q);
            break;
        case OP_HIDE:
            printf("hide %s\n", op->a);
            break;
        case OP_RW:
            printf("rw %s%s\n", op->a, q);
            break;
        case OP_MKDIR:
            printf("mkdir %s%s\n", op->a, q);
            break;
        case OP_TOUCH:
            printf("touch %s%s\n", op->a, q);
            break;
        case OP_TMPFS:
            printf("tmpfs %s %s%s\n", op->a, op->opts ? op->opts : "", q);
            break;
        case OP_FUSE:
            if (op->b) {
                printf("9p %s -> %s %s%s\n", op->b, op->a, op->opts ? op->opts : "", q);
                break;
            }
            printf("fuse %s:", op->a);
            for (char **v = op->argv; *v; v++)
                printf(" %s", *v);
            printf("%s\n", q);
            break;
        case OP_9P:
            printf("v9fs %s -> %s %s%s\n", op->a, op->b, op->opts ? op->opts : "", q);
            break;
        }
    }
    if (p->cd)
        printf("cd %s\n", p->cd);
}
