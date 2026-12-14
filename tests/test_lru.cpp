#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>
#include "flat_hash_map.h"

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

using Lru = flat_hash_map_lru;

struct Value{
  uint64_t key;
  uint64_t sequence;
  uint64_t inverse;
};
static Value make(uint64_t key, uint64_t sequence){
  return {key, sequence, ~sequence};
}
static bool intact(uint64_t key, const Value& v){
  return v.key == key && v.inverse == ~v.sequence;
}

static const char* name(Lru mode){
  return mode == Lru::write ? "write" : "access";
}

template <typename M>
static uint64_t count(const M& m){
  uint64_t n = 0;
  m.iterate([&](const auto&, const auto&){ ++n; });
  return n;
}

// LRU maps never report full; contention (busy lock or exhausted eviction budget) is retried.
template <typename M, typename Fn>
static typename M::Result retry(Fn&& fn){
  for(int i = 0; i < 1000000; ++i){
    auto r = fn();
    CHECK(r != M::Result::full);
    if(r != M::Result::contention){
      return r;
    }
    std::this_thread::yield();
  }
  CHECK(false);
  return M::Result::contention;
}

static void layout(){
  using Off = flat_hash_map<uint64_t, Value, 1000, 4>;
  using Write = flat_hash_map<uint64_t, Value, 1000, 4, 4, 1024, Lru::write>;
  using Access = flat_hash_map<uint64_t, Value, 1000, 4, 4, 1024, Lru::access>;
  // Stamps live outside entries, so entries are identical in every mode.
  static_assert(sizeof(Off::Entry) == sizeof(Write::Entry) && sizeof(Off::Entry) == sizeof(Access::Entry));
  static_assert(sizeof(Write) >= sizeof(Off) + Write::slot_capacity() * sizeof(uint32_t));
  static_assert(Off::slot_capacity() == Write::slot_capacity());
}

// One actor streams unique keys: every insert succeeds, recent keys stay, old keys go.
template <Lru Mode, uint64_t C, uintptr_t T, uintptr_t D>
static void streaming(){
  using M = flat_hash_map<uint64_t, Value, C, T, D, std::bit_ceil(C), Mode>;
  auto m = std::make_unique<M>();
  constexpr uint64_t N = 20 * C;
  uint64_t min_live = UINT64_MAX;
  for(uint64_t k = 0; k < N; ++k){
    CHECK(retry<M>([&]{ return m->template update<1>(0, k, make(k, k)); }) == M::Result::ok);
    CHECK(m->lookup(k) != nullptr);
    if(k >= 2 * C && k % (C / 8 + 1) == 0){
      uint64_t n = count(*m);
      CHECK(n <= M::slot_capacity());
      min_live = n < min_live ? n : min_live;
    }
  }
  for(uint64_t k = N - C / 2; k < N; ++k){
    Value v;
    CHECK(m->lookup_copy(k, v) == M::Result::ok && intact(k, v));
  }
  uint64_t oldest = N;
  m->iterate([&](const uint64_t& k, Value& v){
    CHECK(intact(k, v));
    oldest = k < oldest ? k : oldest;
  });
  std::printf("streaming %s C=%llu T=%zu block=%zu round=%zu: min_live=%llu oldest_age=%llu\n",
    name(Mode), (unsigned long long)C, T, M::storage_t::data_per_block, M::lru_round,
    (unsigned long long)min_live, (unsigned long long)(N - oldest));
  CHECK(min_live + 2 * M::lru_round >= C);
  CHECK(N - oldest <= C + 2 * M::lru_round + C / 8);
}

