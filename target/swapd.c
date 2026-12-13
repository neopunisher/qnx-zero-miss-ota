/*
 * swapd - live update of the running ACC controller with zero missed cycles.
 *
 *   swapd start  BIN [ARGS...]    start the first controller and wait until it owns /dev/brake
 *   swapd update BIN [ARGS...]    hot swap the running controller for BIN
 *   swapd naive  BIN [ARGS...]    the usual way, for comparison: stop the old one, start BIN
 *   swapd status
 *   swapd waitphase SEC           wait until the traffic pattern is SEC s into its 30 s loop (9 = lead car braking)
 *
 * options (before the verb): --shadow N (cycles, default 500) --probation N (default 1500)
 *   --max-div-over N (shadow/probation cycles allowed over tolerance, default 20)
 *   --log FILE (controller stdout/stderr, default /data/ota/accd.log) --prio P (default 45)
 *
 * The update protocol (docs/ARCHITECTURE.md):
 *   1. posix_spawn(BIN --join accd_<oldpid>): the new process registers with
 *      /dev/brake as a SHADOW, name_open()s the old one and MsgSend()s a
 *      snapshot request, which the old one answers with MsgReply() between two
 *      cycles. The new one imports (migrates) the state and replays any frames
 *      it missed, then computes every cycle without actuating.
 *   2. Shadow check: for --shadow cycles the actuator compares its command with
 *      the owner's, every cycle. Any miss or too much divergence aborts.
 *   3. Handoff: DCMD_BRAKE_HANDOFF. The actuator swaps the owner token between
 *      two cycles; the old version keeps running as a HOT STANDBY.
 *   4. Probation: for --probation cycles a PC_FAULT pulse from the actuator
 *      (missed or late command, NaN/envelope, process gone) or divergence from
 *      the standby rolls back: the token goes back to the old version at the
 *      next cycle boundary. The actuator already actuated the standby's command
 *      in every faulty cycle, so no cycle is lost.
 *   5. Commit: DCMD_BRAKE_RETIRE + ACCD_EXIT to the old version.
 *
 * QNX APIs: posix_spawn, ChannelCreate, MsgReceivePulse + TimerTimeout, devctl,
 * name_open/MsgSend, ClockCycles, slog2f, SCHED_FIFO.
 *
 * Copyright (c) 2026 Carter Cole. MIT licensed.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/slog2.h>
#include <sys/syspage.h>
#include <sys/wait.h>

#include "ota_proto.h"

extern char **environ;

static struct {
    unsigned shadow, probation, max_div_over, prio;
    const char *log;
} cfg = {500, 1500, 20, 45, "/data/ota/accd.log"};

static int fd = -1, chid = -1;
static uint64_t cps, t_start;
static slog2_buffer_t slog;

static double ms_since(uint64_t t0) { return (double)(ClockCycles() - t0) * 1e3 / (double)cps; }

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    char buf[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    printf("[swapd %8.2f ms] %s\n", ms_since(t_start), buf);
    fflush(stdout);
    if (slog)
        slog2c(slog, 0, SLOG2_INFO, buf);
}

static void mark(const char *fmt, ...)
{
    struct brake_mark m = {{0}};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m.text, sizeof m.text, fmt, ap);
    va_end(ap);
    devctl(fd, DCMD_BRAKE_MARK, &m, sizeof m, NULL);
}

static int status(struct brake_status *s)
{
    int e = devctl(fd, DCMD_BRAKE_STATUS, s, sizeof *s, NULL);
    if (e != EOK) {
        fprintf(stderr, "status: %s\n", strerror(e));
        exit(1);
    }
    return 0;
}

static struct brake_ctl_status *ctl_by_tok(struct brake_status *s, uint32_t tok)
{
    for (unsigned i = 0; i < s->nctl; i++)
        if (s->ctl[i].token == tok)
            return &s->ctl[i];
    return NULL;
}

static struct brake_ctl_status *ctl_by_pid(struct brake_status *s, pid_t pid)
{
    for (unsigned i = 0; i < s->nctl; i++)
        if (s->ctl[i].pid == pid)
            return &s->ctl[i];
    return NULL;
}

/* Wait up to ms for a pulse from the actuator. Returns the pulse code, 0 on timeout. */
static int wait_pulse(unsigned ms, int *value)
{
    struct _pulse p;
    uint64_t to = (uint64_t)ms * 1000000ull;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &to, NULL);
    if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1)
        return 0;
    if (value)
        *value = p.value.sival_int;
    return p.code;
}

