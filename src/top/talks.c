/*
 * talks.c - which processes hold socket connections to which
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sock_diag.h>
#include <linux/unix_diag.h>

#include "talks.h"

#define ST_ESTAB   1
#define ST_LISTEN 10

struct owner { unsigned ino; int idx; };
struct usock { unsigned ino, peer; char path[108]; };
struct tsock { unsigned la, ra, lp, rp, ino; };

struct vec { void *v; int n, max; };

static void *grow (struct vec *a, size_t size) {
   if (a->n == a->max) {
      int max = a->max ? a->max * 2 : 256;
      void *p = realloc(a->v, max * size);
      if (!p) return NULL;
      a->v = p;
      a->max = max;
   }
   return memset((char *)a->v + size * a->n++, 0, size);
}

/* 'ino' is the 1st member of both owner and usock */
static int cmp_ino (const void *a, const void *b) {
   unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
   return (x > y) - (x < y);
}

static int cmp_owner (const void *a, const void *b) {
   int c = cmp_ino(a, b);
   return c ? c : ((const struct owner *)a)->idx - ((const struct owner *)b)->idx;
}

/* other users' descriptors can't be read without privileges */
static void find_owners (struct vec *o, const int *pids, int n) {
   int i, k;

   for (i = 0; i < n; i++) {
      char path[64], link[64];
      struct dirent *d;
      DIR *dir;

      snprintf(path, sizeof(path), "/proc/%d/fd", pids[i]);
      if (!(dir = opendir(path))) continue;
      while ((d = readdir(dir))) {
         struct owner *w;
         unsigned ino;
         ssize_t len = readlinkat(dirfd(dir), d->d_name, link, sizeof(link) - 1);
         if (len < 1) continue;
         link[len] = '\0';
         if (1 != sscanf(link, "socket:[%u]", &ino)) continue;
         if (!(w = grow(o, sizeof(*w)))) break;
         w->ino = ino;
         w->idx = i;
      }
      closedir(dir);
   }
   if (!o->n) return;
   qsort(o->v, o->n, sizeof(struct owner), cmp_owner);
   // a shared socket belongs to the first process holding it
   for (i = k = 1; i < o->n; i++) {
      struct owner *w = o->v;
      if (w[i].ino != w[k - 1].ino) w[k++] = w[i];
   }
   o->n = k;
}

static void find_unix (struct vec *u) {
   struct { struct nlmsghdr h; struct unix_diag_req r; } req;
   struct timeval tv = { .tv_sec = 1 };
   static char buf[32768] __attribute__((aligned(8)));
   int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);

   if (fd < 0) return;
   setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
   memset(&req, 0, sizeof(req));
   req.h.nlmsg_len = sizeof(req);
   req.h.nlmsg_type = SOCK_DIAG_BY_FAMILY;
   req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
   req.r.sdiag_family = AF_UNIX;
   req.r.udiag_states = 1 << ST_ESTAB;
   req.r.udiag_show = UDIAG_SHOW_NAME | UDIAG_SHOW_PEER;
   if (send(fd, &req, sizeof(req), 0) < 0) goto done;

   for (;;) {
      int len = recv(fd, buf, sizeof(buf), 0);
      struct nlmsghdr *h;
      if (len <= 0) goto done;
      for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)len); h = NLMSG_NEXT(h, len)) {
         struct unix_diag_msg *m = NLMSG_DATA(h);
         struct rtattr *a;
         struct usock *s;
         int left;

         if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) goto done;
         if (h->nlmsg_len < NLMSG_LENGTH(sizeof(*m)) || m->udiag_type != SOCK_STREAM) continue;
         if (!(s = grow(u, sizeof(*s)))) goto done;
         s->ino = m->udiag_ino;
         left = h->nlmsg_len - NLMSG_LENGTH(sizeof(*m));
         for (a = (struct rtattr *)(m + 1); RTA_OK(a, left); a = RTA_NEXT(a, left)) {
            size_t n = RTA_PAYLOAD(a);
            if (a->rta_type == UNIX_DIAG_PEER && n >= 4)
               memcpy(&s->peer, RTA_DATA(a), 4);
            else if (a->rta_type == UNIX_DIAG_NAME && n) {
               if (n >= sizeof(s->path)) n = sizeof(s->path) - 1;
               memcpy(s->path, RTA_DATA(a), n);
               if (!s->path[0]) s->path[0] = '@';      // the abstract namespace
            }
         }
      }
   }
done:
   close(fd);
   if (u->n) qsort(u->v, u->n, sizeof(struct usock), cmp_ino);
}

/* reduce a loopback address to one word, 0 if it's something else */
static unsigned loopback (const char *hex) {
   unsigned w = strtoul(hex + (strlen(hex) == 32 ? 24 : 0), NULL, 16);

   if (strlen(hex) == 32) {
      if (!strcmp(hex, "00000000000000000000000001000000")) return 1;
      if (strncmp(hex, "0000000000000000FFFF0000", 24)) return 0;
   }
   return (w & 0xff) == 127 ? w : 0;             // in network order
}

