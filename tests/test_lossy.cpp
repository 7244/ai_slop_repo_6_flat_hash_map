#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unordered_map>
#include <vector>
#include "flat_hash_map_lossy.h"

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

template <typename M>
static uint64_t count(const M& m){
  uint64_t n = 0;
  m.iterate([&](const auto&, const auto&){ ++n; });
  return n;
}

static void basics(){
  using M = flat_hash_map_lossy<int, int, 8, 2>;
  static_assert(M::SetCount == 1);
  static_assert(M::slot_capacity() == 16);
  static_assert(alignof(M::Set) == 64);
  alignas(M) static unsigned char backing[sizeof(M)];
  std::memset(backing, 0xa5, sizeof(backing));
  M* m = new(backing) M;
  CHECK(count(*m) == 0);
  CHECK(m->lookup(0) == nullptr);
  int out = -1;
  CHECK(m->lookup_copy(0, out) == M::Result::absent);

  for(int k = 1; k <= 16; ++k){
    CHECK(m->update<1>(0, k, k * 10) == M::Result::ok);
  }
  CHECK(count(*m) == 16);
  for(int k = 1; k <= 16; ++k){
    CHECK(*m->lookup(k) == k * 10);
    out = 0;
    CHECK(m->lookup_copy(k, out) == M::Result::ok && out == k * 10);
  }

  M::UpdateInfo info{true, 1};
  CHECK(m->update<1>(0, 17, 170, &info) == M::Result::set_full);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(m->update<0>(0, 17, 170, &info) == M::Result::set_full);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(m->update<2>(0, 17, 170, &info) == M::Result::absent);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(m->lookup(17) == nullptr);

  CHECK(m->update<2>(1, 5, 555, &info) == M::Result::ok);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(m->update<1>(0, 5, 556) == M::Result::exists);
  CHECK(*m->lookup(5) == 555);
  CHECK(m->lookup_copy(5, out) == M::Result::ok && out == 555);

  CHECK(m->erase(1, 5) == M::Result::ok);
  CHECK(m->lookup(5) == nullptr);
  CHECK(m->erase(1, 5) == M::Result::absent);
  CHECK(m->update<1>(0, 17, 170, &info) == M::Result::ok);
  CHECK(info.inserted && info.evicted == 0);
  CHECK(*m->lookup(17) == 170);
  CHECK(count(*m) == 16);

  long long sum = 0;
  m->iterate([&](const int& k, int& v){
    v = -1;
    sum += k;
  });
  CHECK(sum == 17LL * 18 / 2 - 5);
  CHECK(*m->lookup(17) == 170);

  for(int k = 1; k <= 17; ++k){
    if(k == 5){
      continue;
    }
    CHECK(m->erase(0, k) == M::Result::ok);
  }
  CHECK(count(*m) == 0);
  CHECK(m->erase(0, 17) == M::Result::absent);
  m->~M();
}

static void set_independence(){
  using M = flat_hash_map_lossy<uint32_t, int, 16, 1>;
  static_assert(M::SetCount == 2);
  std::vector<uint32_t> in_set[2];
  for(uint32_t k = 1; in_set[0].size() < 17 || in_set[1].empty(); ++k){
    uint32_t si = M::set_of(M::hash_for(k));
    if(si == 0 && in_set[0].size() < 17){
      in_set[0].push_back(k);
    }else if(si == 1 && in_set[1].empty()){
      in_set[1].push_back(k);
    }
  }
  M m;
  for(uint32_t i = 0; i < 16; ++i){
    CHECK(m.update<1>(0, in_set[0][i], (int)i) == M::Result::ok);
  }
  CHECK(m.update<1>(0, in_set[0][16], 99) == M::Result::set_full);
  CHECK(m.update<1>(0, in_set[1][0], 42) == M::Result::ok);
  CHECK(*m.lookup(in_set[1][0]) == 42);
  CHECK(m.lookup(in_set[0][16]) == nullptr);
  CHECK(count(m) == 17);
}

