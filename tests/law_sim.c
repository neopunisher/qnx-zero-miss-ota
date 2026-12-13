/* law_sim.c - host check of the plant and the v1/v2 laws (no QNX needed).
 *   cc -O2 -o law_sim tests/law_sim.c -lm && ./law_sim
 * Drives the plant with v1 for 60 s while v2 shadows it, and reports the
 * tracking quality and the v1/v2 divergence (sets swapd's tolerance). */
#include <stdio.h>
#include "../target/accd_law.h"
int main(void)
{
    struct plant p; plant_init(&p);
    struct law_state s1 = {0}, s2 = {0};
    double maxdiv = 0, mingap = 1e9, maxe = 0, sumdiv = 0, amin = 0, amax = 0;
    long n = 60000;
    for (long k = 0; k < n; k++) {
        double gap, vrel, v, a;
        plant_sense(&p, &gap, &vrel, &v, &a);
        if (k == 0) { s2.a_prev = 0; }
        double a1 = law_v1(&s1, gap, vrel, v);
        double a2 = law_v2(&s2, gap, vrel, v);
        double d = fabs(a1 - a2);
        if (k > 100) { if (d > maxdiv) maxdiv = d; sumdiv += d; }
        double e = fabs(p.gap - (LAW_D0 + LAW_TH * p.v));
        if (e > maxe) maxe = e;
        if (p.gap < mingap) mingap = p.gap;
        if (a1 < amin) amin = a1; if (a1 > amax) amax = a1;
        plant_step(&p, a1);
        if (k % 5000 == 0) printf("t=%5.1f v=%5.2f vl=%5.2f gap=%6.2f a1=%6.3f a2=%6.3f\n", p.t, p.v, p.vl, p.gap, a1, a2);
    }
    printf("v1 drives 60 s: min gap %.2f m, max gap err %.2f m, a in [%.2f, %.2f]\n", mingap, maxe, amin, amax);
    printf("v2 shadow vs v1: max |diff| %.3f, mean %.4f m/s^2\n", maxdiv, sumdiv / (n - 101));
    return 0;
}
