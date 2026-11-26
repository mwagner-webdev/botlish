/* uring.c -- the native adapter of the io_uring prototype driver
 * (audit/io-uring; IO-URING-VIABILITY-CENSUS-MILESTONE-1.md): what
 * std::event_loop's Driver contract needs from Linux, and completion-based
 * I/O, over ONE io_uring per loop. An experiment: evidence for the census,
 * never loaded by production code. Its shape follows the production epoll
 * adapter (packages/event_loop_linux/native/event_loop_linux.c) so the two
 * can be compared operation by operation.
 *
 *   clock      CLOCK_MONOTONIC, microseconds                        urn_now
 *   waiting    io_uring_enter: ONE syscall submits every operation queued
 *              since the last wait and sleeps until a completion, a wakeup
 *              or the deadline (IORING_ENTER_EXT_ARG's timespec)   urn_block
 *   wakeups    one eventfd, read by an operation of the ring: a post from
 *              any thread completes that read, which ends the sleep; the
 *              read is queued again by the next wait (no syscall of its own)
 *   endpoints  the production adapter's per-source record rings, unchanged
 *              in protocol (a mutex-guarded FIFO each, -EAGAIN when full)
 *   operations recv, send, read, write, accept, openat, close, fsync, nop
 *              and one-shot readiness (poll): each is an SQE queued in
 *              memory and ONE record (slot, gen, result, token) when its
 *              CQE arrives. A data operation's buffer is the ADAPTER's
 *              (malloc, one per operation): bytes are copied in when the
 *              operation is queued (send, write, openat's path) and copied
 *              out when its result is taken (recv, read). The kernel never
 *              holds an address of Botlish storage, and Botlish never holds
 *              an address at all.
 *   detaching  an operation nobody will take (its task ended, its
 *              registration was revoked) is detached: cancelled in the
 *              kernel (IORING_OP_ASYNC_CANCEL), its buffer kept until its
 *              CQE arrives -- the kernel may still write it -- then freed
 *              here, with no record.
 *   records    (slot, gen, a, b), handed to the scheduler round-robin over
 *              the sources that have one (endpoints and operations), as the
 *              production adapter does; a held source gives nothing until
 *              released.
 *
 * Setup: IORING_SETUP_DEFER_TASKRUN | SINGLE_ISSUER where the kernel has
 * them (6.1): completions are posted only while the loop's own thread is
 * inside io_uring_enter, so the completion queue is never written while
 * this code reads it. Older kernels fall back to COOP_TASKRUN (5.19), then
 * to the plain ring. BOTLISH_URING_SETUP=plain|coop forces a fallback
 * (measurements). The ring's memory is read with acquire loads and written
 * with release stores throughout, so the plain ring (whose io-wq workers
 * post completions from other threads) is correct too.
 *
 * Everything here runs on the loop's thread except urn_post and urn_wake.
 * No Botlish code ever runs in this file.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef IORING_SETUP_COOP_TASKRUN
#define IORING_SETUP_COOP_TASKRUN (1U << 8)
#endif
#ifndef IORING_SETUP_TASKRUN_FLAG
#define IORING_SETUP_TASKRUN_FLAG (1U << 9)
#endif
#ifndef IORING_SETUP_SINGLE_ISSUER
#define IORING_SETUP_SINGLE_ISSUER (1U << 12)
#endif
#ifndef IORING_SETUP_DEFER_TASKRUN
#define IORING_SETUP_DEFER_TASKRUN (1U << 13)
#endif
#ifndef IORING_SQ_TASKRUN
#define IORING_SQ_TASKRUN (1U << 2)
#endif
#ifndef IORING_ASYNC_CANCEL_ALL
#define IORING_ASYNC_CANCEL_ALL (1U << 0)
#endif
#ifndef IORING_ASYNC_CANCEL_ANY
#define IORING_ASYNC_CANCEL_ANY (1U << 2)
#endif

#define URN_ABI 1
#define MAX_LOOPS 16
#define MAX_ENDPOINTS 64
#define MAX_OPS 4096
#define MAX_SOURCES (MAX_ENDPOINTS + MAX_OPS)
#define SQ_ENTRIES 256
#define MAX_BUFFER (1 << 20)

#define UD_WAKE UINT64_MAX
#define UD_IGNORE (UINT64_MAX - 1)

typedef struct {
    int slot, gen;
    long long a, b;
} urn_rec;

typedef struct {
    /* guarded by L->lock */
    int open;
    urn_rec *items;
    int cap, head, count;
    int marked;
    /* the loop's thread */
    int rotating, paused, held;
    urn_rec held_rec;
} urn_endpoint;

enum { K_FREE, K_RECV, K_SEND, K_READ, K_WRITE, K_ACCEPT, K_CLOSE, K_OPEN, K_FSYNC, K_POLL, K_NOP };
enum { S_FREE, S_INFLIGHT, S_DONE, S_TAKEN, S_IDLE };

typedef struct {
    int kind, state;
    unsigned seq;
    int slot, gen, fd, interest;
    int detached;
    int rotating, paused, held;
    long long res;
    unsigned char *buf;
    unsigned cap;
    urn_rec held_rec;
} urn_op;

enum {
    ST_BLOCKS, ST_SLEEPS, ST_POLL_SYSCALLS, ST_POLLS_SKIPPED, ST_ENTERS, ST_SQES, ST_CQES,
    ST_WAKEUPS, ST_EVENTFD_WRITES, ST_POSTS, ST_REFUSED, ST_TAKEN, ST_HOLDS, ST_RELEASES,
    ST_SQ_FLUSHES, ST_INFLIGHT_MAX, ST_BYTES_IN, ST_BYTES_OUT, ST_DETACHED, ST_CANCELS,
    ST_TIMEOUTS, ST_DROPPED, ST_COUNT
};

