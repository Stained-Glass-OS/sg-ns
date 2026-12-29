/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Test file server: speaks the FUSE protocol on a descriptor that is already
 * mounted ("/dev/fd/N", the way sg-ns hands it over) and serves one file,
 * "hello", whose content is the second argument. No library.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/fuse.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

static int dev;
static const char *content;

static void reply(const struct fuse_in_header *in, int err, const void *data, size_t len)
{
    struct fuse_out_header out;
    struct iovec iov[2];

    memset(&out, 0, sizeof(out));
    out.len = (uint32_t)(sizeof(out) + len);
    out.error = -err;
    out.unique = in->unique;
    iov[0].iov_base = &out;
    iov[0].iov_len = sizeof(out);
    iov[1].iov_base = (void *)(uintptr_t)data;
    iov[1].iov_len = len;
    if (writev(dev, iov, len ? 2 : 1) < 0)
        perror("fusehello: reply");
}

static void fill(struct fuse_attr *a, uint64_t ino)
{
    memset(a, 0, sizeof(*a));
    a->ino = ino;
    a->uid = (uint32_t)getuid();
    a->gid = (uint32_t)getgid();
    if (ino == 1) {
        a->mode = S_IFDIR | 0555;
        a->nlink = 2;
    } else {
        a->mode = S_IFREG | 0444;
        a->nlink = 1;
        a->size = strlen(content);
    }
}

int main(int argc, char **argv)
{
    static char buf[FUSE_MIN_READ_BUFFER + 65536];

    if (argc != 3 || sscanf(argv[1], "/dev/fd/%d", &dev) != 1) {
        fprintf(stderr, "usage: fusehello /dev/fd/N content\n");
        return 2;
    }
    content = argv[2];
    for (;;) {
        ssize_t n = read(dev, buf, sizeof(buf));
        struct fuse_in_header *in = (struct fuse_in_header *)(void *)buf;
        void *arg = buf + sizeof(*in);

        if (n < 0) {
            if (errno == EINTR || errno == ENOENT)
                continue;
            if (errno == ENODEV)
                return 0; /* unmounted: the view is gone */
            perror("fusehello: read");
            return 1;
        }
        if ((size_t)n < sizeof(*in))
            return 1;
        switch (in->opcode) {
        case FUSE_INIT: {
            struct fuse_init_in *ii = arg;
            struct fuse_init_out io;

            memset(&io, 0, sizeof(io));
            io.major = FUSE_KERNEL_VERSION;
            io.minor = ii->minor < FUSE_KERNEL_MINOR_VERSION ? ii->minor : FUSE_KERNEL_MINOR_VERSION;
            io.max_readahead = ii->max_readahead;
            io.max_write = 4096;
            reply(in, 0, &io, sizeof(io));
            break;
        }
        case FUSE_GETATTR: {
            struct fuse_attr_out ao;

            if (in->nodeid != 1 && in->nodeid != 2) {
                reply(in, ENOENT, NULL, 0);
                break;
            }
            memset(&ao, 0, sizeof(ao));
            ao.attr_valid = 1;
            fill(&ao.attr, in->nodeid);
            reply(in, 0, &ao, sizeof(ao));
            break;
        }
        case FUSE_LOOKUP: {
            struct fuse_entry_out eo;

            if (in->nodeid != 1 || strcmp(arg, "hello")) {
                reply(in, ENOENT, NULL, 0);
                break;
            }
            memset(&eo, 0, sizeof(eo));
            eo.nodeid = 2;
            eo.attr_valid = 1;
            eo.entry_valid = 1;
            fill(&eo.attr, 2);
            reply(in, 0, &eo, sizeof(eo));
            break;
        }
        case FUSE_OPEN:
        case FUSE_OPENDIR: {
            struct fuse_open_out oo;

            memset(&oo, 0, sizeof(oo));
            reply(in, 0, &oo, sizeof(oo));
            break;
        }
        case FUSE_READ: {
            struct fuse_read_in *ri = arg;
            size_t len = strlen(content), off = (size_t)ri->offset;

            if (in->nodeid != 2 || off >= len)
                reply(in, 0, NULL, 0);
            else
                reply(in, 0, content + off, len - off < ri->size ? len - off : ri->size);
            break;
        }
        case FUSE_READDIR: {
            struct fuse_read_in *ri = arg;
            char e[32];
            struct fuse_dirent d;

            if (ri->offset != 0) {
                reply(in, 0, NULL, 0);
                break;
            }
            memset(e, 0, sizeof(e));
            memset(&d, 0, sizeof(d));
            d.ino = 2;
            d.off = 1;
            d.namelen = 5;
            d.type = S_IFREG >> 12;
            memcpy(e, &d, FUSE_NAME_OFFSET);
            memcpy(e + FUSE_NAME_OFFSET, "hello", 5);
            reply(in, 0, e, FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + 5));
            break;
        }
        case FUSE_RELEASE:
        case FUSE_RELEASEDIR:
        case FUSE_FLUSH:
        case FUSE_ACCESS:
            reply(in, 0, NULL, 0);
            break;
        case FUSE_FORGET:
        case FUSE_BATCH_FORGET:
            break;
        case FUSE_DESTROY:
            reply(in, 0, NULL, 0);
            return 0;
        default:
            reply(in, ENOSYS, NULL, 0);
        }
    }
}
