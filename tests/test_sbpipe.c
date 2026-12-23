#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <time.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define CAP 4096

static volatile sig_atomic_t got_sig = 0;
static void sig_handler(int s) { (void)s; got_sig = 1; }

static int fail_count = 0;
static void report(const char *id, const char *desc, int ok, const char *detail) {
    printf("[%s] %s: %s (%s)\n", ok ? "PASS" : "FAIL", id, desc, detail);
    if (!ok) fail_count++;
}

static int test_tc01_fifo(void) {
    int fd = open(DEV0, O_RDWR);
    if (fd < 0) { report("TC01", "FIFO read/write", 0, strerror(errno)); return 0; }
    const char *msg = "HELLO_SBPIPE_12345";
    char buf[64] = {0};
    ssize_t w = write(fd, msg, strlen(msg));
    ssize_t r = read(fd, buf, sizeof(buf));
    close(fd);
    int ok = (w == (ssize_t)strlen(msg) && r == w && strcmp(buf, msg) == 0);
    report("TC01", "FIFO order and exact byte count", ok, ok ? "exact match" : "mismatch");
    return ok;
}

static int test_tc02_isolation_lseek(void) {
    int fd0 = open(DEV0, O_RDWR);
    int fd1 = open(DEV1, O_RDWR);
    off_t off = lseek(fd0, 0, SEEK_SET);
    int lseek_ok = (off == -1 && errno == ESPIPE);
    write(fd0, "AAA", 3);
    char b[8] = {0};
    int fd1_nb = open(DEV1, O_RDONLY | O_NONBLOCK);
    ssize_t r1 = read(fd1_nb, b, sizeof(b));
    int iso_ok = (r1 == -1 && errno == EAGAIN);
    read(fd0, b, 3);
    close(fd1_nb); close(fd1); close(fd0);
    int ok = lseek_ok && iso_ok;
    report("TC02", "lseek returns ESPIPE & dev0/dev1 isolated", ok, ok ? "ESPIPE + isolated" : "failed");
    return ok;
}

static void *delayed_writer(void *arg) {
    int fd = *(int *)arg;
    usleep(150000);
    write(fd, "WAKE", 4);
    return NULL;
}

static int test_tc03_blocking_read(void) {
    int fd = open(DEV0, O_RDWR);
    pthread_t th;
    pthread_create(&th, NULL, delayed_writer, &fd);
    char buf[8] = {0};
    ssize_t r = read(fd, buf, 4);
    pthread_join(th, NULL);
    close(fd);
    int ok = (r == 4 && memcmp(buf, "WAKE", 4) == 0);
    report("TC03", "Blocking read wakes on write", ok, ok ? "received WAKE" : "bad data");
    return ok;
}

static int test_tc04_eof(void) {
    int fdw = open(DEV0, O_WRONLY);
    int fdr = open(DEV0, O_RDONLY);
    close(fdw);
    char b[8];
    ssize_t r = read(fdr, b, sizeof(b));
    close(fdr);
    int ok = (r == 0);
    report("TC04", "Read returns 0 (EOF) when no writers", ok, ok ? "EOF=0" : "not 0");
    return ok;
}

static void *delayed_reader(void *arg) {
    int fd = *(int *)arg;
    char tmp[1024];
    usleep(150000);
    read(fd, tmp, sizeof(tmp));
    return NULL;
}

static int test_tc05_blocking_write(void) {
    int fd = open(DEV0, O_RDWR);
    char fill[CAP];
    memset(fill, 'X', sizeof(fill));
    ssize_t w1 = write(fd, fill, sizeof(fill));
    pthread_t th;
    pthread_create(&th, NULL, delayed_reader, &fd);
    ssize_t w2 = write(fd, "Z", 1);
    pthread_join(th, NULL);
    /* drain */
    char drain[CAP];
    while (read(fd, drain, sizeof(drain)) > 0) {
        int fd_nb = open(DEV0, O_RDONLY | O_NONBLOCK);
        char t[1];
        if (read(fd_nb, t, 1) < 0 && errno == EAGAIN) { close(fd_nb); break; }
        close(fd_nb);
    }
    close(fd);
    int ok = (w1 == CAP && w2 == 1);
    report("TC05", "Blocking write wakes when reader frees space", ok, ok ? "w1=4096 w2=1" : "wrong count");
    return ok;
}

