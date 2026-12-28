#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool start, attempting;
static int rounds;

static void check(int error)
{
    if (error) {
        fprintf(stderr, "pthread: %s\n", strerror(error));
        exit(EXIT_FAILURE);
    }
}

static void *worker(void *unused)
{
    (void)unused;
    while (!atomic_load(&start))
        sched_yield();
    atomic_store(&attempting, 1);
    for (int round = 0; round < rounds; ++round) {
        check(pthread_mutex_lock(&mutex));
        check(pthread_mutex_unlock(&mutex));
    }
    return NULL;
}

static int run_mutex(int contended)
{
    pthread_t thread;
    rounds = contended ? 1 : 100000;
    /* Print the glibc lock address to distinguish it from pthread_join. */
    fprintf(stderr, "mutex word: %p\n", (void *)&mutex.__data.__lock);
    check(pthread_create(&thread, NULL, worker, NULL));
    if (contended)
        check(pthread_mutex_lock(&mutex));
    atomic_store(&start, 1);
    if (contended) {
        while (!atomic_load(&attempting))
            sched_yield();
        /* Allow time for the worker to queue. Verify the order in strace. */
        usleep(100000);
        check(pthread_mutex_unlock(&mutex));
    }
    check(pthread_join(thread, NULL));
    check(pthread_mutex_destroy(&mutex));
    return EXIT_SUCCESS;
}

static int run_late_wait(int restore)
{
    /* Replay the two roles in one thread; this word is not a mutex. */
    _Alignas(4) uint32_t word = 2;
    const uint32_t expected = word;
    const struct timespec limit = { .tv_nsec = 20000000 };
    word = 0;
    long woken = syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
    if (woken != 0) {
        fprintf(stderr, "unexpected wake result: %ld\n", woken);
        return EXIT_FAILURE;
    }
    if (restore)
        word = expected;
    long result = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, expected,
                          &limit, NULL, 0);
    int error = result < 0 ? errno : 0;
    fprintf(stderr, "word=%u, wake=%ld, wait=%ld (%s)\n",
            word, woken, result, strerror(error));
    return error == (restore ? ETIMEDOUT : EAGAIN) ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        if (!strcmp(argv[1], "fast"))
            return run_mutex(0);
        if (!strcmp(argv[1], "contended"))
            return run_mutex(1);
        if (!strcmp(argv[1], "late"))
            return run_late_wait(0);
        if (!strcmp(argv[1], "aba"))
            return run_late_wait(1);
    }
    fprintf(stderr, "usage: %s fast|contended|late|aba\n", argv[0]);
    return EXIT_FAILURE;
}