typedef struct {
    int gen, opened, lock_ready;
    int ring_fd, wakefd;
    unsigned features, setup_flags, sq_entries, cq_entries;
    void *ring_mem, *sqe_mem;
    size_t ring_size, sqe_size;
    unsigned *sq_head, *sq_tail, *sq_flags, *sq_array, sq_mask, sq_local;
    unsigned *cq_head, *cq_tail, *cq_overflow, cq_mask;
    struct io_uring_sqe *sqes;
    struct io_uring_cqe *cqes;
    uint64_t wake_value;
    int wake_inflight, inflight;
    pthread_mutex_t lock;
    urn_endpoint eps[MAX_ENDPOINTS];
    int pending[MAX_ENDPOINTS];
    int npending;
    urn_op ops[MAX_OPS];
    int next_op;
    int rot[MAX_SOURCES + 1];
    int rot_head, rot_count;
    urn_rec cur;
    int cur_source;
    long long stats[ST_COUNT];
} urn_loop;

static urn_loop LOOPS[MAX_LOOPS];
static pthread_mutex_t LOOPS_LOCK = PTHREAD_MUTEX_INITIALIZER;

static urn_loop *loop_of(int handle) {
    if (handle < MAX_LOOPS) return NULL;
    urn_loop *L = &LOOPS[handle % MAX_LOOPS];
    if (__atomic_load_n(&L->gen, __ATOMIC_ACQUIRE) != handle / MAX_LOOPS || !__atomic_load_n(&L->opened, __ATOMIC_ACQUIRE)) return NULL;
    return L;
}

static void count(urn_loop *L, int i) {
    __atomic_add_fetch(&L->stats[i], 1, __ATOMIC_RELAXED);
}

long long urn_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

long long urn_cpu_us(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (long long)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000LL + u.ru_utime.tv_usec + u.ru_stime.tv_usec;
}

long long urn_stat(int loop, int i) {
    urn_loop *L = loop_of(loop);
    if (!L || i < 0 || i >= ST_COUNT) return -1;
    return __atomic_load_n(&L->stats[i], __ATOMIC_RELAXED);
}

/* 0: the setup flags the kernel accepted; 1: its feature bits; 2, 3: the
 * submission and completion queues' entries; 4: completions the kernel
 * could not queue (the CQ ring's overflow counter). */
long long urn_info(int loop, int i) {
    urn_loop *L = loop_of(loop);
    if (!L) return -1;
    switch (i) {
        case 0: return L->setup_flags;
        case 1: return L->features;
        case 2: return L->sq_entries;
        case 3: return L->cq_entries;
        case 4: return __atomic_load_n(L->cq_overflow, __ATOMIC_RELAXED);
        default: return -1;
    }
}

int urn_abi(void) {
    return URN_ABI;
}

/* ---------------------------------------------------------------------
 * The rotation (the loop's thread), as the production adapter's. */

static void rot_push(urn_loop *L, int source) {
    L->rot[(L->rot_head + L->rot_count) % (MAX_SOURCES + 1)] = source;
    L->rot_count++;
}

static int rot_pop(urn_loop *L) {
    if (L->rot_count == 0) return -1;
    int s = L->rot[L->rot_head];
    L->rot_head = (L->rot_head + 1) % (MAX_SOURCES + 1);
    L->rot_count--;
    return s;
}

static void drain_pending(urn_loop *L) {
    pthread_mutex_lock(&L->lock);
    for (int i = 0; i < L->npending; i++) {
        urn_endpoint *ep = &L->eps[L->pending[i]];
        if (ep->open && !ep->paused && !ep->rotating) {
            ep->rotating = 1;
            rot_push(L, L->pending[i]);
        }
    }
    L->npending = 0;
    pthread_mutex_unlock(&L->lock);
}

/* ---------------------------------------------------------------------
 * The ring */

static int ring_enter(urn_loop *L, unsigned to_submit, unsigned min_complete, unsigned flags, long long timeout_us) {
    struct io_uring_getevents_arg arg;
    struct __kernel_timespec ts;
    void *argp = NULL;
    size_t argsz = 0;
    if (timeout_us >= 0) {
        ts.tv_sec = timeout_us / 1000000;
        ts.tv_nsec = (timeout_us % 1000000) * 1000;
        memset(&arg, 0, sizeof arg);
        arg.ts = (uint64_t)(uintptr_t)&ts;
        argp = &arg;
        argsz = sizeof arg;
        flags |= IORING_ENTER_EXT_ARG;
    }
    count(L, ST_ENTERS);
    long r = syscall(SYS_io_uring_enter, L->ring_fd, to_submit, min_complete, flags, argp, argsz);
    return r < 0 ? -errno : (int)r;
}

static unsigned sq_pending(urn_loop *L) {
    return L->sq_local - __atomic_load_n(L->sq_head, __ATOMIC_ACQUIRE);
}

static void sq_publish(urn_loop *L) {
    __atomic_store_n(L->sq_tail, L->sq_local, __ATOMIC_RELEASE);
}

static void reap(urn_loop *L);

/* The next free SQE, zeroed; NULL when the queue stays full after a flush
 * (the kernel refused to take what is queued). A full queue costs one
 * submitting syscall (ST_SQ_FLUSHES), never an operation. */
