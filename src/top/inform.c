/*
 * inform.c - information shared by, and flowing between, two or more series
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "inform.h"

#define SHIFTS   199             /* most rotated copies to try */
#define NEAREST   10             /* smallest rotation, in samples */

/* entropy of those variables (bits of the cell number) found in 'mask' */
static double H (const int *cells, int ncell, int mask) {
   int sum[256] = {0}, i, tot = 0;
   double h = 0;

   for (i = 0; i < ncell; i++) { sum[i & mask] += cells[i]; tot += cells[i]; }
   for (i = 0; i < ncell; i++)
      if (sum[i]) h -= sum[i] * log2((double)sum[i] / tot);
   return tot ? h / tot : 0;
}

static int cmp_flt (const void *a, const void *b) {
   float x = *(const float *)a, y = *(const float *)b;
   return (x > y) - (x < y);
}

void inform_binary (const float *in, unsigned char *out, int n) {
   float *v = n > 0 ? malloc(n * sizeof(*v)) : NULL, mid;
   int i;

   if (!v) { if (n > 0) memset(out, 0, n); return; }
   memcpy(v, in, n * sizeof(*v));
   qsort(v, n, sizeof(*v), cmp_flt);
   mid = v[(n - 1) / 2];
   free(v);
   for (i = 0; i < n; i++) out[i] = in[i] > mid;
}

void inform_pair (const unsigned char *x, const unsigned char *y, int n, int shift, struct inform *r) {
   enum { X = 1, Y = 2, P = 4, Q = 8 };  // now, then the previous x and y
   int c[16] = {0}, i, j;
   double pq, xpq, ypq;

   memset(r, 0, sizeof(*r));
   if (n < 3) return;
   for (i = 1, j = (shift + 1) % n; i < n; i++) {
      int k = j ? j - 1 : n - 1;
      c[(x[j] ? X : 0) | (y[i] ? Y : 0) | (x[k] ? P : 0) | (y[i - 1] ? Q : 0)]++;
      if (++j == n) j = 0;
   }
   pq  = H(c, 16, P|Q);
   xpq = H(c, 16, X|P|Q);
   ypq = H(c, 16, Y|P|Q);
   r->v[INF_mi]    = H(c, 16, X) + H(c, 16, Y) - H(c, 16, X|Y);
   r->v[INF_te_xy] = H(c, 16, Y|Q) - H(c, 16, Q) - ypq + pq;
   r->v[INF_te_yx] = H(c, 16, X|P) - H(c, 16, P) - xpq + pq;
   r->v[INF_inst]  = xpq + ypq - pq - H(c, 16, X|Y|P|Q);
   r->v[INF_di_xy] = r->v[INF_te_xy] + r->v[INF_inst];
   r->v[INF_di_yx] = r->v[INF_te_yx] + r->v[INF_inst];
   r->v[INF_total] = r->v[INF_di_xy] + r->v[INF_te_yx];
}

void inform_test (const unsigned char *x, const unsigned char *y, int n, struct inform *r) {
   double sum[INF_max] = {0};
   int beat[INF_max] = {0}, room = n - 2 * NEAREST, tries = room < SHIFTS ? room : SHIFTS, i, k;

   inform_pair(x, y, n, 0, r);
   for (k = 0; k < INF_max; k++) r->p[k] = 1;
   if (tries < 1) return;
   for (i = 0; i < tries; i++) {
      struct inform s;
      inform_pair(x, y, n, NEAREST + (int)((long)i * room / tries), &s);
      for (k = 0; k < INF_max; k++) {
         sum[k] += s.v[k];
         beat[k] += s.v[k] >= r->v[k] - 1e-12;
      }
   }
   for (k = 0; k < INF_max; k++) {
      r->p[k] = (beat[k] + 1.0) / (tries + 1);
      r->v[k] = fmax(0, r->v[k] - sum[k] / tries);
   }
}

double inform_given (const unsigned char *x, const unsigned char *y, const unsigned char *z, int n) {
   int c[8] = {0}, i;

   for (i = 0; i < n; i++) c[(x[i] ? 1 : 0) | (y[i] ? 2 : 0) | (z[i] ? 4 : 0)]++;
   return fmax(0, H(c, 8, 1|4) + H(c, 8, 2|4) - H(c, 8, 4) - H(c, 8, 7));
}

double inform_group (const unsigned char *const *x, int k, int n) {
   int c[256] = {0}, i, j;
   double t = 0;

   if (k < 2 || k > 8) return 0;
   for (i = 0; i < n; i++) {
      int cell = 0;
      for (j = 0; j < k; j++) cell |= !!x[j][i] << j;
      c[cell]++;
   }
   for (j = 0; j < k; j++) t += H(c, 1 << k, 1 << j);
   return fmax(0, t - H(c, 1 << k, (1 << k) - 1));
}
