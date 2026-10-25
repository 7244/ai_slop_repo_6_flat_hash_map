#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
#include "bench_lookup_shared.h"

struct{
  __uint(type, BPF_MAP_TYPE_HASH);
  __uint(max_entries, LOOKUP_BENCH_MAX_QUERIES);
  __type(key, __u32);
  __type(value, __u32);
} table SEC(".maps");

const volatile struct LookupWorkload workload = {0};
struct LookupState state;

static __always_inline int run(int lookup){
  __u32 cursor = state.cursor;
  __u32 mask = workload.mask & (LOOKUP_BENCH_MAX_QUERIES - 1);
  __u64 checksum = 0;
  __u64 hits = 0;
#pragma clang loop unroll(disable)
  for(__u32 i = 0; i < LOOKUP_BENCH_BATCH; ++i){
    __u32 index = (cursor + i) & mask;
    __u32 key = workload.queries[index].key;
    if(lookup){
      __u32* value = bpf_map_lookup_elem(&table, &key);
      if(value){
        checksum += *value;
        ++hits;
      }
    }else{
      asm volatile("" : "+r"(key));
      __u32 value = workload.queries[index].expected;
      checksum += value;
      hits += value != 0;
    }
  }
  state.cursor = (cursor + LOOKUP_BENCH_BATCH) & mask;
  state.checksum += checksum;
  state.hits += hits;
  return XDP_PASS;
}

SEC("xdp")
int lookup_bench(struct xdp_md* ctx){
  return run(1);
}

SEC("xdp")
int lookup_control(struct xdp_md* ctx){
  return run(0);
}

char LICENSE[] SEC("license") = "GPL";
