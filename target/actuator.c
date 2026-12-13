/*
 * actuator - the brake/throttle actuator of a simulated car with adaptive
 * cruise control, as a QNX resource manager at /dev/brake, plus the
 * deadline monitor.
 *
 *   resmgr_attach / iofunc_*   /dev/brake: write() a struct brake_cmd,
 *                              devctl() to register, hand off, read status
 *   timer_create(SIGEV_PULSE)  the 1 kHz release clock (TimerSettime
 *     + TimerSettime            TIMER_ABSTIME|TIMER_PRECISE, re-armed per cycle)
 *   pthread_setschedparam      tick thread SCHED_FIFO 63
 *   ConnectAttach + MsgSendPulse  release pulse to each registered controller,
 *                              fault pulse to the update supervisor
 *   ClockCycles                timestamps every command and release
 *   slog2f                     handoffs and faults go to the system log
 *
 * Every cycle k the tick thread
 *   1. closes cycle k-1: actuates the owner's command if it is there, finite
 *      and inside the envelope; otherwise the hot standby's or shadow's command
 *      for the same cycle (a "fallback" cycle, not a miss); otherwise holds the
 *      last command and counts a MISSED cycle;
 *   2. compares every follower's command with the owner's (divergence);
 *   3. applies a pending ownership handoff (so the switch is atomic between
 *      two cycles);
 *   4. steps the vehicle model, publishes the sensor frame for cycle k and
 *      pulses every controller: the oldest generation at priority 50, a newer
 *      (unproven) one at 49, so a runaway update cannot starve its fallback.
 *
 * usage: actuator [--csv FILE] [--duration-s N] [--tol 0.30] [--prio 63]
 *
 * Copyright (c) 2026 Carter Cole. MIT licensed.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/slog2.h>
#include <sys/syspage.h>

#include "ota_proto.h"
#include "accd_law.h"

#define PULSE_RELEASE (_PULSE_CODE_MINAVAIL + 9)
#define TICK_LEAD_NS  50000ull
#define MAX_MARKS     8192
#define CTL_PRIO      50     /* controllers' release priority */

struct ctl {
    int      used;
    uint32_t token;
    pid_t    pid;
    int      coid;
    uint32_t version;
    uint32_t role;
    void    *ocb;
    /* the command for the open cycle */
    int      have, valid;
    double   a;
    uint64_t arr_cc;
    struct brake_ctl_status st;
};

struct rec {                    /* one row of the per-cycle CSV */
    uint32_t cycle;
    uint16_t owner;
    char     src;               /* A active, F fallback (standby/shadow), M missed */
    char     nfollow;
    float    a, lat_a, lat_f, div, gap, v, vl, aact, wake;
};

static struct {
    const char *csv;
    double duration_s;
    double tol;
    int prio;
} cfg = { NULL, 0, 0.30, 63 };

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static struct ctl ctls[OTA_MAX_CTL];
static uint32_t owner_tok, pending_tok, next_tok = 1;
static int ever_owned;               /* cycles before the first owner are not misses */
static uint64_t cur_cycle;            /* last released cycle */
static uint64_t rel_cc;               /* ClockCycles() at its release */
static struct brake_frame ring[OTA_FRAME_RING];
static struct plant plant;
static double a_applied;
static struct brake_status st;        /* counters (ctl[] filled on demand) */
static int sub_coid = -1;             /* swapd's channel for PC_FAULT */
static void *sub_ocb;
static uint64_t last_fault_pulse_cycle;
static struct rec *recs;
static size_t nrec, maxrec;
static struct { uint64_t cycle; char text[56]; } marks[MAX_MARKS];
static size_t nmarks;
static volatile sig_atomic_t stop_flag;
static pthread_t main_tid;
static uint64_t cps;                  /* ClockCycles per second */
static slog2_buffer_t slog;

#include "dlog.h"
#define logf_ dlog

static inline double cc_us(uint64_t d) { return (double)d * 1e6 / (double)cps; }

static struct ctl *find_tok(uint32_t tok)
{
    if (!tok)
        return NULL;
    for (int i = 0; i < OTA_MAX_CTL; i++)
        if (ctls[i].used && ctls[i].token == tok)
            return &ctls[i];
    return NULL;
}

