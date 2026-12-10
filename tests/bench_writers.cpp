#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include <pthread.h>
#include <sched.h>
#include <flat_hash_map.h>

static constexpr unsigned MaxThreads = 8;
static constexpr unsigned Iterations = 200000;

template <typename M>
static uint64_t count(const M& m){
  uint64_t n = 0;
  m.iterate([&](const auto&, const auto&){ ++n; });
  return n;
}

struct alignas(64) Stats{
  uint64_t retries = 0;
  uint64_t checksum = 0;
};

template <typename Fn>
static void measure(const char* name, unsigned threads, uint64_t operations, Fn&& fn){
  cpu_set_t available;
  if(sched_getaffinity(0, sizeof(available), &available) != 0){
    std::abort();
  }
  std::vector<int> cpus;
  for(int cpu = 0; cpu < CPU_SETSIZE; ++cpu){
    if(CPU_ISSET(cpu, &available)){
      cpus.push_back(cpu);
    }
  }
  if(threads > cpus.size()){
    return;
  }
  Stats stats[MaxThreads];
  std::barrier start(threads + 1);
  std::barrier finish(threads + 1);
  std::vector<std::thread> workers;
  for(unsigned ti = 0; ti < threads; ++ti){
    workers.emplace_back([&, ti]{
      cpu_set_t cpu;
      CPU_ZERO(&cpu);
      CPU_SET(cpus[ti], &cpu);
      if(pthread_setaffinity_np(pthread_self(), sizeof(cpu), &cpu) != 0){
        std::abort();
      }
      start.arrive_and_wait();
      fn(ti, stats[ti]);
      finish.arrive_and_wait();
    });
  }
  auto begin = std::chrono::steady_clock::now();
  start.arrive_and_wait();
  finish.arrive_and_wait();
  double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  uint64_t retries = 0;
  uint64_t checksum = 0;
  for(auto& worker : workers){
    worker.join();
  }
  for(unsigned ti = 0; ti < threads; ++ti){
    retries += stats[ti].retries;
    checksum += stats[ti].checksum;
  }
  std::printf("%-19s threads=%u Mops/s=%.3f retries=%llu checksum=%llu\n", name, threads,
    operations * threads / seconds / 1000000,
    (unsigned long long)retries, (unsigned long long)checksum);
}

// Benchmark alternative: one shared free-index stack, with a 32-bit ABA tag.
struct CasPool{
  static constexpr unsigned Slots = 10240;
  alignas(64) uint64_t head = 0;
  uint32_t next[Slots];