static void busy_contention(){
  using M = flat_hash_map_lossy<int, int, 8, 1>;
  M m;
  CHECK(m.update<1>(0, 7, 70) == M::Result::ok);
  uint32_t tag = M::tag_of(M::hash_for(7));
  uint32_t way = M::Ways;
  for(uint32_t i = 0; i < M::Ways; ++i){
    if(m.sets[0].tags[i] == tag){
      way = i;
      break;
    }
  }
  CHECK(way != M::Ways);
  uint32_t saved = m.sets[0].tags[way];
  __atomic_store_n(&m.sets[0].tags[way], M::BUSY_TAG, __ATOMIC_RELEASE);

  CHECK(m.lookup(7) == nullptr);
  int out = -1;
  CHECK(m.lookup_copy(7, out) == M::Result::contention);
  M::UpdateInfo info{true, 1};
  CHECK(m.update<2>(0, 7, 71, &info) == M::Result::contention);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(m.update<1>(0, 8, 80) == M::Result::contention);
  CHECK(m.erase(0, 7) == M::Result::contention);

  __atomic_store_n(&m.sets[0].tags[way], saved, __ATOMIC_RELEASE);
  CHECK(*m.lookup(7) == 70);
  CHECK(m.update<2>(0, 7, 72) == M::Result::ok);
  CHECK(*m.lookup(7) == 72);
}

static void bytewise_keys(){
  using Floats = flat_hash_map_lossy<double, int, 8, 1>;
  Floats f;
  CHECK(f.update<1>(0, 0.0, 1) == Floats::Result::ok);
  CHECK(f.update<1>(0, -0.0, 2) == Floats::Result::ok);
  double nan = std::bit_cast<double>(UINT64_C(0x7ff8000000000001));
  CHECK(f.update<1>(0, nan, 3) == Floats::Result::ok);
  CHECK(f.update<1>(0, nan, 4) == Floats::Result::exists);
  CHECK(*f.lookup(nan) == 3);
  CHECK(*f.lookup(0.0) == 1 && *f.lookup(-0.0) == 2);

  struct Padded{ uint8_t a; uint32_t b; };
  using M = flat_hash_map_lossy<Padded, int, 8, 1>;
  static_assert(offsetof(Padded, b) > 1);
  M m;
  Padded a{};
  Padded b{};
  a.a = 1;
  a.b = 2;
  std::memcpy(&b, &a, sizeof(b));
  reinterpret_cast<unsigned char*>(&b)[1] = 1;
  CHECK(m.update<1>(0, a, 10) == M::Result::ok);
  CHECK(m.update<1>(0, b, 20) == M::Result::ok);
  CHECK(*m.lookup(a) == 10 && *m.lookup(b) == 20);

  using Arr = flat_hash_map_lossy<int[4], int, 8, 1>;
  Arr arr;
  int k1[4] = {1, 2, 3, 4};
  int k2[4] = {1, 2, 3, 5};
  CHECK(arr.update<1>(0, k1, 11) == Arr::Result::ok);
  CHECK(arr.update<1>(0, k2, 22) == Arr::Result::ok);
  CHECK(*arr.lookup(k1) == 11 && *arr.lookup(k2) == 22);
}

static void concurrent_reads_writes(){
  using M = flat_hash_map_lossy<uint32_t, uint64_t, 512, 4>;
  constexpr uint32_t KeyCount = 64;
  M m;
  for(uint32_t k = 1; k <= KeyCount; ++k){
    uint64_t v = ((uint64_t)k << 32) | 1;
    CHECK(m.update<1>(0, k, v) == M::Result::ok);
  }

  std::atomic<uint64_t> reads_ok{0};
  std::atomic<uint64_t> reads_contended{0};
  std::vector<std::thread> threads;
  for(uint32_t w = 0; w < 2; ++w){
    threads.emplace_back([&, w]{
      uint32_t begin = 1 + w * (KeyCount / 2);
      uint32_t end = begin + KeyCount / 2;
      for(uint32_t round = 0; round < 4000; ++round){
        uint32_t k = begin + round % (end - begin);
        uint64_t v = ((uint64_t)k << 32) | (uint64_t)(round + w + 2);
        M::Result r = m.update<0>(w, k, v);
        CHECK(r == M::Result::ok || r == M::Result::contention);
      }
    });
  }
  for(uint32_t t = 0; t < 2; ++t){
    threads.emplace_back([&, t]{
      uint64_t ok = 0;
      uint64_t contended = 0;
      for(uint32_t i = 0; i < 8000; ++i){
        uint32_t k = 1 + (i * 19 + t * 7) % KeyCount;
        uint64_t out = 0;
        M::Result r = m.lookup_copy(k, out);
        CHECK(r == M::Result::ok || r == M::Result::contention);
        if(r == M::Result::ok){
          CHECK((out >> 32) == k);
          ++ok;
        }else{
          ++contended;
        }
      }
      reads_ok.fetch_add(ok, std::memory_order_relaxed);
      reads_contended.fetch_add(contended, std::memory_order_relaxed);
    });
  }
  for(auto& thread : threads){
    thread.join();
  }
  CHECK(reads_ok.load() > 0);
  CHECK(count(m) == KeyCount);
  for(uint32_t k = 1; k <= KeyCount; ++k){
    uint64_t out = 0;
    CHECK(m.lookup_copy(k, out) == M::Result::ok);
    CHECK((out >> 32) == k);
  }
}

