/*
 * accd - adaptive cruise control controller. One source, three builds:
 *   accd-v1      PI gap control + relative-speed feedback
 *   accd-v2      + radar low-pass filters and a jerk limit (the update)
 *   accd-v3bad   v2's law with a latent fault that only shows once it owns
 *                the actuator (-DACCD_BUGGY): after --bug-after active cycles it
 *                either overruns its budget (--bug overrun, default) or outputs
 *                NaN (--bug nan). Used to demonstrate automatic rollback.
 *
 * QNX APIs used here:
 *   name_attach("accd_<pid>")  the controller's channel: release pulses from
 *                              the actuator, snapshot requests, swapd messages
 *   name_open + MsgSend        (--join) ask the running version for its state
 *   MsgReceive / MsgReply      reply to a successor's snapshot request between
 *                              two cycles, so the state is cycle-consistent
 *   TimerTimeout               watchdog on the release pulses
 *   devctl / write             /dev/brake: register, fetch frames, command
 *   pthread_setschedparam      SCHED_FIFO
 *   ClockCycles                compute-time measurement
 *
 * usage: accd [--join NAME] [--claim] [--prio 50] [--bug overrun|nan] [--bug-after N]
 *
 * Copyright (c) 2026 Carter Cole. MIT licensed.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "ota_proto.h"
#include "accd_law.h"
#include "dlog.h"

#ifndef ACCD_VERSION
#define ACCD_VERSION 1
#endif
#if ACCD_VERSION >= 2
#define STATE_SCHEMA ACCD_STATE_SCHEMA_V2
#else
#define STATE_SCHEMA ACCD_STATE_SCHEMA_V1
#endif

static int fd = -1;
static uint32_t token;
static struct law_state law;
static uint64_t last_cycle, seq, active_cycles;
static uint64_t cps;
static char tag[32];
static int bug_nan;
static uint64_t bug_after = 1500;

static double compute(const struct brake_frame *f)
{
#if ACCD_VERSION >= 2
    return law_v2(&law, f->gap_m, f->vrel_mps, f->v_mps);
#else
    return law_v1(&law, f->gap_m, f->vrel_mps, f->v_mps);
#endif
}

static int get_frame(uint64_t cycle, struct brake_frame *f)
{
    memset(f, 0, sizeof *f);
    f->cycle = cycle;
    return devctl(fd, DCMD_BRAKE_GETFRAME, f, sizeof *f, NULL);
}

static void spin_us(unsigned us)
{
    uint64_t end = ClockCycles() + (uint64_t)us * cps / 1000000u;
    while (ClockCycles() < end) {
    }
}

static void on_tick(uint64_t c, int active)
{
    struct brake_frame f;
    if (c <= last_cycle)
        return;                                 /* already covered by the snapshot */
    /* catch up on cycles we did not see (only after a join): replay their frames */
    while (last_cycle + 1 < c) {
        if (get_frame(last_cycle + 1, &f) == EOK)
            (void)compute(&f);
        last_cycle++;
    }
    uint64_t t0 = ClockCycles();
    if (get_frame(c, &f) != EOK) {
        last_cycle = c;
        return;
    }
    double a = compute(&f);
    last_cycle = c;
    if (active)
        active_cycles++;
#ifdef ACCD_BUGGY
    /* The latent bug: a "trip logger" that only runs on the active path and
     * blocks the loop once its buffer fills, or a divide by a stale estimate. */
    if (active && active_cycles > bug_after) {
        if (bug_nan)
            a = a / 0.0 * 0.0;                  /* NaN */
        else
            spin_us(2500);                      /* 2.5 ms: blows the 1 ms period */
    }
#else
    (void)spin_us;
#endif
    struct brake_cmd cmd = {.magic = BRAKE_CMD_MAGIC, .token = token, .cycle = c, .a_cmd = a,
                            .version = ACCD_VERSION};
    cmd.compute_ns = (uint32_t)((ClockCycles() - t0) * 1000000000ull / cps);
    if (write(fd, &cmd, sizeof cmd) == (ssize_t)sizeof cmd)
        seq++;
}

static void fill_state(struct accd_state *s)
{
    memset(s, 0, sizeof *s);
    s->schema = STATE_SCHEMA;
    s->version = ACCD_VERSION;
    s->last_cycle = last_cycle;
    s->seq = seq;
    s->integ = law.integ;
    s->a_prev = law.a_prev;
    s->vrel_filt = law.vrel_filt;
    s->gap_filt = law.gap_filt;
}

/* State migration: import whatever schema the running version speaks. */
static void import_state(const struct accd_state *s)
{
    memset(&law, 0, sizeof law);
    law.integ = s->integ;
    law.a_prev = s->a_prev;
    if (s->schema >= ACCD_STATE_SCHEMA_V2 && STATE_SCHEMA >= ACCD_STATE_SCHEMA_V2) {
        law.vrel_filt = s->vrel_filt;
        law.gap_filt = s->gap_filt;
        law.filt_init = 1;
    }
    /* schema 1 -> 2: filters start from the first frame (law_v2 does that) */
    last_cycle = s->last_cycle;
    seq = s->seq;
}