static struct io_uring_sqe *get_sqe(urn_loop *L) {
    if (sq_pending(L) >= L->sq_entries) {
        count(L, ST_SQ_FLUSHES);
        sq_publish(L);
        int r = ring_enter(L, sq_pending(L), 0, 0, -1);
        if (r == -EBUSY || r == -EAGAIN) {
            /* The completion queue is full: make room, then submit. */
            reap(L);
            ring_enter(L, sq_pending(L), 0, IORING_ENTER_GETEVENTS, -1);
        }
        if (sq_pending(L) >= L->sq_entries) return NULL;
    }
    struct io_uring_sqe *sqe = &L->sqes[L->sq_local & L->sq_mask];
    memset(sqe, 0, sizeof *sqe);
    L->sq_local++;
    count(L, ST_SQES);
    return sqe;
}

static uint64_t op_ud(urn_loop *L, urn_op *op) {
    return ((uint64_t)op->seq << 32) | (uint64_t)(op - L->ops);
}

static void op_free(urn_op *op) {
    free(op->buf);
    op->buf = NULL;
    op->cap = 0;
    op->kind = K_FREE;
    op->state = S_FREE;
    op->detached = 0;
    op->held = 0;
    op->paused = 0;
}

/* Kinds whose result the adapter keeps until it is taken (urn_result): bytes
 * in its buffer, or a descriptor the kernel made -- which a record dropped
 * as stale would leak, so the adapter owns it until then and closes it when
 * the operation is detached. Every other kind's record is its whole result. */
static int owns_descriptor(int kind) {
    return kind == K_ACCEPT || kind == K_OPEN;
}

static int kept_until_result(int kind) {
    return kind == K_RECV || kind == K_READ || owns_descriptor(kind);
}

/* The record handed out last has been accepted (the scheduler asked for the
 * next one, or waits again): an operation whose record was its whole result
 * ends here. Until then it can still be held (urn_hold). */
static void settle(urn_loop *L) {
    int s = L->cur_source;
    if (s >= MAX_ENDPOINTS) {
        urn_op *op = &L->ops[s - MAX_ENDPOINTS];
        if (op->state == S_TAKEN && !kept_until_result(op->kind)) {
            int rotating = op->rotating;
            op_free(op);
            op->rotating = rotating;
        }
    }
    L->cur_source = -1;
}

static void op_done(urn_loop *L, urn_op *op, long long res) {
    L->inflight--;
    if (op->detached) {
        /* Nobody takes it: the buffer the kernel may have written until now
         * is released here, and a descriptor it made is closed. */
        if (owns_descriptor(op->kind) && res >= 0) close((int)res);
        op_free(op);
        return;
    }
    op->state = S_DONE;
    if (op->kind == K_POLL) {
        long long bits = 0;
        if (res < 0) {
            bits = 8;
        } else {
            if (res & POLLIN) bits |= 1;
            if (res & POLLOUT) bits |= 2;
            if (res & (POLLHUP | POLLRDHUP)) bits |= 4;
            if (res & POLLERR) bits |= 8;
        }
        op->res = bits;
    } else {
        op->res = res;
    }
    if (!op->paused && !op->rotating) {
        op->rotating = 1;
        rot_push(L, MAX_ENDPOINTS + (int)(op - L->ops));
    }
}

static void reap(urn_loop *L) {
    unsigned head = *L->cq_head;
    unsigned tail = __atomic_load_n(L->cq_tail, __ATOMIC_ACQUIRE);
    while (head != tail) {
        struct io_uring_cqe *cqe = &L->cqes[head & L->cq_mask];
        uint64_t ud = cqe->user_data;
        count(L, ST_CQES);
        if (ud == UD_WAKE) {
            L->wake_inflight = 0;
            count(L, ST_WAKEUPS);
        } else if (ud != UD_IGNORE) {
            unsigned id = (unsigned)(ud & 0xffffffffu), seq = (unsigned)(ud >> 32);
            if (id < MAX_OPS && L->ops[id].seq == seq && L->ops[id].state == S_INFLIGHT) {
                op_done(L, &L->ops[id], cqe->res);
            } else {
                count(L, ST_DROPPED);
            }
        }
        head++;
    }
    __atomic_store_n(L->cq_head, head, __ATOMIC_RELEASE);
}

static void ring_unmap(urn_loop *L) {
    if (L->ring_mem) munmap(L->ring_mem, L->ring_size);
    if (L->sqe_mem) munmap(L->sqe_mem, L->sqe_size);
    L->ring_mem = L->sqe_mem = NULL;
    if (L->ring_fd >= 0) close(L->ring_fd);
    L->ring_fd = -1;
}

