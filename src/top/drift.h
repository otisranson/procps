/*
 * drift.h - per service drift lanes for top (information theory)
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#ifndef PROCPS_TOP_DRIFT_H
#define PROCPS_TOP_DRIFT_H

#include <stddef.h>

#define DRIFT_LANES   8          /* most lanes ever shown at once */
#define DRIFT_MAXCOLS 240        /* widest panel, in columns */
#define DRIFT_MAXROWS 100        /* ... and its most lines */

/* --- scoring primitives, exposed for the unit test --- */
double drift_entropy (const int *counts, int n);
double drift_jsd (const int *a, const int *b, int n);
double drift_transfer (const unsigned char *x, const unsigned char *y, int n);
double drift_threshold (const double *scores, int n);

/* Start the 1 second sampler (first call only), 0 = success */
int drift_start (void);

/* Format the panel as at most 'rows' lines, each ending in a newline and
   using the '~#' attributes known to top's show_special().  'maxlanes'
   limits the services shown.  Returns the number of lines produced. */
int drift_render (char *buf, size_t size, int cols, int rows, int maxlanes);

/* As above, but a node/edge graph: which services are connected to which
   or (when 'drives' is set) whose drift predicts whose */
int drift_graph (char *buf, size_t size, int cols, int rows, int drives);

/* As above, but which services share information (mutual, directed and
   conditional), second by second */
int drift_shared (char *buf, size_t size, int cols, int rows);

#endif
