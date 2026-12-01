/* Astride: adaptive-distance per-PC stride prefetcher (CSE220 Lab 4 championship).

   Trains at the DCACHE on every on-path load: misses, hits, and first hits to prefetched
   lines (the built-in stridepc misses that last kind, so it stops seeing a PC's accesses
   once its own prefetches start working).

   Per load PC: last line, line stride, 2-bit confidence, lookahead distance (in strides),
   and the furthest line already prefetched (frontier). With confidence >= threshold it keeps
   the frontier at line + dist*stride, at most DEGREE new prefetches per access.

   Distance adapts per PC from the prefetcher's own feedback. A small direct-mapped filter
   remembers recently issued prefetch lines and which entry issued them:
     - a demand MISS to a remembered line means the prefetch was late -> dist += STEP
     - a first HIT to a remembered prefetched line means it was timely; after TIMELY_DEC
       of those in a row, dist -= 1 (to keep pollution down)
   Optional: an accuracy epoch per PC throttles a PC whose prefetches are rarely used, and
   an MLC tier prefetches further out (dist*MLC_MULT) into the MLC.

   Storage (defaults): 256 entries x ~15 B + 1024-entry filter x ~4 B = ~7.8 KB. */
#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"
#include "globals/utils.h"

#include "debug/debug.param.h"
#include "debug/debug_macros.h"
#include "debug/debug_print.h"

#include "core.param.h"
#include "general.param.h"
#include "memory/memory.param.h"
#include "prefetcher/pref.param.h"
#include "prefetcher/pref_astride.param.h"

#include "prefetcher/pref_astride.h"
#include "prefetcher/pref_common.h"

#include "statistics.h"

typedef struct {
  Flag valid;
  Addr pc;
  Addr last_line;
  int stride;
  uns conf;      /* 0..3 */
  uns dist;      /* lookahead in strides */
  Addr frontier; /* furthest line prefetched to the DCACHE (0 = none) */
  Addr mlc_frontier;
  uns timely_run;
  uns issued, used; /* accuracy epoch */
  Flag throttled;
  Counter lru;
} Astride_Entry;

typedef struct {
  Addr line;
  uns entry; /* table index that issued it */
  Addr pc;
} Astride_Rpf;

static struct {
  HWP_Info* hwp_info;
  HWP_Type dest;
  Astride_Entry* tab;
  Astride_Rpf* rpf;
  Counter tick;
} ads;

void pref_astride_init(HWP* hwp) {
  if (!pref_hwp_enabled(hwp))
    return;
  ASSERTM(0, pref_hwp_instance_enabled(hwp, PREF_TRAIN_LEVEL_DCACHE), "astride trains at the DCACHE only\n");
  hwp->hwp_info->enabled = TRUE;
  ads.hwp_info = hwp->hwp_info;
  ads.dest = pref_hwp_instance_dest(hwp, PREF_TRAIN_LEVEL_DCACHE);
  ads.tab = (Astride_Entry*)calloc(PREF_ASTRIDE_TABLE_N, sizeof(Astride_Entry));
  ads.rpf = (Astride_Rpf*)calloc(PREF_ASTRIDE_RPF_N, sizeof(Astride_Rpf));
}

static inline uns rpf_idx(Addr line) {
  return (uns)((line ^ (line >> 10)) % PREF_ASTRIDE_RPF_N);
}

static Astride_Entry* rpf_take(Addr line) {
  Astride_Rpf* r = &ads.rpf[rpf_idx(line)];
  if (r->line != line || !r->line)
    return NULL;
  r->line = 0;
  Astride_Entry* e = &ads.tab[r->entry];
  return (e->valid && e->pc == r->pc) ? e : NULL;
}

static void issue(Astride_Entry* e, Addr line, HWP_Type dest) {
  if (dest == ads.dest) {
    Astride_Rpf* r = &ads.rpf[rpf_idx(line)];
    r->line = line;
    r->entry = (uns)(e - ads.tab);
    r->pc = e->pc;
    e->issued++;
  }
  pref_addto_dest_req_queue(0, dest, line, ads.hwp_info->id);
}

static void accuracy_epoch(Astride_Entry* e) {
  if (!PREF_ASTRIDE_ACC_EPOCH || e->issued < PREF_ASTRIDE_ACC_EPOCH)
    return;
  e->throttled = (e->used * 100 < e->issued * PREF_ASTRIDE_ACC_MIN_PCT);
  if (e->throttled)
    e->dist = PREF_ASTRIDE_DIST_MIN;
  e->issued = e->used = 0;
}