int main(int argc, char **argv)
{
    const char *join = NULL;
    int claim = 0, prio = 50;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--join") && i + 1 < argc) join = argv[++i];
        else if (!strcmp(argv[i], "--claim")) claim = 1;
        else if (!strcmp(argv[i], "--prio") && i + 1 < argc) prio = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bug") && i + 1 < argc) bug_nan = !strcmp(argv[++i], "nan");
        else if (!strcmp(argv[i], "--bug-after") && i + 1 < argc) bug_after = strtoull(argv[++i], NULL, 0);
        else { fprintf(stderr, "usage: %s [--join NAME] [--claim] [--prio P] [--bug overrun|nan] [--bug-after N]\n", argv[0]); return 2; }
    }
    cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    snprintf(tag, sizeof tag, "accd v%d pid %d", ACCD_VERSION, getpid());
    struct sched_param sp = {.sched_priority = prio};
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    char name[32];
    snprintf(name, sizeof name, "accd_%d", getpid());
    name_attach_t *att = name_attach(NULL, name, 0);
    if (!att) { perror("name_attach"); return 1; }
    fd = open(BRAKE_PATH, O_RDWR);
    if (fd == -1) { perror(BRAKE_PATH); return 1; }

    struct brake_register reg = {.chid = att->chid, .version = ACCD_VERSION, .flags = claim ? REG_CLAIM_IF_FREE : 0};
    int err = devctl(fd, DCMD_BRAKE_REGISTER, &reg, sizeof reg, NULL);
    if (err != EOK) { fprintf(stderr, "[%s] register: %s\n", tag, strerror(err)); return 1; }
    token = reg.token;
    last_cycle = reg.cycle;
    dlog_start("", NULL);       /* from here on nothing in the loop touches the disk */

    if (join) {
        /* ask the running version for its state; it replies between two cycles */
        uint64_t t0 = ClockCycles();
        int coid = name_open(join, 0);
        if (coid == -1) { fprintf(stderr, "[%s] name_open %s: %s\n", tag, join, strerror(errno)); return 1; }
        struct accd_msg m = {.type = ACCD_SNAPSHOT};
        struct accd_state s;
        if (MsgSend(coid, &m, sizeof m, &s, sizeof s) == -1) {
            fprintf(stderr, "[%s] snapshot from %s: %s\n", tag, join, strerror(errno));
            return 1;
        }
        name_close(coid);
        import_state(&s);
        dlog("[%s] token %u, joined %s: state schema %u (v%u) at cycle %llu imported as schema %u in %.0f us",
               tag, token, join, s.schema, s.version, (unsigned long long)s.last_cycle, STATE_SCHEMA,
               (double)(ClockCycles() - t0) * 1e6 / (double)cps);
    } else {
        dlog("[%s] token %u, cold start at cycle %llu%s", tag, token, (unsigned long long)reg.cycle,
               claim ? ", claiming the actuator" : "");
    }

    union {
        struct _pulse pulse;
        struct accd_msg m;
        struct _io_connect conn;
        uint16_t type;
        char buf[256];
    } msg;
    int quiet_ms = 0;
    for (;;) {
        uint64_t to = 20000000ull;     /* 20 ms without a release pulse = actuator stalled */
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &to, NULL);
        struct _msg_info info;
        int rcvid = MsgReceive(att->chid, &msg, sizeof msg, &info);
        if (rcvid == -1) {
            if (errno == ETIMEDOUT) {
                quiet_ms += 20;
                if (quiet_ms >= 2000) {
                    dlog("[%s] no release pulse for 2 s, exiting", tag);
                    break;
                }
                continue;
            }
            if (errno == EINTR)
                continue;
            perror("MsgReceive");
            break;
        }
        if (rcvid == 0) {
            int code = msg.pulse.code;
            if (code == PC_TICK_ACTIVE || code == PC_TICK_FOLLOW) {
                quiet_ms = 0;
                on_tick((uint32_t)msg.pulse.value.sival_int, code == PC_TICK_ACTIVE);
            } else if (code == PC_STOP) {
                dlog("[%s] actuator stopped", tag);
                break;
            } else if (code == _PULSE_CODE_DISCONNECT) {
                ConnectDetach(msg.pulse.scoid);
            }
            continue;
        }
        if (msg.type == _IO_CONNECT) {           /* name_open() handshake */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type > _IO_BASE && msg.type <= _IO_MAX) {
            MsgError(rcvid, ENOSYS);
            continue;
        }
        switch (msg.m.type) {
        case ACCD_SNAPSHOT: {
            struct accd_state s;
            fill_state(&s);
            MsgReply(rcvid, EOK, &s, sizeof s);
            dlog("[%s] snapshot at cycle %llu given to pid %d", tag, (unsigned long long)last_cycle, info.pid);
            break;
        }
        case ACCD_PING: {
            struct accd_ping_reply r = {.version = ACCD_VERSION, .last_cycle = last_cycle, .seq = seq};
            MsgReply(rcvid, EOK, &r, sizeof r);
            break;
        }
        case ACCD_EXIT:
            MsgReply(rcvid, EOK, NULL, 0);
            dlog("[%s] retired after %llu commands", tag, (unsigned long long)seq);
            close(fd);
            dlog_flush();
            name_detach(att, 0);
            return 0;
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
    close(fd);
    name_detach(att, 0);
    dlog_flush();
    return 0;
}
