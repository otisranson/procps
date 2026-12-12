/*
 * test_drift.c - checks for top's information theory and graph layout
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../top/drift.h"
#include "../top/graph.h"
#include "../top/inform.h"

static int bad;

static void check (const char *what, double got, double want) {
   int ok = fabs(got - want) < 1e-9;
   printf("%s: %s (%g, expected %g)\n", ok ? "ok" : "FAILED", what, got, want);
   if (!ok) bad = 1;
}

int main (void) {
   int flat[4] = { 5, 5, 5, 5 }, one[4] = { 20, 0, 0, 0 }, other[4] = { 0, 0, 0, 20 };
   double s[7] = { .01, .01, .01, .01, .01, .9, .9 };
   unsigned char x[400], y[400], z[400];
   const unsigned char *three[3] = { x, x, x };
   const float ramp[5] = { 1, 1, 1, 2, 9 };
   struct inform f;
   int wrong = 0;
   struct graph_edge e[5] = {
      { "a", "b", 5, 0 }, { "b", "c", 4, 0 }, { "a", "c", 3, 0 }, { "c", "a", 2, 0 }, { "d", "c", 1, 0 }
   };
   static char canvas[30 * 80];
   unsigned rng = 1;
   int i, rows;

   check("entropy of 4 equal states", drift_entropy(flat, 4), 2);
   check("entropy of 1 state", drift_entropy(one, 4), 0);
   check("jsd with itself", drift_jsd(flat, flat, 4), 0);
   check("jsd is symmetric", drift_jsd(one, flat, 4) - drift_jsd(flat, one, 4), 0);
   check("jsd of opposites is high", drift_jsd(one, other, 4) > .7 && drift_jsd(one, other, 4) <= 1, 1);
   check("bad minutes don't raise the threshold", drift_threshold(s, 7), .04);

   // y repeats x one step later, so x drives y and not the reverse
   for (i = 0; i < 400; i++) {
      rng = rng * 1103515245u + 12345u;
      x[i] = (rng >> 16) & 1;
      y[i] = i ? x[i - 1] : 0;
   }
   check("transfer entropy x -> y", drift_transfer(x, y, 400) > .9, 1);
   check("transfer entropy y -> x", drift_transfer(y, x, 400) < .05, 1);

   inform_test(x, y, 400, &f);
   check("lagged copy: no mutual information", f.v[INF_mi] < .05, 1);
   check("lagged copy: directed x -> y", f.v[INF_di_xy] > .9 && f.p[INF_di_xy] < .01, 1);
   check("lagged copy: no transfer y -> x", f.v[INF_te_yx] < .05, 1);
   inform_pair(x, y, 400, 0, &f);
   check("directed + reverse transfer = total"
      , f.v[INF_di_xy] + f.v[INF_te_yx] - f.v[INF_di_yx] - f.v[INF_te_xy], 0);
   inform_test(x, x, 400, &f);
   check("same series: mutual information", f.v[INF_mi] > .95, 1);
   check("same series: nothing from the past", f.v[INF_te_xy] < .01 && f.v[INF_te_yx] < .01, 1);

   // neither input alone says anything about an exclusive or
   for (i = 0; i < 400; i++) z[i] = x[i] ^ y[i];
   check("xor: shared only when given the 3rd", inform_given(x, z, y, 400) > .95, 1);
   check("a common cause explains the link", inform_given(x, x, x, 400), 0);
   check("total correlation of 3 copies", inform_group(three, 3, 400) > 1.95, 1);
   inform_binary(ramp, z, 5);
   check("binary is above the median", z[0] + z[1] + z[2] == 0 && z[3] + z[4] == 2, 1);

   // unrelated but slow moving series must seldom look related
   for (rows = 0; rows < 200; rows++) {
      for (i = 0; i < 400; i++) {
         rng = rng * 1103515245u + 12345u;
         x[i] = i && (rng >> 16) % 10 ? x[i - 1] : (rng >> 24) & 1;
         rng = rng * 1103515245u + 12345u;
         y[i] = i && (rng >> 16) % 10 ? y[i - 1] : (rng >> 24) & 1;
      }
      inform_test(x, y, 400, &f);
      wrong += f.p[INF_total] <= .00995;
   }
   printf("false alarms: %d of 200\n", wrong);
   check("few false alarms", wrong <= 6, 1);

   rows = graph_draw(canvas, 30, 80, e, 5, NULL);
   for (i = 0; i < rows; i++) printf("%.80s\n", canvas + i * 80);
   check("edges a-b b-c a-c d-c drawn", e[0].drawn && e[1].drawn && e[2].drawn && e[4].drawn, 1);
   check("edge closing a cycle not drawn", e[3].drawn, 0);
   return bad;
}