static void find_tcp (const char *path, struct vec *t, unsigned char *listening) {
   char line[512], l[40], r[40];
   unsigned lp, rp, st, ino;
   FILE *fp = fopen(path, "re");

   if (!fp) return;
   while (fgets(line, sizeof(line), fp)) {
      struct tsock *s;
      if (6 != sscanf(line
         , " %*d: %39[0-9A-F]:%x %39[0-9A-F]:%x %x %*s %*s %*s %*u %*u %u"
         , l, &lp, r, &rp, &st, &ino)) continue;
      if (st == ST_LISTEN) listening[lp & 0xffff] = 1;
      if (st != ST_ESTAB || !loopback(l) || !loopback(r)) continue;
      if (!(s = grow(t, sizeof(*s)))) break;
      s->la = loopback(l); s->lp = lp;
      s->ra = loopback(r); s->rp = rp;
      s->ino = ino;
   }
   fclose(fp);
}

/* name a server we aren't allowed to inspect after its socket's path */
static void name_by_path (char *dst, const char *path) {
   static const struct { const char *part, *name; } known[] = {
      { "/run/dbus/", "dbus" }, { "/run/systemd/journal", "systemd-journald" },
      { "/run/systemd/private", "systemd" }, { ".X11-unix/", "Xorg" }
   };
   const char *p = strrchr(path, '/');
   size_t i, n;

   for (i = 0; i < sizeof(known) / sizeof(*known); i++)
      if (strstr(path, known[i].part)) { strcpy(dst, known[i].name); return; }
   p = p ? p + 1 : path;
   n = strcspn(p, ".");
   if (!n) n = strlen(p);
   if (n >= GRAPH_NAME) n = GRAPH_NAME - 1;
   for (i = 0; i < n; i++)
      dst[i] = (isgraph((unsigned char)p[i]) && p[i] != '~' && (unsigned char)p[i] < 127) ? p[i] : '_';
   dst[n] = '\0';
}

static int cmp_edge (const void *a, const void *b) {
   const struct graph_edge *x = a, *y = b;
   int c = (x->weight < y->weight) - (x->weight > y->weight);
   if (!c) c = strcmp(x->from, y->from);
   return c ? c : strcmp(x->to, y->to);          // so it doesn't jump about
}

int talks_find (const int *pids, const char *names, int stride, int npids,
   struct graph_edge *out, int max, int *hidden) {
   static unsigned char listening[65536];
   struct vec o = {0}, u = {0}, t = {0}, e = {0};
   int i, k, n;

   *hidden = 0;
   memset(listening, 0, sizeof(listening));
   find_owners(&o, pids, npids);
   find_unix(&u);
   find_tcp("/proc/net/tcp", &t, listening);
   find_tcp("/proc/net/tcp6", &t, listening);

   for (i = 0; i < u.n + t.n; i++) {
      unsigned cli = 0, srv = 0;
      const char *path = "";
      char from[GRAPH_NAME] = "", to[GRAPH_NAME] = "";
      struct graph_edge *g = NULL;
      struct owner *w;

      if (i < u.n) {                     // the accepted end has the path
         struct usock *s = (struct usock *)u.v + i, *p;
         if (!s->path[0]) continue;
         p = bsearch(&s->peer, u.v, u.n, sizeof(*s), cmp_ino);
         if (!p || p->path[0]) continue;
         srv = s->ino; cli = p->ino; path = s->path;
      } else {                           // the server's port is listening
         struct tsock *v = t.v, *s = v + (i - u.n);
         if (!listening[s->lp & 0xffff]) continue;
         srv = s->ino;
         for (k = 0; k < t.n; k++)
            if (v[k].la == s->ra && v[k].lp == s->rp && v[k].ra == s->la && v[k].rp == s->lp)
               cli = v[k].ino;
      }
      if (o.n && (w = bsearch(&cli, o.v, o.n, sizeof(*w), cmp_ino)))
         snprintf(from, sizeof(from), "%s", names + (size_t)w->idx * stride);
      if (o.n && (w = bsearch(&srv, o.v, o.n, sizeof(*w), cmp_ino)))
         snprintf(to, sizeof(to), "%s", names + (size_t)w->idx * stride);
      else if (*path) name_by_path(to, path);
      if (!*from || !*to) { ++*hidden; continue; }
      if (!strcmp(from, to)) continue;
      for (k = 0; k < e.n; k++) {
         g = (struct graph_edge *)e.v + k;
         if (!strcmp(g->from, from) && !strcmp(g->to, to)) break;
      }
      if (k == e.n) {
         if (!(g = grow(&e, sizeof(*g)))) break;
         strcpy(g->from, from);
         strcpy(g->to, to);
      }
      g->weight++;
   }
   if (e.n) qsort(e.v, e.n, sizeof(struct graph_edge), cmp_edge);
   n = e.n < max ? e.n : max;
   if (n) memcpy(out, e.v, n * sizeof(*out));
   free(o.v); free(u.v); free(t.v); free(e.v);
   return n;
}
