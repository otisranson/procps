/*
 * graph.c - layered node/edge graphs, drawn in plain ascii
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#include <stdio.h>
#include <string.h>

#include "graph.h"

#define MAXNODE  64
#define MAXLAYER 4
#define MAXSLOT  16
#define BOX_W    18              /* a box, borders included */
#define BOX_H    4

/* Each layer is a column of slots.  A slot holds a node's box, or a 'via'
   which lets an edge pass through on its way to some later layer.

   Within a slot arrows always arrive on the box's 1st text row and leave
   from its 2nd.  Thus unrelated arrows can never share a row. */

struct layout {
   int nnode, nedge;
   char name[MAXNODE][GRAPH_NAME];
   int from[GRAPH_EDGES], to[GRAPH_EDGES];
   int layer[MAXNODE];
   int count[MAXLAYER];                  // slots used, by layer
   int slot[MAXLAYER][MAXSLOT];          // a node, or a via as ~node
};

static int node_of (struct layout *g, const char *name) {
   int i;

   for (i = 0; i < g->nnode; i++)
      if (!strcmp(g->name[i], name)) return i;
   if (g->nnode == MAXNODE) return -1;
   snprintf(g->name[g->nnode], GRAPH_NAME, "%s", name);
   return g->nnode++;
}

static int has_slot (const struct layout *g, int layer, int what) {
   int i;

   for (i = 0; i < g->count[layer]; i++)
      if (g->slot[layer][i] == what) return i;
   return -1;
}

static int add_slot (struct layout *g, int layer, int what, int max) {
   if (has_slot(g, layer, what) >= 0) return 1;
   if (g->count[layer] >= max) return 0;
   g->slot[layer][g->count[layer]++] = what;
   return 1;
}

/* assign layers then slots, failing if there's a cycle or too little room */
static int arrange (struct layout *g, int layers, int slots, int channels) {
   int i, k, pass, moved;

   memset(g->layer, 0, sizeof(g->layer));
   memset(g->count, 0, sizeof(g->count));
   do {                                  // longest path from any source
      for (moved = i = 0; i < g->nedge; i++)
         if (g->layer[g->to[i]] <= g->layer[g->from[i]]) {
            if ((g->layer[g->to[i]] = g->layer[g->from[i]] + 1) >= layers) return 0;
            moved = 1;
         }
   } while (moved);
   for (i = 0; i < g->nnode; i++) {      // bring pure sources nearer their targets
      int near = layers;
      for (k = 0; k < g->nedge; k++) {
         if (g->to[k] == i) break;
         if (g->from[k] == i && g->layer[g->to[k]] < near) near = g->layer[g->to[k]];
      }
      if (k == g->nedge && near < layers) g->layer[i] = near - 1;
   }
   for (i = 0; i < g->nnode; i++)
      if (!add_slot(g, g->layer[i], i, slots)) return 0;
   for (i = 0; i < g->nedge; i++)        // one via serves all of a node's edges
      for (k = g->layer[g->from[i]] + 1; k < g->layer[g->to[i]]; k++)
         if (!add_slot(g, k, ~g->from[i], slots)) return 0;
   for (k = 0; k + 1 < layers; k++)
      if (g->count[k] > channels) return 0;

   for (pass = 0; pass < 6; pass++) {    // order by the mean slot of neighbours
      int down = pass % 2 == 0, step;
      for (step = 1; step < layers; step++) {
         int l = down ? step : layers - 1 - step, o = down ? l - 1 : l + 1, a, b;
         double at[MAXSLOT];
         for (a = 0; a < g->count[l]; a++) {
            int what = g->slot[l][a], me = what < 0 ? ~what : what, n = 0;
            double sum = 0;
            for (i = 0; i < g->nedge; i++) {
               int f = g->from[i], t = g->to[i], p = -1;
               if (down) {
                  if (what < 0 ? f != me : t != me) continue;
                  p = has_slot(g, o, g->layer[f] == o ? f : ~f);
               } else {
                  if (f != me || g->layer[t] <= l) continue;
                  p = has_slot(g, o, g->layer[t] == o ? t : ~f);
               }
               if (p >= 0) { sum += p; n++; }
            }
            at[a] = n ? sum / n : a;
         }
         for (a = 1; a < g->count[l]; a++)
            for (b = a; b > 0 && at[b - 1] > at[b]; b--) {
               double d = at[b]; at[b] = at[b - 1]; at[b - 1] = d;
               i = g->slot[l][b]; g->slot[l][b] = g->slot[l][b - 1]; g->slot[l][b - 1] = i;
            }
      }
   }
   return 1;
}

