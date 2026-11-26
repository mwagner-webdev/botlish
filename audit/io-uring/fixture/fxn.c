/* fxn.c -- the network fixture of the io_uring census (audit/io-uring):
 * listening sockets, test clients on threads (blocking sockets, so the
 * server under test is the only event-driven party), and measurements.
 * Every function takes and returns scalars. Used by the programs of both
 * drivers (the io_uring prototype and the production epoll driver), so the
 * peers of a comparison are byte for byte the same.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 1024

typedef struct {
    pthread_t thread;
    int port, id, messages, size, mode, delay_ms;
    long long replies, errors;
    int done;
} client;

static client CLIENTS[MAX_CLIENTS];
static int NCLIENTS;

/* A listening TCP socket on 127.0.0.1, any port (NONBLOCK: for a readiness
 * driver). The descriptor, or -errno. */
int fxn_listen(int nonblock) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | (nonblock ? SOCK_NONBLOCK : 0), 0);
    if (fd < 0) return -errno;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 1024) < 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    return fd;
}

int fxn_port(int fd) {
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    if (getsockname(fd, (struct sockaddr *)&a, &n) < 0) return -errno;
    return ntohs(a.sin_port);
}

/* A readiness driver's accept: the next connection (non-blocking,
 * TCP_NODELAY), or -errno (-EAGAIN: none waits). */
int fxn_accept_nb(int lfd) {
    int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return -errno;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

int fxn_nodelay(int fd) {
    int one = 1;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) < 0 ? -errno : 0;
}

int fxn_close(int fd) {
    return close(fd) < 0 ? -errno : 0;
}

static unsigned char pattern(int id, int message, int i) {
    return (unsigned char)(id * 31 + message * 7 + i * 13 + 1);
}

static int send_all(int fd, const unsigned char *p, int n) {
    while (n > 0) {
        ssize_t w = send(fd, p, (size_t)n, MSG_NOSIGNAL);
        if (w <= 0) return -1;
        p += w;
        n -= (int)w;
    }
    return 0;
}

static int recv_all(int fd, unsigned char *p, int n) {
    while (n > 0) {
        ssize_t r = recv(fd, p, (size_t)n, 0);
        if (r <= 0) return -1;
        p += r;
        n -= (int)r;
    }
    return 0;
}

/* mode 0: ping-pong (send a message, read its echo, verify, repeat).
 * mode 1: silent (connect, send nothing for delay_ms, then one message).
 * mode 2: burst (send every message at once, then read every echo). */
static void *client_main(void *arg) {
    client *c = arg;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)c->port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        c->errors++;
        if (fd >= 0) close(fd);
        c->done = 1;
        return NULL;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    unsigned char *out = malloc((size_t)c->size), *in = malloc((size_t)c->size);
    if (c->mode == 1) {
        struct timespec d = { c->delay_ms / 1000, (c->delay_ms % 1000) * 1000000L };
        nanosleep(&d, NULL);
    }
    if (c->mode == 2) {
        for (int m = 0; m < c->messages; m++) {
            for (int i = 0; i < c->size; i++) out[i] = pattern(c->id, m, i);
            if (send_all(fd, out, c->size) < 0) {
                c->errors++;
                break;
            }
        }
    }
    for (int m = 0; m < c->messages; m++) {
        for (int i = 0; i < c->size; i++) out[i] = pattern(c->id, m, i);
        if (c->mode != 2 && send_all(fd, out, c->size) < 0) {
            c->errors++;
            break;
        }
        if (recv_all(fd, in, c->size) < 0) {
            c->errors++;
            break;
        }
        if (memcmp(in, out, (size_t)c->size) != 0) {
            c->errors++;
            break;
        }
        c->replies++;
    }
    shutdown(fd, SHUT_RDWR);
    close(fd);
    free(out);
    free(in);
    c->done = 1;
    return NULL;
}