static void add_mark(uint64_t cycle, const char *text)
{
    if (nmarks < MAX_MARKS) {
        marks[nmarks].cycle = cycle;
        snprintf(marks[nmarks].text, sizeof marks[nmarks].text, "%s", text);
        nmarks++;
    }
}

static void remove_ctl(struct ctl *c, const char *why)
{
    if (c->coid != -1)
        ConnectDetach(c->coid);
    logf_("cycle %llu: controller token %u pid %d v%u removed (%s)", (unsigned long long)cur_cycle, c->token,
          c->pid, c->version, why);
    if (owner_tok == c->token)
        owner_tok = 0;
    if (pending_tok == c->token)
        pending_tok = 0;
    memset(c, 0, sizeof *c);
    c->coid = -1;
}

static void send_fault(enum ota_fault f, uint32_t tok)
{
    st.last_fault = f;
    st.last_fault_token = tok;
    st.last_fault_cycle = cur_cycle;
    if (sub_coid != -1 && cur_cycle >= last_fault_pulse_cycle + 5) {
        last_fault_pulse_cycle = cur_cycle;
        st.faults++;
        MsgSendPulse(sub_coid, cfg.prio - 1, PC_FAULT, (int)f);
    }
}

/* ---------------------------------------------------------------- the tick */

