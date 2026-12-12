/*
 * talks.h - which processes hold socket connections to which
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#ifndef PROCPS_TOP_TALKS_H
#define PROCPS_TOP_TALKS_H

#include "graph.h"

/* Find established unix and loopback tcp connections, client -> server.
   pids[] and names[] are parallel, 'stride' is the distance between names.
   Returns the edges found, heaviest first (weight = connections), with
   those whose ends couldn't both be identified counted in *hidden. */
int talks_find (const int *pids, const char *names, int stride, int npids,
   struct graph_edge *out, int max, int *hidden);

#endif
