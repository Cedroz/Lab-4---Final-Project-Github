/* CSE220 Lab 4 analysis instrumentation (not a prefetcher, not part of any design).
 *
 * Per-load-PC statistics, enabled with --load_pc_track 1:
 *   - on-path demand load misses in the DCACHE and in the MLC, per PC
 *   - every retired (on-path, program-order) load: address, unique address set,
 *     delta-to-previous-access histogram, and whether its address registers were
 *     produced by an earlier load (register dataflow, used to detect A[B[i]]).
 * Everything is reset at the FULL_WARMUP boundary and dumped at the end of simulation
 * into load_pc_track.out (text) and load_pc_track.addrs (binary address sets).
 */
#ifndef __LOAD_PC_TRACK_H__
#define __LOAD_PC_TRACK_H__

#include "globals/global_types.h"

#ifdef __cplusplus
extern "C" {
#endif

struct Op_struct;

void load_pc_track_dcache_miss(Addr pc);
void load_pc_track_mlc_miss(Addr pc);
void load_pc_track_retire(struct Op_struct* op);
void load_pc_track_reset(void);
void load_pc_track_dump(void);

#ifdef __cplusplus
}
#endif

#endif /* __LOAD_PC_TRACK_H__ */