// Rewritten keys survive in both modes; a key that is only read survives only in access mode.
template <Lru Mode>
static void hot_keys(){
  constexpr uint64_t C = 4096;
  using M = flat_hash_map<uint64_t, Value, C, 4, 64, 4096, Mode>;
  auto m = std::make_unique<M>();
  constexpr uint64_t Hot = 1000000000;
  constexpr uint64_t ReadOnly = 2000000000;
  for(uint64_t h = 0; h < 16; ++h){
    CHECK(m->template update<1>(0, Hot + h, make(Hot + h, 0)) == M::Result::ok);
  }
  CHECK(m->template update<1>(0, ReadOnly, make(ReadOnly, 0)) == M::Result::ok);
  for(uint64_t k = 0; k < 8 * C; ++k){
    CHECK(retry<M>([&]{ return m->template update<1>(0, k, make(k, k)); }) == M::Result::ok);
    if(k % 256 == 0){
      for(uint64_t h = 0; h < 16; ++h){
        CHECK(retry<M>([&]{ return m->template update<2>(0, Hot + h, make(Hot + h, k)); }) == M::Result::ok);
      }
      Value v;
      auto r = m->lookup_copy(ReadOnly, v);
      CHECK(r == M::Result::absent || (r == M::Result::ok && intact(ReadOnly, v)));
    }
  }
  for(uint64_t h = 0; h < 16; ++h){
    Value v;
    CHECK(m->lookup_copy(Hot + h, v) == M::Result::ok && intact(Hot + h, v));
  }
  CHECK((m->lookup(ReadOnly) != nullptr) == (Mode == Lru::access));
}

// Once evicting, only inserts that lack a slot evict; other operations behave as without LRU.
static void exhausted_semantics(){
  constexpr uint64_t C = 4096;
  using M = flat_hash_map<uint64_t, Value, C, 4, 64, 4096, Lru::write>;
  auto m = std::make_unique<M>();
  constexpr uint64_t N = 3 * C;
  for(uint64_t k = 0; k < N; ++k){
    CHECK(retry<M>([&]{ return m->template update<1>(0, k, make(k, k)); }) == M::Result::ok);
  }
  uint64_t c0 = count(*m);
  typename M::UpdateInfo info{true, 1};
  CHECK(m->template update<2>(0, N + 1, make(N + 1, 0), &info) == M::Result::absent);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(m->template update<1>(0, N - 1, make(N - 1, 0), &info) == M::Result::exists);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(m->template update<0>(0, N - 2, make(N - 2, 7), &info) == M::Result::ok);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(count(*m) == c0);

  for(uint64_t k = N - C / 2; k < N; ++k){
    CHECK(m->erase(0, k) == M::Result::ok);
  }
  std::vector<uint64_t> survivors;
  m->iterate([&](const uint64_t& k, Value&){ survivors.push_back(k); });
  CHECK(survivors.size() == c0 - C / 2);
  // Fewer than Capacity live entries remain throughout, so no insert may evict.
  for(uint64_t k = 0; k < C / 4; ++k){
    typename M::UpdateInfo fresh{true, 1};
    CHECK(m->template update<1>(1, N + k, make(N + k, 0), &fresh) == M::Result::ok);
    CHECK(fresh.inserted && fresh.evicted == 0);
  }
  for(uint64_t k : survivors){
    CHECK(m->lookup(k) != nullptr);
  }
  CHECK(count(*m) == c0 - C / 2 + C / 4);
}

// Every new entry is either still live or reported evicted, including evictions
// made by rounds that end in contention.
template <Lru Mode>
static void eviction_counts(){
  constexpr uint64_t C = 4096;
  using M = flat_hash_map<uint64_t, Value, C, 4, 64, 4096, Mode>;
  auto m = std::make_unique<M>();
  constexpr uint64_t N = 4 * C;
  uint64_t evicted = 0;
  for(uint64_t k = 0; k < N; ++k){
    for(int attempt = 0;; ++attempt){
      CHECK(attempt < 1000000);
      typename M::UpdateInfo info{true, 1};
      auto r = m->template update<1>(0, k, make(k, k), &info);
      evicted += info.evicted;
      CHECK(r != M::Result::full);
      CHECK(k >= C || info.evicted == 0);
      if(r != M::Result::contention){
        CHECK(r == M::Result::ok && info.inserted);
        break;
      }
      CHECK(!info.inserted);
      std::this_thread::yield();
    }
  }
  uint64_t live = count(*m);
  std::printf("eviction_counts %s C=%llu: live=%llu evicted=%llu\n",
    name(Mode), (unsigned long long)C, (unsigned long long)live, (unsigned long long)evicted);
  CHECK(live < N);
  CHECK(evicted == N - live);
}