static char *Canvas;
static int   Cols;
#define AT(y,x) Canvas[(y) * Cols + (x)]

static void hline (int y, int x0, int x1) {
   for (; x0 <= x1; x0++)
      if (AT(y, x0) == ' ') AT(y, x0) = '-';      // a crossing stays '|'
}

static void vline (int x, int y0, int y1) {
   if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
   for (; y0 <= y1; y0++)
      if (AT(y0, x) != '+') AT(y0, x) = '|';
}

static void text (int y, int x, const char *s, int max) {
   for (; *s && max > 0; max--) AT(y, x++) = *s++;
}

int graph_draw (char *canvas, int rows, int cols, struct graph_edge *e, int n,
   void (*note)(const char *, char *, int)) {
   static struct layout g, try;
   int layers = cols >= 120 ? 4 : cols >= 72 ? 3 : 2;
   int gut = (cols - layers * BOX_W) / (layers - 1);
   int pitch = BOX_H + 1, slots, i, k, s, used = 0;

   memset(canvas, ' ', (size_t)rows * cols);
   Canvas = canvas;
   Cols = cols;
   for (i = 0; i < n; i++) e[i].drawn = 0;
   if (gut > 24) gut = 24;
   if (gut < 5 || rows < BOX_H) return 0;
   slots = (rows + 1) / pitch;
   if (slots < 4) slots = rows / (pitch = BOX_H);
   if (slots > MAXSLOT) slots = MAXSLOT;

   memset(&g, 0, sizeof(g));
   for (i = 0; i < n && g.nedge < GRAPH_EDGES; i++) {
      try = g;
      try.from[try.nedge] = node_of(&try, e[i].from);
      try.to[try.nedge] = node_of(&try, e[i].to);
      if (try.from[try.nedge] < 0 || try.to[try.nedge] < 0) continue;
      if (try.from[try.nedge] == try.to[try.nedge]) continue;
      try.nedge++;
      if (!arrange(&try, layers, slots, gut - 3)) continue;
      g = try;
      e[i].drawn = 1;
   }
   if (!g.nedge) return 0;

   for (k = 0; k < layers; k++)
      for (s = 0; s < g.count[k]; s++) {
         int x = k * (BOX_W + gut), y = s * pitch, what = g.slot[k][s];
         char buf[GRAPH_NAME] = "";

         if (y + BOX_H > used) used = y + BOX_H;
         if (what < 0) {                 // passing through
            hline(y + 1, x, x + 1);
            AT(y + 1, x + 2) = AT(y + 2, x + 2) = '+';
            hline(y + 2, x + 3, x + BOX_W - 1);
            continue;
         }
         for (i = 0; i < BOX_W; i++) AT(y, x + i) = AT(y + 3, x + i) = '-';
         AT(y, x) = AT(y, x + BOX_W - 1) = AT(y + 3, x) = AT(y + 3, x + BOX_W - 1) = '+';
         AT(y + 1, x) = AT(y + 1, x + BOX_W - 1) = AT(y + 2, x) = AT(y + 2, x + BOX_W - 1) = '|';
         text(y + 1, x + 2, g.name[what], BOX_W - 4);
         if (note) note(g.name[what], buf, sizeof(buf));
         text(y + 2, x + 2, buf, BOX_W - 4);
      }

   // verticals and corners go first, so that horizontals know what they cross
   for (int pass = 0; pass < 2; pass++)
      for (k = 0; k + 1 < layers; k++)
         for (s = 0; s < g.count[k]; s++) {
            int what = g.slot[k][s], me = what < 0 ? ~what : what;
            int x0 = k * (BOX_W + gut) + BOX_W, x1 = x0 + gut - 1;
            int step = (gut - 3) / g.count[k] > 3 ? 3 : (gut - 3) / g.count[k];
            int cx = x0 + 1 + s * step, ey = s * pitch + 2, any = 0;

            for (i = 0; i < g.nedge; i++) {
               int t = g.to[i], p, ty;
               if (g.from[i] != me || g.layer[t] <= k) continue;
               p = g.layer[t] == k + 1 ? has_slot(&g, k + 1, t) : has_slot(&g, k + 1, ~me);
               if (p < 0) continue;
               ty = p * pitch + 1;
               any = 1;
               if (!pass) {
                  vline(cx, ey, ty);
                  AT(ty, cx) = '+';
               } else {
                  hline(ty, cx + 1, x1);
                  if (g.layer[t] == k + 1) AT(ty, x1) = '>';
               }
            }
            if (!any) continue;
            if (!pass) AT(ey, cx) = '+';
            else hline(ey, x0, cx - 1);
         }
   return used;
}
