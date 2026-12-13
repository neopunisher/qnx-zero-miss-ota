/*
 * accd_law.h - the vehicle model (used by the actuator) and the ACC control
 * laws (used by accd v1/v2/v3). Plain C, no OS calls, so the same code also
 * builds on the host for tests/law_sim.c.
 *
 * Copyright (c) 2026 Carter Cole. MIT licensed.
 */
#ifndef ACCD_LAW_H
#define ACCD_LAW_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#define LAW_DT        0.001     /* 1 kHz */
#define LAW_D0        5.0       /* standstill gap, m */
#define LAW_TH        1.5       /* time gap, s */
#define LAW_AMIN     (-6.0)     /* controller output limits, m/s^2 */
#define LAW_AMAX      2.0

/* ------------------------------------------------------------------ plant */
struct plant {
    double t;                   /* s */
    double v, a;                /* ego speed, actual accel */
    double vl;                  /* lead speed */
    double gap;                 /* true gap */
    uint32_t rng;
};

static inline void plant_init(struct plant *p)
{
    memset(p, 0, sizeof *p);
    p->v = 25.0;
    p->vl = 25.0;
    p->gap = LAW_D0 + LAW_TH * p->v;
    p->rng = 0x2545F491u;
}

/* Lead-car acceleration profile, repeating every 30 s: cruise, a firm brake,
 * hold, recover, plus a gentle 7 s weave. Deterministic, so every run sees
 * the same traffic. */
static inline double plant_lead_accel(double t)
{
    double tm = fmod(t, 30.0);
    double a = 0.35 * sin(2.0 * M_PI * t / 7.0);
    if (tm >= 8.0 && tm < 11.0)        a += -3.0;   /* brake 25 -> ~16 m/s */
    else if (tm >= 14.0 && tm < 20.0)  a +=  1.5;   /* recover */
    return a;
}

static inline double plant_noise(struct plant *p)   /* uniform [-1, 1) */
{
    p->rng = p->rng * 1664525u + 1013904223u;
    return (double)(p->rng >> 8) / (double)(1u << 23) - 1.0;
}

/* Advance the plant by one period with the actuated command. */
static inline void plant_step(struct plant *p, double a_cmd)
{
    const double tau = 0.25;    /* brake/powertrain lag */
    p->a += (a_cmd - p->a) * LAW_DT / tau;
    p->v += p->a * LAW_DT;
    if (p->v < 0) { p->v = 0; if (p->a < 0) p->a = 0; }
    p->vl += plant_lead_accel(p->t) * LAW_DT;
    if (p->vl < 0) p->vl = 0;
    p->gap += (p->vl - p->v) * LAW_DT;
    p->t += LAW_DT;
}

/* Sensor view: radar gap and range rate with noise. */
static inline void plant_sense(struct plant *p, double *gap, double *vrel, double *v, double *a)
{
    *gap = p->gap + 0.10 * plant_noise(p);
    *vrel = (p->vl - p->v) + 0.05 * plant_noise(p);
    *v = p->v;
    *a = p->a;
}

/* ------------------------------------------------------------- controllers */
struct law_state {
    double integ;
    double a_prev;
    double vrel_filt, gap_filt;
    int    filt_init;
};

static inline double clampd(double x, double lo, double hi) { return x < lo ? lo : x > hi ? hi : x; }

/* v1: PI on the gap error plus relative-speed feedback. */
static inline double law_v1(struct law_state *s, double gap, double vrel, double v)
{
    const double kp = 0.20, kv = 0.80, ki = 0.010;
    double e = gap - (LAW_D0 + LAW_TH * v);
    double u = kp * e + kv * vrel + ki * s->integ;
    double a = clampd(u, LAW_AMIN, LAW_AMAX);
    if (a == u) s->integ += e * LAW_DT;              /* anti-windup */
    s->a_prev = a;
    return a;
}

/* v2: same gains, plus radar low-pass filters (50 ms) and a jerk limit
 * (12 m/s^3) for comfort. Within ~0.1 m/s^2 of v1 in normal driving. */
static inline double law_v2(struct law_state *s, double gap, double vrel, double v)
{
    const double kp = 0.20, kv = 0.80, ki = 0.010;
    const double alpha = LAW_DT / (0.050 + LAW_DT);
    const double jmax = 12.0 * LAW_DT;
    if (!s->filt_init) { s->gap_filt = gap; s->vrel_filt = vrel; s->filt_init = 1; }
    s->gap_filt += alpha * (gap - s->gap_filt);
    s->vrel_filt += alpha * (vrel - s->vrel_filt);
    double e = s->gap_filt - (LAW_D0 + LAW_TH * v);
    double u = kp * e + kv * s->vrel_filt + ki * s->integ;
    double a = clampd(u, LAW_AMIN, LAW_AMAX);
    if (a == u) s->integ += e * LAW_DT;
    a = clampd(a, s->a_prev - jmax, s->a_prev + jmax);
    s->a_prev = a;
    return a;
}

#endif