static void lru_sizing(){
  using Off = flat_hash_map_lossy<int, int, 8, 1>;
  using Write = flat_hash_map_lossy<int, int, 8, 1, flat_hash_map_lru::write>;
  static_assert(Off::SetCount == 1);
  static_assert(sizeof(Off::Set) == 256);
  static_assert(offsetof(Off::Set, entries) == 64);
  static_assert(Write::SetCount == 2);
  using BigOff = flat_hash_map_lossy<int, int, 60000, 1>;
  using BigLru = flat_hash_map_lossy<int, int, 60000, 1, flat_hash_map_lru::write>;
  static_assert(BigOff::SetCount == 8192 && BigOff::slot_capacity() == 131072);
  static_assert(BigLru::SetCount == 16384 && BigLru::slot_capacity() == 262144);
}

static void lru_write_basics(){
  using M = flat_hash_map_lossy<int, int, 4, 2, flat_hash_map_lru::write>;
  static_assert(M::SetCount == 1 && M::slot_capacity() == 16);
  M m;
  M::UpdateInfo info{true, 1};
  for(int k = 1; k <= 16; ++k){
    CHECK(m.update<1>(0, k, k * 10, &info) == M::Result::ok);
    CHECK(info.inserted && info.evicted == 0);
  }
  CHECK(count(m) == 16);

  // Lookups never refresh write-mode LRU; key 1 is the oldest.
  CHECK(*m.lookup(1) == 10);
  CHECK(m.update<1>(0, 17, 170, &info) == M::Result::ok);
  CHECK(info.inserted && info.evicted == 1);
  CHECK(count(m) == 16);
  CHECK(m.lookup(1) == nullptr);
  CHECK(*m.lookup(17) == 170);

  CHECK(m.update<2>(0, 99, 990, &info) == M::Result::absent);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(count(m) == 16);

  // Replacing key 5 refreshes it; key 2 becomes the oldest.
  CHECK(m.update<0>(0, 5, 555, &info) == M::Result::ok);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(*m.lookup(2) == 20);
  CHECK(m.update<1>(0, 18, 180, &info) == M::Result::ok);
  CHECK(info.inserted && info.evicted == 1);
  CHECK(m.lookup(2) == nullptr);
  CHECK(*m.lookup(5) == 555);
  CHECK(m.update<1>(0, 5, 556, &info) == M::Result::exists);
  CHECK(!info.inserted && info.evicted == 0);

  // A write-mode lookup must not refresh key 3.
  CHECK(*m.lookup(3) == 30);
  CHECK(m.update<1>(0, 19, 190, &info) == M::Result::ok);
  CHECK(info.inserted && info.evicted == 1);
  CHECK(m.lookup(3) == nullptr);

  CHECK(m.update<1>(0, 4, 40, &info) == M::Result::exists);
  CHECK(m.update<2>(0, 6, 66, &info) == M::Result::ok);
  CHECK(m.update<1>(0, 20, 200, &info) == M::Result::ok);
  CHECK(m.lookup(4) == nullptr);
  CHECK(*m.lookup(6) == 66);
}

