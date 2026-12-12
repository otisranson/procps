/*
 * graph.h - layered node/edge graphs, drawn in plain ascii
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#ifndef PROCPS_TOP_GRAPH_H
#define PROCPS_TOP_GRAPH_H

#define GRAPH_NAME  40
#define GRAPH_EDGES 48           /* most edges ever considered */

struct graph_edge {
   char from[GRAPH_NAME], to[GRAPH_NAME];
   double weight;
   int drawn;                    /* set by graph_draw */
};

/* Draw edges (heaviest first) left to right on a rows x cols canvas which
   has no line ends or terminators.  Edges that would not fit, or that run
   against the flow, are left with 'drawn' unset.  The optional 'note'
   supplies the 2nd line of a node's box.  Returns the rows used. */
int graph_draw (char *canvas, int rows, int cols, struct graph_edge *e, int n,
   void (*note)(const char *name, char *buf, int size));

#endif