  CasPool(){
    for(uint32_t i = 0; i < Slots; ++i){
      next[i] = i + 1;
    }
    next[Slots - 1] = UINT32_MAX;
  }
  bool try_consume_unsafe(uintptr_t, uint32_t* out){
    uint64_t h = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
    uint32_t id = (uint32_t)h;
    if(id == UINT32_MAX){
      return false;
    }
    uint32_t n = __atomic_load_n(&next[id], __ATOMIC_RELAXED);
    uint64_t desired = ((h + (UINT64_C(1) << 32)) & UINT64_C(0xffffffff00000000)) | n;
    if(!__atomic_compare_exchange_n(&head, &h, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)){
      return false;
    }
    *out = id;
    return true;
  }
  bool try_produce_unsafe(uintptr_t, uint32_t id){
    uint64_t h = __atomic_load_n(&head, __ATOMIC_RELAXED);
    __atomic_store_n(&next[id], (uint32_t)h, __ATOMIC_RELAXED);
    uint64_t desired = ((h + (UINT64_C(1) << 32)) & UINT64_C(0xffffffff00000000)) | id;
    return __atomic_compare_exchange_n(&head, &h, desired, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
};

template <class Pool, unsigned Batch>
static void allocator_bench(const char* name, unsigned threads){
  auto pool = std::make_unique<Pool>();
  constexpr unsigned rounds = Iterations / Batch;
  measure(name, threads, rounds * Batch * 2, [&](unsigned ti, Stats& stats){
    uint32_t ids[Batch];
    for(unsigned round = 0; round < rounds; ++round){
      for(auto& id : ids){
        if constexpr(std::is_same_v<Pool, CasPool>){
          while(!pool->try_consume_unsafe(ti, &id)){
            ++stats.retries;
          }
        }else{
          id = pool->consume(ti);
          if(id == Pool::invalid){
            std::abort();
          }
        }
        stats.checksum += id;
      }
      for(auto id : ids){
        if constexpr(std::is_same_v<Pool, CasPool>){
          while(!pool->try_produce_unsafe(ti, id)){
            ++stats.retries;
          }
        }else{
          pool->produce(ti, id);
        }
      }
    }
  });
}

struct Key{
  uint32_t src_ip;
  uint32_t dst_ip;
  uint32_t id;
};
struct __attribute__((packed)) Key13{
  Key fields;
  uint8_t protocol;
};
struct Value{
  uint64_t time;
  uint64_t tokens;
  uint32_t limit;
};
template <typename K>
using Map = flat_hash_map<K, Value, 32768, MaxThreads>;

template <typename K>
static K make_key(unsigned ti, uint32_t key){
  if constexpr(std::is_same_v<K, uint32_t>){
    return ti * 1024 + key;
  }else if constexpr(std::is_same_v<K, uint64_t>){
    return ((uint64_t)ti << 32) | key;
  }else if constexpr(std::is_same_v<K, Key>){
    return {ti, key, 42};
  }else{
    return {{ti, key, 42}, 6};
  }
}

template <typename K>
static void map_bench(bool churn, unsigned threads){
  using M = Map<K>;
  auto map = std::make_unique<M>();
  for(unsigned ti = 0; ti < threads; ++ti){
    for(uint32_t key = 0; key < 1024; ++key){
      if(map->template update<1>(ti, make_key<K>(ti, key), {0, 0, 100}) != M::Result::ok){
        std::abort();
      }
    }
  }
  measure(churn ? "map erase/insert" : "map replace", threads, Iterations * (churn ? 2 : 1),
    [&](unsigned ti, Stats& stats){
      auto retry = [&](auto&& op){
        for(;;){
          auto r = op();
          if(r == M::Result::ok){
            return;
          }
          if(r != M::Result::contention){
            std::abort();
          }
          ++stats.retries;
        }
      };
      for(unsigned i = 0; i < Iterations; ++i){
        K key = make_key<K>(ti, i % 1024);
        if(churn){
          retry([&]{ return map->erase(ti, key); });
          retry([&]{ return map->template update<1>(ti, key, {i, i, 100}); });
        }else{
          retry([&]{ return map->template update<2>(ti, key, {i, i, 100}); });
        }
      }
      stats.checksum = Iterations;
    });
  if(count(*map) != threads * 1024){
    std::abort();
  }
}

template <typename K>
static void map_benches(){
  std::printf("key bytes=%zu map bytes=%zu\n", sizeof(K), sizeof(Map<K>));
  for(unsigned threads : {1u, 4u, 8u}){
    map_bench<K>(false, threads);
    map_bench<K>(true, threads);
  }
}

int main(int argc, char** argv){
  if(argc != 2 || (std::strcmp(argv[1], "map") != 0 && std::strcmp(argv[1], "alloc") != 0)){
    std::fprintf(stderr, "usage: %s map|alloc\n", argv[0]);
    return 1;
  }
  if(std::strcmp(argv[1], "map") == 0){
    map_benches<uint32_t>();
    map_benches<uint64_t>();
    map_benches<Key>();
    map_benches<Key13>();
  }else{
    for(unsigned threads : {1u, 4u, 8u}){
      using Pool = flwb_t<uint32_t, MaxThreads, 8192, flwb_settings_t{.block_total_divisor = 4, .implement_rotate = true}>;
      allocator_bench<Pool, 1>("flwb cached", threads);
      allocator_bench<CasPool, 1>("CAS stack pairs", threads);
      allocator_bench<Pool, 1024>("flwb burst", threads);
      allocator_bench<CasPool, 1024>("CAS stack burst", threads);
    }
  }
}
