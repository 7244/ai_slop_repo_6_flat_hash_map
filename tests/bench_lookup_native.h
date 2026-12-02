#pragma once

#include <algorithm>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <stdexcept>
#include <system_error>
#include <vector>
#include <sched.h>
#include <flat_hash_map.h>
#include "bench_lookup_shared.h"

struct LookupConfig{
  unsigned samples = 9;
  unsigned repeat = 4096;
};

inline void require(bool condition, const char* message){
  if(!condition){
    throw std::runtime_error(message);
  }
}

inline void check(int result, const char* operation){
  if(result < 0){
    throw std::system_error(-result, std::generic_category(), operation);
  }
}

inline unsigned number(const char* text){
  unsigned value;
  const char* end = text + std::strlen(text);
  auto parsed = std::from_chars(text, end, value);
  require(parsed.ec == std::errc{} && parsed.ptr == end && value > 0,
    "options require a positive integer");
  return value;
}

inline void validate_options(const LookupConfig& config){
  require(config.repeat <= INT_MAX && config.repeat % (LOOKUP_BENCH_MAX_QUERIES / LOOKUP_BENCH_BATCH) == 0,
    "repeat must be a positive multiple of 256, at most INT_MAX");
}

inline int pin_cpu(){
  cpu_set_t available;
  if(sched_getaffinity(0, sizeof(available), &available) != 0){
    check(-errno, "sched_getaffinity");
  }
  for(int cpu = 0; cpu < CPU_SETSIZE; ++cpu){
    if(CPU_ISSET(cpu, &available)){
      cpu_set_t selected;
      CPU_ZERO(&selected);
      CPU_SET(cpu, &selected);
      if(sched_setaffinity(0, sizeof(selected), &selected) != 0){
        check(-errno, "sched_setaffinity");
      }
      return cpu;
    }
  }
  throw std::runtime_error("no available CPU");
}

// Odd multipliers and xor shifts make this a bijection: hit/miss keys cannot overlap.
inline uint32_t make_key(uint32_t index){
  index += UINT32_C(0x9e3779b9);
  index = (index ^ (index >> 16)) * UINT32_C(0x21f0aaad);
  index = (index ^ (index >> 15)) * UINT32_C(0x735a2d97);
  return index ^ (index >> 15);
}

inline void validate(const LookupState& state, uint64_t operations, unsigned entries, bool hit){
  uint64_t expected = hit ? operations / entries * ((uint64_t)entries * (entries + 1) / 2) : 0;
  require(state.cursor == 0 && state.hits == (hit ? operations : 0) && state.checksum == expected,
    "lookup checksum, hit count, or query cursor mismatch");
}

template <bool Lookup, typename M>
__attribute__((noinline)) static void flat_batch(const M& map, const volatile LookupWorkload& workload,
    LookupState& state){
  uint32_t cursor = state.cursor;
  uint32_t mask = workload.mask & (LOOKUP_BENCH_MAX_QUERIES - 1);
  uint64_t checksum = 0;
  uint64_t hits = 0;
  for(unsigned i = 0; i < LOOKUP_BENCH_BATCH; ++i){
    uint32_t index = (cursor + i) & mask;
    uint32_t key = workload.queries[index].key;
    if constexpr(Lookup){
      const uint32_t* value = map.lookup(key);
      if(value){
        checksum += *value;
        ++hits;
      }
    }else{
      __asm__ volatile("" : "+r"(key));
      uint32_t value = workload.queries[index].expected;
      checksum += value;
      hits += value != 0;
    }
  }
  state.cursor = (cursor + LOOKUP_BENCH_BATCH) & mask;
  state.checksum += checksum;
  state.hits += hits;
}

template <bool Lookup, typename M>
static double measure_flat(const M& map, const LookupWorkload& workload, const LookupConfig& config, bool hit){
  LookupState state{};
  auto begin = std::chrono::steady_clock::now();
  for(unsigned i = 0; i < config.repeat; ++i){
    flat_batch<Lookup>(map, workload, state);
  }
  double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - begin).count();
  uint64_t operations = (uint64_t)config.repeat * LOOKUP_BENCH_BATCH;
  validate(state, operations, workload.mask + 1, hit);
  return ns / operations;
}

template <typename M>
static void sample_flat(const M& map, const LookupWorkload& workload, const LookupConfig& config, bool hit,
    unsigned sample, std::vector<double>& lookup, std::vector<double>& control){
  if(sample % 2){
    lookup.push_back(measure_flat<true>(map, workload, config, hit));
    control.push_back(measure_flat<false>(map, workload, config, hit));
  }else{
    control.push_back(measure_flat<false>(map, workload, config, hit));
    lookup.push_back(measure_flat<true>(map, workload, config, hit));
  }
}

template <unsigned Capacity, typename Run>
static void lookup_cases(Run&& run){
  using M = flat_hash_map<uint32_t, uint32_t, Capacity, 1>;
  static_assert(Capacity <= LOOKUP_BENCH_MAX_QUERIES);
  for(unsigned occupancy : {50u, 100u}){
    unsigned entries = Capacity * occupancy / 100;
    for(bool hit : {true, false}){
      auto map = std::make_unique<M>();
      auto workload = std::make_unique<LookupWorkload>();
      workload->mask = entries - 1;
      for(uint32_t i = 0; i < entries; ++i){
        require(map->template update<1>(0, make_key(i), i + 1) == M::Result::ok, "populate flat hash map failed");
        workload->queries[i] = {make_key(hit ? i : Capacity + i), hit ? i + 1 : 0};
      }
      std::mt19937 random(1);
      std::shuffle(workload->queries, workload->queries + entries, random);
      std::printf("capacity=%u buckets=%u entries=%u occupancy=%u%% workload=%s flat_bytes=%zu\n",
        Capacity, Capacity, entries, occupancy, hit ? "hit" : "miss", sizeof(M));
      run(*map, *workload, entries, hit);
    }
  }
}

inline double median(std::vector<double> values){
  std::sort(values.begin(), values.end());
  size_t middle = values.size() / 2;
  return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

inline double report(const char* name, const std::vector<double>& lookup, const std::vector<double>& control){
  double ns = median(lookup);
  auto range = std::minmax_element(lookup.begin(), lookup.end());
  std::printf("  %-4s lookup_ns/op=%.3f Mops/s=%.3f control_ns/op=%.3f min=%.3f max=%.3f\n",
    name, ns, 1000 / ns, median(control), *range.first, *range.second);
  return ns;
}