// Untouched entries stay evictable however far the clock runs, past full wraps of
// the 31-bit tick and of the clock word. Time is skipped in jumps shorter than the
// clamp bound, each followed by enough real ticks (one per insert below 256) for a
// full re-aging pass, while insert/erase churn keeps the map below capacity.
static void clock_wrap(){
  constexpr uint64_t C = 128;
  using M = flat_hash_map<uint64_t, Value, C, 1, 4, C, Lru::write>;
  static_assert(M::lru_interval == 1 && M::lru_flush == 1);
  auto m = std::make_unique<M>();
  constexpr uint64_t Old = C / 2;
  for(uint64_t k = 0; k < Old; ++k){
    CHECK(m->template update<1>(0, k, make(k, k)) == M::Result::ok);
  }
  uint64_t key = uint64_t(1) << 40;
  for(int cycle = 0; cycle < 20; ++cycle){  // 20 * 2^28 ticks > 2^32
    m->lru.clock += uint32_t(1) << 28;
    for(uint64_t i = 0; i < 2 * M::slot_capacity(); ++i, ++key){
      CHECK(m->template update<1>(0, key, make(key, 0)) == M::Result::ok);
      CHECK(m->erase(0, key) == M::Result::ok);
    }
    // A stamp clamped early in this cycle's pass ages through the rest of it.
    uint32_t now = m->lru_now();
    for(uintptr_t id = 0; id < M::slot_capacity(); ++id){
      uint32_t stamp = m->lru.stamps[id];
      CHECK(stamp == M::DEAD ||
        (M::lru_not_after(stamp, now) && M::lru_age(now, stamp) <= M::lru_max_age + 2 * M::slot_capacity()));
    }
  }
  for(uint64_t k = 0; k < Old; ++k){
    CHECK(m->lookup(k) != nullptr);
  }
  // Streaming into the full map now evicts the old keys first.
  for(uint64_t i = 0; i < 4 * C; ++i, ++key){
    CHECK(retry<M>([&]{ return m->template update<1>(0, key, make(key, 0)); }) == M::Result::ok);
  }
  for(uint64_t k = 0; k < Old; ++k){
    CHECK(m->lookup(k) == nullptr);
  }
}

// Every map size, thread count and divisor still evicts and inserts, including tiny maps.
template <uint64_t C, uintptr_t T, uintptr_t D>
static void tiny(){
  using M = flat_hash_map<uint64_t, Value, C, T, D, std::bit_ceil(C), Lru::write>;
  auto m = std::make_unique<M>();
  for(uint64_t k = 0; k < 200 * C; ++k){
    uintptr_t ti = k % T;
    CHECK(retry<M>([&]{ return m->template update<1>(ti, k, make(k, k)); }) == M::Result::ok);
    CHECK(m->lookup(k) != nullptr);
  }
  CHECK(count(*m) <= M::slot_capacity());
}

