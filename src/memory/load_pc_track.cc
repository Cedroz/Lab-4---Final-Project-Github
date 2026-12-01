/* CSE220 Lab 4 analysis instrumentation. See load_pc_track.h. */

#include "memory/load_pc_track.h"

extern "C" {
#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"

#include "memory/memory.param.h"

#include "op.h"
#include "static_inst_info.h"
}

#include <algorithm>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// A load is "address-dependent on a load" if one of its address registers was produced by a
// load within this many register-dataflow hops (load -> ALU ... -> address reg). The hop limit
// keeps induction variables that were loaded long ago (i = [rsp+x]; i++; i++; ...) from being
// counted as indirect.
constexpr int kMaxDepHops = 3;
constexpr size_t kMaxDeltaBins = 4096;  // exact delta histogram per PC; rarer deltas spill to "other"
constexpr int kNumRegs = 1024;

struct PcStats {
  Counter dc_miss = 0;
  Counter mlc_miss = 0;
  Counter accesses = 0;
  Counter dep = 0;       // address regs produced by a load from another PC (within kMaxDepHops)
  Counter self_dep = 0;  // address regs produced by this same PC (pointer chasing)
  Counter delta_other = 0;
  Counter ndeltas = 0;
  Addr last_va = 0;
  bool has_last = false;
  std::unordered_map<int64_t, Counter> deltas;
  std::unordered_map<Addr, Counter> producers;  // producing load PC for dependent accesses
  std::unordered_set<Addr> addrs;
};

struct RegTaint {
  Addr producer = 0;  // load PC whose value (transitively) produced this register; 0 = none
  int hops = 0;
};

std::unordered_map<Addr, PcStats> g_pcs;
RegTaint g_regs[kNumRegs];
Counter g_insts = 0;
Counter g_dc_total = 0;
Counter g_mlc_total = 0;
Counter g_ld_val_nonzero = 0;
Counter g_ld_retired = 0;

PcStats& pc_entry(Addr pc) { return g_pcs[pc]; }

}  // namespace

extern "C" void load_pc_track_dcache_miss(Addr pc) {
  if (!LOAD_PC_TRACK)
    return;
  pc_entry(pc).dc_miss++;
  g_dc_total++;
}

extern "C" void load_pc_track_mlc_miss(Addr pc) {
  if (!LOAD_PC_TRACK)
    return;
  pc_entry(pc).mlc_miss++;
  g_mlc_total++;
}

extern "C" void load_pc_track_retire(Op* op) {
  if (!LOAD_PC_TRACK)
    return;
  if (op->eom)
    g_insts++;

  const Static_Op_Info* uop = op->uop;

  // Find the closest load producer among the source registers.
  RegTaint best;
  for (uns i = 0; i < uop->num_src_regs; i++) {
    uns id = uop->srcs[i].id;
    if (id >= kNumRegs)
      continue;
    const RegTaint& t = g_regs[id];
    if (t.producer && (!best.producer || t.hops < best.hops))
      best = t;
  }

  if (uop->mem_type == MEM_LD) {
    Addr pc = op->inst->addr;
    Addr va = op->oracle_info.va;
    PcStats& s = pc_entry(pc);
    s.accesses++;
    g_ld_retired++;
    if (op->dst_val[0])
      g_ld_val_nonzero++;
    s.addrs.insert(va);
    if (s.has_last) {
      int64_t d = (int64_t)(va - s.last_va);
      auto it = s.deltas.find(d);
      if (it != s.deltas.end())
        it->second++;
      else if (s.deltas.size() < kMaxDeltaBins)
        s.deltas.emplace(d, 1);
      else
        s.delta_other++;
      s.ndeltas++;
    }
    s.last_va = va;
    s.has_last = true;
    if (best.producer && best.hops <= kMaxDepHops) {
      if (best.producer == pc)
        s.self_dep++;
      else {
        s.dep++;
        s.producers[best.producer]++;
      }
    }
    for (uns i = 0; i < uop->num_dest_regs; i++) {
      uns id = uop->dests[i].id;
      if (id < kNumRegs)
        g_regs[id] = RegTaint{pc, 0};
    }
  } else {
    RegTaint out;
    if (best.producer) {
      out.producer = best.producer;
      out.hops = best.hops + 1;
    }
    for (uns i = 0; i < uop->num_dest_regs; i++) {
      uns id = uop->dests[i].id;
      if (id < kNumRegs)
        g_regs[id] = out;
    }
  }
}

extern "C" void load_pc_track_reset(void) {
  if (!LOAD_PC_TRACK)
    return;
  // Keep last_va so the first post-warmup access still gets a delta; drop all counts.
  for (auto& kv : g_pcs) {
    PcStats& s = kv.second;
    Addr last = s.last_va;
    bool has = s.has_last;
    s = PcStats();
    s.last_va = last;
    s.has_last = has;
  }
  g_insts = g_dc_total = g_mlc_total = g_ld_val_nonzero = g_ld_retired = 0;
}

extern "C" void load_pc_track_dump(void) {
  if (!LOAD_PC_TRACK)
    return;
  FILE* f = fopen("load_pc_track.out", "w");
  FILE* fa = fopen("load_pc_track.addrs", "wb");
  if (!f || !fa)
    return;
  fprintf(f, "# insts %llu dc_ld_miss %llu mlc_ld_miss %llu ld_retired %llu ld_val_nonzero %llu\n",
          (unsigned long long)g_insts, (unsigned long long)g_dc_total, (unsigned long long)g_mlc_total,
          (unsigned long long)g_ld_retired, (unsigned long long)g_ld_val_nonzero);
  fprintf(f,
          "# pc dc_miss mlc_miss accesses unique dep self_dep top_producer top_producer_cnt ndeltas delta_other "
          "ntop d1:c1 d2:c2 ...\n");

  // Address sets are written for every PC that missed at either level, so the table script can take
  // exact unions across simpoints.
  for (auto& kv : g_pcs) {
    const PcStats& s = kv.second;
    if (!s.dc_miss && !s.mlc_miss)
      continue;
    std::vector<std::pair<Counter, int64_t>> top;
    for (auto& d : s.deltas)
      top.push_back({d.second, d.first});
    std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
    if (top.size() > 8)
      top.resize(8);
    Addr tp = 0;
    Counter tpc = 0;
    for (auto& p : s.producers)
      if (p.second > tpc) {
        tp = p.first;
        tpc = p.second;
      }
    fprintf(f, "%llx %llu %llu %llu %zu %llu %llu %llx %llu %llu %llu %zu", (unsigned long long)kv.first,
            (unsigned long long)s.dc_miss, (unsigned long long)s.mlc_miss, (unsigned long long)s.accesses,
            s.addrs.size(), (unsigned long long)s.dep, (unsigned long long)s.self_dep, (unsigned long long)tp,
            (unsigned long long)tpc, (unsigned long long)s.ndeltas, (unsigned long long)s.delta_other, top.size());
    for (auto& t : top)
      fprintf(f, " %lld:%llu", (long long)t.second, (unsigned long long)t.first);
    fprintf(f, "\n");

    {
      std::vector<uint64_t> v(s.addrs.begin(), s.addrs.end());
      std::sort(v.begin(), v.end());
      uint64_t hdr[2] = {(uint64_t)kv.first, (uint64_t)v.size()};
      fwrite(hdr, sizeof(uint64_t), 2, fa);
      fwrite(v.data(), sizeof(uint64_t), v.size(), fa);
    }
  }
  fclose(f);
  fclose(fa);
}