static int ring_setup(urn_loop *L) {
    struct io_uring_params p;
    const char *mode = getenv("BOTLISH_URING_SETUP");
    unsigned tries[3] = {
        IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_TASKRUN_FLAG,
        IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
        0
    };
    int first = 0;
    if (mode && strcmp(mode, "coop") == 0) first = 1;
    if (mode && strcmp(mode, "plain") == 0) first = 2;
    int fd = -1;
    for (int i = first; i < 3; i++) {
        memset(&p, 0, sizeof p);
        p.flags = tries[i] | IORING_SETUP_CLAMP;
        fd = (int)syscall(SYS_io_uring_setup, SQ_ENTRIES, &p);
        if (fd >= 0 || errno != EINVAL) break;
    }
    if (fd < 0) return -errno;
    L->ring_fd = fd;
    /* What this adapter relies on: one mapping for both rings (5.4), a
     * completion queue that never drops (5.5: NODROP), and a wait with a
     * timeout argument (5.11). A kernel without one is refused, never worked
     * around. */
    unsigned need = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP | IORING_FEAT_EXT_ARG;
    if ((p.features & need) != need) {
        ring_unmap(L);
        return -ENOSYS;
    }
    L->features = p.features;
    L->setup_flags = p.flags;
    L->sq_entries = p.sq_entries;
    L->cq_entries = p.cq_entries;
    size_t sq_size = p.sq_off.array + p.sq_entries * sizeof(unsigned);
    size_t cq_size = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
    L->ring_size = sq_size > cq_size ? sq_size : cq_size;
    L->ring_mem = mmap(NULL, L->ring_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
    if (L->ring_mem == MAP_FAILED) {
        int e = errno;
        L->ring_mem = NULL;
        ring_unmap(L);
        return -e;
    }
    L->sqe_size = p.sq_entries * sizeof(struct io_uring_sqe);
    L->sqe_mem = mmap(NULL, L->sqe_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
    if (L->sqe_mem == MAP_FAILED) {
        int e = errno;
        L->sqe_mem = NULL;
        ring_unmap(L);
        return -e;
    }
    char *base = L->ring_mem;
    L->sq_head = (unsigned *)(base + p.sq_off.head);
    L->sq_tail = (unsigned *)(base + p.sq_off.tail);
    L->sq_flags = (unsigned *)(base + p.sq_off.flags);
    L->sq_array = (unsigned *)(base + p.sq_off.array);
    L->sq_mask = *(unsigned *)(base + p.sq_off.ring_mask);
    L->cq_head = (unsigned *)(base + p.cq_off.head);
    L->cq_tail = (unsigned *)(base + p.cq_off.tail);
    L->cq_overflow = (unsigned *)(base + p.cq_off.overflow);
    L->cq_mask = *(unsigned *)(base + p.cq_off.ring_mask);
    L->cqes = (struct io_uring_cqe *)(base + p.cq_off.cqes);
    L->sqes = L->sqe_mem;
    for (unsigned i = 0; i < p.sq_entries; i++) L->sq_array[i] = i;
    L->sq_local = *L->sq_tail;
    return 0;
}

/* Open a loop: its handle (> 0), or -errno (-ENOSYS: a kernel without
 * io_uring or without a feature this adapter needs; -EPERM: io_uring is
 * disabled for this process -- a seccomp filter, a container's policy,
 * kernel.io_uring_disabled). */
int urn_open(int flags) {
    (void)flags;
    pthread_mutex_lock(&LOOPS_LOCK);
    urn_loop *L = NULL;
    for (int i = 0; i < MAX_LOOPS; i++) {
        if (!LOOPS[i].opened) {
            L = &LOOPS[i];
            break;
        }
    }
    if (!L) {
        pthread_mutex_unlock(&LOOPS_LOCK);
        return -EMFILE;
    }
    if (!L->lock_ready) pthread_mutex_init(&L->lock, NULL);
    int gen = L->gen + 1;
    if (gen <= 0 || gen > 30000000) gen = 1;
    pthread_mutex_t lock = L->lock;
    memset(L, 0, sizeof *L);
    L->lock = lock;
    L->lock_ready = 1;
    L->gen = gen;
    L->ring_fd = L->wakefd = -1;
    L->cur_source = -1;
    int r = ring_setup(L);
    if (r < 0) {
        pthread_mutex_unlock(&LOOPS_LOCK);
        return r;
    }
    L->wakefd = eventfd(0, EFD_CLOEXEC);
    if (L->wakefd < 0) {
        int e = errno;
        ring_unmap(L);
        pthread_mutex_unlock(&LOOPS_LOCK);
        return -e;
    }
    __atomic_store_n(&L->opened, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&LOOPS_LOCK);
    return L->gen * MAX_LOOPS + (int)(L - LOOPS);
}

/* Close the loop: what is in flight is cancelled and awaited, then the ring
 * is closed and the buffers released. Descriptors of the program stay open;
 * descriptors of results nobody took are closed. The number of operations
 * the kernel had not given back in time (their buffers are leaked: 0 in
 * every run of the census). */
int urn_close(int loop) {
    urn_loop *L = loop_of(loop);
    if (!L) return 0;
    pthread_mutex_lock(&L->lock);
    for (int i = 0; i < MAX_ENDPOINTS; i++) {
        if (L->eps[i].open) {
            free(L->eps[i].items);
            memset(&L->eps[i], 0, sizeof L->eps[i]);
        }
    }
    L->npending = 0;
    __atomic_store_n(&L->opened, 0, __ATOMIC_RELEASE);
    close(L->wakefd);
    L->wakefd = -1;
    pthread_mutex_unlock(&L->lock);
    /* Closing a ring is NOT a synchronization point: the kernel cancels its
     * requests from a work queue after close(2) returns, and may write a
     * buffer until then. So everything is cancelled and awaited first (a
     * bounded wait), and a buffer whose operation is still in flight after
     * it is leaked, never freed. */
    for (int i = 0; i < MAX_OPS; i++) {
        if (L->ops[i].state == S_INFLIGHT) L->ops[i].detached = 1;
    }
    if (L->inflight > 0 || L->wake_inflight) {
        struct io_uring_sqe *sqe = get_sqe(L);
        if (sqe) {
            sqe->opcode = IORING_OP_ASYNC_CANCEL;
            sqe->fd = -1;
            sqe->cancel_flags = IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_ANY;
            sqe->user_data = UD_IGNORE;
        }
        for (int round = 0; round < 200 && (L->inflight > 0 || L->wake_inflight); round++) {
            sq_publish(L);
            ring_enter(L, sq_pending(L), 1, IORING_ENTER_GETEVENTS, 10000);
            reap(L);
        }
    }
    int leaked = L->inflight;
    ring_unmap(L);
    for (int i = 0; i < MAX_OPS; i++) {
        if (L->ops[i].state != S_INFLIGHT) {
            if (L->ops[i].state != S_FREE && owns_descriptor(L->ops[i].kind) && L->ops[i].res >= 0) close((int)L->ops[i].res);
            free(L->ops[i].buf);
        }
        L->ops[i].buf = NULL;
        L->ops[i].state = S_FREE;
    }
    return leaked;
}

/* ---------------------------------------------------------------------
 * Endpoints and wakeups (any thread) */

int urn_endpoint_open(int loop, int capacity) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EPIPE;
    if (capacity < 1) capacity = 1;
    urn_rec *items = calloc((size_t)capacity, sizeof(urn_rec));
    if (!items) return -ENOMEM;
    pthread_mutex_lock(&L->lock);
    for (int i = 0; i < MAX_ENDPOINTS; i++) {
        urn_endpoint *ep = &L->eps[i];
        if (!ep->open && !ep->rotating) {
            memset(ep, 0, sizeof *ep);
            ep->open = 1;
            ep->items = items;
            ep->cap = capacity;
            pthread_mutex_unlock(&L->lock);
            return i;
        }
    }
    pthread_mutex_unlock(&L->lock);
    free(items);
    return -ENOSPC;
}

static void signal_wakefd(urn_loop *L) {
    uint64_t one = 1;
    if (L->wakefd >= 0 && write(L->wakefd, &one, sizeof one) == sizeof one) count(L, ST_EVENTFD_WRITES);
}

int urn_post(int loop, int endpoint, int slot, int gen, long long a, long long b) {
    if (loop < MAX_LOOPS) return -EINVAL;
    urn_loop *L = &LOOPS[loop % MAX_LOOPS];
    if (endpoint < 0 || endpoint >= MAX_ENDPOINTS) return -EINVAL;
    if (!L->lock_ready) return -EPIPE;
    pthread_mutex_lock(&L->lock);
    if (!L->opened || L->gen != loop / MAX_LOOPS) {
        pthread_mutex_unlock(&L->lock);
        return -EPIPE;
    }
    urn_endpoint *ep = &L->eps[endpoint];
    if (!ep->open) {
        pthread_mutex_unlock(&L->lock);
        return -EINVAL;
    }
    if (ep->count == ep->cap) {
        pthread_mutex_unlock(&L->lock);
        count(L, ST_REFUSED);
        return -EAGAIN;
    }
    ep->items[(ep->head + ep->count) % ep->cap] = (urn_rec){ slot, gen, a, b };
    ep->count++;
    count(L, ST_POSTS);
    if (!ep->marked) {
        ep->marked = 1;
        L->pending[L->npending++] = endpoint;
        /* One wakeup per batch: the empty -> non-empty edge of the list. */
        if (L->npending == 1) signal_wakefd(L);
    }
    pthread_mutex_unlock(&L->lock);
    return 0;
}

int urn_wake(int loop) {
    if (loop < MAX_LOOPS) return -EPIPE;
    urn_loop *L = &LOOPS[loop % MAX_LOOPS];
    if (!L->lock_ready) return -EPIPE;
    pthread_mutex_lock(&L->lock);
    if (!L->opened || L->gen != loop / MAX_LOOPS) {
        pthread_mutex_unlock(&L->lock);
        return -EPIPE;
    }
    signal_wakefd(L);
    pthread_mutex_unlock(&L->lock);
    return 0;
}

/* ---------------------------------------------------------------------
 * Operations (the loop's thread). A token names one operation:
 * SEQ * MAX_OPS + ID, so a token of a finished operation names nothing. */

static long long op_token(urn_loop *L, urn_op *op) {
    return (long long)op->seq * MAX_OPS + (op - L->ops);
}

static urn_op *op_of(urn_loop *L, long long token) {
    if (token < 0) return NULL;
    urn_op *op = &L->ops[token % MAX_OPS];
    if (op->state == S_FREE || (long long)op->seq != token / MAX_OPS) return NULL;
    return op;
}

static urn_op *op_new(urn_loop *L, int kind, int fd, unsigned cap, int slot, int gen) {
    if (cap > MAX_BUFFER) {
        errno = EMSGSIZE;
        return NULL;
    }
    for (int n = 0; n < MAX_OPS; n++) {
        int i = (L->next_op + n) % MAX_OPS;
        urn_op *op = &L->ops[i];
        if (op->state == S_FREE && !op->rotating) {
            unsigned seq = op->seq + 1;
            if (seq == 0 || seq > 0x3fffffffu) seq = 1;
            unsigned char *buf = NULL;
            if (cap > 0) {
                buf = malloc(cap);
                if (!buf) {
                    errno = ENOMEM;
                    return NULL;
                }
            }
            memset(op, 0, sizeof *op);
            op->seq = seq;
            op->kind = kind;
            op->fd = fd;
            op->slot = slot;
            op->gen = gen;
            op->buf = buf;
            op->cap = cap;
            L->next_op = (i + 1) % MAX_OPS;
            return op;
        }
    }
    errno = ENOSPC;
    return NULL;
}

/* Queue OP's SQE (filled by the caller through *OUT). */
static long long op_start(urn_loop *L, urn_op *op, struct io_uring_sqe **out) {
    struct io_uring_sqe *sqe = get_sqe(L);
    if (!sqe) {
        op_free(op);
        return -EBUSY;
    }
    sqe->user_data = op_ud(L, op);
    sqe->fd = op->fd;
    op->state = S_INFLIGHT;
    L->inflight++;
    if (L->inflight > L->stats[ST_INFLIGHT_MAX]) L->stats[ST_INFLIGHT_MAX] = L->inflight;
    *out = sqe;
    return op_token(L, op);
}

/* recv(2) of at most CAP bytes from socket FD, into a buffer of this
 * adapter's. One record (SLOT, GEN, bytes or -errno, token); the bytes are
 * taken with urn_result. A token, or -errno. */
long long urn_recv(int loop, int fd, int cap, int slot, int gen) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EPIPE;
    if (cap < 1) return -EINVAL;
    urn_op *op = op_new(L, K_RECV, fd, (unsigned)cap, slot, gen);
    if (!op) return -errno;
    struct io_uring_sqe *sqe;
    long long t = op_start(L, op, &sqe);
    if (t < 0) return t;
    sqe->opcode = IORING_OP_RECV;
    sqe->addr = (uint64_t)(uintptr_t)op->buf;
    sqe->len = op->cap;
    return t;
}

