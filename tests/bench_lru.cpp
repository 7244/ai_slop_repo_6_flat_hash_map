// LRU vs non-LRU cost: inserts below capacity, replaces, lookups, streaming
// inserts into a full map (mean and per-insert latency), and lookups during
// streaming writes. `off` streaming erases the oldest key itself before each
// insert; LRU modes only insert and let the map evict.
#include <algorithm>
#include <atomic>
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

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

using Lru = flat_hash_map_lru;
using clock_type = std::chrono::steady_clock;

static constexpr uint64_t C = uint64_t(1) << 20;
static constexpr uintptr_t T = 4;
static constexpr uint64_t RandomCount = uint64_t(1) << 20;

static std::vector<int> cpus;
static std::vector<uint32_t> random_offsets;

static void pin(unsigned index){
  cpu_set_t cpu;
  CPU_ZERO(&cpu);
  CPU_SET(cpus[index], &cpu);
  CHECK(pthread_setaffinity_np(pthread_self(), sizeof(cpu), &cpu) == 0);
}

static double ns_since(clock_type::time_point begin){
  return std::chrono::duration<double, std::nano>(clock_type::now() - begin).count();
}

enum Metric{
  insert_below,
  replace,
  hit,
  hit_skewed,
  miss,
  stream1,
  stream1_p50,
  stream1_p99,
  stream1_p999,
  stream1_max,
  stream1_slow,
  stream4,
  stream4_p50,
  stream4_p99,
  stream4_p999,
  stream4_max,
  stream4_retries,
  mixed_read,
  mixed_write,
  metric_count
};
using Sample = double[metric_count];

static void percentiles(std::vector<uint32_t>& ns, Sample& s, Metric p50){
  std::sort(ns.begin(), ns.end());
  auto at = [&](double q){ return (double)ns[(size_t)(q * (ns.size() - 1))]; };
  s[p50] = at(0.5);
  s[p50 + 1] = at(0.99);
  s[p50 + 2] = at(0.999);
  s[p50 + 3] = (double)ns.back();
}

template <Lru L, uintptr_t D>
struct Bench{
  using M = flat_hash_map<uint64_t, uint64_t, C, T, D, C, L>;
  std::unique_ptr<M> m = std::make_unique<M>();
  // Keys [base, base + C) are the most recent; all are present in `off`.
  uint64_t base = 0;
  uint64_t checksum = 0;

  // Returns contention retries.
  uint64_t stream_op(uintptr_t ti, uint64_t key){
    uint64_t retries = 0;
    if constexpr(L == Lru::off){
      for(;;){
        auto r = m->erase(ti, key - C);
        if(r == M::Result::ok){
          break;
        }
        CHECK(r == M::Result::contention);
        ++retries;
      }
    }
    for(;;){
      auto r = m->template update<1>(ti, key, key);
      if(r == M::Result::ok){
        return retries;
      }
      CHECK(r == M::Result::contention);
      ++retries;
    }
  }

  void fill(Sample& s){
    auto begin = clock_type::now();
    for(uint64_t k = 0; k < C / 2; ++k){
      CHECK(m->template update<1>(0, k, k) == M::Result::ok);
    }
    s[insert_below] = ns_since(begin) / (C / 2);
    for(uint64_t k = C / 2; k < C; ++k){
      CHECK(m->template update<1>(0, k, k) == M::Result::ok);
    }
  }

  void replaces(Sample& s){
    auto begin = clock_type::now();
    for(uint64_t i = 0; i < C; ++i){
      uint64_t k = base + random_offsets[i];
      CHECK(m->template update<0>(0, k, i) == M::Result::ok);
    }
    s[replace] = ns_since(begin) / C;
  }

  void lookups(Sample& s){
    auto run = [&](Metric metric, auto key_of){
      uint64_t sum = 0;
      auto begin = clock_type::now();
      for(uint64_t i = 0; i < RandomCount; ++i){
        uint64_t v;
        if(m->lookup_copy(key_of(i), v) == M::Result::ok){
          sum += v;
        }
        if(const uint64_t* p = m->lookup(key_of(i ^ 1))){
          sum += *p;
        }
      }
      s[metric] = ns_since(begin) / (2 * RandomCount);
      checksum += sum;
    };
    run(hit, [&](uint64_t i){ return base + random_offsets[i]; });
    // 99% of queries go to 1% of keys.
    run(hit_skewed, [&](uint64_t i){
      uint32_t r = random_offsets[i];
      return base + (r % 100 ? r % (C / 100) : r);
    });
    run(miss, [&](uint64_t i){ return base + 16 * C + random_offsets[i]; });
  }

