/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sg-ns: build a personality's view of the system and start a program in it.
 * See DESIGN.md.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>

#include "sgns.h"

#ifndef SGNS_VERSION
#define SGNS_VERSION "0"
#endif

static void usage(FILE *f)
{
    fputs("usage: sg-ns [-nouv] [-e statement]... view [--] command [args...]\n"
          "       sg-ns -p [-e statement]... view     print what the recipe does\n"
          "       sg-ns -q view                       is there such a view? (exit 0: yes,\n"
          "                                           1: no, 2: its recipe does not read)\n"
          "       sg-ns -r view                       look over the session's view: mount\n"
          "                                           file servers that came up since\n"
          "       sg-ns -s                            serve starts from other views\n"
          "       sg-ns -t                            can views be built here? (exit 0: yes)\n"
          "view: a recipe name (linux, windows, ...), a recipe file (with a '/'),\n"
          "      or '.' for the view the caller is in.\n"
          "  -e statement   one more recipe statement, applied after the recipe\n"
          "  -n             build on the caller's own view, never ask the spawn server\n"
          "  -o             if the view cannot be had, run the command where the caller\n"
          "                 is (SG_NS_FAILED=view in its environment), saying so once\n"
          "  -u             a named view without mounts still joins the session's user\n"
          "                 namespace\n"
          "  -v             say what is skipped\n", f);
}

/* Descriptors the command is to have at given numbers (a start handed over
 * by a client in a view). Put in place last, just before the exec: until
 * then this process opens and closes descriptors of its own. */
static int inherit_fd[256], inherit_at[256], ninherit;

int sgns_dry, sgns_past_view, sgns_must_join;
#define must_join sgns_must_join

void sgns_inherit(const int *fds, const int *numbers, int n)
{
    struct rlimit rl;
    int top = 3;

    /* Every number must be one this process may have: else none of the
     * descriptors could be kept out of the way, and all would be lost
     * without a word. */
    if (getrlimit(RLIMIT_NOFILE, &rl) < 0)
        rl.rlim_cur = 1024;
    if (n > 256)
        die("too many descriptors handed over (%d)", n);
    for (int i = 0; i < n; i++) {
        if (numbers[i] < 0 || (rlim_t)numbers[i] + 1 >= rl.rlim_cur)
            die("descriptor %d handed over is above what the session's server may open (%lu)",
                numbers[i], (unsigned long)rl.rlim_cur);
        if (numbers[i] >= top)
            top = numbers[i] + 1;
    }
    /* out of the way of every number that will be wanted; none is given up
     * without a word (no room left above the highest number) */
    for (int i = 0; i < n; i++) {
        inherit_fd[ninherit] = fcntl(fds[i], F_DUPFD_CLOEXEC, top);
        if (inherit_fd[ninherit] < 0)
            die("descriptor %d handed over cannot be kept (%s): the session's server has no room above %d",
                numbers[i], strerror(errno), top);
        inherit_at[ninherit] = numbers[i];
        close(fds[i]);
        ninherit++;
    }
}