/* read(2) of at most CAP bytes of FD at OFFSET (-1: the file's position). */
long long urn_read(int loop, int fd, int cap, long long offset, int slot, int gen) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EPIPE;
    if (cap < 1) return -EINVAL;
    urn_op *op = op_new(L, K_READ, fd, (unsigned)cap, slot, gen);
    if (!op) return -errno;
    struct io_uring_sqe *sqe;
    long long t = op_start(L, op, &sqe);
    if (t < 0) return t;
    sqe->opcode = IORING_OP_READ;
    sqe->addr = (uint64_t)(uintptr_t)op->buf;
    sqe->len = op->cap;
    sqe->off = (uint64_t)offset;
    return t;
}

static long long send_like(int loop, int kind, int fd, const void *data, unsigned long len, long long offset, int slot, int gen) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EPIPE;
    if (len > MAX_BUFFER) return -EMSGSIZE;
    urn_op *op = op_new(L, kind, fd, (unsigned)(len ? len : 1), slot, gen);
    if (!op) return -errno;
    /* The copy in: DATA is Botlish storage, exposed for this call alone. */
    memcpy(op->buf, data, len);
    L->stats[ST_BYTES_IN] += (long long)len;
    struct io_uring_sqe *sqe;
    long long t = op_start(L, op, &sqe);
    if (t < 0) return t;
    sqe->addr = (uint64_t)(uintptr_t)op->buf;
    sqe->len = (unsigned)len;
    if (kind == K_SEND) {
        sqe->opcode = IORING_OP_SEND;
        /* The whole buffer or an error: the kernel retries a short send of
         * a stream socket itself (MSG_WAITALL, 5.19). */
        sqe->msg_flags = MSG_NOSIGNAL | MSG_WAITALL;
    } else {
        sqe->opcode = IORING_OP_WRITE;
        sqe->off = (uint64_t)offset;
    }
    return t;
}