  void stream_single(Sample& s){
    constexpr uint64_t N = C;
    auto begin = clock_type::now();
    for(uint64_t i = 0; i < N; ++i){
      stream_op(0, base + C + i);
    }
    s[stream1] = ns_since(begin) / N;
    base += N;
    std::vector<uint32_t> ns(N);
    for(uint64_t i = 0; i < N; ++i){
      auto t0 = clock_type::now();
      stream_op(0, base + C + i);
      double d = ns_since(t0);
      ns[i] = d > UINT32_MAX ? UINT32_MAX : (uint32_t)d;
    }
    base += N;
    s[stream1_slow] = (double)std::count_if(ns.begin(), ns.end(), [](uint32_t d){ return d > 10000; });
    percentiles(ns, s, stream1_p50);
  }

  // Thread ti inserts base + C + i*threads + ti and (off) erases that minus C,
  // which is present: it is from the window or this thread inserted it earlier.
  template <typename Fn>
  void run_threads(unsigned threads, Fn&& fn){
    std::barrier start(threads);
    std::vector<std::thread> workers;
    for(unsigned ti = 0; ti < threads; ++ti){
      workers.emplace_back([&, ti]{
        pin(ti);
        start.arrive_and_wait();
        fn(ti);
      });
    }
    for(auto& w : workers){
      w.join();
    }
  }

  void stream_multi(Sample& s){
    constexpr uint64_t PerThread = 2 * C / T;
    std::atomic<uint64_t> retries{0};
    auto begin = clock_type::now();
    run_threads(T, [&](unsigned ti){
      uint64_t local = 0;
      for(uint64_t i = 0; i < PerThread; ++i){
        local += stream_op(ti, base + C + i * T + ti);
      }
      retries += local;
    });
    s[stream4] = ns_since(begin) / (PerThread * T);
    s[stream4_retries] = (double)retries.load();
    base += PerThread * T;
    std::vector<uint32_t> per[T];
    run_threads(T, [&](unsigned ti){
      per[ti].resize(PerThread);
      for(uint64_t i = 0; i < PerThread; ++i){
        auto t0 = clock_type::now();
        stream_op(ti, base + C + i * T + ti);
        double d = ns_since(t0);
        per[ti][i] = d > UINT32_MAX ? UINT32_MAX : (uint32_t)d;
      }
    });
    base += PerThread * T;
    std::vector<uint32_t> ns;
    for(auto& v : per){
      ns.insert(ns.end(), v.begin(), v.end());
    }
    percentiles(ns, s, stream4_p50);
  }

  // Two writers stream for a fixed time while two readers query the recent half.
  void mixed(Sample& s){
    constexpr unsigned Writers = 2;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> progress[Writers] = {};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> writes{0};
    std::atomic<uint64_t> sum{0};
    double seconds = 0;
    std::barrier start(2 * Writers + 1);
    std::vector<std::thread> threads;
    for(unsigned ti = 0; ti < Writers; ++ti){
      threads.emplace_back([&, ti]{
        pin(ti);
        start.arrive_and_wait();
        uint64_t i = 0;
        for(; !stop.load(std::memory_order_relaxed); ++i){
          stream_op(ti, base + C + i * Writers + ti);
          if(i % 256 == 0){
            progress[ti].store(i, std::memory_order_relaxed);
          }
        }
        writes += i;
      });
    }
    for(unsigned r = 0; r < 2; ++r){
      threads.emplace_back([&, r]{
        pin(Writers + r);
        start.arrive_and_wait();
        uint64_t n = 0;
        uint64_t local = 0;
        uint64_t front = base + C;
        while(!stop.load(std::memory_order_relaxed)){
          uint64_t p = std::min(progress[0].load(std::memory_order_relaxed), progress[1].load(std::memory_order_relaxed));
          front = base + C + p * Writers;
          for(unsigned j = 0; j < 256; ++j, ++n){
            uint64_t k = front - 1 - random_offsets[(n * 2 + r) % RandomCount] % (C / 2);
            uint64_t v;
            if(m->lookup_copy(k, v) == M::Result::ok){
              local += v;
            }
          }
        }
        reads += n;
        sum += local;
      });
    }
    start.arrive_and_wait();
    auto begin = clock_type::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    stop.store(true);
    seconds = ns_since(begin) / 1e9;
    for(auto& t : threads){
      t.join();
    }
    checksum += sum.load();
    s[mixed_read] = reads.load() / seconds / 1e6;
    s[mixed_write] = writes.load() / seconds / 1e6;
  }