void run_here(const char *view, const struct recipe *base, const struct recipe *extra, char **argv,
              const char *cwd, int srv)
{
    struct plan p, pe;
    const char *name;
    int joined = 0;

    /* In order: env statements of the recipe count for the -e statements. */
    if (recipe_eval(base, &p) < 0 || recipe_eval(extra, &pe) < 0)
        exit(125);
    if (p.mounts) {
        if (srv >= 0) {
            /* The session's one namespace for this view. */
            int mntfd = server_view(srv, view, base);

            if (view_join(mntfd) < 0)
                die("cannot enter the view: %s", strerror(errno));
            close(mntfd);
            joined = 1;
        } else if (view_build(&p, 0) < 0) {
            exit(125);
        }
    } else {
        if (srv >= 0)
            close(srv);
        /* -u: no mounts, but still one of the session's views' programs (a
         * caller that tells "in a view" by the namespace must not find
         * itself where it started). */
        if (must_join && strcmp(view, ".") && view_join_userns() < 0)
            die("view '%s': cannot enter the session's user namespace: %s", view,
                sgns_userns_fd < 0 ? "no session server" : strerror(errno));
    }
    /* -e: the caller's own rearrangement, on a copy. */
    if (pe.mounts && view_build(&pe, joined) < 0)
        exit(125);
    if (sgns_dry)
        _exit(0); /* -o: the view can be had */
    /* The working directory is looked up again: in the view the same name
     * may be another place. */
    if (pe.cd || p.cd) {
        if (chdir(pe.cd ? pe.cd : p.cd) < 0)
            die("cd %s: %s", pe.cd ? pe.cd : p.cd, strerror(errno));
    } else if (!cwd || chdir(cwd) < 0) {
        if (chdir("/") < 0)
            die("cd /: %s", strerror(errno));
    }
    if (strcmp(view, ".")) {
        name = strrchr(view, '/');
        setenv("SG_NS_VIEW", name ? name + 1 : view, 1);
    }
    for (int i = 0; i < ninherit; i++) {
        dup2(inherit_fd[i], inherit_at[i]); /* without close-on-exec */
        close(inherit_fd[i]);
    }
    sgns_past_view = 1;
    execvp(argv[0], argv);
    fprintf(stderr, "sg-ns: %s: %s\n", argv[0], strerror(errno));
    exit(errno == ENOENT ? 127 : 126);
}

/*
 * -o: the view cannot be had. The command runs where the caller is, told so
 * by SG_NS_FAILED; said once per session and view on stderr and in the
 * system log (a stamp in the runtime directory: every Windows program of a
 * session comes this way).
 */
static void fall_back(const char *view, char **argv, const char *why)
{
    const char *run = getenv("XDG_RUNTIME_DIR"), *name = strrchr(view, '/');
    int first = 1;

    name = name ? name + 1 : view;
    if (run && *run == '/') {
        char *dir = xasprintf("%s/sg-ns", run), *stamp = xasprintf("%s/failed.%s", dir, name);
        int fd;

        mkdir(dir, 0700);
        fd = open(stamp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            /* what the stamp is for, for whoever looks: the reason and the first command */
            dprintf(fd, "view '%s' cannot be had (%s); first: %s\n", name, why, argv[0]);
            close(fd);
        } else if (errno == EEXIST) {
            first = 0;
        }
        free(dir);
        free(stamp);
    }
    if (first) {
        warnx_("view '%s' cannot be had (%s): %s and what follows run outside it", name, why, argv[0]);
        openlog("sg-ns", LOG_PID, LOG_USER);
        syslog(LOG_ERR, "view '%s' cannot be had (%s): %s and what follows run outside it (uid %d)",
               name, why, argv[0], (int)getuid());
        closelog();
    }
    setenv("SG_NS_FAILED", name, 1);
    execvp(argv[0], argv);
    fprintf(stderr, "sg-ns: %s: %s\n", argv[0], strerror(errno));
    exit(errno == ENOENT ? 127 : 126);
}