static void lru_access_basics(){
  using M = flat_hash_map_lossy<int, int, 4, 2, flat_hash_map_lru::access>;
  static_assert(M::SetCount == 1);
  M m;
  M::UpdateInfo info{true, 1};
  for(int k = 1; k <= 16; ++k){
    CHECK(m.update<1>(0, k, k * 10, &info) == M::Result::ok);
  }

  // lookup refreshes key 1; key 2 is evicted next.
  CHECK(*m.lookup(1) == 10);
  CHECK(m.update<1>(0, 17, 170, &info) == M::Result::ok);
  CHECK(info.inserted && info.evicted == 1);
  CHECK(m.lookup(2) == nullptr);
  CHECK(*m.lookup(1) == 10);

  // lookup_copy also refreshes; key 4 is evicted instead of key 3.
  int out = 0;
  CHECK(m.lookup_copy(3, out) == M::Result::ok && out == 30);
  CHECK(m.update<1>(0, 18, 180, &info) == M::Result::ok);
  CHECK(info.inserted && info.evicted == 1);
  CHECK(m.lookup(4) == nullptr);
  CHECK(*m.lookup(3) == 30);

  // iterate does not refresh; key 5 is still oldest.
  m.iterate([](const int&, int&){});
  CHECK(m.update<1>(0, 19, 190, &info) == M::Result::ok);
  CHECK(info.inserted && info.evicted == 1);
  CHECK(m.lookup(5) == nullptr);
  CHECK(*m.lookup(19) == 190);
}

static void lru_accounting(){
  using M = flat_hash_map_lossy<int, int, 4, 1, flat_hash_map_lru::access>;
  M m;
  uint64_t inserted = 0;
  uint64_t evicted = 0;
  M::UpdateInfo info{};
  for(int k = 1; k <= 100; ++k){
    CHECK(m.update<1>(0, k, k, &info) == M::Result::ok);
    CHECK(info.inserted);
    CHECK(info.evicted <= 1);
    ++inserted;
    evicted += info.evicted;
  }
  CHECK(count(m) == 16);
  CHECK(inserted - evicted == 16);
  CHECK(m.update<1>(0, 100, 1000, &info) == M::Result::exists);
  CHECK(!info.inserted && info.evicted == 0);
}

static void lru_set_independence(){
  using M = flat_hash_map_lossy<uint32_t, int, 8, 1, flat_hash_map_lru::write>;
  static_assert(M::SetCount == 2);
  std::vector<uint32_t> set0;
  uint32_t in_set1 = 0;
  for(uint32_t k = 1; set0.size() < 17 || in_set1 == 0; ++k){
    uint32_t si = M::set_of(M::hash_for(k));
    if(si == 0 && set0.size() < 17){
      set0.push_back(k);
    }else if(si == 1 && in_set1 == 0){
      in_set1 = k;
    }
  }
  M m;
  for(uint32_t i = 0; i < 16; ++i){
    CHECK(m.update<1>(0, set0[i], (int)i) == M::Result::ok);
  }
  M::UpdateInfo info{};
  CHECK(m.update<1>(0, set0[16], 99, &info) == M::Result::ok);
  CHECK(info.inserted && info.evicted == 1);
  CHECK(m.lookup(set0[0]) == nullptr);
  CHECK(*m.lookup(set0[16]) == 99);
  CHECK(m.update<1>(0, in_set1, 42, &info) == M::Result::ok);
  CHECK(info.inserted && info.evicted == 0);
  CHECK(*m.lookup(in_set1) == 42);
  CHECK(count(m) == 17);
}