  static void sample(Sample& s, uint64_t& checksum_out){
    Bench b;
    pin(0);
    b.fill(s);
    b.replaces(s);
    b.lookups(s);
    b.stream_single(s);
    b.stream_multi(s);
    b.mixed(s);
    checksum_out += b.checksum;
  }
};

struct Config{
  const char* name;
  uintptr_t block;
  Sample median;
};

template <Lru L, uintptr_t D>
static Config run_config(const char* name, unsigned samples, uint64_t& checksum){
  std::vector<std::vector<double>> values(metric_count);
  for(unsigned i = 0; i < samples; ++i){
    Sample s = {};
    Bench<L, D>::sample(s, checksum);
    for(unsigned m = 0; m < metric_count; ++m){
      values[m].push_back(s[m]);
    }
  }
  Config c{name, Bench<L, D>::M::storage_t::data_per_block, {}};
  for(unsigned m = 0; m < metric_count; ++m){
    std::sort(values[m].begin(), values[m].end());
    c.median[m] = values[m][values[m].size() / 2];
  }
  std::fprintf(stderr, "done %s\n", name);
  return c;
}

int main(int argc, char** argv){
  unsigned samples = 3;
  for(int i = 1; i < argc; ++i){
    if(!std::strcmp(argv[i], "--samples") && i + 1 < argc){
      samples = (unsigned)std::atoi(argv[++i]);
    }else{
      std::fprintf(stderr, "usage: %s [--samples N]\n", argv[0]);
      return 2;
    }
  }
  CHECK(samples > 0);
  cpu_set_t available;
  CHECK(sched_getaffinity(0, sizeof(available), &available) == 0);
  for(int cpu = 0; cpu < CPU_SETSIZE; ++cpu){
    if(CPU_ISSET(cpu, &available)){
      cpus.push_back(cpu);
    }
  }
  if(cpus.size() < 4){
    std::fprintf(stderr, "needs 4 CPUs\n");
    return 1;
  }
  random_offsets.resize(RandomCount);
  uint64_t x = 0x9e3779b97f4a7c15ULL;
  for(auto& r : random_offsets){
    x += 0x9e3779b97f4a7c15ULL;
    uint64_t z = x;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    r = (uint32_t)((z ^ (z >> 31)) % C);
  }

  uint64_t checksum = 0;
  Config configs[] = {
    run_config<Lru::off, 4>("off D=4", samples, checksum),
    run_config<Lru::off, 100>("off D=100", samples, checksum),
    run_config<Lru::write, 4>("write D=4", samples, checksum),
    run_config<Lru::write, 100>("write D=100", samples, checksum),
    run_config<Lru::access, 100>("access D=100", samples, checksum),
  };

  std::printf("Capacity=%llu MaxThreads=%zu, 8-byte keys and values, median of %u samples\n"
    "off streaming = erase oldest + insert; LRU streaming = insert (map evicts)\n\n",
    (unsigned long long)C, T, samples);
  auto table = [&](const char* title, std::initializer_list<std::pair<const char*, Metric>> cols, const char* fmt){
    std::printf("%s\n%-14s %6s", title, "config", "block");
    for(auto& col : cols){
      std::printf(" %10s", col.first);
    }
    std::printf("\n");
    for(auto& c : configs){
      std::printf("%-14s %6zu", c.name, c.block);
      for(auto& col : cols){
        std::printf(fmt, c.median[col.second]);
      }
      std::printf("\n");
    }
    std::printf("\n");
  };
  table("single thread, ns/op", {{"insert<C/2", insert_below}, {"replace", replace},
    {"hit", hit}, {"hit 1%hot", hit_skewed}, {"miss", miss}}, " %10.1f");
  table("streaming into full map, 1 writer, ns/insert", {{"mean", stream1}, {"p50", stream1_p50},
    {"p99", stream1_p99}, {"p99.9", stream1_p999}, {"max", stream1_max}, {">10us", stream1_slow}}, " %10.0f");
  table("streaming into full map, 4 writers, ns/insert (mean = wall/total)", {{"mean", stream4},
    {"p50", stream4_p50}, {"p99", stream4_p99}, {"p99.9", stream4_p999}, {"max", stream4_max},
    {"retries", stream4_retries}}, " %10.0f");
  table("2 streaming writers + 2 readers, Mops/s", {{"reads", mixed_read}, {"writes", mixed_write}}, " %10.2f");
  std::printf("checksum=%llu\n", (unsigned long long)checksum);
}
