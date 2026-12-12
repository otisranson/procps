/*
 * drift.c - per service drift lanes for top (information theory)
 *
 * A C port of the scoring in SmartWatcher:
 *    https://github.com/otisranson/SmartWatcher   (MIT licensed)
 *
 * Every second each service's cpu use falls into one of 5 states and the
 * change in its resident memory into one of 3.  Seconds are grouped into
 * calendar minutes, then each minute's mix of states is compared with all
 * other minutes from the last half hour:
 *
 *    entropy          H(X) = -sum p log2 p              how varied a minute is
 *    Jensen-Shannon   JSD  = D(p||m)/2 + D(q||m)/2      drift score, 0 to 1
 *    transfer entropy T(X->Y) = H(Y'|Y) - H(Y'|Y,X)     whose drift precedes whose
 *
 * See inform.h for those measures which compare services by the second.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "drift.h"
#include "graph.h"
#include "inform.h"
#include "talks.h"

#define NCPU_ST    5             /* idle, light, busy, heavy, multi-core */
#define NMEM_ST    3             /* shrink, flat, grow */
#define WIN_SEC   60             /* one drift window = one minute */
#define WINS      31             /* 30 minutes of history + the current one */
#define LEARN      5             /* complete minutes needed before judging */
#define TE_MIN     8             /* complete minutes needed for 'drives' */
#define SIGMAS     4.0           /* alarm at median + this many sigma */
#define MARGIN     0.03          /* ... but never closer than this */
#define SURROGATES 200
#define MAXLANES 256
#define NAMELEN   GRAPH_NAME
#define TALK_SEC   5             /* how often connections are read */
#define CHART    600             /* seconds of cpu kept, >= DRIFT_MAXCOLS */
#define INF_MIN  120             /* seconds needed for shared information */
#define INF_SEC    5             /* ... and how often it's refreshed */
#define INF_GROUP  4             /* most services in a total correlation */
#define INF_ODDS   0.00995       /* no rotated copy (of 100 to 199) did as well */
#define STATS_W   27             /* columns right of a chart */

struct win {                     /* minutes, common to all lanes */
   long id;                      /* wall clock minute */
   int n;                        /* samples seen */
   int complete, scored;
};

struct lwin {                    /* one lane's share of a minute */
   int cc[NCPU_ST], mc[NMEM_ST];
   double cpusum, rss0, rss1;
   double jsdc, jsdm, H;
   int driftc, driftm;
};

struct lane {
   char name[NAMELEN];
   float cpu[CHART];             /* ring, same index as Secs[] */
   double rss;                   /* MiB, < 0 when not running */
   double ncpu, nrss;            /* being accumulated, this sample */
   int nprocs;
   int nowst;                    /* latest memory state */
   int ready;                    /* thresholds are valid */
   double thrc, thrm;
   struct lwin w[WINS];
};

struct proc {
   int pid, ok;
   unsigned long long start, ticks;
   long long ns;                 /* < 0 when schedstat is unavailable */
   double rss;
   int tries;
   char name[NAMELEN];
};

static pthread_mutex_t Lock = PTHREAD_MUTEX_INITIALIZER;

/* everything below is guarded by Lock */
static struct win  Win[WINS];
static int         Nwin;
static struct lane *Lanes[MAXLANES];
static int         Nlanes;
static long        Secs[CHART];  /* the minute each ring slot belongs to */
static int         Head, Nsecs;  /* next ring slot, slots in use */
static struct graph_edge Talk[GRAPH_EDGES];
static int         Ntalk = -1;   /* -1 until first read */
static int         Hidden;       /* connections we couldn't attribute */
static int         Want_talks;   /* the graph is on display */

/* ------------------------------------------------ information theory --- */

double drift_entropy (const int *c, int n) {
   double h = 0, tot = 0;
   int i;

   for (i = 0; i < n; i++) tot += c[i];
   if (tot <= 0) return 0;
   for (i = 0; i < n; i++)
      if (c[i] > 0) h -= c[i] / tot * log2(c[i] / tot);
   return h;
}

/* Krichevsky-Trofimov smoothing keeps unseen states from costing infinity */
double drift_jsd (const int *a, const int *b, int n) {
   double ta = 0.5 * n, tb = 0.5 * n, d = 0;
   int i;

   for (i = 0; i < n; i++) { ta += a[i]; tb += b[i]; }
   for (i = 0; i < n; i++) {
      double p = (a[i] + 0.5) / ta, q = (b[i] + 0.5) / tb, m = (p + q) / 2;
      d += 0.5 * p * log2(p / m) + 0.5 * q * log2(q / m);
   }
   return d;
}

/* Schreiber's transfer entropy for two 0/1 series, history length 1 */
double drift_transfer (const unsigned char *x, const unsigned char *y, int n) {
   int fpx[8] = {0}, fp[4] = {0}, px[4] = {0}, p[2] = {0};
   double t;
   int i;

   if (n <= 2) return 0;
   for (i = 0; i + 1 < n; i++) {
      int f = !!y[i + 1], b = !!y[i], a = !!x[i];
      fpx[f * 4 + b * 2 + a]++;
      fp[f * 2 + b]++;
      px[b * 2 + a]++;
      p[b]++;
   }
   t = (drift_entropy(fp, 4) - drift_entropy(p, 2))
     - (drift_entropy(fpx, 8) - drift_entropy(px, 4));
   return t > 0 ? t : 0;
}

