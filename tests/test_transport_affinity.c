/* Affinity and progress regression, loopback/socketpair only. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MEMENTO_IMPLEMENTATION
#include "memento.h"
#define SUSPENDERS_IMPLEMENTATION
#include "suspenders.h"

static void check(bool ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s (suspenders_errno=%d errno=%d)\n",
                what, suspenders_errno, errno);
        exit(1);
    }
}

static uint64_t ms(unsigned n) {
    return suspenders_now_ns() + (uint64_t)n * UINT64_C(1000000);
}

static void check_bind(const char *uri, const char *address) {
    suspenders_hose_t h;
    suspenders_hose_init(&h, NULL);
    check(suspenders_hose_listen(&h, uri), uri);
    struct sockaddr_in got;
    socklen_t n = sizeof(got);
    check(suspenders_hose_sockname(&h, (struct sockaddr*)&got, &n) == SUSPENDERS_OK,
          "getsockname");
    struct in_addr expected;
    check(inet_pton(AF_INET, address, &expected) == 1, "test address");
    check(got.sin_family == AF_INET && got.sin_addr.s_addr == expected.s_addr &&
          got.sin_port != 0, "requested bind address and ephemeral port");
    suspenders_hose_close(&h);
}

static void bind_tests(void) {
    check_bind("tcp://127.0.0.1:0", "127.0.0.1");
    check_bind("udp://127.0.0.1:0", "127.0.0.1");
    /* Only UDP wildcard is opened, then closed immediately. */
    check_bind("udp://0.0.0.0:0", "0.0.0.0");
    const char *invalid[] = {
        "tcp://no-such-address:0", "udp://no-such-address:0",
        "tcp://127.0.0.1:-1", "tcp://127.0.0.1:65536",
        "tcp://127.0.0.1:9999999999999999999999999",
        "tcp://127.0.0.1:1tail", "tcp://127.0.0.1:",
        "tcp://:0", "udp://127.0.0.1:+0"
    };
    for (size_t i = 0; i < sizeof(invalid)/sizeof(invalid[0]); i++) {
        suspenders_hose_t h;
        suspenders_hose_init(&h, NULL);
        check(!suspenders_hose_listen(&h, invalid[i]) &&
              suspenders_errno == SUSPENDERS_INVAL &&
              h.fd == SUSPENDERS_INVALID_SOCK, "invalid URI: no opened listener");
        suspenders_hose_close(&h);
    }
}

enum { PAYLOAD = 1024 * 1024 };
static unsigned char payload[PAYLOAD];
static suspenders_hose_t writer, reader;
static size_t accepted;
static suspenders_chan_t *written, *drained, *cancel_writer;

static void partial_writer(void *arg) {
    (void)arg;
    check(suspenders_worker_index() == 2, "writer affinity");
    check(suspenders_hose_write_some(&writer, NULL, 0) == 0, "zero-length no-op");
    check(suspenders_hose_write_some(&writer, NULL, 1) == -1 &&
          suspenders_errno == SUSPENDERS_INVAL, "null data");
    check(suspenders_hose_write_some_dl(&writer, payload, 1, suspenders_now_ns()) == -1 &&
          suspenders_errno == SUSPENDERS_TIMEDOUT, "already-expired write");
    check(s_io_deadline_ns == 0, "expired scope restored");
    ssize_t n = suspenders_hose_write_some_dl(&writer, payload, sizeof(payload), ms(2000));
    check(n > 0 && (size_t)n < sizeof(payload), "positive short write without reader");
    accepted = (size_t)n;
    /* Nobody drains until a subsequent operation really times out. */
    uint64_t limit = ms(30);
    while (accepted < sizeof(payload)) {
        n = suspenders_hose_write_some_dl(&writer, payload + accepted,
                                         sizeof(payload) - accepted, limit);
        if (n < 0) {
            check(suspenders_errno == SUSPENDERS_TIMEDOUT, "full socket timeout");
            break;
        }
        check(n > 0 && (size_t)n <= sizeof(payload) - accepted, "progress range");
        accepted += (size_t)n;
    }
    check(accepted < sizeof(payload), "bounded kernel buffer");
    check(s_io_deadline_ns == 0, "timed-out scope restored");
    suspenders_cr_t *self = suspenders_self();
    check(suspenders_chan_send(cancel_writer, &self) == SUSPENDERS_OK, "signal canceler");
    check(suspenders_hose_write_some_dl(&writer, payload + accepted,
              sizeof(payload) - accepted, ms(3000)) == -1 &&
          suspenders_errno == SUSPENDERS_CANCELED, "cancel full-socket write");
    check(s_io_deadline_ns == 0, "canceled scope restored");
    unsigned char token = 1;
    check(suspenders_chan_send(written, &token) == SUSPENDERS_OK, "signal accepted prefix");
    check(suspenders_chan_recv_dl(drained, &token, ms(3000)) == SUSPENDERS_OK, "peer drained");
    /* With the previous deadline restored, another call can make progress. */
    check(suspenders_hose_write_some_dl(&writer, "X", 1, ms(1000)) == 1,
          "resume after timeout");
    check(suspenders_worker_index() == 2, "writer still on same worker");
}

