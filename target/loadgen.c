/*
 * loadgen - background load for the demo: N CPU-bound threads at a low
 * SCHED_FIFO priority plus one thread doing small file writes, i.e. the kind
 * of work (logging, downloading the update, compression) that runs on an ECU
 * while it is being updated. Runs until killed.
 *
 * usage: loadgen [--threads N] [--prio P] [--duty PCT]
 *
 * Copyright (c) 2026 Carter Cole. MIT licensed.
 */
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int prio = 10;
static int duty = 100;              /* % of each 10 ms window a spinner burns */

static void set_prio(void)
{
    struct sched_param sp = {.sched_priority = prio};
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

static void *spin(void *arg)
{
    (void)arg;
    set_prio();
    volatile unsigned long x = 0;
    struct timespec a, b;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &a);
        do {
            for (int i = 0; i < 1000; i++)
                x++;
            clock_gettime(CLOCK_MONOTONIC, &b);
        } while ((b.tv_sec - a.tv_sec) * 1000000000L + (b.tv_nsec - a.tv_nsec) < duty * 100000L);
        if (duty < 100)
            usleep((useconds_t)((100 - duty) * 100));
    }
    return NULL;
}

static void *io(void *arg)
{
    (void)arg;
    set_prio();
    char buf[4096];
    memset(buf, 0x5a, sizeof buf);
    for (;;) {
        int fd = open("/tmp/loadgen.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            for (int i = 0; i < 256; i++)
                if (write(fd, buf, sizeof buf) < 0)
                    break;
            close(fd);
        }
        usleep(2000);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int n = 2;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--threads") && i + 1 < argc) n = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--prio") && i + 1 < argc) prio = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--duty") && i + 1 < argc) duty = atoi(argv[++i]);
    }
    pthread_t t;
    for (int i = 0; i < n; i++)
        pthread_create(&t, NULL, spin, NULL);
    pthread_create(&t, NULL, io, NULL);
    printf("[loadgen] %d spinning threads (%d%% duty) + 1 I/O thread at SCHED_FIFO %d\n", n, duty, prio);
    fflush(stdout);
    pause();
    return 0;
}