/* Advance a frontier toward target along stride, at most `budget` lines. */
static uns advance(Astride_Entry* e, Addr line, Addr* frontier, Addr target, uns budget, HWP_Type dest) {
  int s = e->stride;
  Addr next = line + s;
  /* Reuse the frontier if it is ahead of the current line and not past the target. */
  if (*frontier) {
    long ahead = (long)(*frontier - line) / s;
    long limit = (long)(target - line) / s;
    if (ahead > 0 && ahead <= limit)
      next = *frontier + s;
  }
  uns n = 0;
  while (n < budget && ((s > 0) ? (next <= target) : (next >= target))) {
    issue(e, next, dest);
    *frontier = next;
    next += s;
    n++;
  }
  return n;
}

static void train(Addr lineAddr, Addr pc, int kind /* 0 miss, 1 hit, 2 pref hit */) {
  if (!pc)
    return;
  Addr line = lineAddr >> LOG2(DCACHE_LINE_SIZE);
  ads.tick++;

  /* Feedback on our own prefetches. */
  if (kind != 1) {
    Astride_Entry* f = rpf_take(line);
    if (f) {
      f->used++;
      if (kind == 0) { /* demand missed on a line we prefetched: late */
        f->dist = MIN2(f->dist + PREF_ASTRIDE_DIST_STEP, PREF_ASTRIDE_DIST_MAX);
        f->timely_run = 0;
        STAT_EVENT(0, PREF_ASTRIDE_LATE);
      } else {
        STAT_EVENT(0, PREF_ASTRIDE_TIMELY);
        if (PREF_ASTRIDE_TIMELY_DEC && ++f->timely_run >= PREF_ASTRIDE_TIMELY_DEC) {
          f->timely_run = 0;
          if (f->dist > PREF_ASTRIDE_DIST_MIN)
            f->dist--;
        }
      }
      accuracy_epoch(f);
    }
  }

  /* Find or allocate the PC's entry (allocate only on a miss or prefetched hit). */
  Astride_Entry* e = NULL;
  uns victim = 0;
  for (uns i = 0; i < PREF_ASTRIDE_TABLE_N; i++) {
    Astride_Entry* t = &ads.tab[i];
    if (t->valid && t->pc == pc) {
      e = t;
      break;
    }
    if (!t->valid || (ads.tab[victim].valid && t->lru < ads.tab[victim].lru))
      victim = i;
  }
  if (!e) {
    if (kind == 1)
      return;
    e = &ads.tab[victim];
    memset(e, 0, sizeof(*e));
    e->valid = TRUE;
    e->pc = pc;
    e->last_line = line;
    e->dist = PREF_ASTRIDE_DIST_INIT;
    e->lru = ads.tick;
    return;
  }
  e->lru = ads.tick;

  long delta = (long)(line - e->last_line);
  if (delta == 0)
    return;
  e->last_line = line;
  if (delta == e->stride) {
    if (e->conf < 3)
      e->conf++;
  } else {
    if (e->conf > 0)
      e->conf--;
    if (e->conf == 0) {
      e->stride = (int)delta;
      e->frontier = e->mlc_frontier = 0;
    }
    return;
  }

  uns need = PREF_ASTRIDE_CONF_THRESH + (e->throttled ? 1 : 0);
  if (e->conf < need || e->stride == 0)
    return;
  Addr target = line + (long)e->dist * e->stride;
  uns n = advance(e, line, &e->frontier, target, PREF_ASTRIDE_DEGREE, ads.dest);
  if (PREF_ASTRIDE_MLC_MULT > 1 && !e->throttled && n < PREF_ASTRIDE_DEGREE) {
    Addr mt = line + (long)e->dist * PREF_ASTRIDE_MLC_MULT * e->stride;
    if (!e->mlc_frontier || (long)(e->mlc_frontier - e->frontier) / e->stride < 0)
      e->mlc_frontier = e->frontier;
    advance(e, line, &e->mlc_frontier, mt, PREF_ASTRIDE_DEGREE - n, PREF_TO_UMLC);
  }
}

void pref_astride_dl0_miss(Addr lineAddr, Addr loadPC) {
  train(lineAddr, loadPC, 0);
}
void pref_astride_dl0_hit(Addr lineAddr, Addr loadPC) {
  train(lineAddr, loadPC, 1);
}
void pref_astride_dl0_pref_hit(Addr lineAddr, Addr loadPC) {
  train(lineAddr, loadPC, 2);
}