/* close cycle cur_cycle, hand off if asked, release cur_cycle + 1 */
static void cycle_boundary(double wake_us)
{
    pthread_mutex_lock(&mtx);
    uint64_t k = cur_cycle;
    struct ctl *own = find_tok(owner_tok);
    char src = 'M';
    double a = a_applied;
    float lat_a = -1, lat_f = -1, divmax = -1;
    int nfollow = 0;

    int own_ok = own && own->have && own->valid;
    if (own_ok) {
        src = 'A';
        a = own->a;
        lat_a = (float)cc_us(own->arr_cc - rel_cc);
    }
    /* best follower: the standby first (it is the proven version), then a shadow */
    struct ctl *fb = NULL;
    for (int pass = 0; pass < 2 && !fb; pass++)
        for (int i = 0; i < OTA_MAX_CTL; i++) {
            struct ctl *c = &ctls[i];
            if (!c->used || c == own || !c->have || !c->valid)
                continue;
            if ((pass == 0 && c->role == ROLE_STANDBY) || (pass == 1 && c->role == ROLE_SHADOW)) {
                fb = c;
                break;
            }
        }
    if (k > 0 && !own_ok && ever_owned) {
        if (fb) {
            src = 'F';
            a = fb->a;
            st.fallback++;
        } else {
            st.missed++;
        }
        if (own)
            send_fault(own->have ? FAULT_ACTIVE_ENVELOPE : FAULT_ACTIVE_MISSING, own->token);
    }
    /* compare followers with the owner */
    for (int i = 0; i < OTA_MAX_CTL; i++) {
        struct ctl *c = &ctls[i];
        if (!c->used || c == own || k == 0)
            continue;
        nfollow++;
        if (c->have) {
            float l = (float)cc_us(c->arr_cc - rel_cc);
            if (lat_f < 0 || l > lat_f)
                lat_f = l;
        } else {
            c->st.follow_missing++;
        }
        if (own_ok && c->have && c->valid) {
            double d = fabs(c->a - own->a);
            c->st.follow_cycles++;
            if (d > c->st.max_div)
                c->st.max_div = d;
            if (d > cfg.tol)
                c->st.div_over++;
            if (d > divmax)
                divmax = (float)d;
        }
    }
    if (recs && nrec < maxrec && k > 0 && ever_owned) {
        struct rec *r = &recs[nrec++];
        r->cycle = (uint32_t)k;
        r->owner = (uint16_t)owner_tok;
        r->src = src;
        r->nfollow = (char)nfollow;
        r->a = (float)a;
        r->lat_a = lat_a;
        r->lat_f = lat_f;
        r->div = divmax;
        r->gap = (float)plant.gap;
        r->v = (float)plant.v;
        r->vl = (float)plant.vl;
        r->aact = (float)plant.a;
        r->wake = (float)wake_us;
    }
    for (int i = 0; i < OTA_MAX_CTL; i++)
        ctls[i].have = 0;

    /* atomic handoff between cycle k and k+1 */
    if (pending_tok) {
        struct ctl *nw = find_tok(pending_tok);
        if (nw) {
            if (own)
                own->role = ROLE_STANDBY;
            nw->role = ROLE_ACTIVE;
            owner_tok = nw->token;
            ever_owned = 1;
            st.handoffs++;
            char t[56];
            snprintf(t, sizeof t, "owner=%u v%u", nw->token, nw->version);
            add_mark(k + 1, t);
            logf_("cycle %llu: owner token %u (v%u) -> %u (v%u)", (unsigned long long)(k + 1),
                  own ? own->token : 0, own ? own->version : 0, nw->token, nw->version);
        }
        pending_tok = 0;
    }

    /* advance the car and release cycle k+1 */
    a_applied = a;
    plant_step(&plant, a);
    k++;
    struct brake_frame *f = &ring[k % OTA_FRAME_RING];
    f->cycle = k;
    f->t_ns = k * OTA_PERIOD_NS;
    plant_sense(&plant, &f->gap_m, &f->vrel_mps, &f->v_mps, &f->a_mps2);
    cur_cycle = k;
    rel_cc = ClockCycles();
    /* Release priority: the oldest generation (the proven version) runs at
     * CTL_PRIO, any newer one (shadow, or active on probation) one below, so a
     * runaway update can never take the CPU from its own fallback. A pulse's
     * priority is the priority the controller runs this cycle at. */
    uint32_t oldest = 0;
    for (int i = 0; i < OTA_MAX_CTL; i++)
        if (ctls[i].used && (!oldest || ctls[i].token < oldest))
            oldest = ctls[i].token;
    int coids[OTA_MAX_CTL], codes[OTA_MAX_CTL], prios[OTA_MAX_CTL], n = 0;
    for (int i = 0; i < OTA_MAX_CTL; i++)
        if (ctls[i].used) {
            coids[n] = ctls[i].coid;
            prios[n] = ctls[i].token == oldest ? CTL_PRIO : CTL_PRIO - 1;
            codes[n++] = ctls[i].token == owner_tok ? PC_TICK_ACTIVE : PC_TICK_FOLLOW;
        }
    pthread_mutex_unlock(&mtx);
    for (int i = 0; i < n; i++)
        MsgSendPulse(coids[i], prios[i], codes[i], (int)(uint32_t)k);
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void *tick_main(void *arg)
{
    (void)arg;
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    pthread_setname_np(pthread_self(), "tick");
    struct sched_param sp = {.sched_priority = cfg.prio};
    int err = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (err != EOK)
        logf_("SCHED_FIFO %d: %s", cfg.prio, strerror(err));

    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, cfg.prio, PULSE_RELEASE, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        logf_("timer_create: %s", strerror(errno));
        exit(1);
    }
    int flags = TIMER_ABSTIME | TIMER_PRECISE;
    struct _itimer it = {.nsec = now_ns() + OTA_PERIOD_NS, .interval_nsec = 0};
    if (TimerSettime(tid, flags, &it, NULL) == -1) {
        flags = TIMER_ABSTIME;
        TimerSettime(tid, flags, &it, NULL);
    }
    struct _pulse p;
    while (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1 && errno == EINTR) {
    }
    /* release just before a kernel tick, as the first entry's servo does */
    uint64_t next = now_ns() + 2 * OTA_PERIOD_NS - TICK_LEAD_NS;
    uint64_t t0 = next;
    for (;;) {
        it.nsec = next;
        TimerSettime(tid, flags, &it, NULL);
        while (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1 && errno == EINTR) {
        }
        double wake_us = (double)(int64_t)(now_ns() - next) / 1e3;   /* release latency */
        if (stop_flag || (cfg.duration_s > 0 && (next - t0) >= (uint64_t)(cfg.duration_s * 1e9)))
            break;
        cycle_boundary(wake_us);
        next += OTA_PERIOD_NS;
        uint64_t now = now_ns();
        while (next + OTA_PERIOD_NS <= now) {   /* we lost whole periods (VM descheduled): keep phase */
            next += OTA_PERIOD_NS;
            st.skipped_periods++;
        }
    }
    pthread_mutex_lock(&mtx);
    for (int i = 0; i < OTA_MAX_CTL; i++)
        if (ctls[i].used)
            MsgSendPulse(ctls[i].coid, CTL_PRIO, PC_STOP, 0);
    if (sub_coid != -1)
        MsgSendPulse(sub_coid, 50, PC_STOP, 0);
    pthread_mutex_unlock(&mtx);
    stop_flag = 1;
    pthread_kill(main_tid, SIGTERM);
    return NULL;
}