// Writers stream unique keys concurrently and refresh shared hot keys; readers check integrity.
template <Lru Mode, uint64_t C, uintptr_t T, uintptr_t D>
static void concurrent(){
  using M = flat_hash_map<uint64_t, Value, C, T, D, std::bit_ceil(C), Mode>;
  auto m = std::make_unique<M>();
  constexpr uint64_t Hot = 16;
  constexpr uint64_t HotBase = uint64_t(1) << 60;
  constexpr uint64_t PerWriter = 16 * C / T + 1000;
  for(uint64_t h = 0; h < Hot; ++h){
    CHECK(m->template update<1>(0, HotBase + h, make(HotBase + h, 0)) == M::Result::ok);
  }
  std::atomic<bool> start{false};
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> contentions{0};
  std::atomic<uint64_t> evictions{0};
  std::atomic<uint64_t> reads{0};
  std::vector<std::thread> readers;
  for(int r = 0; r < 2; ++r){
    readers.emplace_back([&, r]{
      while(!start.load(std::memory_order_acquire)){
        std::this_thread::yield();
      }
      uint64_t loops = 0;
      do{
        for(uint64_t h = 0; h < Hot; ++h){
          Value v;
          CHECK(m->lookup_copy(HotBase + h, v) == M::Result::ok && intact(HotBase + h, v));
          ++reads;
        }
        for(uintptr_t ti = 0; ti < T; ++ti){
          uint64_t k = ((uint64_t)ti << 40) | (loops * 7 + r) % PerWriter;
          Value v;
          auto res = m->lookup_copy(k, v);
          CHECK(res == M::Result::absent || (res == M::Result::ok && intact(k, v)));
          const Value* p = m->lookup(k);
          (void)p;
        }
        if(++loops % 64 == 0){
          m->iterate([](const uint64_t& k, Value& v){ CHECK(intact(k, v)); });
        }
      }while(!stop.load(std::memory_order_acquire));
    });
  }
  std::vector<std::thread> writers;
  for(uintptr_t ti = 0; ti < T; ++ti){
    writers.emplace_back([&, ti]{
      while(!start.load(std::memory_order_acquire)){
        std::this_thread::yield();
      }
      uint64_t local_contentions = 0;
      uint64_t local_evictions = 0;
      for(uint64_t seq = 0; seq < PerWriter; ++seq){
        uint64_t k = ((uint64_t)ti << 40) | seq;
        for(;;){
          typename M::UpdateInfo info{true, 1};
          auto r = m->template update<1>(ti, k, make(k, seq), &info);
          local_evictions += info.evicted;
          CHECK(r != M::Result::full);
          if(r == M::Result::ok){
            CHECK(info.inserted);
            break;
          }
          CHECK(r == M::Result::contention);
          CHECK(!info.inserted);
          ++local_contentions;
          std::this_thread::yield();
        }
        // Every writer refreshes every hot key once per 64 of its inserts, so at most
        // 64*T inserts pass between refreshes of a hot key while any writer runs.
        if(seq % 64 == 0){
          for(uint64_t h = 0; h < Hot; ++h){
            uint64_t hk = HotBase + h;
            if constexpr(Mode == Lru::write){
              CHECK(retry<M>([&]{ return m->template update<2>(ti, hk, make(hk, seq)); }) == M::Result::ok);
            }else{
              Value v;
              CHECK(m->lookup_copy(hk, v) == M::Result::ok && intact(hk, v));
            }
          }
        }
      }
      contentions += local_contentions;
      evictions += local_evictions;
    });
  }
  start.store(true, std::memory_order_release);
  for(auto& t : writers){
    t.join();
  }
  stop.store(true, std::memory_order_release);
  for(auto& t : readers){
    t.join();
  }
  for(uint64_t h = 0; h < Hot; ++h){
    Value v;
    CHECK(m->lookup_copy(HotBase + h, v) == M::Result::ok && intact(HotBase + h, v));
  }
  uint64_t live = count(*m);
  uint64_t evicted = evictions.load();
  std::printf("concurrent %s C=%llu T=%zu block=%zu round=%zu: live=%llu evicted=%llu contentions=%llu reads=%llu\n",
    name(Mode), (unsigned long long)C, T, M::storage_t::data_per_block, M::lru_round,
    (unsigned long long)live, (unsigned long long)evicted,
    (unsigned long long)contentions.load(), (unsigned long long)reads.load());
  CHECK(reads.load() > 0);
  CHECK(live <= M::slot_capacity());
  CHECK(evicted == Hot + T * PerWriter - live);
  // Concurrent evictors stop when their own allocation succeeds, so the total
  // shortfall stays near one round (about Capacity/BlockDivisor), not T rounds.
  CHECK(live + 2 * M::lru_round + T >= C);
}

int main(){
  layout();
  streaming<Lru::write, 4096, 4, 64>();
  streaming<Lru::access, 4096, 4, 64>();
  streaming<Lru::write, 65536, 8, 100>();
  hot_keys<Lru::write>();
  hot_keys<Lru::access>();
  exhausted_semantics();
  eviction_counts<Lru::write>();
  eviction_counts<Lru::access>();
  clock_wrap();
  tiny<1, 1, 1>();
  tiny<31, 4, 4>();
  tiny<100, 16, 100>();
  concurrent<Lru::write, 8192, 4, 64>();
  concurrent<Lru::access, 8192, 4, 64>();
  concurrent<Lru::write, 32768, 32, 100>();
  std::puts("LRU PASS");
}