static void partial_reader(void *arg) {
    (void)arg;
    unsigned char token, buf[4096];
    check(suspenders_worker_index() == 2, "reader affinity");
    check(suspenders_chan_recv_dl(written, &token, ms(3000)) == SUSPENDERS_OK, "writer progress");
    size_t off = 0;
    while (off < accepted) {
        size_t need = accepted - off;
        if (need > sizeof(buf)) need = sizeof(buf);
        ssize_t n = suspenders_hose_read_dl(&reader, buf, need, ms(1000));
        check(n > 0 && (size_t)n <= need && memcmp(buf, payload + off, (size_t)n) == 0,
              "exact accepted prefix");
        off += (size_t)n;
    }
    /* Earlier timeout must not have written an unreported byte. */
    check(suspenders_hose_read_dl(&reader, buf, 1, ms(20)) == -1 &&
          suspenders_errno == SUSPENDERS_TIMEDOUT, "no hidden prefix");
    check(suspenders_chan_send(drained, &token) == SUSPENDERS_OK, "drain signal");
    check(suspenders_hose_read_dl(&reader, buf, 1, ms(1000)) == 1 && buf[0] == 'X',
          "post-timeout progress");
    check(suspenders_worker_index() == 2, "reader still on same worker");
}

static void cancel_on_main(void *arg) {
    (void)arg;
    suspenders_cr_t *target = NULL;
    check(suspenders_worker_index() == 0, "canceler affinity");
    check(suspenders_chan_recv_dl(cancel_writer, &target, ms(3500)) == SUSPENDERS_OK,
          "canceler received handle");
    check(suspenders_sleep_ns(UINT64_C(5000000)) == SUSPENDERS_OK, "give writer time to park");
    check(suspenders_cancel(target) == SUSPENDERS_OK, "cross-worker cancellation");
}