/* ------------------------------------------------------------ resource manager */

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t io_funcs;
static iofunc_attr_t attr;

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    uint64_t arr = ClockCycles();
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    size_t n = _IO_WRITE_GET_NBYTES(msg);
    struct brake_cmd cmd;
    if (n != sizeof cmd)
        return EINVAL;
    if (resmgr_msgread(ctp, &cmd, sizeof cmd, sizeof msg->i) != (ssize_t)sizeof cmd)
        return EFAULT;
    if (cmd.magic != BRAKE_CMD_MAGIC)
        return EINVAL;
    int ret = EOK;
    pthread_mutex_lock(&mtx);
    struct ctl *c = find_tok(cmd.token);
    if (!c || c->pid != ctp->info.pid) {
        st.rejected++;                      /* stale generation or someone else's token */
        ret = EPERM;
    } else if (cmd.cycle < cur_cycle) {
        st.late++;                          /* its cycle is already closed */
        ret = ETIMEDOUT;
    } else if (cmd.cycle > cur_cycle) {
        st.rejected++;
        ret = EINVAL;
    } else if (c->have) {
        st.dup++;
        ret = EALREADY;
    } else {
        c->have = 1;
        c->a = cmd.a_cmd;
        c->arr_cc = arr;
        c->valid = isfinite(cmd.a_cmd) && cmd.a_cmd >= ENVELOPE_MIN && cmd.a_cmd <= ENVELOPE_MAX;
        c->st.cmds++;
        if (!c->valid) {
            st.envelope++;
            if (c->token == owner_tok)
                send_fault(FAULT_ACTIVE_ENVELOPE, c->token);
        }
    }
    pthread_mutex_unlock(&mtx);
    if (ret != EOK)
        return ret;
    _IO_SET_WRITE_NBYTES(ctp, n);
    return EOK;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT)
        return status;
    void *data = _DEVCTL_DATA(msg->i);
    size_t nout = 0;
    int ret = EOK;
    pthread_mutex_lock(&mtx);
    switch (msg->i.dcmd) {
    case DCMD_BRAKE_REGISTER: {
        struct brake_register *r = data;
        int slot = -1;
        for (int i = 0; i < OTA_MAX_CTL; i++)
            if (!ctls[i].used) { slot = i; break; }
        if (slot < 0) { ret = EBUSY; break; }
        int coid = ConnectAttach(0, ctp->info.pid, r->chid, _NTO_SIDE_CHANNEL, 0);
        if (coid == -1) { ret = errno; break; }
        struct ctl *c = &ctls[slot];
        memset(c, 0, sizeof *c);
        c->used = 1;
        c->token = next_tok++;
        c->pid = ctp->info.pid;
        c->coid = coid;
        c->version = r->version;
        c->ocb = ocb;
        if (!owner_tok && !pending_tok && (r->flags & REG_CLAIM_IF_FREE)) {
            pending_tok = c->token;          /* takes over at the next cycle boundary */
            c->role = ROLE_SHADOW;
        } else {
            c->role = ROLE_SHADOW;
        }
        r->token = c->token;
        r->cycle = cur_cycle;
        char t[56];
        snprintf(t, sizeof t, "register tok=%u v%u%s", c->token, c->version,
                 (r->flags & REG_CLAIM_IF_FREE) ? " claim" : "");
        add_mark(cur_cycle, t);
        logf_("cycle %llu: registered pid %d v%u token %u%s", (unsigned long long)cur_cycle, c->pid, c->version,
              c->token, pending_tok == c->token ? " (claims ownership)" : " (shadow)");
        nout = sizeof *r;
        break;
    }
    case DCMD_BRAKE_GETFRAME: {
        struct brake_frame *f = data;
        uint64_t want = f->cycle;
        if (want > cur_cycle || want + OTA_FRAME_RING <= cur_cycle || want == 0) { ret = ERANGE; break; }
        *f = ring[want % OTA_FRAME_RING];
        nout = sizeof *f;
        break;
    }
    case DCMD_BRAKE_HANDOFF: {
        struct brake_handoff *h = data;
        struct ctl *c = find_tok(h->token);
        if (!c) { ret = ESRCH; break; }
        if (pending_tok) { ret = EBUSY; break; }
        if (c->token == owner_tok) { h->at_cycle = cur_cycle; nout = sizeof *h; break; }
        pending_tok = c->token;
        h->at_cycle = cur_cycle + 1;
        nout = sizeof *h;
        break;
    }
    case DCMD_BRAKE_RETIRE: {
        uint32_t tok = *(uint32_t *)data;
        struct ctl *c = find_tok(tok);
        if (!c) { ret = ESRCH; break; }
        if (c->token == owner_tok) { ret = EBUSY; break; }   /* never retire the owner */
        char t[56];
        snprintf(t, sizeof t, "retire tok=%u v%u", c->token, c->version);
        add_mark(cur_cycle, t);
        remove_ctl(c, "retired");
        break;
    }
    case DCMD_BRAKE_STATUS: {
        struct brake_status *s = data;
        *s = st;
        s->cycle = cur_cycle;
        s->owner_token = owner_tok;
        s->pending_token = pending_tok;
        s->tol = cfg.tol;
        s->nctl = 0;
        for (int i = 0; i < OTA_MAX_CTL; i++)
            if (ctls[i].used) {
                struct brake_ctl_status *o = &s->ctl[s->nctl++];
                *o = ctls[i].st;
                o->token = ctls[i].token;
                o->pid = ctls[i].pid;
                o->version = ctls[i].version;
                o->role = ctls[i].role;
            }
        nout = sizeof *s;
        break;
    }
    case DCMD_BRAKE_SUBSCRIBE: {
        int32_t chid = *(int32_t *)data;
        if (sub_coid != -1)
            ConnectDetach(sub_coid);
        sub_coid = ConnectAttach(0, ctp->info.pid, chid, _NTO_SIDE_CHANNEL, 0);
        sub_ocb = ocb;
        if (sub_coid == -1)
            ret = errno;
        break;
    }
    case DCMD_BRAKE_MARK: {
        struct brake_mark *m = data;
        m->text[sizeof m->text - 1] = 0;
        add_mark(cur_cycle, m->text);
        break;
    }
    default:
        ret = ENOSYS;
    }
    pthread_mutex_unlock(&mtx);
    if (ret != EOK)
        return ret;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.nbytes = nout;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + nout);
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    pthread_mutex_lock(&mtx);
    for (int i = 0; i < OTA_MAX_CTL; i++) {
        struct ctl *c = &ctls[i];
        if (!c->used || c->ocb != ocb)
            continue;
        int was_owner = c->token == owner_tok;
        uint32_t tok = c->token;
        remove_ctl(c, "closed /dev/brake (exit or crash)");
        if (was_owner) {
            /* the owner died: promote the hot standby (or shadow) right away */
            struct ctl *nb = NULL;
            for (int j = 0; j < OTA_MAX_CTL && !nb; j++)
                if (ctls[j].used && ctls[j].role == ROLE_STANDBY)
                    nb = &ctls[j];
            for (int j = 0; j < OTA_MAX_CTL && !nb; j++)
                if (ctls[j].used && ctls[j].role == ROLE_SHADOW)
                    nb = &ctls[j];
            if (nb && !pending_tok) {
                pending_tok = nb->token;
                logf_("cycle %llu: owner gone, promoting token %u", (unsigned long long)cur_cycle, nb->token);
            }
            send_fault(FAULT_ACTIVE_GONE, tok);
        }
    }
    if (ocb == sub_ocb) {
        if (sub_coid != -1)
            ConnectDetach(sub_coid);
        sub_coid = -1;
        sub_ocb = NULL;
    }
    pthread_mutex_unlock(&mtx);
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

