#include <jemalloc/jemalloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A square grid lets one full slab and one object per slab keep equal counts. */
enum { REQUEST = 129, SIDE = 128, COUNT = SIDE * SIDE };
static void *objects[COUNT];
static void *extra[SIDE];

static void check(int error, const char *name) {
    if (error != 0) {
        fprintf(stderr, "%s: %s\n", name, strerror(error));
        exit(EXIT_FAILURE);
    }
}

static void read_ctl(const char *name, void *value, size_t length) {
    check(mallctl(name, value, &length, NULL, 0), name);
}

static size_t read_size(const char *format, unsigned arena, unsigned bin) {
    char name[96];
    snprintf(name, sizeof(name), format, arena, bin);
    size_t value;
    read_ctl(name, &value, sizeof(value));
    return value;
}

static unsigned geometry(void) {
    const char *version;
    unsigned nbins;
    read_ctl("version", &version, sizeof(version));
    read_ctl("arenas.nbins", &nbins, sizeof(nbins));
    size_t page = read_size("arenas.page", 0, 0);
    printf("%s page=%zu quantum=%zu nbins=%u tcache_max=%zu\n", version, page,
        read_size("arenas.quantum", 0, 0), nbins, read_size("opt.tcache_max", 0, 0));
    unsigned target = nbins;
    for (unsigned bin = 0; bin < nbins; ++bin) {
        char name[64];
        uint32_t nregs;
        snprintf(name, sizeof(name), "arenas.bin.%u.nregs", bin);
        read_ctl(name, &nregs, sizeof(nregs));
        size_t size = read_size("arenas.bin.%u.size", bin, 0);
        size_t slab = read_size("arenas.bin.%u.slab_size", bin, 0);
        printf("bin=%u size=%zu slab=%zu nregs=%u\n", bin, size, slab, nregs);
        if (page == 4096 && size == 160 && nregs == SIDE && slab == 5 * page
            && size == nallocx(REQUEST, 0)) {
            target = bin;
        }
    }
    printf("14337 -> %zu; 65536 -> %zu; 65537 -> %zu\n",
        nallocx(14337, 0), nallocx(65536, 0), nallocx(65537, 0));
    if (target == nbins || nallocx(161, 0) != 192) {
        fputs("Unexpected size classes or slab geometry\n", stderr);
        exit(EXIT_FAILURE);
    }
    return target;
}

static void snapshot(unsigned arena, unsigned bin, const char *stage) {
    uint64_t epoch = 1;
    check(mallctl("epoch", NULL, NULL, &epoch, sizeof(epoch)), "epoch");
    printf("%-11s curregs=%zu curslabs=%zu pactive=%zu pdirty=%zu\n", stage,
        read_size("stats.arenas.%u.bins.%u.curregs", arena, bin),
        read_size("stats.arenas.%u.bins.%u.curslabs", arena, bin),
        read_size("stats.arenas.%u.pactive", arena, bin),
        read_size("stats.arenas.%u.pdirty", arena, bin));
}

static void *allocate(size_t bytes, int flags) {
    void *ptr = mallocx(bytes, flags);
    if (!ptr) {
        perror("mallocx");
        exit(EXIT_FAILURE);
    }
    memset(ptr, 1, bytes);
    return ptr;
}

static void trace(unsigned bin) {
    /* Empty the thread cache before switching to a fresh arena. */
    unsigned arena, previous;
    read_ctl("arenas.create", &arena, sizeof(arena));
    check(mallctl("thread.tcache.flush", NULL, NULL, NULL, 0), "flush");
    size_t length = sizeof(previous);
    check(mallctl("thread.arena", &previous, &length, &arena, sizeof(arena)), "bind");
    puts("tcache");
    void *ptr = malloc(REQUEST);
    if (!ptr) {
        exit(EXIT_FAILURE);
    }
    snapshot(arena, bin, "malloc");
    free(ptr);
    snapshot(arena, bin, "free");
    check(mallctl("thread.tcache.flush", NULL, NULL, NULL, 0), "flush");
    snapshot(arena, bin, "flush");
    check(mallctl("thread.arena", NULL, NULL, &previous, sizeof(previous)), "unbind");
    char command[64];
    snprintf(command, sizeof(command), "arena.%u.destroy", arena);
    check(mallctl(command, NULL, NULL, NULL, 0), command);
}

static void run(unsigned bin, bool sparse) {
    unsigned arena;
    read_ctl("arenas.create", &arena, sizeof(arena));
    int flags = MALLOCX_ARENA(arena) | MALLOCX_TCACHE_NONE;
    puts(sparse ? "sparse" : "packed");
    for (size_t index = 0; index < COUNT; ++index) {
        objects[index] = allocate(REQUEST, flags);
        /* Reject a run whose address order does not match the assumed grid. */
        size_t slot = index % SIDE;
        uintptr_t base = (uintptr_t)objects[index - slot];
        if (base % 4096 != 0 || (uintptr_t)objects[index] != base + slot * 160) {
            fputs("Unexpected slab layout\n", stderr);
            exit(EXIT_FAILURE);
        }
    }
    snapshot(arena, bin, "full");
    for (size_t index = 0; index < COUNT; ++index) {
        bool keep = sparse ? index % SIDE == 0 : index < SIDE;
        if (!keep) {
            dallocx(objects[index], MALLOCX_TCACHE_NONE);
            objects[index] = NULL;
        }
    }
    snapshot(arena, bin, "keep");
    char command[64];
    snprintf(command, sizeof(command), "arena.%u.purge", arena);
    check(mallctl(command, NULL, NULL, NULL, 0), command);
    snapshot(arena, bin, "purge");
    if (sparse) {
        /* Keep both batches live while comparing same-class and larger requests. */
        for (size_t index = 0; index < SIDE; ++index) {
            extra[index] = allocate(160, flags);
        }
        snapshot(arena, bin, "+128x160");
        for (size_t index = 0; index < SIDE; ++index) {
            objects[index * SIDE + 1] = allocate(161, flags);
        }
        snapshot(arena, bin, "+128x161");
        for (size_t index = 0; index < SIDE; ++index) {
            dallocx(extra[index], MALLOCX_TCACHE_NONE);
        }
    }
    for (size_t index = 0; index < COUNT; ++index) {
        if (objects[index]) {
            dallocx(objects[index], MALLOCX_TCACHE_NONE);
        }
    }
    snapshot(arena, bin, "empty");
    snprintf(command, sizeof(command), "arena.%u.destroy", arena);
    check(mallctl(command, NULL, NULL, NULL, 0), command);
}

int main(void) {
    unsigned bin = geometry();
    trace(bin);
    run(bin, false);
    run(bin, true);
    return 0;
}