static void write_tests(void) {
    int fd[2], sz = 4096;
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0, "socketpair");
    check(setsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0, "send buffer");
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (unsigned char)(i * 17u);
    suspenders_hose_init(&writer, NULL);
    suspenders_hose_init(&reader, NULL);
    writer.fd = fd[0]; reader.fd = fd[1];
    writer.transport = reader.transport = suspenders_transport_find("unix://");
    writer.roles = reader.roles = SUSPENDERS_HOSE_ROLE_READER | SUSPENDERS_HOSE_ROLE_WRITER;
    check(suspenders_set_nonblocking(fd[0]) && suspenders_set_nonblocking(fd[1]),
          "nonblocking sockets");
    written = suspenders_chan_create(1, 1);
    drained = suspenders_chan_create(1, 1);
    cancel_writer = suspenders_chan_create(sizeof(suspenders_cr_t*), 1);
    check(written && drained && cancel_writer, "channels");
    check(suspenders_spawn_local(cancel_on_main, NULL, SUSPENDERS_QOS_NORMAL) != NULL,
          "canceler on worker 0");
    check(suspenders_spawn_on(2, partial_writer, NULL, SUSPENDERS_QOS_NORMAL) != NULL,
          "target writer");
    check(suspenders_spawn_on(2, partial_reader, NULL, SUSPENDERS_QOS_NORMAL) != NULL,
          "target reader");
    suspenders_run();
    check(accepted > 0, "accepted data");
    suspenders_chan_destroy(written); suspenders_chan_destroy(drained);
    suspenders_chan_destroy(cancel_writer);
    suspenders_hose_close(&writer); suspenders_hose_close(&reader);
    suspenders_hose_t no_write;
    suspenders_hose_init(&no_write, NULL);
    no_write.transport = suspenders_transport_find("udp://");
    check(suspenders_hose_write_some(&no_write, "X", 1) == -1 &&
          suspenders_errno == SUSPENDERS_NOTFOUND, "unsupported transport never calls write-all");
}

enum { WORKERS = 4, PRODUCERS = 4, PER_PRODUCER = 128 };
typedef struct {
    unsigned expected;
    atomic_uint parent_runs;
    atomic_uint child_runs;
} task_t;
static task_t tasks[PRODUCERS][PER_PRODUCER];
static atomic_uint canceled, foreign_calls;
static unsigned order[3], order_n;

static void child(void *arg) {
    task_t *t = (task_t*)arg;
    check(suspenders_worker_index() == (int)t->expected, "local child affinity");
    suspenders_yield();
    check(suspenders_worker_index() == (int)t->expected, "local child after yield");
    atomic_fetch_add(&t->child_runs, 1);
}

static void parent(void *arg) {
    task_t *t = (task_t*)arg;
    check(suspenders_worker_index() == (int)t->expected, "target parent affinity");
    check(suspenders_spawn_local(child, t, SUSPENDERS_QOS_NORMAL) != NULL,
          "spawn local");
    check(suspenders_sleep_ns(UINT64_C(100000)) == SUSPENDERS_OK, "parent timer");
    check(suspenders_worker_index() == (int)t->expected, "target after timer");
    atomic_fetch_add(&t->parent_runs, 1);
}

static void pre_canceled(void *arg) {
    (void)arg;
    check(suspenders_worker_index() == 0, "pre-canceled target");
    check(suspenders_sleep_ns(UINT64_C(1000000)) == SUSPENDERS_CANCELED,
          "cancel before target admission");
    atomic_fetch_add(&canceled, 1);
}

static void ordered(void *arg) {
    check(suspenders_worker_index() == 0 && order_n < 3, "ordered target");
    order[order_n++] = *(const unsigned*)arg;
}
static const unsigned ids[] = {0, 1, 2};

static void *producer(void *arg) {
    size_t p = *(const unsigned*)arg;
    check(suspenders_worker_count() == WORKERS && suspenders_worker_index() == -1,
          "foreign worker identity");
    check(!suspenders_spawn_local(child, &tasks[p][0], SUSPENDERS_QOS_NORMAL) &&
          suspenders_errno == SUSPENDERS_PERM, "reject foreign local spawn");
    check(!suspenders_spawn_on(WORKERS, child, &tasks[p][0], SUSPENDERS_QOS_NORMAL) &&
          suspenders_errno == SUSPENDERS_INVAL, "reject invalid worker");
    for (size_t i = 0; i < PER_PRODUCER; i++) {
        task_t *t = &tasks[p][i];
        t->expected = (unsigned)((i + p) % WORKERS);
        check(suspenders_spawn_on(t->expected, parent, t, SUSPENDERS_QOS_NORMAL) != NULL,
              "foreign targeted submission");
    }
    if (p == 0) {
        /* Worker zero has not pumped yet; deterministic pre-admission cancel. */
        suspenders_cr_t *cr = suspenders_spawn_on(0, pre_canceled, NULL, SUSPENDERS_QOS_NORMAL);
        check(cr && suspenders_cancel(cr) == SUSPENDERS_OK, "cancel awaiting admission");
        check(suspenders_spawn_on(0, ordered, (void*)&ids[0], SUSPENDERS_QOS_NORMAL) != NULL,
              "ordered normal 0");
        check(suspenders_spawn_on(0, ordered, (void*)&ids[1], SUSPENDERS_QOS_HIGH) != NULL,
              "ordered high");
        check(suspenders_spawn_on(0, ordered, (void*)&ids[2], SUSPENDERS_QOS_NORMAL) != NULL,
              "ordered normal 2");
    }
    atomic_fetch_add(&foreign_calls, 1);
    return NULL;
}

