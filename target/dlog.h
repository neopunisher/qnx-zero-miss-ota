/*
 * dlog.h - deferred logging for real-time threads. dlog() only formats the
 * line into a memory ring; a low-priority logger thread does the printf (to a
 * file on disk) and slog2. Learned the hard way: an fflush() to the QNX6 data
 * partition from inside the 1 kHz tick thread took up to ~1 ms in the VM and
 * made the handoff cycle miss its deadline (results/run1, see README).
 *
 * Copyright (c) 2026 Carter Cole. MIT licensed.
 */
#ifndef DLOG_H
#define DLOG_H
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/slog2.h>

#define DLOG_LINES 128
#define DLOG_LEN   240
static struct {
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    char line[DLOG_LINES][DLOG_LEN];
    unsigned head, tail, dropped;
    const char *prefix;
    slog2_buffer_t slog;
} dlog_q = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, {{0}}, 0, 0, 0, "", NULL};

__attribute__((format(printf, 1, 2))) static void dlog(const char *fmt, ...)
{
    pthread_mutex_lock(&dlog_q.mtx);
    if (dlog_q.head - dlog_q.tail < DLOG_LINES) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(dlog_q.line[dlog_q.head % DLOG_LINES], DLOG_LEN, fmt, ap);
        va_end(ap);
        dlog_q.head++;
        pthread_cond_signal(&dlog_q.cv);
    } else {
        dlog_q.dropped++;
    }
    pthread_mutex_unlock(&dlog_q.mtx);
}

static void *dlog_thread(void *arg)
{
    (void)arg;
    struct sched_param sp = {.sched_priority = 8};
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    pthread_setname_np(pthread_self(), "dlog");
    char buf[DLOG_LEN];
    for (;;) {
        pthread_mutex_lock(&dlog_q.mtx);
        while (dlog_q.head == dlog_q.tail)
            pthread_cond_wait(&dlog_q.cv, &dlog_q.mtx);
        snprintf(buf, sizeof buf, "%s", dlog_q.line[dlog_q.tail % DLOG_LINES]);
        dlog_q.tail++;
        pthread_mutex_unlock(&dlog_q.mtx);
        printf("%s%s\n", dlog_q.prefix, buf);
        fflush(stdout);
        if (dlog_q.slog)
            slog2c(dlog_q.slog, 0, SLOG2_INFO, buf);
    }
    return NULL;
}

/* flush what is queued (call before exit, from a non-RT context) */
static void dlog_flush(void)
{
    pthread_mutex_lock(&dlog_q.mtx);
    while (dlog_q.tail != dlog_q.head) {
        printf("%s%s\n", dlog_q.prefix, dlog_q.line[dlog_q.tail % DLOG_LINES]);
        dlog_q.tail++;
    }
    fflush(stdout);
    pthread_mutex_unlock(&dlog_q.mtx);
}

static void dlog_start(const char *prefix, slog2_buffer_t slog)
{
    dlog_q.prefix = prefix;
    dlog_q.slog = slog;
    pthread_t t;
    pthread_create(&t, NULL, dlog_thread, NULL);
}
#endif