static int cmp_dbl (const void *a, const void *b) {
   double x = *(const double *)a, y = *(const double *)b;
   return (x > y) - (x < y);
}

static double median (double *v, int n) {
   qsort(v, n, sizeof(*v), cmp_dbl);
   return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

/* median + k sigma, with sigma taken from the median absolute deviation so
   that a minority of bad minutes can't raise the bar */
double drift_threshold (const double *s, int n) {
   double v[WINS], m, sd;
   int i;

   if (n < 1) return INFINITY;
   if (n > WINS) n = WINS;
   memcpy(v, s, n * sizeof(*v));
   m = median(v, n);
   for (i = 0; i < n; i++) v[i] = fabs(s[i] - m);
   sd = 1.4826 * median(v, n);
   return fmax(m + SIGMAS * sd, m + MARGIN);
}

/* ---------------------------------------------------------- scoring --- */

static int cpu_state (double c) {
   return c < 1 ? 0 : c < 10 ? 1 : c < 50 ? 2 : c < 150 ? 3 : 4;
}

static void score_lane (struct lane *l) {
   int tc[NCPU_ST] = {0}, tm[NMEM_ST] = {0};
   double sc[WINS], sm[WINS];
   int i, k, n = 0;

   for (i = 0; i < Nwin; i++) {
      if (!Win[i].complete) continue;
      for (k = 0; k < NCPU_ST; k++) tc[k] += l->w[i].cc[k];
      for (k = 0; k < NMEM_ST; k++) tm[k] += l->w[i].mc[k];
   }
   for (i = 0; i < Nwin; i++) {
      struct lwin *w = &l->w[i];
      int qc[NCPU_ST], qm[NMEM_ST];

      if (!Win[i].scored) continue;
      // a complete minute is judged against all the others, not itself
      for (k = 0; k < NCPU_ST; k++) qc[k] = tc[k] - (Win[i].complete ? w->cc[k] : 0);
      for (k = 0; k < NMEM_ST; k++) qm[k] = tm[k] - (Win[i].complete ? w->mc[k] : 0);
      w->jsdc = drift_jsd(w->cc, qc, NCPU_ST);
      w->jsdm = drift_jsd(w->mc, qm, NMEM_ST);
      w->H = drift_entropy(w->cc, NCPU_ST);
      if (Win[i].complete) {
         sc[n] = w->jsdc;
         sm[n++] = w->jsdm;
      }
   }
   l->ready = n >= LEARN;
   if (l->ready) {
      l->thrc = drift_threshold(sc, n);
      l->thrm = drift_threshold(sm, n);
   }
   for (i = 0; i < Nwin; i++) {
      struct lwin *w = &l->w[i];
      int judge = l->ready && Win[i].scored;
      w->driftc = judge && w->jsdc > l->thrc;
      w->driftm = judge && w->jsdm > l->thrm
         && w->rss0 >= 0 && w->rss1 != w->rss0;
   }
}

static void open_window (long id) {
   int i;

   if (Nwin == WINS) {
      memmove(Win, Win + 1, (WINS - 1) * sizeof(*Win));
      for (i = 0; i < Nlanes; i++)
         memmove(Lanes[i]->w, Lanes[i]->w + 1, (WINS - 1) * sizeof(struct lwin));
      Nwin--;
   }
   memset(&Win[Nwin], 0, sizeof(*Win));
   Win[Nwin].id = id;
   for (i = 0; i < Nlanes; i++) {
      memset(&Lanes[i]->w[Nwin], 0, sizeof(struct lwin));
      Lanes[i]->w[Nwin].rss0 = Lanes[i]->w[Nwin].rss1 = -1;
   }
   Nwin++;
}

static int lane_idle (const struct lane *l) {
   int i;

   if (l->rss >= 0) return 0;
   for (i = 0; i < Nwin; i++)
      if (l->w[i].cpusum > 0 || l->w[i].rss0 >= 0) return 0;
   return 1;
}

static struct lane *find_lane (const char *name) {
   struct lane *l;
   int i;

   for (i = 0; i < Nlanes; i++)
      if (!strcmp(Lanes[i]->name, name)) return Lanes[i];
   if (Nlanes == MAXLANES || !(l = calloc(1, sizeof(*l)))) return NULL;
   snprintf(l->name, sizeof(l->name), "%s", name);
   l->rss = -1;
   l->nowst = 1;
   // it was idle, with steady memory, for as long as we weren't seeing it
   for (i = 0; i < Nwin; i++) {
      l->w[i].cc[0] = Win[i].n;
      l->w[i].mc[1] = Win[i].n;
      l->w[i].rss0 = l->w[i].rss1 = -1;
   }
   return Lanes[Nlanes++] = l;
}

/* fold one finished sample into every lane (Lock is held) */
static void add_sample (const struct proc *p, const double *cpu, int np, time_t now) {
   long id = now / WIN_SEC;
   int i, sec;

   // a clock set backwards must not create out of order minutes
   if (Nwin && id < Win[Nwin - 1].id) id = Win[Nwin - 1].id;

   for (i = 0; i < Nlanes; i++) {
      Lanes[i]->ncpu = Lanes[i]->nrss = 0;
      Lanes[i]->nprocs = 0;
   }
   for (i = 0; i < np; i++) {
      struct lane *l = p[i].ok ? find_lane(p[i].name) : NULL;
      if (!l) continue;
      l->ncpu += cpu[i];
      l->nrss += p[i].rss;
      l->nprocs++;
   }
   if (!Nwin || Win[Nwin - 1].id != id) open_window(id);
   Win[Nwin - 1].n++;
   Secs[Head] = id;

   for (i = 0; i < Nwin; i++) {
      int last = i == Nwin - 1;
      Win[i].complete = !last && Win[i].n >= WIN_SEC / 2;
      // judging the current minute too early would flag anything
      // which a service always does at some fixed second of it
      Win[i].scored = Win[i].complete || (last && Win[i].n >= WIN_SEC * 3 / 4);
   }
   for (i = 0; i < Nlanes; i++) {
      struct lane *l = Lanes[i];
      struct lwin *w = &l->w[Nwin - 1];
      double rss = l->nprocs ? l->nrss : -1;

      l->nowst = 1;
      if (rss >= 0 && l->rss >= 0)
         l->nowst = rss - l->rss > 0.5 ? 2 : rss - l->rss < -0.5 ? 0 : 1;
      l->rss = rss;
      if (rss >= 0) {
         if (w->rss0 < 0) w->rss0 = rss;
         w->rss1 = rss;
      }
      w->cc[cpu_state(l->ncpu)]++;
      w->mc[l->nowst]++;
      w->cpusum += l->ncpu;
      l->cpu[Head] = l->ncpu;
   }
   Head = (Head + 1) % CHART;
   if (Nsecs < CHART) Nsecs++;

   for (sec = i = 0; i < Nlanes; i++) {
      if (lane_idle(Lanes[i])) { free(Lanes[i]); continue; }
      Lanes[sec++] = Lanes[i];
   }
   Nlanes = sec;
   for (i = 0; i < Nlanes; i++) score_lane(Lanes[i]);
}

/* --------------------------------------------------------- sampling --- */

static ssize_t slurp (const char *path, char *buf, size_t size) {
   ssize_t n;
   int fd = open(path, O_RDONLY | O_CLOEXEC);

   if (fd < 0) return -1;
   n = read(fd, buf, size - 1);
   close(fd);
   if (n < 0) return -1;
   buf[n] = '\0';
   return n;
}

/* names come from other users' processes: nothing which might confuse the
   terminal or show_special's '~' markup gets through */
static void set_name (char *dst, const char *src, size_t len) {
   size_t i;

   if (len >= NAMELEN) len = NAMELEN - 1;
   for (i = 0; i < len; i++) {
      unsigned char c = src[i];
      dst[i] = (c > ' ' && c < 127 && c != '~') ? c : '_';
   }
   dst[i] = '\0';
}

static const char *base_name (const char *s) {
   const char *p = strrchr(s, '/');
   return p ? p + 1 : s;
}

static int ends_with (const char *s, size_t n, const char *suffix) {
   size_t k = strlen(suffix);
   return n >= k && !strncmp(s + n - k, suffix, k);
}

/* the systemd service, else (for login sessions and such) the program */
static int name_by_unit (struct proc *p, const char *path) {
   char buf[4096], *cg, *s, *e;

   if (slurp(path, buf, sizeof(buf)) < 0) return 0;
   // the unified hierarchy's entry looks like '0::/path'
   if (!(cg = strstr(buf, "0::/"))) return 0;
   cg += 3;
   cg[strcspn(cg, "\n")] = '\0';
   for (e = cg + strlen(cg); e > cg; e = s) {
      size_t n;
      for (s = e; s > cg && s[-1] != '/'; s--) ;
      n = e - s;
      if (ends_with(s, n, ".scope")) return 0;
      if (ends_with(s, n, ".service")) {
         if (!strncmp(s, "user@", 5)) return 0;
         set_name(p->name, s, n - 8);
         return 1;
      }
      if (s > cg) s--;                       // step over the slash
   }
   return 0;
}

static int is_interpreter (const char *s) {
   static const char *const tab[] = { "node", "nodejs", "perl", "ruby", "bash", "sh", "dash" };
   size_t i;

   if (!strncmp(s, "python", 6)) return !s[6 + strspn(s + 6, "0123456789.")];
   for (i = 0; i < sizeof(tab) / sizeof(*tab); i++)
      if (!strcmp(s, tab[i])) return 1;
   return 0;
}

static void name_proc (struct proc *p, const char *comm) {
   char path[64], buf[2048];
   const char *a;
   ssize_t n;

   snprintf(path, sizeof(path), "/proc/%d/cgroup", p->pid);
   if (name_by_unit(p, path)) { p->tries = 3; return; }

   snprintf(path, sizeof(path), "/proc/%d/cmdline", p->pid);
   n = slurp(path, buf, sizeof(buf));
   if (n > 0) p->tries = 3;
   a = n > 0 ? base_name(buf) : "";
   if (is_interpreter(a)) {
      const char *arg = buf + strlen(buf) + 1;
      if (arg < buf + n && *arg && *arg != '-') a = base_name(arg);
   }
   if (!*a || strlen(a) >= NAMELEN || strpbrk(a, " \t\n")) a = comm;
   set_name(p->name, a, strlen(a));
}

static long long run_ns (int pid) {
   char path[64], buf[128];
   long long sum = 0;
   int seen = 0;
   struct dirent *d;
   DIR *dir;

   snprintf(path, sizeof(path), "/proc/%d/task", pid);
   if (!(dir = opendir(path))) return -1;
   while ((d = readdir(dir))) {
      char *end;
      long tid = strtol(d->d_name, &end, 10);
      if (tid < 1 || *end) continue;
      snprintf(path, sizeof(path), "/proc/%d/task/%ld/schedstat", pid, tid);
      if (slurp(path, buf, sizeof(buf)) < 1) continue;
      sum += strtoll(buf, NULL, 10);
      seen = 1;
   }
   closedir(dir);
   return seen ? sum : -1;
}

static int cmp_proc (const void *a, const void *b) {
   return ((const struct proc *)a)->pid - ((const struct proc *)b)->pid;
}

static int read_proc (struct proc *p, const struct proc *old, int nold, double page) {
   char path[64], buf[1024], comm[32], *o, *c;
   unsigned long long ut, st;
   const struct proc *was;
   long rss;
   int ppid;

   snprintf(path, sizeof(path), "/proc/%d/stat", p->pid);
   if (slurp(path, buf, sizeof(buf)) < 1) return 0;
   if (!(o = strchr(buf, '(')) || !(c = strrchr(buf, ')')) || c < o) return 0;
   *c = '\0';
   snprintf(comm, sizeof(comm), "%.31s", o + 1);
   if (5 != sscanf(c + 1
      , " %*c %d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu"
        " %*d %*d %*d %*d %*d %*d %llu %*u %ld"
      , &ppid, &ut, &st, &p->start, &rss)) return 0;
   p->ticks = ut + st;
   p->rss = rss * page;
   p->ns = run_ns(p->pid);

   was = nold ? bsearch(p, old, nold, sizeof(*old), cmp_proc) : NULL;
   if (was && was->start == p->start) {
      p->tries = was->tries;
      memcpy(p->name, was->name, sizeof(p->name));
   }
   if (ppid == 2 || p->pid == 2) strcpy(p->name, "kernel");
   else if (p->tries < 3) {                  // it might not have exec'd yet
      p->tries++;
      name_proc(p, comm);
   }
   return p->ok = 1;
}

static int scan_procs (struct proc **out, const struct proc *old, int nold, double page) {
   struct proc *v = NULL;
   int n = 0, max = 0;
   struct dirent *d;
   DIR *dir = opendir("/proc");

   *out = NULL;
   if (!dir) return 0;
   while ((d = readdir(dir))) {
      char *end;
      long pid = strtol(d->d_name, &end, 10);
      if (pid < 1 || *end) continue;
      if (n == max) {
         struct proc *t = realloc(v, (max = max ? max * 2 : 512) * sizeof(*v));
         if (!t) break;
         v = t;
      }
      memset(&v[n], 0, sizeof(*v));
      v[n].pid = pid;
      if (read_proc(&v[n], old, nold, page)) n++;
   }
   closedir(dir);
   if (n) qsort(v, n, sizeof(*v), cmp_proc);
   *out = v;
   return n;
}

static double mono (void) {
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void update_talks (const struct proc *p, int np) {
   struct graph_edge e[GRAPH_EDGES];
   int *pids = malloc((np + 1) * sizeof(*pids));
   int i, n, hidden;

   if (!pids) return;
   for (i = 0; i < np; i++) pids[i] = p[i].pid;
   n = talks_find(pids, p[0].name, sizeof(*p), np, e, GRAPH_EDGES, &hidden);
   free(pids);
   pthread_mutex_lock(&Lock);
   memcpy(Talk, e, n * sizeof(*e));
   Ntalk = n;
   Hidden = hidden;
   pthread_mutex_unlock(&Lock);
}

static void *sampler (void *unused) {
   double page = sysconf(_SC_PAGESIZE) / 1048576.0;
   double hz = sysconf(_SC_CLK_TCK), was = 0;
   struct proc *old = NULL;
   struct timespec next;
   int nold = 0, talks, since = TALK_SEC;

   (void)unused;
   clock_gettime(CLOCK_MONOTONIC, &next);
   for (;;) {
      struct proc *cur;
      double at = mono(), secs = at - was, *cpu;
      int i, n = scan_procs(&cur, old, nold, page);

      if (old && n && secs > 0 && (cpu = calloc(n, sizeof(*cpu)))) {
         for (i = 0; i < n; i++) {
            struct proc *a = bsearch(&cur[i], old, nold, sizeof(*old), cmp_proc);
            double ticks, ns;
            if (!a || a->start != cur[i].start || strcmp(a->name, cur[i].name)) continue;
            ticks = cur[i].ticks > a->ticks ? 100.0 * (cur[i].ticks - a->ticks) / hz / secs : 0;
            ns = cur[i].ns > a->ns ? 100.0 * (cur[i].ns - a->ns) / 1e9 / secs : 0;
            // an exiting thread takes its nanoseconds along, but ticks remain
            cpu[i] = (cur[i].ns < 0 || a->ns < 0 || ticks - ns > 2) ? ticks : ns;
         }
         pthread_mutex_lock(&Lock);
         add_sample(cur, cpu, n, time(NULL));
         pthread_mutex_unlock(&Lock);
         free(cpu);
      }
      pthread_mutex_lock(&Lock);
      talks = Want_talks;
      pthread_mutex_unlock(&Lock);
      if (!talks) since = TALK_SEC;
      else if (n && ++since > TALK_SEC) {
         since = 1;
         update_talks(cur, n);
      }
      free(old);
      old = cur;
      nold = n;
      was = at;

      next.tv_sec++;
      if (mono() > next.tv_sec + next.tv_nsec / 1e9)      // overrun or ^Z
         clock_gettime(CLOCK_MONOTONIC, &next);
      while (EINTR == clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL)) ;
   }
   return NULL;
}

int drift_start (void) {
   static int running;
   sigset_t all, was;
   pthread_t id;
   int rc;

   if (running) return 0;
   sigfillset(&all);                         // signals belong to top itself
   pthread_sigmask(SIG_BLOCK, &all, &was);
   rc = pthread_create(&id, NULL, sampler, NULL);
   pthread_sigmask(SIG_SETMASK, &was, NULL);
   if (rc) return rc;
   pthread_detach(id);
   running = 1;
   return 0;
}

/* --------------------------------------------------------- 'drives' --- */

struct edge { int from, to; double te; };

/* whose drift precedes whose, tested against shuffled copies */
static int find_edges (struct lane *const *v, int n, struct edge *e, int max) {
   static struct edge hit[DRIFT_LANES * DRIFT_LANES];
   static char key[DRIFT_LANES][NAMELEN];
   static long done = -1;
   static int nhit, nkey;
   unsigned char s[DRIFT_LANES][WINS], mix[WINS];
   int i, j, k, r, len = 0;

   // once a minute is enough, unless the lanes shown have changed
   for (i = 0; i < n && i < nkey && !strcmp(key[i], v[i]->name); i++) ;
   if (!Nwin) return 0;
   if (done != Win[Nwin - 1].id || i != n || n != nkey) {
      uint32_t rng = 7;
      done = Win[Nwin - 1].id;
      nhit = 0;
      nkey = n;
      for (i = 0; i < n; i++) strcpy(key[i], v[i]->name);
      for (k = 0; k < Nwin; k++) {
         if (!Win[k].complete) continue;
         for (i = 0; i < n; i++) s[i][len] = v[i]->w[k].driftc || v[i]->w[k].driftm;
         len++;
      }
      for (i = 0; i < n && len >= TE_MIN; i++)
         for (j = 0; j < n; j++) {
            double te = i == j ? 0 : drift_transfer(s[i], s[j], len);
            int beat = 0;
            if (te < 0.02) continue;
            memcpy(mix, s[i], len);
            for (r = 0; r < SURROGATES; r++) {
               for (k = len - 1; k > 0; k--) {
                  unsigned char t = mix[k];
                  int x;
                  rng = rng * 1664525u + 1013904223u;
                  x = (rng >> 16) % (k + 1);
                  mix[k] = mix[x];
                  mix[x] = t;
               }
               if (drift_transfer(mix, s[j], len) >= te - 1e-12) beat++;
            }
            if ((beat + 1.0) / (SURROGATES + 1) >= 0.05) continue;
            for (k = nhit++; k > 0 && hit[k - 1].te < te; k--) hit[k] = hit[k - 1];
            hit[k].from = i; hit[k].to = j; hit[k].te = te;
         }
   }
   for (i = 0; i < nhit && i < max; i++) e[i] = hit[i];
   return i;
}

/* -------------------------------------------------------- rendering --- */

struct out { char *p; size_t left; int lines; };

static void put (struct out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put (struct out *o, const char *fmt, ...) {
   va_list ap;
   int n;

   va_start(ap, fmt);
   n = vsnprintf(o->p, o->left, fmt, ap);
   va_end(ap);
   if (n < 0) return;
   if ((size_t)n >= o->left) n = o->left - 1;
   o->p += n;
   o->left -= n;
}

static void fill (char *dst, char c, int n) {
   if (n < 0) n = 0;
   memset(dst, c, n);
   dst[n] = '\0';
}

static void rule (struct out *o, int cols, const char *title) {
   char dash[DRIFT_MAXCOLS + 1];

   fill(dash, '-', cols - (int)strlen(title) - 5);
   put(o, "--- %s~2 %s\n", title, dash);
   o->lines++;
}

static double lane_mean (const struct lane *l) {
   double sum = 0;
   int i, n = 0;

   for (i = 0; i < Nwin; i++) { sum += l->w[i].cpusum; n += Win[i].n; }
   return n ? sum / n : 0;
}

/* newest minute with a verdict, -1 if none */
static int newest (void) {
   int i;
   for (i = Nwin - 1; i >= 0 && !Win[i].scored; i--) ;
   return i;
}

static int lane_drifts (const struct lane *l) {
   int i = newest();
   return i >= 0 && (l->w[i].driftc || l->w[i].driftm);
}

static int minute_drifts (const struct lane *l, long id) {
   int i;
   for (i = Nwin - 1; i >= 0; i--)
      if (Win[i].id == id) return l->w[i].driftc || l->w[i].driftm;
   return 0;
}

/* drifting services first, then the busiest */
static int pick_lanes (struct lane **v, int max) {
   double rank[DRIFT_LANES];
   int i, k, n = 0;

   for (i = 0; i < Nlanes; i++) {
      double r = lane_mean(Lanes[i]) + (lane_drifts(Lanes[i]) ? 1e6 : 0);
      if (n == max && r <= rank[n - 1]) continue;
      for (k = n < max ? n++ : n - 1; k > 0 && rank[k - 1] < r; k--) {
         rank[k] = rank[k - 1];
         v[k] = v[k - 1];
      }
      rank[k] = r;
      v[k] = Lanes[i];
   }
   return n;
}

static void render_lane (struct out *o, const struct lane *l, int cols, int bars) {
   static const char *const mem[] = { "shrink", "flat", "grow" };
   int stats = cols >= 60, width = cols - 7 - (stats ? STATS_W : 0);
   int show = width < Nsecs ? width : Nsecs, i, r, last = newest(), drifts = lane_drifts(l);
   double peak = 0, top, now = l->cpu[(Head + CHART - 1) % CHART];
   char side[4][STATS_W + 8], info[64], pad[DRIFT_MAXCOLS + 1];

   for (i = 0; i < show; i++)
      peak = fmax(peak, l->cpu[(Head + CHART - show + i) % CHART]);
   for (top = 10; top < peak; ) {            // 10 20 50 100 200 500 ...
      double d = pow(10, floor(log10(top) + 1e-9));
      top = top / d < 1.5 ? 2 * d : top / d < 3 ? 5 * d : 10 * d;
   }

   snprintf(info, sizeof(info), "cpu %.0f%%  mem %.0fM %s"
      , now, l->rss < 0 ? 0 : l->rss, mem[l->nowst]);
   fill(pad, ' ', cols - 2 - (int)strlen(l->name) - (int)strlen(info));
   put(o, " %s~2%s %s\n", l->name, pad, info);
   o->lines++;

   for (i = 0; i < 4; i++) side[i][0] = '\0';
   if (l->ready && last >= 0) {
      const struct lwin *w = &l->w[last];
      double rc = w->jsdc / l->thrc, rm = w->jsdm / l->thrm;
      int m = w->driftm && !w->driftc ? 1 : w->driftc && !w->driftm ? 0 : rm > rc;
      int on = (int)((m ? rm : rc) * 5 + 0.5);
      char meter[12];

      // the bar is the alarm threshold, so anything past it is drift
      for (i = 0; i < 11; i++) meter[i] = i == 5 ? '|' : (i - (i > 5)) < on ? '#' : ' ';
      meter[11] = '\0';
      snprintf(side[0], sizeof(side[0]), "  H    %.2f bits", w->H);
      snprintf(side[1], sizeof(side[1]), "  JSD  %.2f %s  ", m ? w->jsdm : w->jsdc, m ? "mem" : "cpu");
      snprintf(side[2], sizeof(side[2]), "  [%s]", meter);
   } else {
      int done = 0;
      for (i = 0; i < Nwin; i++) done += Win[i].complete;
      snprintf(side[0], sizeof(side[0]), "  learning: %d of %d min", done, LEARN);
   }

   for (r = bars - 1; r >= 0; r--) {
      int row = bars - 1 - r, red = 0;

      if (row == 0) put(o, "%5.0f|", top);
      else put(o, "%5s|", r ? "" : "0");
      for (i = 0; i < width; i++) {
         int slot = (Head + CHART - width + i) % CHART, d = 0;
         char c = ' ';
         if (i >= width - show) {
            double h = l->cpu[slot] / top * bars - r;
            c = h >= 1 ? '#' : h >= 0.55 ? ':' : h >= 0.15 ? '.' : r ? ' ' : '_';
            d = minute_drifts(l, Secs[slot]);
         }
         if (d != red) { put(o, red ? "~3" : "~1"); red = d; }
         put(o, "%c", c);
      }
      put(o, red ? "~3" : "~1");
      if (stats && row < 3 && side[row][0]) {
         put(o, "%s", side[row]);
         if (row == 1 && l->ready && last >= 0) put(o, drifts ? "~1DRIFT~4" : "ok");
      }
      put(o, "\n");
      o->lines++;
   }

   put(o, "      ");
   for (i = width - show; i < width; i++) {
      if (i == width - show) { fill(pad, ' ', i); put(o, "%s", pad); }
      put(o, "%c", minute_drifts(l, Secs[(Head + CHART - width + i) % CHART]) ? '^' : ' ');
   }
   put(o, "~3\n");
   o->lines++;
}

int drift_render (char *buf, size_t size, int cols, int rows, int maxlanes) {
   struct out o = { buf, size, 0 };
   struct lane *v[DRIFT_LANES];
   struct edge e[3];
   int i, n, ne, fit, bars;

   *buf = '\0';
   if (cols > DRIFT_MAXCOLS) cols = DRIFT_MAXCOLS;
   if (cols < 30 || rows < 7) return 0;
   if (maxlanes > DRIFT_LANES) maxlanes = DRIFT_LANES;

   pthread_mutex_lock(&Lock);
   Want_talks = 0;
   rule(&o, cols, "SmartWatcher");
   // a lane is its title, 3 or more rows of chart and the drift markers;
   // the rules above and below plus 'drives' need another 3
   fit = (rows - 2) / 5;
   if (fit > maxlanes) fit = maxlanes;
   n = pick_lanes(v, fit);
   if (!n) {
      put(&o, " collecting the first samples ...\n");
      o.lines++;
   } else {
      bars = (rows - 2) / n - 2;
      if (bars > 8) bars = 8;
      if (maxlanes < DRIFT_LANES && bars > 4) bars = 4;
      for (i = 0; i < n; i++) render_lane(&o, v[i], cols, bars);
      ne = find_edges(v, n, e, cols / 40 < 3 ? cols / 40 : 3);
      put(&o, " drives:~2 ");
      if (!ne) put(&o, "nothing yet");
      for (i = 0; i < ne; i++)
         put(&o, "%s%.15s ==%.2f==> %.15s", i ? "   " : "", v[e[i].from]->name, e[i].te, v[e[i].to]->name);
      put(&o, "\n");
      o.lines++;
   }
   pthread_mutex_unlock(&Lock);
   return o.lines;
}

/* the 2nd line in a node's box (Lock is held) */
static void node_note (const char *name, char *buf, int size) {
   int i;

   for (i = 0; i < Nlanes; i++)
      if (!strcmp(Lanes[i]->name, name)) {
         snprintf(buf, size, "%.0f%%%s", Lanes[i]->cpu[(Head + CHART - 1) % CHART]
            , lane_drifts(Lanes[i]) ? " DRIFT" : "");
         return;
      }
}

int drift_graph (char *buf, size_t size, int cols, int rows, int drives) {
   static char canvas[DRIFT_MAXROWS * DRIFT_MAXCOLS];
   struct graph_edge e[GRAPH_EDGES];
   struct out o = { buf, size, 0 };
   int i, n = 0, used, minutes = 0, first = 1, width;

   *buf = '\0';
   if (cols > DRIFT_MAXCOLS) cols = DRIFT_MAXCOLS;
   if (rows > DRIFT_MAXROWS) rows = DRIFT_MAXROWS;
   if (cols < 44 || rows < 8) return 0;

   pthread_mutex_lock(&Lock);
   Want_talks = !drives;
   if (drives) {
      struct lane *v[DRIFT_LANES];
      struct edge hit[GRAPH_EDGES];
      int nl = pick_lanes(v, DRIFT_LANES);
      n = find_edges(v, nl, hit, GRAPH_EDGES);
      for (i = 0; i < n; i++) {
         strcpy(e[i].from, v[hit[i].from]->name);
         strcpy(e[i].to, v[hit[i].to]->name);
         e[i].weight = hit[i].te;
      }
      for (i = 0; i < Nwin; i++) minutes += Win[i].complete;
   } else if (Ntalk > 0)
      memcpy(e, Talk, (n = Ntalk) * sizeof(*e));

   rule(&o, cols, drives ? "SmartWatcher: who drives whom" : "SmartWatcher: who talks to whom");
   used = graph_draw(canvas, rows - 3, cols, e, n, node_note);
   for (i = 0; i < used; i++) {
      put(&o, "%.*s\n", cols, canvas + i * cols);
      o.lines++;
   }
   if (!n) {
      if (!drives) put(&o, Ntalk < 0 ? " reading connections ...\n" : " no connections found\n");
      else if (minutes < TE_MIN) put(&o, " learning: %d of %d minutes\n", minutes, TE_MIN);
      else put(&o, " no service's drift predicts another's\n");
      o.lines++;
   } else {
      // what the picture can't show: strengths, then whatever was left out
      width = cols;
      put(&o, drives ? " bits:~2" : " connections:~2");
      width -= drives ? 6 : 13;
      for (int pass = 0; pass < 2; pass++)
         for (i = 0; i < n; i++) {
            char tmp[2 * NAMELEN + 32];
            int len;
            if (!!e[i].drawn == pass) continue;
            len = snprintf(tmp, sizeof(tmp), "%s%s%.14s>%.14s %.*f", first && pass ? " not drawn:" : ""
               , "  ", e[i].from, e[i].to, drives ? 2 : 0, e[i].weight);
            if (len > width) goto full;
            put(&o, "%s", tmp);
            width -= len;
            if (pass) first = 0;
         }
   full:
      put(&o, "\n");
      o.lines++;
   }
   if (!drives && Hidden) {
      put(&o, " %d more belong to other users' processes (run as root to see them)\n", Hidden);
      o.lines++;
   }
   pthread_mutex_unlock(&Lock);
   return o.lines;
}

/* ---------------------------------------------- shared information --- */

struct link {
   char a[NAMELEN], b[NAMELEN], via[NAMELEN];
   struct inform f;
   double ha, hb, given;         /* entropies, and I(a;b|via) */
};

static struct link Link[DRIFT_LANES * (DRIFT_LANES - 1) / 2];
static int    Nlink, Link_secs, Link_group;
static double Link_tc;

static int cmp_link (const void *a, const void *b) {
   double x = ((const struct link *)a)->f.v[INF_total], y = ((const struct link *)b)->f.v[INF_total];
   return (x < y) - (x > y);
}

/* compare the busiest services, pair by pair (Lock is held) */
static void find_links (void) {
   static unsigned char s[DRIFT_LANES][CHART];
   static double at = -INF_SEC;
   const unsigned char *group[INF_GROUP];
   struct lane *v[DRIFT_LANES];
   double h[DRIFT_LANES];
   int i, j, k, n, len = Nsecs;

   if (len < INF_MIN || mono() - at < INF_SEC) return;
   at = mono();
   n = pick_lanes(v, DRIFT_LANES);
   Nlink = Link_group = 0;
   Link_secs = len;
   for (i = 0; i < n; i++) {
      float line[CHART];
      int c[2] = {0};
      for (k = 0; k < len; k++) line[k] = v[i]->cpu[(Head + CHART - len + k) % CHART];
      inform_binary(line, s[i], len);
      for (k = 0; k < len; k++) c[s[i][k]]++;
      h[i] = drift_entropy(c, 2);
      if (h[i] > 0 && Link_group < INF_GROUP) group[Link_group++] = s[i];
   }
   Link_tc = inform_group(group, Link_group, len);
   for (i = 0; i < n; i++)
      for (j = i + 1; j < n; j++) {
         struct link *l = &Link[Nlink];
         if (h[i] <= 0 || h[j] <= 0) continue;
         inform_test(s[i], s[j], len, &l->f);
         // one test per pair, and a strict one since there are many pairs
         if (l->f.p[INF_total] > INF_ODDS || l->f.v[INF_total] < 0.02) continue;
         strcpy(l->a, v[i]->name);
         strcpy(l->b, v[j]->name);
         l->ha = h[i];
         l->hb = h[j];
         l->via[0] = '\0';
         for (k = 0; k < n; k++) {       // who best explains the pair away
            double g;
            if (k == i || k == j || h[k] <= 0) continue;
            g = inform_given(s[i], s[j], s[k], len);
            if (!l->via[0] || g < l->given) {
               l->given = g;
               strcpy(l->via, v[k]->name);
            }
         }
         Nlink++;
      }
   qsort(Link, Nlink, sizeof(*Link), cmp_link);
}

static void render_bar (struct out *o, int cols, const char *label, double bits, const char *note) {
   char bar[DRIFT_MAXCOLS + 1];
   int width = cols - 70, on;

   if (width > 50) width = 50;
   if (width < 10) width = 10;
   on = (int)(bits * width + 0.5);       // two states can share 1 bit at most
   if (on > width) on = width;
   fill(bar, '#', on);
   put(o, "   %-34.34s %.2f [%s~1%*s] %s\n", label, bits, bar, width - on, "", note);
   o->lines++;
}

int drift_shared (char *buf, size_t size, int cols, int rows) {
   struct out o = { buf, size, 0 };
   int i, fit;

   *buf = '\0';
   if (cols > DRIFT_MAXCOLS) cols = DRIFT_MAXCOLS;
   if (cols < 80 || rows < 9) return 0;

   pthread_mutex_lock(&Lock);
   Want_talks = 0;
   find_links();
   rule(&o, cols, "SmartWatcher: who shares information with whom");
   if (Nsecs < INF_MIN) {
      put(&o, " learning: %d of %d seconds\n", Nsecs, INF_MIN);
      o.lines++;
   } else {
      put(&o, " bits per second of cpu activity, last %d seconds", Link_secs);
      if (Link_group > 1)
         put(&o, "; %d busiest together: %.2f", Link_group, Link_tc);
      put(&o, "\n");
      o.lines++;
      if (!Nlink) {
         put(&o, " no two services share more than chance would\n");
         o.lines++;
      }
      fit = (rows - 3) / 6;
      for (i = 0; i < Nlink && i < fit; i++) {
         const struct link *l = &Link[i];
         const double *v = l->f.v, *p = l->f.p;
         int ab = p[INF_te_xy] <= INF_ODDS && v[INF_te_xy] >= 0.01;
         int ba = p[INF_te_yx] <= INF_ODDS && v[INF_te_yx] >= 0.01;
         int less = l->hb < l->ha;       // the one which is easier to explain
         double part = 100 * v[INF_mi] / (less ? l->hb : l->ha);
         char label[2 * NAMELEN + 8], note[64];

         put(&o, "\n %.20s and %.20s~2  ", l->a, l->b);
         if (ab != ba) put(&o, "%.20s leads\n", ab ? l->a : l->b);
         else put(&o, ab ? "each leads the other\n" : "move together\n");
         o.lines += 2;
         snprintf(note, sizeof(note), "%.0f%% of %.14s", part > 100 ? 100 : part, less ? l->b : l->a);
         render_bar(&o, cols, "mutual", v[INF_mi], note);
         snprintf(label, sizeof(label), "directed %.11s > %.11s", l->a, l->b);
         snprintf(note, sizeof(note), "%.2f from the past", v[INF_te_xy]);
         render_bar(&o, cols, label, v[INF_di_xy], note);
         snprintf(label, sizeof(label), "directed %.11s > %.11s", l->b, l->a);
         snprintf(note, sizeof(note), "%.2f from the past", v[INF_te_yx]);
         render_bar(&o, cols, label, v[INF_di_yx], note);
         if (l->via[0]) {
            snprintf(label, sizeof(label), "mutual, given %.19s", l->via);
            render_bar(&o, cols, label, l->given
               , v[INF_mi] >= 0.02 && l->given < v[INF_mi] / 4 ? "mostly explained by it" : "");
         }
      }
      if (i < Nlink) {
         put(&o, " %d more not shown\n", Nlink - i);
         o.lines++;
      }
   }
   pthread_mutex_unlock(&Lock);
   return o.lines;
}