static void affinity_tests(void) {
    pthread_t threads[PRODUCERS];
    unsigned id[PRODUCERS];
    for (unsigned p = 0; p < PRODUCERS; p++) {
        id[p] = p;
        check(pthread_create(&threads[p], NULL, producer, &id[p]) == 0, "producer create");
    }
    for (unsigned p = 0; p < PRODUCERS; p++)
        check(pthread_join(threads[p], NULL) == 0, "producer join");
    suspenders_run();
    for (unsigned p = 0; p < PRODUCERS; p++)
        for (unsigned i = 0; i < PER_PRODUCER; i++)
            check(atomic_load(&tasks[p][i].parent_runs) == 1 &&
                  atomic_load(&tasks[p][i].child_runs) == 1, "exactly-once execution");
    check(atomic_load(&foreign_calls) == PRODUCERS && atomic_load(&canceled) == 1,
          "all producers and cancellation");
    check(order_n == 3 && order[0] == 1 && order[1] == 0 && order[2] == 2,
          "QoS ordering and FIFO within QoS");
}

static void never_run(void *arg) { (void)arg; check(false, "abandoned target ran"); }
static void *abandon(void *arg) {
    (void)arg;
    for (unsigned i = 0; i < 32; i++)
        check(suspenders_spawn_on(0, never_run, NULL, SUSPENDERS_QOS_NORMAL) != NULL,
              "abandoned admission");
    return NULL;
}

int main(void) {
    alarm(30);
    signal(SIGPIPE, SIG_IGN);
    check(suspenders_worker_count() == 0 && suspenders_worker_index() == -1, "uninitialized state");
    check(!suspenders_spawn_on(0, never_run, NULL, SUSPENDERS_QOS_NORMAL) &&
          suspenders_errno == SUSPENDERS_NOTINIT, "spawn before init");
    check(suspenders_init(WORKERS, 256) == SUSPENDERS_OK, "init 4 workers");
    check(suspenders_worker_count() == WORKERS && suspenders_worker_index() == 0, "main worker");
    bind_tests();
    write_tests();
    affinity_tests();
    pthread_t t;
    check(pthread_create(&t, NULL, abandon, NULL) == 0 && pthread_join(t, NULL) == 0,
          "admission without pump");
    suspenders_shutdown();
    check(suspenders_worker_count() == 0 && suspenders_worker_index() == -1, "shutdown state");
    check(suspenders_init(1, 256) == SUSPENDERS_OK, "reinit one worker");
    check(suspenders_worker_count() == 1 && suspenders_worker_index() == 0, "reinit identity");
    task_t single = { .expected = 0 };
    check(suspenders_spawn_local(parent, &single, SUSPENDERS_QOS_NORMAL) != NULL, "local on main");
    suspenders_run();
    check(atomic_load(&single.parent_runs) == 1 && atomic_load(&single.child_runs) == 1,
          "reinit dispatch");
    suspenders_shutdown();
    alarm(0);
    printf("bind/progress/affinity: PASS; exact prefix %zu; %u targeted parents + %u local children\n",
           accepted, PRODUCERS * PER_PRODUCER, PRODUCERS * PER_PRODUCER);
    return 0;
}