/* ------------------------------------------------------------------ output */

static void dump(void)
{
    double lmax = 0, lsum = 0, wmax = 0;
    size_t ln = 0;
    for (size_t i = 0; i < nrec; i++) {
        if (recs[i].lat_a >= 0) {
            lsum += recs[i].lat_a;
            ln++;
            if (recs[i].lat_a > lmax)
                lmax = recs[i].lat_a;
        }
        if (recs[i].wake > wmax)
            wmax = recs[i].wake;
    }
    printf("[actuator] SUMMARY cycles=%zu missed=%llu fallback=%llu late=%llu dup=%llu rejected=%llu envelope=%llu "
           "handoffs=%llu faults=%llu skipped_periods=%llu active_lat_mean_us=%.1f active_lat_max_us=%.1f release_jitter_max_us=%.1f\n",
           nrec, (unsigned long long)st.missed, (unsigned long long)st.fallback, (unsigned long long)st.late,
           (unsigned long long)st.dup, (unsigned long long)st.rejected, (unsigned long long)st.envelope,
           (unsigned long long)st.handoffs, (unsigned long long)st.faults, (unsigned long long)st.skipped_periods, ln ? lsum / (double)ln : 0.0, lmax, wmax);
    if (!cfg.csv)
        return;
    FILE *f = fopen(cfg.csv, "w");
    if (!f) {
        perror(cfg.csv);
        return;
    }
    fprintf(f, "cycle,owner,src,a_cmd,lat_active_us,lat_follow_us,div,gap_m,v_mps,vlead_mps,a_act,wake_us,nfollow\n");
    for (size_t i = 0; i < nrec; i++) {
        struct rec *r = &recs[i];
        fprintf(f, "%u,%u,%c,%.4f,%.1f,%.1f,%.4f,%.3f,%.3f,%.3f,%.4f,%.1f,%d\n", r->cycle, r->owner, r->src, r->a,
                r->lat_a, r->lat_f, r->div, r->gap, r->v, r->vl, r->aact, r->wake, r->nfollow);
    }
    fclose(f);
    char mp[512];
    snprintf(mp, sizeof mp, "%s.marks", cfg.csv);
    f = fopen(mp, "w");
    if (f) {
        fprintf(f, "cycle,text\n");
        for (size_t i = 0; i < nmarks; i++)
            fprintf(f, "%llu,%s\n", (unsigned long long)marks[i].cycle, marks[i].text);
        fclose(f);
    }
    printf("[actuator] wrote %s (%zu cycles) and %s\n", cfg.csv, nrec, mp);
}

