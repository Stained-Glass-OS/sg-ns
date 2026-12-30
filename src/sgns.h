/* SPDX-License-Identifier: GPL-2.0-or-later */
/* sg-ns: build a personality's view of the system and start a program in it. */
#ifndef SGNS_H
#define SGNS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define SGNS_PROTO "SGNS1\n"
#define SGNS_MAX_REQUEST (8u * 1024u * 1024u)
#define SGNS_MAX_INCLUDE 16

/* One recipe line with where it came from (for error messages). */
struct line {
    char *file;
    int no;
    char *text;
};

struct recipe {
    struct line *lines;
    size_t n;
};

enum opkind {
    OP_BIND,   /* a = new, b = old; flags: before/after/create */
    OP_RO,     /* a = path */
    OP_HIDE,   /* a = path */
    OP_TMPFS,  /* a = old, opts */
    OP_FUSE,   /* a = old, argv = server command */
    OP_9P,     /* a = socket, b = old, opts */
    OP_MKDIR,  /* a = directory to make, inside a tmpfs of this recipe */
    OP_TOUCH,  /* a = empty file to make, likewise */
    OP_RW      /* a = path */
};

struct op {
    enum opkind kind;
    int before, after, create, optional;
    char *a, *b, *opts;
    char **argv;
    const struct line *src;
    int fuse_fd;  /* OP_FUSE: /dev/fuse descriptor */
    int go_fd;    /* OP_FUSE: write end that releases the server */
    int skip;     /* found impossible before the namespace was made */
};

struct plan {
    struct op *ops;
    size_t n;
    int mounts; /* number of operations that need a namespace of our own */
    char *cd;
};

extern int sgns_verbose;

/* util.c */
extern void (*sgns_message_hook)(const char *msg);
extern void (*sgns_fatal_hook)(void);
void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
void warnx_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xasprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int write_all(int fd, const void *buf, size_t len);
int read_all(int fd, void *buf, size_t len);

/* recipe.c */
void recipe_add_line(struct recipe *r, const char *file, int no, const char *text);
int recipe_load(struct recipe *r, const char *view);
extern int recipe_missing, recipe_quiet;
int recipe_load_file(struct recipe *r, const char *path, int depth);
/* Evaluates the lines in order: variables are expanded from the environment,
 * env/unset statements change the environment at once. Returns -1 on error. */
int recipe_eval(const struct recipe *r, struct plan *p);
void plan_print(const struct plan *p);

/* view.c */
/* A user namespace to join instead of making one: the session's, handed out
 * by the session server, so that all views of a session share it. -1: none. */
extern int sgns_userns_fd;
/* Where a view's file servers complain, when not on the launcher's stderr:
 * a shared view outlives the client that happened to ask first. -1: stderr. */
extern int sgns_daemon_stderr;
int view_possible(void);
int view_own_userns(void);
/* Builds the plan's mounts in a mount namespace of the caller's own (a copy
 * of the one it is in). With joined, the caller has already entered a
 * shared view and holds the right to mount. Returns -1 on error (message
 * printed). */
int view_build(struct plan *p, int joined);
/* Enters a shared view: the session's user namespace, then that mount
 * namespace. */
int view_join(int mntfd);
/* Late and dead file-server mounts of a view that exists (see view.c). */
int view_has_late(const struct plan *p);
int view_repair(struct plan *p, int mntfd);
/* The session's user namespace alone (a view without mounts, -u). */
int view_join_userns(void);
/* Is this process in the initial user namespace? (1 also when that cannot be told) */
int view_in_initial_userns(void);
/* Does the socket a server would listen on exist? */
int view_socket_expected(void);
extern int sgns_dry, sgns_past_view, sgns_must_join;

/* spawn.c */
uint64_t userns_id(void);
char *spawn_socket_path(void);
int spawn_serve(void);
/* Connects to the session's server; -1 if there is none of ours. *in_base
 * says whether the caller is in the server's own namespace (then the
 * session's user namespace is in sgns_userns_fd). */
int server_open(int *in_base);
/* The shared mount namespace of the view the recipe describes (built if it
 * is the first time). Closes s. Does not return if the view cannot be built. */
int server_view(int s, const char *view, const struct recipe *base);
/* Asks for a look at the view's file-server mounts now (sg-ns -r). */
int server_refresh(int s, const char *view, const struct recipe *base);
/* Hands the start to the server and relays its exit status. */
/* Returns only when or_here is set and the server said the command could
 * not be started in the view (nothing ran). */
void server_spawn(int s, const char *view, const struct recipe *base, const struct recipe *extra,
                  char **argv, int or_here);

/* main.c */
/* The command started next is to have these descriptors at these numbers. */
void sgns_inherit(const int *fds, const int *numbers, int n);
/* srv: a connection to the session server from its own namespace, or -1. */
void run_here(const char *view, const struct recipe *base, const struct recipe *extra, char **argv,
              const char *cwd, int srv) __attribute__((noreturn));

#endif