static int test_tc06_nonblock(void) {
    int fdr = open(DEV0, O_RDONLY | O_NONBLOCK);
    int fdw = open(DEV0, O_WRONLY | O_NONBLOCK);
    char b[16];
    ssize_t r = read(fdr, b, sizeof(b));
    int r_ok = (r == -1 && errno == EAGAIN);

    char fill[CAP];
    memset(fill, 'F', sizeof(fill));
    write(fdw, fill, CAP);
    ssize_t w = write(fdw, "Y", 1);
    int w_ok = (w == -1 && errno == EAGAIN);

    char drain[CAP];
    read(fdr, drain, CAP);
    close(fdr); close(fdw);
    int ok = r_ok && w_ok;
    report("TC06", "O_NONBLOCK returns -EAGAIN on empty/full", ok, ok ? "both EAGAIN" : "missing EAGAIN");
    return ok;
}

static void *signal_sender(void *arg) {
    pthread_t target = *(pthread_t *)arg;
    usleep(120000);
    pthread_kill(target, SIGUSR1);
    return NULL;
}

static int test_tc07_signal_eintr(void) {
    struct sigaction sa = {0};
    sa.sa_handler = sig_handler;
    sigaction(SIGUSR1, &sa, NULL);
    got_sig = 0;

    int fd = open(DEV0, O_RDWR);
    pthread_t self = pthread_self(), th;
    pthread_create(&th, NULL, signal_sender, &self);
    char b[8];
    errno = 0;
    ssize_t r = read(fd, b, 1);
    int err = errno;
    pthread_join(th, NULL);
    close(fd);
    int ok = (r == -1 && err == EINTR && got_sig);
    report("TC07", "Signal interrupts blocking read (-ERESTARTSYS/EINTR)", ok, ok ? "EINTR" : "unexpected");
    return ok;
}

static int test_tc08_efault(void) {
    int fd = open(DEV0, O_RDWR);
    write(fd, "SAFE", 4);
    errno = 0;
    ssize_t w = write(fd, (void *)0xdeadbeef, 4);
    int w_ok = (w == -1 && errno == EFAULT);
    errno = 0;
    ssize_t r = read(fd, (void *)0xdeadbeef, 4);
    int r_ok = (r == -1 && errno == EFAULT);
    char b[8] = {0};
    ssize_t r2 = read(fd, b, 4);
    close(fd);
    int ok = w_ok && r_ok && r2 == 4 && memcmp(b, "SAFE", 4) == 0;
    report("TC08", "Invalid user pointer returns -EFAULT, buffer intact", ok, ok ? "buffer SAFE intact" : "corrupted");
    return ok;
}

static int test_tc09_poll(void) {
    int fd = open(DEV0, O_RDWR);
    struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };
    poll(&pfd, 1, 50);
    int empty_ok = !(pfd.revents & POLLIN) && (pfd.revents & POLLOUT);

    write(fd, "P", 1);
    poll(&pfd, 1, 50);
    int data_ok = (pfd.revents & POLLIN) && (pfd.revents & POLLOUT);

    char c;
    read(fd, &c, 1);
    close(fd);
    int ok = empty_ok && data_ok;
    report("TC09", "poll() reports POLLIN/POLLOUT accurately", ok, ok ? "accurate" : "wrong mask");
    return ok;
}

/* ===== TC10: 4W-4R Stress Test (>=60s) with Atomic <=64B packets ===== */
#define NUM_W 4
#define NUM_R 4
#define PKT_SIZE 32
#define MAGIC 0xA55A

typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint16_t writer_id;
    uint32_t seq;
    uint32_t crc;
    uint8_t  pad[20];
} pkt_t;

static uint32_t pkt_crc(const pkt_t *p) {
    return (uint32_t)p->magic * 31u + (uint32_t)p->writer_id * 17u + p->seq * 131u;
}

static volatile int stop_stress = 0;
static unsigned long writer_sent[NUM_W] = {0};
static pthread_mutex_t check_mtx = PTHREAD_MUTEX_INITIALIZER;
static unsigned long total_recv = 0;
static unsigned long corrupt_cnt = 0;
static unsigned long dup_cnt = 0;
#define MAX_SEEN 400000
static uint8_t seen[NUM_W][MAX_SEEN];