static void colliding_tags(){
  using M = flat_hash_map_lossy<uint32_t, uint32_t, 4, 2, flat_hash_map_lru::write>;
  static_assert(M::SetCount == 1);
  std::unordered_map<uint32_t, uint32_t> by_tag;
  by_tag.reserve(200000);
  uint32_t key_a = 0;
  uint32_t key_b = 0;
  for(uint32_t k = 1; key_b == 0; ++k){
    uint32_t tag = M::tag_of(M::hash_for(k));
    auto [it, inserted] = by_tag.emplace(tag, k);
    if(!inserted){
      key_a = it->second;
      key_b = k;
    }
  }
  CHECK(key_a != key_b);
  CHECK(M::tag_of(M::hash_for(key_a)) == M::tag_of(M::hash_for(key_b)));

  M m;
  CHECK(m.update<1>(0, key_a, 10) == M::Result::ok);
  CHECK(m.update<1>(0, key_b, 20) == M::Result::ok);
  CHECK(*m.lookup(key_a) == 10);
  CHECK(*m.lookup(key_b) == 20);
  CHECK(m.update<1>(0, key_a, 11) == M::Result::exists);
  uint32_t out = 0;
  CHECK(m.lookup_copy(key_a, out) == M::Result::ok && out == 10);
  CHECK(m.lookup_copy(key_b, out) == M::Result::ok && out == 20);

  std::vector<uint32_t> used = {key_a, key_b};
  for(uint32_t k = 1; used.size() < 16; ++k){
    if(k == key_a || k == key_b){
      continue;
    }
    CHECK(m.update<1>(0, k, k) == M::Result::ok);
    used.push_back(k);
  }
  uint32_t extra = 1;
  while(std::find(used.begin(), used.end(), extra) != used.end()){
    ++extra;
  }
  CHECK(m.update<1>(0, extra, 99) == M::Result::ok);
  CHECK(m.lookup(key_a) == nullptr);
  CHECK(*m.lookup(key_b) == 20);
  CHECK(count(m) == 16);

  std::vector<uint32_t> fillers;
  for(uint32_t k = 1; fillers.size() < 15; ++k){
    if(k == key_a || k == key_b || k == extra){
      continue;
    }
    fillers.push_back(k);
  }
  for(uint32_t round = 0; round < 300; ++round){
    M rm;
    CHECK(rm.update<1>(0, key_a, 1) == M::Result::ok);
    for(uint32_t i = 0; i < fillers.size(); ++i){
      CHECK(rm.update<1>(0, fillers[i], i + 2) == M::Result::ok);
    }
    CHECK(count(rm) == 16);
    std::atomic<uint32_t> ready{0};
    std::atomic<bool> go{false};
    M::UpdateInfo info0{true, 1};
    M::UpdateInfo info1{true, 1};
    M::Result r0{};
    M::Result r1{};
    std::thread t0([&]{
      ready.fetch_add(1, std::memory_order_relaxed);
      while(!go.load(std::memory_order_acquire)){}
      r0 = rm.update<1>(0, key_b, 2, &info0);
    });
    std::thread t1([&]{
      ready.fetch_add(1, std::memory_order_relaxed);
      while(!go.load(std::memory_order_acquire)){}
      r1 = rm.update<1>(1, extra, 3, &info1);
    });
    while(ready.load(std::memory_order_acquire) != 2){}
    go.store(true, std::memory_order_release);
    t0.join();
    t1.join();
    auto check = [&](M::Result r, const M::UpdateInfo& info){
      CHECK(r == M::Result::ok || r == M::Result::exists || r == M::Result::contention);
      if(r == M::Result::ok){
        CHECK(info.inserted && info.evicted == 1);
      }else{
        CHECK(!info.inserted && info.evicted == 0);
      }
    };
    check(r0, info0);
    check(r1, info1);
    std::vector<uint32_t> keys;
    rm.iterate([&](const uint32_t& k, uint32_t&){ keys.push_back(k); });
    CHECK(keys.size() == 16);
    std::sort(keys.begin(), keys.end());
    for(size_t i = 1; i < keys.size(); ++i){
      CHECK(keys[i] != keys[i - 1]);
    }
    for(uint32_t k : keys){
      uint32_t value = 0;
      CHECK(rm.lookup_copy(k, value) == M::Result::ok);
    }
  }
}