int main(int argc, char **argv)
{
    struct recipe r = { NULL, 0 }, extra = { NULL, 0 };
    int opt, nest = 0, print = 0, nextra = 0, srv, in_base = 0, or_here = 0, refresh = 0, loaded;
    int query = 0;
    const char *view;
    char *cwd;

    while ((opt = getopt(argc, argv, "+e:nouvpqrsthV")) != -1) {
        switch (opt) {
        case 'e':
            recipe_add_line(&extra, "-e", ++nextra, optarg);
            break;
        case 'n':
            nest = 1;
            break;
        case 'o':
            or_here = 1;
            break;
        case 'u':
            must_join = 1;
            break;
        case 'v':
            sgns_verbose = 1;
            break;
        case 'p':
            print = 1;
            break;
        case 'q':
            query = 1;
            break;
        case 'r':
            refresh = 1;
            break;
        case 's':
            return spawn_serve();
        case 't':
            return view_possible() ? 0 : 1;
        case 'V':
            puts("sg-ns " SGNS_VERSION);
            return 0;
        case 'h':
            usage(stdout);
            return 0;
        default:
            usage(stderr);
            return 125;
        }
    }
    if (optind >= argc) {
        usage(stderr);
        return 125;
    }
    view = argv[optind++];
    if (query) {
        /* Is there such a view? Nothing is built or started. 0: a recipe of
         * that name is there and reads; 1: there is none; 2: there is one
         * and it does not read (what is wrong with it is written). */
        struct plan qp;

        recipe_quiet = 1;
        if (recipe_load(&r, view) < 0)
            return recipe_missing ? 1 : 2;
        return recipe_eval(&r, &qp) < 0 ? 2 : 0; /* (its statements too, as they read here) */
    }
    loaded = recipe_load(&r, view);
    /* (with -o a recipe that cannot be read is one more way a view cannot
     * be had: decided below, where the command is known) */
    if (loaded < 0 && (!or_here || print || refresh))
        return 125;
    if (print) {
        struct plan p;

        for (size_t i = 0; i < extra.n; i++)
            recipe_add_line(&r, extra.lines[i].file, extra.lines[i].no, extra.lines[i].text);
        if (recipe_eval(&r, &p) < 0)
            return 125;
        plan_print(&p);
        return 0;
    }
    if (refresh) {
        /* Look over the session's view now: a file server that came up
         * after the view was built, or was started again, gets its mount. */
        srv = server_open(&in_base);
        if (srv < 0)
            die("no session server");
        return server_refresh(srv, view, &r) < 0 ? 1 : 0;
    }
    if (optind < argc && !strcmp(argv[optind], "--"))
        optind++;
    if (optind >= argc) {
        usage(stderr);
        return 125;
    }
    if (or_here && (nextra || nest || !strcmp(view, "."))) {
        fputs("sg-ns: -o is for a named view, without -e and -n\n", stderr);
        return 125;
    }
    if (loaded < 0)
        fall_back(view, argv + optind, "its recipe cannot be read");
    /* A named view is the session's: entered directly from the session's
     * own namespace, asked of the server from anywhere else. '.' and -n
     * build on the caller's view. */
    srv = server_open(&in_base);
    if (srv >= 0 && !in_base) {
        if (!nest && strcmp(view, ".")) {
            server_spawn(srv, view, &r, &extra, argv + optind, or_here);
            fall_back(view, argv + optind, "the session's server could not start it there");
        }
        close(srv);
        srv = -1;
    } else if (srv < 0 && !nest && strcmp(view, ".") && !view_in_initial_userns() && view_socket_expected()) {
        /* In a view, and nobody to hand the start to: it is built on the
         * caller's view (for "linux": the command runs in the caller's
         * view, not in the session's namespace). Never silently. */
        warnx_("no session server answers: '%s' is built on the caller's own view", view);
    }
    if (or_here) {
        pid_t pid;
        int st = 0;

        /* A trial in a child: the recipe is evaluated and, if it needs a
         * namespace, the view built and entered there. Whatever fails,
         * fails there: this process is still where it was, with its
         * environment as it was (the recipe's env statements are applied
         * once, by the start itself). The server gives a connection 5 s
         * for its request, so this one is opened again after the trial. */
        if (srv >= 0)
            close(srv);
        if (sgns_userns_fd >= 0)
            close(sgns_userns_fd);
        sgns_userns_fd = -1;
        pid = fork();
        if (pid == 0) {
            struct plan p;
            int base = 0, s2;

            if (recipe_eval(&r, &p) < 0)
                _exit(3);
            if (!p.mounts && !must_join)
                _exit(0);
            s2 = srv >= 0 ? server_open(&base) : -1;
            if (s2 < 0 || !base)
                _exit(4);
            sgns_dry = 1;
            run_here(view, &r, &extra, argv + optind, NULL, s2);
        }
        while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR)
            ;
        if (pid < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
            fall_back(view, argv + optind,
                      pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 3 ? "its recipe is in error" :
                      pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 4 ? "no session server answers" :
                      "it could not be built or entered");
        if (srv >= 0) {
            srv = server_open(&in_base);
            if (srv < 0 || !in_base)
                fall_back(view, argv + optind, "the session's server went away");
        }
    }
    cwd = getcwd(NULL, 0);
    run_here(view, &r, &extra, argv + optind, cwd, srv);
}