static void *stress_writer(void *arg) {
    int id = *(int *)arg;
    int fd = open(DEV0, O_WRONLY | O_NONBLOCK);
    uint32_t seq = 0;
    while (!stop_stress) {
        if (seq >= MAX_SEEN) { usleep(1000); continue; }
        pkt_t p = {0};
        p.magic = MAGIC;
        p.writer_id = (uint16_t)id;
        p.seq = seq;
        p.crc = pkt_crc(&p);
        ssize_t w = write(fd, &p, sizeof(p));
        if (w == sizeof(p)) {
            seq++;
            writer_sent[id] = seq;
            usleep(200);
        } else if (w < 0 && errno == EAGAIN) {
            usleep(50);
        }
    }
    close(fd);
    return NULL;
}

static void *stress_reader(void *arg) {
    (void)arg;
    int fd = open(DEV0, O_RDONLY);
    uint8_t buf[PKT_SIZE];
    while (1) {
        ssize_t got = 0;
        while (got < PKT_SIZE) {
            ssize_t r = read(fd, buf + got, PKT_SIZE - got);
            if (r == 0) { close(fd); return NULL; }
            if (r < 0) {
                if (errno == EINTR) continue;
                close(fd);
                return NULL;
            }
            got += r;
        }
        pkt_t *p = (pkt_t *)buf;
        pthread_mutex_lock(&check_mtx);
        if (p->magic != MAGIC || p->writer_id >= NUM_W || p->seq >= MAX_SEEN || p->crc != pkt_crc(p)) {
            corrupt_cnt++;
        } else if (seen[p->writer_id][p->seq]) {
            dup_cnt++;
        } else {
            seen[p->writer_id][p->seq] = 1;
            total_recv++;
        }
        pthread_mutex_unlock(&check_mtx);
    }
}

static int test_tc10_stress(int seconds) {
    memset(seen, 0, sizeof(seen));
    memset(writer_sent, 0, sizeof(writer_sent));
    total_recv = corrupt_cnt = dup_cnt = stop_stress = 0;

    pthread_t wt[NUM_W], rt[NUM_R];
    int wid[NUM_W];
    printf("Starting TC10 stress test (4W-4R, atomic %dB packets) for %d seconds...\n", PKT_SIZE, seconds);
    int hold_fd = open(DEV0, O_WRONLY);
    for (int i = 0; i < NUM_R; i++) pthread_create(&rt[i], NULL, stress_reader, NULL);
    for (int i = 0; i < NUM_W; i++) { wid[i] = i; pthread_create(&wt[i], NULL, stress_writer, &wid[i]); }

    sleep(seconds);
    stop_stress = 1; printf("Time up, waiting for writers...\n"); fflush(stdout);
    for (int i = 0; i < NUM_W; i++) pthread_join(wt[i], NULL);
    if (hold_fd >= 0) close(hold_fd);
    printf("Writers done, waiting for readers...\n"); fflush(stdout); for (int i = 0; i < NUM_R; i++) pthread_join(rt[i], NULL);

    unsigned long total_sent = 0;
    for (int i = 0; i < NUM_W; i++) total_sent += writer_sent[i];
    char info[128];
    snprintf(info, sizeof(info), "sent=%lu recv=%lu corrupt=%lu dup=%lu",
             total_sent, total_recv, corrupt_cnt, dup_cnt);
    int ok = (total_sent > 0 && total_recv == total_sent && corrupt_cnt == 0 && dup_cnt == 0);
    report("TC10", "4W-4R 60s stress & <=64B atomicity", ok, info);
    return ok;
}

int main(int argc, char **argv) {
    int stress_sec = (argc > 1) ? atoi(argv[1]) : 60;
    printf("=== sbpipe Test Suite (stress=%ds) ===\n", stress_sec);
    test_tc01_fifo();
    test_tc02_isolation_lseek();
    test_tc03_blocking_read();
    test_tc04_eof();
    test_tc05_blocking_write();
    test_tc06_nonblock();
    test_tc07_signal_eintr();
    test_tc08_efault();
    test_tc09_poll();
    test_tc10_stress(stress_sec);
    printf("=== Summary: %s (failures=%d) ===\n", fail_count == 0 ? "ALL PASSED" : "FAILED", fail_count);
    return fail_count == 0 ? 0 : 1;
}