template <flat_hash_map_lru Lru>
static void concurrent_lru_churn(){
  using M = flat_hash_map_lossy<uint32_t, uint32_t, 4, 8, Lru>;
  using Result = typename M::Result;
  static_assert(M::SetCount == 1);
  constexpr uint32_t KeyCount = 32;
  constexpr uint32_t ThreadCount = 8;
  constexpr uint32_t Ops = 8000;
  for(uint32_t round = 0; round < 2; ++round){
    M m;
    std::vector<std::thread> threads;
    for(uint32_t tid = 0; tid < ThreadCount; ++tid){
      threads.emplace_back([&, tid]{
        uint32_t state = 0x9e3779b9u * (tid + 1) + 0x85ebca6bu * (round + 1);
        auto next = [&]() noexcept{
          state ^= state << 13;
          state ^= state >> 17;
          state ^= state << 5;
          return state;
        };
        if(tid < 6){
          for(uint32_t op = 0; op < Ops; ++op){
            uint32_t r = next();
            uint32_t key = 1 + r % KeyCount;
            uint32_t value = (tid << 24) | op;
            switch((r >> 8) & 3){
              case 0:
              case 1:{
                Result res = m.erase(tid, key);
                CHECK(res == Result::ok || res == Result::absent || res == Result::contention);
                break;
              }
              case 2:{
                Result res = m.template update<1>(tid, key, value);
                CHECK(res == Result::ok || res == Result::exists || res == Result::contention);
                break;
              }
              default:{
                Result res = m.template update<0>(tid, key, value);
                CHECK(res == Result::ok || res == Result::contention);
                break;
              }
            }
          }
        }else{
          for(uint32_t op = 0; op < Ops; ++op){
            uint32_t key = 1 + next() % KeyCount;
            uint32_t out = 0;
            Result res = m.lookup_copy(key, out);
            CHECK(res == Result::ok || res == Result::absent || res == Result::contention);
          }
        }
      });
    }
    for(auto& thread : threads){
      thread.join();
    }

    unsigned seen[KeyCount + 1] = {};
    uint64_t visited = 0;
    m.iterate([&](const uint32_t& key, uint32_t&){
      CHECK(key >= 1 && key <= KeyCount);
      CHECK(seen[key] == 0);
      seen[key] = 1;
      ++visited;
    });
    CHECK(count(m) == visited);
    bool seen_way[M::Ways] = {};
    uint64_t order = m.sets[0].lru.order;
    for(uint32_t pos = 0; pos < M::Ways; ++pos){
      uint32_t way = M::lru_way_at(order, pos);
      CHECK(way < M::Ways);
      CHECK(!seen_way[way]);
      seen_way[way] = true;
    }
    for(uint32_t key = 1; key <= KeyCount; ++key){
      if(seen[key]){
        uint32_t out = 0;
        CHECK(m.lookup_copy(key, out) == M::Result::ok);
        CHECK(m.lookup(key) != nullptr);
      }
    }
    for(uint32_t key = 1; key <= KeyCount; ++key){
      if(seen[key]){
        CHECK(m.erase(0, key) == M::Result::ok);
        CHECK(m.lookup(key) == nullptr);
      }
    }
    CHECK(count(m) == 0);
  }
}

template <flat_hash_map_lru Lru, uint64_t Flags>
static void concurrent_same_key_full(){
  using M = flat_hash_map_lossy<uint32_t, uint32_t, 4, 8, Lru>;
  using Result = typename M::Result;
  using UpdateInfo = typename M::UpdateInfo;
  static_assert(M::SetCount == 1);
  constexpr uint32_t ThreadCount = 8;
  constexpr uint32_t Rounds = 50;
  constexpr uint32_t ContestedKey = 1000;

  for(uint32_t round = 0; round < Rounds; ++round){
    M m;
    for(uint32_t k = 1; k <= 16; ++k){
      CHECK(m.template update<1>(0, k, k) == Result::ok);
    }
    std::atomic<uint32_t> ready{0};
    std::atomic<bool> go{false};
    std::atomic<uint32_t> ok_count{0};
    std::atomic<uint32_t> inserted_count{0};
    std::vector<std::thread> threads;
    for(uint32_t tid = 0; tid < ThreadCount; ++tid){
      threads.emplace_back([&, tid]{
        ready.fetch_add(1, std::memory_order_relaxed);
        while(!go.load(std::memory_order_acquire)){}
        UpdateInfo info{true, 1};
        Result res = m.template update<Flags>(tid, ContestedKey, (tid + 1) << 8, &info);
        if constexpr(Flags == 1){
          CHECK(res == Result::ok || res == Result::exists || res == Result::contention);
          if(res == Result::ok){
            CHECK(info.inserted && info.evicted == 1);
            ok_count.fetch_add(1, std::memory_order_relaxed);
          }else{
            CHECK(!info.inserted && info.evicted == 0);
          }
        }else{
          CHECK(res == Result::ok || res == Result::contention);
          if(res == Result::ok){
            if(info.inserted){
              CHECK(info.evicted == 1);
              inserted_count.fetch_add(1, std::memory_order_relaxed);
            }else{
              CHECK(info.evicted == 0);
            }
          }else{
            CHECK(!info.inserted && info.evicted == 0);
          }
        }
      });
    }
    while(ready.load(std::memory_order_acquire) != ThreadCount){}
    go.store(true, std::memory_order_release);
    for(auto& thread : threads){
      thread.join();
    }

    uint64_t ok = ok_count.load();
    uint64_t inserted = inserted_count.load();
    if constexpr(Flags == 1){
      CHECK(ok <= 1);
    }else{
      CHECK(inserted <= 1);
    }
    CHECK(count(m) == 16);
    unsigned seen_regular[17] = {};
    unsigned seen_contested = 0;
    uint64_t visited = 0;
    m.iterate([&](const uint32_t& key, uint32_t&){
      ++visited;
      if(key == ContestedKey){
        ++seen_contested;
      }else{
        CHECK(key >= 1 && key <= 16);
        CHECK(seen_regular[key] == 0);
        seen_regular[key] = 1;
      }
    });
    CHECK(visited == 16);
    CHECK(seen_contested <= 1);
    uint32_t out = 0;
    if constexpr(Flags == 1){
      CHECK(seen_contested == ok);
    }else{
      CHECK(seen_contested == inserted);
    }
    if(seen_contested){
      CHECK(m.lookup_copy(ContestedKey, out) == Result::ok);
    }else{
      CHECK(m.lookup_copy(ContestedKey, out) == Result::absent);
    }
  }
}