/* send(2) of DATA's LEN bytes to socket FD: copied here, so DATA is free at
 * once. One record (SLOT, GEN, bytes sent or -errno, token). */
long long urn_send(int loop, int fd, const void *data, unsigned long len, int slot, int gen) {
    return send_like(loop, K_SEND, fd, data, len, 0, slot, gen);
}

/* write(2) of DATA's LEN bytes to FD at OFFSET (-1: the file's position). */
long long urn_write(int loop, int fd, const void *data, unsigned long len, long long offset, int slot, int gen) {
    return send_like(loop, K_WRITE, fd, data, len, offset, slot, gen);
}

/* accept4(2) on listening socket FD (close-on-exec): the record's result
 * is the new descriptor, or -errno. */
long long urn_accept(int loop, int fd, int slot, int gen) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EPIPE;
    urn_op *op = op_new(L, K_ACCEPT, fd, 0, slot, gen);
    if (!op) return -errno;
    struct io_uring_sqe *sqe;
    long long t = op_start(L, op, &sqe);
    if (t < 0) return t;
    sqe->opcode = IORING_OP_ACCEPT;
    sqe->accept_flags = SOCK_CLOEXEC;
    return t;
}

/* openat(2) of PATH (LEN bytes, no terminator: one is added in the copy)
 * relative to the working directory: the result is the descriptor. */
long long urn_openat(int loop, const void *path, unsigned long len, int flags, int mode, int slot, int gen) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EPIPE;
    if (len >= 4096) return -ENAMETOOLONG;
    urn_op *op = op_new(L, K_OPEN, AT_FDCWD, (unsigned)len + 1, slot, gen);
    if (!op) return -errno;
    memcpy(op->buf, path, len);
    op->buf[len] = 0;
    struct io_uring_sqe *sqe;
    long long t = op_start(L, op, &sqe);
    if (t < 0) return t;
    sqe->opcode = IORING_OP_OPENAT;
    sqe->addr = (uint64_t)(uintptr_t)op->buf;
    sqe->open_flags = (unsigned)flags | O_CLOEXEC;
    sqe->len = (unsigned)mode;
    return t;
}

static long long plain(int loop, int kind, int opcode, int fd, int slot, int gen) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EPIPE;
    urn_op *op = op_new(L, kind, fd, 0, slot, gen);
    if (!op) return -errno;
    struct io_uring_sqe *sqe;
    long long t = op_start(L, op, &sqe);
    if (t < 0) return t;
    sqe->opcode = (uint8_t)opcode;
    return t;
}

long long urn_close_fd(int loop, int fd, int slot, int gen) {
    return plain(loop, K_CLOSE, IORING_OP_CLOSE, fd, slot, gen);
}

long long urn_fsync(int loop, int fd, int slot, int gen) {
    return plain(loop, K_FSYNC, IORING_OP_FSYNC, fd, slot, gen);
}

/* An operation that does nothing in the kernel (the ring's own round trip,
 * for measurements). */
long long urn_nop(int loop, int slot, int gen) {
    return plain(loop, K_NOP, IORING_OP_NOP, -1, slot, gen);
}

static int poll_arm(urn_loop *L, urn_op *op, int interest) {
    struct io_uring_sqe *sqe = get_sqe(L);
    if (!sqe) return -EBUSY;
    sqe->opcode = IORING_OP_POLL_ADD;
    sqe->fd = op->fd;
    sqe->user_data = op_ud(L, op);
    unsigned mask = POLLRDHUP;
    if (interest & 1) mask |= POLLIN;
    if (interest & 2) mask |= POLLOUT;
    sqe->poll32_events = mask;
    op->state = S_INFLIGHT;
    L->inflight++;
    return 0;
}

