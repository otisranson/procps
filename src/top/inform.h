/*
 * inform.h - information shared by, and flowing between, two or more series
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#ifndef PROCPS_TOP_INFORM_H
#define PROCPS_TOP_INFORM_H

/* All series are 0/1, all results are bits (per sample).

   mi      I(X;Y)            mutual information, same sample, no direction
   te_xy   I(Y;X'|Y')        transfer entropy, X's past helps predict Y
   inst    I(X;Y|X',Y')      exchanged within the sample, whatever the past
   di_xy   I(Y;X,X'|Y')      directed information rate = te_xy + inst
   total   te_xy + te_yx + inst = di_xy + te_yx (Massey's conservation law)

   where ' is the previous sample, i.e. a memory of one step */
enum { INF_mi, INF_te_xy, INF_te_yx, INF_inst, INF_di_xy, INF_di_yx, INF_total, INF_max };

struct inform {
   double v[INF_max];            /* inform_test: less what chance provides */
   double p[INF_max];            /* inform_test: odds of chance doing as well */
};

/* turn a series into 0/1: is it above its own median */
void inform_binary (const float *in, unsigned char *out, int n);

/* raw estimates, with x rotated by 'shift' samples */
void inform_pair (const unsigned char *x, const unsigned char *y, int n, int shift, struct inform *r);

/* as above, then judged against rotated copies of x.  Those keep each
   series' own rhythm, which shuffling would destroy (and so flatter us). */
void inform_test (const unsigned char *x, const unsigned char *y, int n, struct inform *r);

/* conditional mutual information, I(X;Y|Z) */
double inform_given (const unsigned char *x, const unsigned char *y, const unsigned char *z, int n);

/* total correlation of up to 8 series: sum H(Xi) - H(X1,X2,...) */
double inform_group (const unsigned char *const *x, int k, int n);

#endif
