/* fxp.c -- producer threads of the io_uring census: they post records to an
 * endpoint of the prototype driver (urn_post) from outside the loop's
 * thread. Linked only into programs that name them.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

int urn_post(int loop, int endpoint, int slot, int gen, long long a, long long b);
long long urn_now(void);

typedef struct {
    pthread_t thread;
    int loop, endpoint, slot, gen, count, interval_us;
    long long refused;
} producer;

static producer PRODUCERS[16];
static int NPRODUCERS;

static void *producer_main(void *arg) {
    producer *p = arg;
    for (int i = 0; i < p->count; i++) {
        if (p->interval_us > 0) {
            struct timespec d = { p->interval_us / 1000000, (p->interval_us % 1000000) * 1000L };
            nanosleep(&d, NULL);
        }
        /* a: the sequence number; b: when it was posted. */
        while (urn_post(p->loop, p->endpoint, p->slot, p->gen, i, urn_now()) == -EAGAIN) {
            p->refused++;
            struct timespec d = { 0, 50000 };
            nanosleep(&d, NULL);
        }
    }
    return NULL;
}

/* A thread posting COUNT records (a = 0.., b = the post's time) to ENDPOINT,
 * one every INTERVAL_US microseconds. */
int fxp_producer(int loop, int endpoint, int slot, int gen, int count, int interval_us) {
    if (NPRODUCERS >= 16) return -ENOSPC;
    producer *p = &PRODUCERS[NPRODUCERS];
    *p = (producer){ .loop = loop, .endpoint = endpoint, .slot = slot, .gen = gen, .count = count, .interval_us = interval_us };
    if (pthread_create(&p->thread, NULL, producer_main, p) != 0) return -EAGAIN;
    NPRODUCERS++;
    return 0;
}

long long fxp_join(void) {
    long long refused = 0;
    for (int i = 0; i < NPRODUCERS; i++) {
        pthread_join(PRODUCERS[i].thread, NULL);
        refused += PRODUCERS[i].refused;
    }
    NPRODUCERS = 0;
    return refused;
}