/* Readiness of FD (INTEREST 1 readable, 2 writable, 3 both), the production
 * driver's watch: one record (SLOT, GEN, readiness bits, fd) per arming;
 * armed now. Arming is an SQE: it costs no syscall of its own (the epoll
 * driver's is one epoll_ctl). A token, or -errno. */
long long urn_poll(int loop, int fd, int interest, int slot, int gen) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EPIPE;
    urn_op *op = op_new(L, K_POLL, fd, 0, slot, gen);
    if (!op) return -errno;
    op->interest = interest;
    int r = poll_arm(L, op, interest);
    if (r < 0) {
        op_free(op);
        return r;
    }
    return op_token(L, op);
}

/* Arm watch TOKEN again, after its readiness record was taken. */
int urn_poll_rearm(int loop, long long token) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EINVAL;
    urn_op *op = op_of(L, token);
    if (!op || op->kind != K_POLL) return -EINVAL;
    if (op->state != S_IDLE) return 0;
    return poll_arm(L, op, op->interest);
}

/* Take operation TOKEN's result: for a recv or read, at most CAP of the
 * bytes it produced are copied to DST (Botlish storage, exposed for this
 * call alone); the operation ends and its buffer is released. The result
 * (bytes, or -errno), or -EINVAL when TOKEN names no completed operation. */
long long urn_result(int loop, long long token, void *dst, unsigned long cap) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EINVAL;
    urn_op *op = op_of(L, token);
    if (!op || op->state != S_TAKEN) return -EINVAL;
    long long res = op->res;
    if (L->cur_source == MAX_ENDPOINTS + (int)(op - L->ops)) L->cur_source = -1;
    if (res > 0 && (op->kind == K_RECV || op->kind == K_READ)) {
        unsigned long n = (unsigned long)res < cap ? (unsigned long)res : cap;
        memcpy(dst, op->buf, n);
        L->stats[ST_BYTES_OUT] += (long long)n;
    }
    op_free(op);
    return res;
}

/* Take operation TOKEN's result when it has no bytes to copy (an accept's
 * or an openat's descriptor, which is the caller's from here on): the
 * operation ends. The result, or -EINVAL. */
long long urn_finish(int loop, long long token) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EINVAL;
    urn_op *op = op_of(L, token);
    if (!op || op->state != S_TAKEN) return -EINVAL;
    long long res = op->res;
    if (L->cur_source == MAX_ENDPOINTS + (int)(op - L->ops)) L->cur_source = -1;
    op_free(op);
    return res;
}

/* Operation TOKEN will never be taken (its task ended, its registration was
 * revoked): cancel it in the kernel and release it when its completion
 * arrives -- never before, the kernel may still write its buffer -- with no
 * record; one already complete is released now. A watch is removed. 0, or
 * -EINVAL when TOKEN names nothing (already taken: nothing to do). */
int urn_detach(int loop, long long token) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EINVAL;
    urn_op *op = op_of(L, token);
    if (!op) return -EINVAL;
    count(L, ST_DETACHED);
    if (op->state == S_INFLIGHT) {
        op->detached = 1;
        struct io_uring_sqe *sqe = get_sqe(L);
        if (sqe) {
            sqe->opcode = IORING_OP_ASYNC_CANCEL;
            sqe->fd = -1;
            sqe->addr = op_ud(L, op);
            sqe->user_data = UD_IGNORE;
            count(L, ST_CANCELS);
        }
        return 0;
    }
    if (owns_descriptor(op->kind) && op->state != S_IDLE && op->res >= 0) close((int)op->res);
    if (L->cur_source == MAX_ENDPOINTS + (int)(op - L->ops)) L->cur_source = -1;
    int rotating = op->rotating;
    op_free(op);
    op->rotating = rotating;
    return 0;
}

/* Operations in flight (queued or in the kernel), detached ones included. */
int urn_inflight(int loop) {
    urn_loop *L = loop_of(loop);
    return L ? L->inflight : -1;
}

/* ---------------------------------------------------------------------
 * Waiting */

/* Block until a record is available, a wakeup arrives or DEADLINE
 * (microseconds of urn_now's clock) passes; -1: no deadline; a deadline not
 * in the future, or records already available: do not sleep. Returns the
 * number of sources with a record, or -errno.
 *
 * At most ONE syscall: io_uring_enter submits everything queued since the
 * last call and waits. With nothing to submit, nothing in flight that could
 * have completed and no sleep wanted, there is none. */
int urn_block(int loop, long long deadline) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EPIPE;
    count(L, ST_BLOCKS);
    settle(L);
    drain_pending(L);
    reap(L);
    long long timeout = -1;
    if (L->rot_count > 0) {
        timeout = 0;
    } else if (deadline >= 0) {
        timeout = deadline - urn_now();
        if (timeout < 0) timeout = 0;
    }
    if (timeout != 0 && !L->wake_inflight) {
        /* The wakeup's read, submitted by the same call that sleeps: a post
         * before or during the sleep completes it (the eventfd keeps its
         * count until read), so no wakeup is lost and none costs a reset. */
        struct io_uring_sqe *sqe = get_sqe(L);
        if (!sqe) return -EBUSY;
        sqe->opcode = IORING_OP_READ;
        sqe->fd = L->wakefd;
        sqe->addr = (uint64_t)(uintptr_t)&L->wake_value;
        sqe->len = sizeof L->wake_value;
        sqe->user_data = UD_WAKE;
        L->wake_inflight = 1;
    }
    sq_publish(L);
    unsigned pending = sq_pending(L);
    int r = 0;
    if (timeout == 0) {
        int taskrun = (L->setup_flags & IORING_SETUP_TASKRUN_FLAG)
            ? (__atomic_load_n(L->sq_flags, __ATOMIC_ACQUIRE) & IORING_SQ_TASKRUN) != 0
            : L->inflight > 0;
        if (pending == 0 && !taskrun) {
            count(L, ST_POLLS_SKIPPED);
        } else {
            count(L, ST_POLL_SYSCALLS);
            r = ring_enter(L, pending, 0, IORING_ENTER_GETEVENTS, -1);
        }
    } else {
        count(L, ST_SLEEPS);
        r = ring_enter(L, pending, 1, IORING_ENTER_GETEVENTS, timeout);
        if (r == -ETIME) {
            count(L, ST_TIMEOUTS);
            r = 0;
        }
    }
    if (r == -EINTR || r == -EBUSY || r == -EAGAIN) r = 0;
    if (r < 0) return r;
    reap(L);
    drain_pending(L);
    return L->rot_count;
}

