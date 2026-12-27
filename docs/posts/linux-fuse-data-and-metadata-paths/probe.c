// SPDX-License-Identifier: MIT
// Linux 7.4, x86-64, 4 KiB pages. Use a disposable VM with /dev/fuse.
// Build: cc -O2 -Wall -Wextra -o probe probe.c
// Run as root in the guest: ./probe cached
// No external files serve as backing storage. FSYNC only acknowledges the request.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fuse.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

enum scenario { CACHED, ATTR, NAME, DIRECT, AUTO, UNLINKED, THROUGH, BACK, FULL };
static const char *modes[] = {
    "cached", "attr-expired", "name-expired", "direct",
    "auto", "unlink", "through", "back", "full", NULL
};
static unsigned char bytes[4096];
static const uint64_t node = 42, handle = 7;

static struct fuse_attr attrs(uint64_t id)
{
    bool root = id == FUSE_ROOT_ID;
    return (struct fuse_attr){
        .ino = id, .mode = root ? S_IFDIR | 0755 : S_IFREG | 0644,
        .nlink = root ? 2 : 1, .size = root ? 0 : sizeof(bytes),
        .blksize = 4096, .blocks = root ? 0 : 8, .mtime = 1
    };
}

static int serve(int dev, int done, enum scenario mode)
{
    static _Alignas(8) unsigned char buf[256 * 1024];
    uint64_t attr_ttl = (mode == ATTR || mode == AUTO) ? 1 : 60;
    bool wb = mode == BACK || mode == FULL;
    bool present = true;
    for (;;) {
        ssize_t n = read(dev, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == ENODEV) return 0;
        if (n < (ssize_t)sizeof(struct fuse_in_header)) return 1;
        const struct fuse_in_header *h = (const void *)buf;
        const void *in = h + 1;
        struct fuse_out_header out = { .unique = h->unique };
        struct fuse_init_out init = {0};
        struct fuse_entry_out entry = {0};
        struct fuse_attr_out a = {0};
        struct fuse_open_out op = {0};
        struct fuse_write_out written = {0};
        struct iovec vec[2] = {{&out, sizeof(out)}, {NULL, 0}};
        printf("  unique=%" PRIu64 " node=%" PRIu64 " ", (uint64_t)h->unique,
               (uint64_t)h->nodeid);
        switch (h->opcode) {
        case FUSE_INIT: {
            const struct fuse_init_in *offer = in;
            init.major = FUSE_KERNEL_VERSION;
            init.minor = offer->minor < FUSE_KERNEL_MINOR_VERSION ?
                         offer->minor : FUSE_KERNEL_MINOR_VERSION;
            init.flags = offer->flags & (FUSE_BIG_WRITES |
                         (wb ? FUSE_WRITEBACK_CACHE : 0) |
                         (mode == AUTO ? FUSE_AUTO_INVAL_DATA : 0));
            init.max_write = 128 * 1024;
            printf("INIT %u.%u flags=%#x\n", init.major, init.minor, init.flags);
            vec[1] = (struct iovec){&init, sizeof(init)};
            break;
        }
        case FUSE_LOOKUP:
            printf("LOOKUP %s\n", (const char *)in);
            if (!present || h->nodeid != FUSE_ROOT_ID || strcmp(in, "sample")) {
                out.error = -ENOENT;
                break;
            }
            entry.nodeid = node;
            entry.generation = 1;
            entry.entry_valid = mode == NAME ? 1 : 60;
            entry.attr_valid = attr_ttl;
            entry.attr = attrs(node);
            vec[1] = (struct iovec){&entry, sizeof(entry)};
            break;
        case FUSE_GETXATTR:
            puts("GETXATTR");
            out.error = -ENODATA;
            break;
        case FUSE_UNLINK:
            printf("UNLINK %s\n", (const char *)in);
            if (mode == UNLINKED && present && h->nodeid == FUSE_ROOT_ID &&
                !strcmp(in, "sample"))
                present = false;
            else
                out.error = -ENOENT;
            break;
        case FUSE_GETATTR:
        case FUSE_SETATTR:
            if (h->opcode == FUSE_GETATTR) {
                const struct fuse_getattr_in *g = in;
                printf("GETATTR use_fh=%d\n", !!(g->getattr_flags & FUSE_GETATTR_FH));
            } else {
                const struct fuse_setattr_in *s = in;
                printf("SETATTR valid=%#x\n", s->valid);
            }
            a.attr_valid = h->nodeid == FUSE_ROOT_ID ? 60 : attr_ttl;
            a.attr = attrs(h->nodeid);
            if (!present && h->nodeid == node) a.attr.nlink = 0;
            vec[1] = (struct iovec){&a, sizeof(a)};
            break;
        case FUSE_OPEN:
            puts("OPEN");
            op.fh = handle;
            op.open_flags = mode == DIRECT ? FOPEN_DIRECT_IO : 0;
            vec[1] = (struct iovec){&op, sizeof(op)};
            break;
        case FUSE_READ: {
            const struct fuse_read_in *r = in;
            printf("READ fh=%" PRIu64 " off=%" PRIu64 " size=%u\n",
                   (uint64_t)r->fh, (uint64_t)r->offset, r->size);
            size_t left = r->offset < sizeof(bytes) ? sizeof(bytes) - r->offset : 0;
            if (left) vec[1] = (struct iovec){bytes + r->offset,
                                             r->size < left ? r->size : left};
            break;
        }
        case FUSE_WRITE: {
            const struct fuse_write_in *w = in;
            printf("WRITE fh=%" PRIu64 " off=%" PRIu64 " size=%u cache=%d\n",
                   (uint64_t)w->fh, (uint64_t)w->offset, w->size,
                   !!(w->write_flags & FUSE_WRITE_CACHE));
            if (w->offset > sizeof(bytes) || w->size > sizeof(bytes) - w->offset ||
                sizeof(*h) + sizeof(*w) + w->size > (size_t)n) {
                out.error = -EIO;
                break;
            }
            memcpy(bytes + w->offset, w + 1, w->size);
            written.size = w->size;
            vec[1] = (struct iovec){&written, sizeof(written)};
            break;
        }
        case FUSE_FSYNC: {
            size_t i;
            for (i = 0; i < sizeof(bytes); i++)
                if (bytes[i] != (mode == FULL || i == 1 ? 'Z' : 'a')) break;
            if (i != sizeof(bytes)) out.error = -EIO;
            puts(out.error ? "FSYNC mismatch" : "FSYNC bytes OK");
            break;
        }
        case FUSE_FLUSH: puts("FLUSH"); break;
        case FUSE_RELEASE: puts("RELEASE"); break;
        case FUSE_FORGET:
        case FUSE_BATCH_FORGET: puts("FORGET"); continue;
        default: printf("other opcode=%u\n", h->opcode); out.error = -ENOSYS;
        }
        out.len = sizeof(out) + vec[1].iov_len;
        ssize_t sent = writev(dev, vec, 2);
        if (sent < 0 && errno == ENOENT) continue;
        if (sent != out.len) return 1;
        if (h->opcode == FUSE_RELEASE && write(done, "x", 1) != 1) return 1;
    }
}