static void concurrent_churn(){
  using M = flat_hash_map_lossy<uint32_t, uint32_t, 8, 8>;
  static_assert(M::SetCount == 1);
  constexpr uint32_t KeyCount = 32;
  constexpr uint32_t ThreadCount = 8;
  constexpr uint32_t Ops = 12000;

  for(uint32_t round = 0; round < 4; ++round){
    M m;
    std::vector<std::thread> threads;
    for(uint32_t tid = 0; tid < ThreadCount; ++tid){
      threads.emplace_back([&, tid]{
        uint32_t state = 0x9e3779b9u * (tid + 1) + 0x85ebca6bu * (round + 1);
        auto next = [&]() noexcept{
          state ^= state << 13;
          state ^= state >> 17;
          state ^= state << 5;
          return state;
        };
        for(uint32_t op = 0; op < Ops; ++op){
          uint32_t r = next();
          uint32_t key = 1 + r % KeyCount;
          uint32_t value = (tid << 24) | op;
          switch((r >> 8) & 3){
            case 0:
            case 1:{
              M::Result res = m.erase(tid, key);
              CHECK(res == M::Result::ok || res == M::Result::absent || res == M::Result::contention);
              break;
            }
            case 2:{
              M::Result res = m.update<1>(tid, key, value);
              CHECK(res == M::Result::ok || res == M::Result::exists ||
                res == M::Result::set_full || res == M::Result::contention);
              break;
            }
            default:{
              M::Result res = m.update<0>(tid, key, value);
              CHECK(res == M::Result::ok || res == M::Result::set_full ||
                res == M::Result::contention);
              break;
            }
          }
        }
      });
    }
    for(auto& thread : threads){
      thread.join();
    }

    unsigned seen[KeyCount + 1] = {};
    uint64_t visited = 0;
    m.iterate([&](const uint32_t& key, uint32_t&){
      CHECK(key >= 1 && key <= KeyCount);
      CHECK(seen[key] == 0);
      seen[key] = 1;
      ++visited;
    });
    CHECK(count(m) == visited);
    for(uint32_t key = 1; key <= KeyCount; ++key){
      if(seen[key]){
        uint32_t out = 0;
        CHECK(m.lookup_copy(key, out) == M::Result::ok);
        CHECK(m.lookup(key) != nullptr);
      }
    }
    for(uint32_t key = 1; key <= KeyCount; ++key){
      if(seen[key]){
        CHECK(m.erase(0, key) == M::Result::ok);
        CHECK(m.lookup(key) == nullptr);
      }
    }
    CHECK(count(m) == 0);
  }
}

int main(){
  basics();
  set_independence();
  busy_contention();
  bytewise_keys();
  concurrent_reads_writes();
  concurrent_churn();
  lru_sizing();
  lru_write_basics();
  lru_access_basics();
  lru_accounting();
  lru_set_independence();
  colliding_tags();
  concurrent_lru_churn<flat_hash_map_lru::write>();
  concurrent_lru_churn<flat_hash_map_lru::access>();
  concurrent_same_key_full<flat_hash_map_lru::write, 1>();
  concurrent_same_key_full<flat_hash_map_lru::access, 1>();
  concurrent_same_key_full<flat_hash_map_lru::write, 0>();
  concurrent_same_key_full<flat_hash_map_lru::access, 0>();
  std::puts("LOSSY PASS");
}