/* ---------------------------------------------------------------------
 * Records */

int urn_take(int loop) {
    urn_loop *L = loop_of(loop);
    if (!L) return -1;
    settle(L);
    for (;;) {
        int s = rot_pop(L);
        if (s < 0) return -1;
        if (s < MAX_ENDPOINTS) {
            urn_endpoint *ep = &L->eps[s];
            ep->rotating = 0;
            if (ep->paused) continue;
            urn_rec rec;
            pthread_mutex_lock(&L->lock);
            if (!ep->open) {
                pthread_mutex_unlock(&L->lock);
                continue;
            }
            if (ep->held) {
                rec = ep->held_rec;
                ep->held = 0;
            } else if (ep->count > 0) {
                rec = ep->items[ep->head];
                ep->head = (ep->head + 1) % ep->cap;
                ep->count--;
            } else {
                ep->marked = 0;
                pthread_mutex_unlock(&L->lock);
                continue;
            }
            int more = ep->count > 0;
            if (!more) ep->marked = 0;
            pthread_mutex_unlock(&L->lock);
            if (more) {
                ep->rotating = 1;
                rot_push(L, s);
            }
            L->cur = rec;
            L->cur_source = s;
            count(L, ST_TAKEN);
            return rec.slot;
        }
        urn_op *op = &L->ops[s - MAX_ENDPOINTS];
        op->rotating = 0;
        if (op->state != S_DONE || op->paused) continue;
        if (op->held) {
            L->cur = op->held_rec;
            op->held = 0;
        } else if (op->kind == K_POLL) {
            L->cur = (urn_rec){ op->slot, op->gen, op->res, op->fd };
        } else {
            L->cur = (urn_rec){ op->slot, op->gen, op->res, op_token(L, op) };
        }
        L->cur_source = s;
        count(L, ST_TAKEN);
        /* A watch waits to be re-armed; any other operation is taken: until
         * urn_result (bytes, a descriptor) or until the scheduler moves on
         * (settle). */
        op->state = op->kind == K_POLL ? S_IDLE : S_TAKEN;
        return L->cur.slot;
    }
}

int urn_gen(int loop) { urn_loop *L = loop_of(loop); return L ? L->cur.gen : -1; }
long long urn_a(int loop) { urn_loop *L = loop_of(loop); return L ? L->cur.a : 0; }
long long urn_b(int loop) { urn_loop *L = loop_of(loop); return L ? L->cur.b : 0; }

/* The current record could not be accepted (a Reliable registration has no
 * room): its source keeps it and gives nothing more until
 * urn_release(its slot). An endpoint's producers are pushed back, as in the
 * production adapter; a held operation simply waits, its result with it. */
int urn_hold(int loop) {
    urn_loop *L = loop_of(loop);
    if (!L) return -EINVAL;
    int s = L->cur_source;
    if (s < 0) return -EINVAL;
    count(L, ST_HOLDS);
    if (s < MAX_ENDPOINTS) {
        urn_endpoint *ep = &L->eps[s];
        pthread_mutex_lock(&L->lock);
        if (ep->open) {
            ep->held = 1;
            ep->held_rec = L->cur;
            ep->paused = 1;
            ep->marked = 1;
        }
        pthread_mutex_unlock(&L->lock);
    } else {
        urn_op *op = &L->ops[s - MAX_ENDPOINTS];
        if (op->state == S_TAKEN || op->state == S_IDLE) {
            op->held = 1;
            op->held_rec = L->cur;
            op->paused = 1;
            op->state = S_DONE;
        }
    }
    L->cur_source = -1;
    return 0;
}

int urn_release(int loop, int slot) {
    urn_loop *L = loop_of(loop);
    if (!L) return 0;
    int released = 0;
    pthread_mutex_lock(&L->lock);
    for (int i = 0; i < MAX_ENDPOINTS; i++) {
        urn_endpoint *ep = &L->eps[i];
        if (ep->open && ep->paused && ep->held && ep->held_rec.slot == slot) {
            ep->paused = 0;
            ep->marked = 1;
            if (!ep->rotating) {
                ep->rotating = 1;
                rot_push(L, i);
            }
            released++;
        }
    }
    pthread_mutex_unlock(&L->lock);
    for (int i = 0; i < MAX_OPS; i++) {
        urn_op *op = &L->ops[i];
        if (op->state == S_DONE && op->paused && op->held && op->held_rec.slot == slot) {
            op->paused = 0;
            if (!op->rotating) {
                op->rotating = 1;
                rot_push(L, MAX_ENDPOINTS + i);
            }
            released++;
        }
    }
    if (released) __atomic_add_fetch(&L->stats[ST_RELEASES], released, __ATOMIC_RELAXED);
    return released;
}
