#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include "flat_hash_map.h"

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

struct Value{
  uint64_t key;
  uint64_t sequence;
  uint64_t inverse;
};

template <typename M, typename Fn>
static typename M::Result retry(Fn&& fn){
  for(int i = 0; i < 1000000; ++i){
    auto r = fn();
    if(r != M::Result::contention){
      return r;
    }
    std::this_thread::yield();
  }
  CHECK(false);
  return M::Result::contention;
}

template <uintptr_t Buckets, uintptr_t Locks>
static void churn(){
  using M = flat_hash_map<uint64_t, Value, Buckets, Locks, 64, 4>;
  M m{};
  m.init_creator(43);
  for(uint64_t k = 0; k < M::max_entries; ++k){
    CHECK(m.insert(0, k, {k, 0, UINT64_MAX}) == M::Result::ok);
  }
  std::atomic<bool> start{false};
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> reads{0};
  std::thread readers[2];
  for(auto& t : readers){
    t = std::thread([&]{
      while(!start.load(std::memory_order_acquire)){
        std::this_thread::yield();
      }
      do{
        CHECK(m.lookup(0) != nullptr);
        CHECK(m.lookup(63) != nullptr);
        CHECK(m.lookup(1000000) == nullptr);
        for(uint64_t k : {UINT64_C(0), UINT64_C(63)}){
          Value v;
          CHECK(m.lookup_copy(k, v) == M::Result::ok);
          CHECK(v.key == k && v.inverse == ~v.sequence);
          ++reads;
        }
        Value maybe{UINT64_MAX, UINT64_MAX, 0};
        auto r = m.lookup_copy(1, maybe);
        if(r == M::Result::absent){
          CHECK(maybe.key == UINT64_MAX && maybe.sequence == UINT64_MAX && maybe.inverse == 0);
        }else{
          CHECK(r == M::Result::ok && maybe.key == 1 && maybe.inverse == ~maybe.sequence);
        }
        m.iterate([](const uint64_t& k, Value& v){
          CHECK(k == v.key && v.inverse == ~v.sequence);
        });
      }while(!stop.load(std::memory_order_acquire));
    });
  }
  std::thread writers[4];
  for(uintptr_t ti = 0; ti < 4; ++ti){
    writers[ti] = std::thread([&, ti]{
      while(!start.load(std::memory_order_acquire)){
        std::this_thread::yield();
      }
      uint64_t key = ti;
      for(uint64_t seq = 1; seq <= 10000; ++seq){
        if(ti == 0){
          // Carry the same actor's spare between two permanently present keys.
          key = (seq % 2) * 63;
          CHECK(retry<M>([&]{ return m.replace(ti, key, {key, seq, ~seq}); }) == M::Result::ok);
        }else{
          CHECK(retry<M>([&]{ return m.erase(ti, key); }) == M::Result::ok);
          key = ti + (seq % 2) * M::max_entries;
          CHECK(retry<M>([&]{ return m.insert(ti, key, {key, seq, ~seq}); }) == M::Result::ok);
        }
      }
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
  CHECK(reads.load() > 0);
  CHECK(m.size() == M::max_entries);
  CHECK(m.insert(0, 1000, {1000, 0, UINT64_MAX}) == M::Result::full);
  uint64_t visited = 0;
  m.iterate([&](const uint64_t& k, Value& v){
    CHECK(k == v.key && v.inverse == ~v.sequence);
    ++visited;
  });
  CHECK(visited == M::max_entries);
  for(uint64_t k = 0; k < M::max_entries; ++k){
    CHECK(m.erase(0, k) == M::Result::ok);
  }
  for(uint64_t k = 0; k < M::max_entries; ++k){
    CHECK(m.insert(3, k, {k, 0, UINT64_MAX}) == M::Result::ok);
  }
  std::printf("churn buckets=%zu reads=%llu\n", Buckets, (unsigned long long)reads.load());
}

static void concurrent_capacity(){
  using M = flat_hash_map<int, int, 32, 8, 31, 4>;
  M m{};
  m.init_creator(3);
  std::atomic<bool> start{false};
  std::atomic<unsigned> inserted{0};
  std::thread writers[4];
  for(uintptr_t ti = 0; ti < 4; ++ti){
    writers[ti] = std::thread([&, ti]{
      while(!start.load()){
        std::this_thread::yield();
      }
      for(int i = 0; i < 100; ++i){
        int key = (int)ti * 100 + i;
        auto r = retry<M>([&]{ return m.insert(ti, key, key); });
        if(r == M::Result::full){
          return;
        }
        CHECK(r == M::Result::ok);
        ++inserted;
      }
      CHECK(false);
    });
  }
  start.store(true);
  for(auto& t : writers){
    t.join();
  }
  CHECK(inserted == M::max_entries && m.size() == M::max_entries);
  unsigned visited = 0;
  m.iterate([&](const int& k, int& v){
    CHECK(k == v);
    CHECK(m.erase(0, k) == M::Result::ok);
    ++visited;
  });
  CHECK(visited == M::max_entries && m.size() == 0);
}

int main(){
  concurrent_capacity();
  churn<1, 1>();
  churn<16, 4>();
  std::puts("CHURN PASS");
}