static void on_sig(int s) { (void)s; stop_flag = 1; }

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--csv") && i + 1 < argc) cfg.csv = argv[++i];
        else if (!strcmp(argv[i], "--duration-s") && i + 1 < argc) cfg.duration_s = atof(argv[++i]);
        else if (!strcmp(argv[i], "--tol") && i + 1 < argc) cfg.tol = atof(argv[++i]);
        else if (!strcmp(argv[i], "--prio") && i + 1 < argc) cfg.prio = atoi(argv[++i]);
        else { fprintf(stderr, "usage: %s [--csv FILE] [--duration-s N] [--tol A] [--prio P]\n", argv[0]); return 2; }
    }
    cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    main_tid = pthread_self();
    for (int i = 0; i < OTA_MAX_CTL; i++)
        ctls[i].coid = -1;
    maxrec = 600000;    /* 10 minutes */
    recs = calloc(maxrec, sizeof *recs);

    slog2_buffer_set_config_t sc = {0};
    sc.buffer_set_name = "ota-actuator";
    sc.num_buffers = 1;
    sc.verbosity_level = SLOG2_INFO;
    sc.buffer_config[0].buffer_name = "main";
    sc.buffer_config[0].num_pages = 4;
    if (slog2_register(&sc, &slog, 0) == -1)
        slog = NULL;
    dlog_start("[actuator] ", slog);

    plant_init(&plant);
    struct brake_frame *f0 = &ring[0];
    plant_sense(&plant, &f0->gap_m, &f0->vrel_mps, &f0->v_mps, &f0->a_mps2);

    dispatch_t *dpp = dispatch_create();
    resmgr_attr_t rattr = {.nparts_max = 1, .msg_max_size = 2048};
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.write = io_write;
    io_funcs.devctl = io_devctl;
    io_funcs.close_ocb = io_close_ocb;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    if (resmgr_attach(dpp, &rattr, BRAKE_PATH, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr) == -1) {
        perror("resmgr_attach " BRAKE_PATH);
        return 1;
    }
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);

    struct sigaction sa = {0};
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    pthread_t tick;
    pthread_create(&tick, NULL, tick_main, NULL);
    logf_("%s up: 1 kHz, tick prio %d, divergence tolerance %.2f m/s^2, envelope [%.0f, %.0f]", BRAKE_PATH, cfg.prio,
          cfg.tol, ENVELOPE_MIN, ENVELOPE_MAX);

    while (!stop_flag) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (!c) {
            if (errno == EINTR)
                continue;
            break;
        }
        ctp = c;
        dispatch_handler(ctp);
    }
    stop_flag = 1;
    pthread_join(tick, NULL);
    dlog_flush();
    dump();
    return 0;
}