static int exercise(enum scenario mode, const char *file)
{
    int fd;
    char buf[4096];
    if (mode <= UNLINKED) {
        struct stat st;
        puts("stat #1");
        if (stat(file, &st)) return -1;
        if (mode == NAME || mode == ATTR) usleep(1250000);
        puts("stat #2");
        if (stat(file, &st)) return -1;
        puts("open O_RDONLY");
        fd = open(file, O_RDONLY);
        if (fd < 0) return -1;
        if (mode == UNLINKED) {
            puts("unlink");
            if (unlink(file)) return -1;
            if (stat(file, &st) == 0 || errno != ENOENT) { errno = EIO; return -1; }
            puts("stat ENOENT");
        }
        for (int i = 1; i <= 2; i++) {
            if (mode == AUTO && i == 2) usleep(1250000);
            printf("pread #%d\n", i);
            ssize_t n = pread(fd, buf, sizeof(buf), 0);
            if (n < 0) return -1;
            if ((size_t)n != sizeof(buf) || memcmp(buf, bytes, sizeof(buf))) {
                errno = EIO;
                return -1;
            }
        }
    } else {
        puts("open O_WRONLY");
        fd = open(file, O_WRONLY);
        if (fd < 0) return -1;
        size_t len = mode == FULL ? sizeof(buf) : 1;
        off_t off = mode == FULL ? 0 : 1;
        memset(buf, 'Z', sizeof(buf));
        puts("pwrite");
        ssize_t n = pwrite(fd, buf, len, off);
        if (n < 0) return -1;
        if ((size_t)n != len) { errno = EIO; return -1; }
        puts("pwrite returned");
        puts("fsync");
        if (fsync(fd)) return -1;
        puts("fsync returned");
    }
    puts("close");
    return close(fd);
}

int main(int argc, char **argv)
{
    char dir[] = "/tmp/fuse-probe.XXXXXX", file[128], options[160];
    enum scenario mode = CACHED;
    if (argc == 2)
        while (modes[mode] && strcmp(modes[mode], argv[1])) mode++;
    if (argc != 2 || !modes[mode] || sysconf(_SC_PAGESIZE) != 4096) {
        fprintf(stderr, "Use 4 KiB pages and one mode:");
        for (int i = 0; modes[i]; i++) fprintf(stderr, " %s", modes[i]);
        fputc('\n', stderr);
        return 2;
    }
    setbuf(stdout, NULL);
    memset(bytes, 'a', sizeof(bytes));
    if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
        perror("private mount namespace");
        return 1;
    }
    int done[2];
    int dev = open("/dev/fuse", O_RDWR);
    if (dev < 0 || pipe(done) || !mkdtemp(dir)) { perror("prepare"); return 1; }
    snprintf(file, sizeof(file), "%s/sample", dir);
    snprintf(options, sizeof(options),
             "fd=%d,rootmode=40000,user_id=0,group_id=0,default_permissions", dev);
    if (mount("probe", dir, "fuse", MS_NODEV | MS_NOSUID | MS_NOATIME, options)) {
        perror("mount"); rmdir(dir); return 1;
    }
    pid_t child = fork();
    if (!child) {
        close(done[0]);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        _exit(serve(dev, done[1], mode));
    }
    close(done[1]);
    close(dev);
    int result = 0;
    if (child < 0 || exercise(mode, file)) { perror("probe"); result = 1; }
    // RELEASE may still be queued after close() returns.
    struct pollfd p = { .fd = done[0], .events = POLLIN };
    if (!result && (poll(&p, 1, 3000) != 1 || !(p.revents & POLLIN))) {
        fprintf(stderr, "RELEASE not acknowledged\n");
        result = 1;
    }
    close(done[0]);
    if (umount2(dir, MNT_DETACH)) { perror("umount"); result = 1; }
    if (child > 0) {
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
    }
    if (rmdir(dir)) { perror("rmdir"); result = 1; }
    return result;
}