/* Start COUNT clients of PORT, each exchanging MESSAGES messages of SIZE
 * bytes in MODE (client_main). The number started. */
int fxn_clients(int port, int count, int messages, int size, int mode, int delay_ms) {
    int started = 0;
    for (int i = 0; i < count && NCLIENTS < MAX_CLIENTS; i++) {
        client *c = &CLIENTS[NCLIENTS];
        memset(c, 0, sizeof *c);
        c->port = port;
        c->id = NCLIENTS;
        c->messages = messages;
        c->size = size < 1 ? 1 : size;
        c->mode = mode;
        c->delay_ms = delay_ms;
        if (pthread_create(&c->thread, NULL, client_main, c) != 0) break;
        NCLIENTS++;
        started++;
    }
    return started;
}

/* Join every client: how many ended. */
int fxn_join(void) {
    int n = NCLIENTS;
    for (int i = 0; i < n; i++) pthread_join(CLIENTS[i].thread, NULL);
    return n;
}

/* Verified echoes and failed clients, over every client so far; then
 * fxn_reset forgets them. */
long long fxn_replies(void) {
    long long n = 0;
    for (int i = 0; i < NCLIENTS; i++) n += CLIENTS[i].replies;
    return n;
}

long long fxn_errors(void) {
    long long n = 0;
    for (int i = 0; i < NCLIENTS; i++) n += CLIENTS[i].errors;
    return n;
}

int fxn_reset(void) {
    NCLIENTS = 0;
    return 0;
}

/* The calling thread's CPU time, microseconds: the loop's own cost, without
 * the clients'. */
long long fxn_thread_cpu_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

/* The calling thread's CPU time spent in the kernel, microseconds. */
long long fxn_thread_sys_us(void) {
    struct rusage u;
    getrusage(RUSAGE_THREAD, &u);
    return (long long)u.ru_stime.tv_sec * 1000000LL + u.ru_stime.tv_usec;
}

long long fxn_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

/* A file of SIZE bytes at the fixed name NAME_ID (0, 1, ...) in the working
 * directory, byte i holding pattern(7, 0, i): its descriptor (read-only),
 * or -errno. fxn_file_sum is the sum of those bytes. */
int fxn_file(int name_id, long long size) {
    char name[64];
    snprintf(name, sizeof name, "uring-bench-%d.tmp", name_id);
    int fd = open(name, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -errno;
    unsigned char block[65536];
    long long at = 0;
    while (at < size) {
        int n = size - at > (long long)sizeof block ? (int)sizeof block : (int)(size - at);
        for (int i = 0; i < n; i++) block[i] = pattern(7, 0, (int)((at + i) & 0x7fffffff));
        if (write(fd, block, (size_t)n) != n) {
            int e = errno;
            close(fd);
            return -e;
        }
        at += n;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

/* Evict FD's file from the page cache (written back first), so that its
 * next reads go to the storage: 0, or -errno. */
int fxn_evict(int fd) {
    if (fsync(fd) < 0) return -errno;
    int r = posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    return r ? -r : 0;
}

int fxn_unlink(int name_id) {
    char name[64];
    snprintf(name, sizeof name, "uring-bench-%d.tmp", name_id);
    return unlink(name) < 0 ? -errno : 0;
}

/* The sum of DATA's LEN bytes (a check that costs one pass, as a consumer
 * of the bytes would). */
long long fxn_sum(const void *data, unsigned long len) {
    const unsigned char *p = data;
    long long s = 0;
    for (unsigned long i = 0; i < len; i++) s += p[i];
    return s;
}

long long fxn_file_sum(long long size) {
    long long s = 0;
    for (long long i = 0; i < size; i++) s += pattern(7, 0, (int)(i & 0x7fffffff));
    return s;
}

/* The process's open descriptors (a leak check). */
int fxn_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -errno;
    int n = 0;
    while (readdir(d)) n++;
    closedir(d);
    return n - 3;   /* ".", ".." and the directory's own descriptor */
}