/* argv + one extra flag (e.g. --claim) */
static char **with_flag(char **argv, char *flag)
{
    static char *v[24];
    int n = 0;
    v[n++] = argv[0];
    v[n++] = flag;
    for (int i = 1; argv[i] && n < 23; i++)
        v[n++] = argv[i];
    v[n] = NULL;
    return v;
}

static pid_t spawn_ctl(char **argv)
{
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, cfg.log, O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawnattr_init(&at);
    posix_spawnattr_setpgroup(&at, 0);           /* outlive this swapd and its session */
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    pid_t pid;
    int e = posix_spawn(&pid, argv[0], &fa, &at, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    if (e != 0) {
        logf_("posix_spawn %s: %s", argv[0], strerror(e));
        return -1;
    }
    return pid;
}

static int alive(pid_t pid)
{
    int st;
    if (waitpid(pid, &st, WNOHANG) == pid)
        return 0;
    return kill(pid, 0) == 0;
}

static void tell_exit(pid_t pid)
{
    char name[32];
    snprintf(name, sizeof name, "accd_%d", pid);
    int coid = name_open(name, 0);
    if (coid == -1) {
        kill(pid, SIGTERM);
        return;
    }
    struct accd_msg m = {.type = ACCD_EXIT};
    MsgSend(coid, &m, sizeof m, NULL, 0);
    name_close(coid);
}

/* Wait until pid is registered with the actuator; returns its token or 0. */
static uint32_t wait_registered(pid_t pid, unsigned ms)
{
    uint64_t t0 = ClockCycles();
    struct brake_status s;
    while (ms_since(t0) < ms) {
        status(&s);
        struct brake_ctl_status *c = ctl_by_pid(&s, pid);
        if (c)
            return c->token;
        if (!alive(pid))
            return 0;
        wait_pulse(2, NULL);
    }
    return 0;
}

static void result(const char *kind, const char *outcome, const struct brake_status *a, const struct brake_status *b,
                   const char *extra)
{
    printf("RESULT kind=%s outcome=%s missed_delta=%llu fallback_delta=%llu late_delta=%llu cycles=%llu..%llu %s\n",
           kind, outcome, (unsigned long long)(b->missed - a->missed), (unsigned long long)(b->fallback - a->fallback),
           (unsigned long long)(b->late - a->late), (unsigned long long)a->cycle, (unsigned long long)b->cycle, extra);
    fflush(stdout);
}

/* ---------------------------------------------------------------- verbs */

static int do_start(char **argv)
{
    struct brake_status s0, s;
    status(&s0);
    if (s0.owner_token) {
        logf_("the actuator already has an owner (token %u)", s0.owner_token);
        return 1;
    }
    pid_t pid = spawn_ctl(with_flag(argv, "--claim"));
    if (pid < 0)
        return 1;
    uint32_t tok = wait_registered(pid, 3000);
    if (!tok) { logf_("pid %d never registered", pid); return 1; }
    for (int i = 0; i < 300; i++) {
        status(&s);
        if (s.owner_token == tok)
            break;
        wait_pulse(2, NULL);
    }
    logf_("%s pid %d owns /dev/brake (token %u) from cycle %llu", argv[0], pid, tok, (unsigned long long)s.cycle);
    return 0;
}

static int do_naive(char **argv)
{
    struct brake_status s0, s;
    status(&s0);
    struct brake_ctl_status *old = ctl_by_tok(&s0, s0.owner_token);
    if (!old) { logf_("nothing to replace"); return 1; }
    pid_t oldpid = old->pid;
    uint32_t oldv = old->version;
    mark("naive: stop v%u", oldv);
    uint64_t t0 = ClockCycles();
    logf_("NAIVE restart: stopping v%u (pid %d) at cycle %llu", oldv, oldpid, (unsigned long long)s0.cycle);
    kill(oldpid, SIGTERM);
    for (int i = 0; i < 2000; i++) {                 /* wait for it to be gone */
        status(&s);
        if (!ctl_by_pid(&s, oldpid))
            break;
        wait_pulse(1, NULL);
    }
    logf_("old controller gone after %.2f ms; starting %s", ms_since(t0), argv[0]);
    pid_t pid = spawn_ctl(with_flag(argv, "--claim"));
    if (pid < 0)
        return 1;
    uint32_t tok = wait_registered(pid, 3000);
    for (int i = 0; tok && i < 3000; i++) {
        status(&s);
        if (s.owner_token == tok)
            break;
        wait_pulse(1, NULL);
    }
    wait_pulse(5, NULL);
    status(&s);
    logf_("new controller pid %d owns /dev/brake after %.2f ms, cold state (integrator reset)", pid, ms_since(t0));
    char extra[96];
    snprintf(extra, sizeof extra, "gap_ms=%.2f from=v%u", ms_since(t0), oldv);
    result("naive", s.owner_token == tok ? "restarted" : "failed", &s0, &s, extra);
    return 0;
}

static int do_update(char **argv)
{
    struct brake_status s0, s;
    status(&s0);
    struct brake_ctl_status *old = ctl_by_tok(&s0, s0.owner_token);
    if (!old) { logf_("no running controller owns /dev/brake"); return 1; }
    pid_t oldpid = old->pid;
    uint32_t oldtok = old->token, oldv = old->version;
    char oldname[32];
    snprintf(oldname, sizeof oldname, "accd_%d", oldpid);

    /* 1. spawn the new version, joined to the old one */
    char *nargv[24];
    int n = 0;
    nargv[n++] = argv[0];
    nargv[n++] = "--join";
    nargv[n++] = oldname;
    for (int i = 1; argv[i] && n < 22; i++)
        nargv[n++] = argv[i];
    nargv[n] = NULL;
    mark("update: spawn %s", argv[0]);
    uint64_t t0 = ClockCycles();
    logf_("UPDATE v%u (pid %d, token %u) -> %s, cycle %llu", oldv, oldpid, oldtok, argv[0],
          (unsigned long long)s0.cycle);
    pid_t pid = spawn_ctl(nargv);
    if (pid < 0)
        return 1;
    uint32_t tok = wait_registered(pid, 3000);
    if (!tok) {
        logf_("new pid %d did not register; aborted, v%u keeps running", pid, oldv);
        kill(pid, SIGKILL);
        status(&s);
        result("update", "aborted", &s0, &s, "reason=register");
        return 1;
    }
    status(&s);
    uint32_t newv = ctl_by_tok(&s, tok)->version;
    logf_("phase SPAWN  : pid %d registered as SHADOW, token %u, v%u, after %.2f ms (state snapshot via MsgSend to %s)",
          pid, tok, newv, ms_since(t0), oldname);

    /* 2. shadow: compare every cycle */
    uint64_t ts = ClockCycles();
    const char *abort_why = NULL;
    for (;;) {
        wait_pulse(10, NULL);
        status(&s);
        struct brake_ctl_status *c = ctl_by_tok(&s, tok);
        if (!c || !alive(pid)) { abort_why = "new version exited"; break; }
        if (c->div_over > cfg.max_div_over) { abort_why = "shadow output diverged"; break; }
        if (c->follow_missing > 5) { abort_why = "shadow missed cycles"; break; }
        if (c->follow_cycles >= cfg.shadow) break;
    }
    struct brake_ctl_status *c = ctl_by_tok(&s, tok);
    if (abort_why) {
        logf_("phase SHADOW : ABORT (%s), the new version never actuated", abort_why);
        if (c) devctl(fd, DCMD_BRAKE_RETIRE, &tok, sizeof tok, NULL);
        kill(pid, SIGKILL);
        mark("update: abort %s", abort_why);
        status(&s);
        result("update", "aborted", &s0, &s, "reason=shadow");
        return 1;
    }
    logf_("phase SHADOW : %llu cycles compared in %.0f ms, max |v%u - v%u| = %.3f m/s^2 (tol %.2f), %llu over",
          (unsigned long long)c->follow_cycles, ms_since(ts), newv, oldv, c->max_div, s.tol,
          (unsigned long long)c->div_over);
    double shadow_div = c->max_div;

    /* 3. atomic handoff at a cycle boundary */
    struct brake_handoff h = {.token = tok};
    int e = devctl(fd, DCMD_BRAKE_HANDOFF, &h, sizeof h, NULL);
    if (e != EOK) { logf_("handoff: %s", strerror(e)); return 1; }
    uint64_t handoff_cycle = h.at_cycle;
    mark("update: handoff to tok=%u", tok);
    logf_("phase HANDOFF: token %u owns /dev/brake from cycle %llu; v%u stays warm as HOT STANDBY", tok,
          (unsigned long long)handoff_cycle, oldv);

    /* 4. probation */
    struct brake_status sp;
    status(&sp);
    struct brake_ctl_status *o0 = ctl_by_tok(&sp, oldtok);
    uint64_t div_over0 = o0 ? o0->div_over : 0;
    const char *fault = NULL;
    uint64_t fault_cycle = 0;
    for (;;) {
        int v = 0;
        int code = wait_pulse(10, &v);
        status(&s);
        if (code == PC_FAULT && s.last_fault_token == tok) {
            static const char *names[] = {"none", "missed/late command (overrun)", "NaN / out of envelope",
                                          "process died", "divergence"};
            fault = names[v < 5 && v >= 0 ? v : 0];
            fault_cycle = s.last_fault_cycle;
            break;
        }
        struct brake_ctl_status *o = ctl_by_tok(&s, oldtok);
        if (o && o->div_over - div_over0 > cfg.max_div_over) {
            fault = "diverged from the standby";
            fault_cycle = s.cycle;
            break;
        }
        if (!alive(pid)) { fault = "process died"; fault_cycle = s.cycle; break; }
        if (s.cycle >= handoff_cycle + cfg.probation) break;
    }

    if (fault) {
        /* 5a. rollback: the token goes back to the standby at the next boundary */
        struct brake_handoff rb = {.token = oldtok};
        devctl(fd, DCMD_BRAKE_HANDOFF, &rb, sizeof rb, NULL);
        mark("update: ROLLBACK (%s)", fault);
        logf_("phase PROBATION: FAULT at cycle %llu: v%u %s", (unsigned long long)fault_cycle, newv, fault);
        logf_("phase ROLLBACK: token %u (v%u) owns /dev/brake again from cycle %llu (%llu cycles after the fault)",
              oldtok, oldv, (unsigned long long)rb.at_cycle, (unsigned long long)(rb.at_cycle - fault_cycle));
        for (int i = 0; i < 50; i++) {
            status(&s);
            if (s.owner_token == oldtok)
                break;
            wait_pulse(1, NULL);
        }
        devctl(fd, DCMD_BRAKE_RETIRE, &tok, sizeof tok, NULL);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        wait_pulse(5, NULL);
        status(&s);
        char extra[160];
        snprintf(extra, sizeof extra, "from=v%u to=v%u handoff=%llu fault_cycle=%llu rollback_cycle=%llu",
                 oldv, newv, (unsigned long long)handoff_cycle, (unsigned long long)fault_cycle,
                 (unsigned long long)rb.at_cycle);
        logf_("v%u retired and killed; v%u never stopped. missed cycles during the whole update: %llu", newv, oldv,
              (unsigned long long)(s.missed - s0.missed));
        result("update", "rolled_back", &s0, &s, extra);
        return 3;
    }

    /* 5b. commit */
    logf_("phase PROBATION: %u cycles clean", cfg.probation);
    devctl(fd, DCMD_BRAKE_RETIRE, &oldtok, sizeof oldtok, NULL);
    tell_exit(oldpid);
    mark("update: commit v%u", newv);
    status(&s);
    logf_("phase COMMIT : v%u retired (ACCD_EXIT), v%u is the only controller. total %.0f ms, missed cycles: %llu",
          oldv, newv, ms_since(t0), (unsigned long long)(s.missed - s0.missed));
    char extra[160];
    snprintf(extra, sizeof extra, "from=v%u to=v%u handoff=%llu shadow_max_div=%.4f total_ms=%.0f", oldv, newv,
             (unsigned long long)handoff_cycle, shadow_div, ms_since(t0));
    result("update", "committed", &s0, &s, extra);
    return 0;
}

/* wait until the simulated time (cycle / 1000 s) modulo 30 s reaches sec, e.g. 9.0 = the lead car is braking */
static int do_waitphase(double sec)
{
    struct brake_status s;
    uint64_t want = (uint64_t)(sec * 1000.0);
    for (;;) {
        status(&s);
        uint64_t ph = s.cycle % 30000u;
        if (ph >= want && ph < want + 200)
            break;
        uint64_t wait_ms = ph < want ? want - ph : 30000u - ph + want;
        wait_pulse(wait_ms > 50 ? (unsigned)(wait_ms - 20) : 1, NULL);
    }
    logf_("cycle %llu: simulated time %.3f s into the 30 s traffic pattern", (unsigned long long)s.cycle,
          (double)(s.cycle % 30000u) / 1000.0);
    return 0;
}

static int do_status(void)
{
    struct brake_status s;
    status(&s);
    static const char *roles[] = {"-", "ACTIVE", "SHADOW", "STANDBY"};
    printf("cycle %llu  owner token %u  missed %llu  fallback %llu  late %llu  rejected %llu  envelope %llu  handoffs %llu\n",
           (unsigned long long)s.cycle, s.owner_token, (unsigned long long)s.missed, (unsigned long long)s.fallback,
           (unsigned long long)s.late, (unsigned long long)s.rejected, (unsigned long long)s.envelope,
           (unsigned long long)s.handoffs);
    for (unsigned i = 0; i < s.nctl; i++)
        printf("  token %-3u pid %-8d v%u  %-7s cmds %llu\n", s.ctl[i].token, s.ctl[i].pid, s.ctl[i].version,
               roles[s.ctl[i].role & 3], (unsigned long long)s.ctl[i].cmds);
    return 0;
}

int main(int argc, char **argv)
{
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "--shadow") && i + 1 < argc) cfg.shadow = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--probation") && i + 1 < argc) cfg.probation = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-div-over") && i + 1 < argc) cfg.max_div_over = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) cfg.log = argv[++i];
        else if (!strcmp(argv[i], "--prio") && i + 1 < argc) cfg.prio = (unsigned)atoi(argv[++i]);
        else break;
    }
    if (i >= argc) {
        fprintf(stderr, "usage: swapd [opts] start|update|naive BIN [ARGS...] | status\n");
        return 2;
    }
    const char *verb = argv[i++];
    cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    t_start = ClockCycles();
    struct sched_param sp = {.sched_priority = (int)cfg.prio};
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    slog2_buffer_set_config_t sc = {0};
    sc.buffer_set_name = "ota-swapd";
    sc.num_buffers = 1;
    sc.verbosity_level = SLOG2_INFO;
    sc.buffer_config[0].buffer_name = "main";
    sc.buffer_config[0].num_pages = 2;
    if (slog2_register(&sc, &slog, 0) == -1)
        slog = NULL;

    fd = open(BRAKE_PATH, O_RDWR);
    if (fd == -1) { perror(BRAKE_PATH); return 1; }
    if (!strcmp(verb, "status"))
        return do_status();
    if (i >= argc) { fprintf(stderr, "%s needs an argument\n", verb); return 2; }
    if (!strcmp(verb, "waitphase")) { chid = ChannelCreate(_NTO_CHF_PRIVATE); return do_waitphase(atof(argv[i])); }
    chid = ChannelCreate(0);
    int32_t c32 = chid;
    devctl(fd, DCMD_BRAKE_SUBSCRIBE, &c32, sizeof c32, NULL);
    if (!strcmp(verb, "start")) return do_start(&argv[i]);
    if (!strcmp(verb, "update")) return do_update(&argv[i]);
    if (!strcmp(verb, "naive")) return do_naive(&argv[i]);
    fprintf(stderr, "unknown verb %s\n", verb);
    return 2;
}
