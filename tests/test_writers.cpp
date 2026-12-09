#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include "flat_hash_map.h"

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

template <typename M>
static uint64_t count(const M& m){
  uint64_t n = 0;
  m.iterate([&](const auto&, const auto&){ ++n; });
  return n;
}

static void independent_buckets(){
  using M = flat_hash_map<uint32_t, uint32_t, 64, 2>;
  M m{};
  uint32_t a = 0;
  uint32_t b = 1;
  auto bucket = M::bucket_of(m.hash_for(a));
  while(M::bucket_of(m.hash_for(b)) == bucket){
    ++b;
  }
  CHECK(m.update<1>(0, a, 10) == M::Result::ok);
  CHECK(M::try_lock(m.locks[bucket]));
  CHECK(m.update<2>(1, a, 11) == M::Result::contention);
  CHECK(m.erase(1, a) == M::Result::contention);
  CHECK(m.update<1>(1, b, 20) == M::Result::ok);
  CHECK(m.update<2>(1, b, 21) == M::Result::ok);
  CHECK(*m.lookup(a) == 10 && *m.lookup(b) == 21);
  CHECK(m.erase(1, b) == M::Result::ok);
  M::unlock(m.locks[bucket]);
  CHECK(count(m) == 1);
}

template <typename M>
static void check_unlocked(M& m){
  for(auto& word : m.locks){
    CHECK(M::try_lock(word));
    M::unlock(word);
  }
}

// Every result path, including early returns, must release the bucket lock.
static void lock_released_on_every_result(){
  using M = flat_hash_map<uint32_t, uint32_t, 16, 1, 1, 4>;
  M m{};
  CHECK(m.update<1>(0, 1, 10) == M::Result::ok);
  check_unlocked(m);
  CHECK(m.update<1>(0, 1, 11) == M::Result::exists);
  check_unlocked(m);
  CHECK(m.update<2>(0, 2, 20) == M::Result::absent);
  check_unlocked(m);
  CHECK(m.update<0>(0, 1, 12) == M::Result::ok);
  check_unlocked(m);
  CHECK(m.erase(0, 2) == M::Result::absent);
  check_unlocked(m);
  CHECK(m.erase(0, 1) == M::Result::ok);
  check_unlocked(m);
  M::Result r;
  uint32_t key = 0;
  while((r = m.update<1>(0, key, key)) == M::Result::ok){
    ++key;
  }
  CHECK(r == M::Result::full);
  check_unlocked(m);
  CHECK(m.update<2>(0, 0, 1) == M::Result::ok);
  check_unlocked(m);
}

template <uintptr_t C, uintptr_t T, uintptr_t D>
static void concurrent_recycling(){
  using M = flat_hash_map<uint32_t, uint32_t, C, T, D>;
  M m{};
  std::barrier phase(T);
  std::thread writers[T];
  for(uintptr_t ti = 0; ti < T; ++ti){
    writers[ti] = std::thread([&, ti]{
      auto retry = [](auto&& op){
        for(;;){
          auto r = op();
          if(r != M::Result::contention){
            CHECK(r == M::Result::ok);
            return;
          }
          std::this_thread::yield();
        }
      };
      for(unsigned round = 0; round < 64; ++round){
        for(uint32_t key = ti; key < C; key += T){
          retry([&]{ return m.template update<1>(ti, key, key); });
        }
        phase.arrive_and_wait();
        CHECK(count(m) == C);
        phase.arrive_and_wait();
        for(uint32_t key = (ti + round + 1) % T; key < C; key += T){
          retry([&]{ return m.erase(ti, key); });
        }
        phase.arrive_and_wait();
        CHECK(count(m) == 0);
        phase.arrive_and_wait();
      }
    });
  }
  for(auto& writer : writers){
    writer.join();
  }
}

template <uintptr_t C, uintptr_t T, uintptr_t D>
static void idle_caches(){
  using M = flat_hash_map<uint32_t, uint32_t, C, T, D>;
  M m{};
  for(uintptr_t actor = 0; actor < T; ++actor){
    for(unsigned round = 0; round < 32; ++round){
      for(uint32_t key = 0; key < C; ++key){
        CHECK(m.template update<1>(actor, key, key) == M::Result::ok);
      }
      // Capacity is a guaranteed minimum; insert until safe consume reports full.
      uint32_t n = C;
      while(n < M::slot_capacity() && m.template update<1>(actor, n, n) == M::Result::ok){
        ++n;
      }
      CHECK(n < M::slot_capacity());
      CHECK(count(m) == n);
      CHECK(m.template update<1>(actor, n, 0) == M::Result::full);
      for(uint32_t key = 0; key < n; ++key){
        CHECK(m.template update<2>(actor, key, key + 1) == M::Result::ok);
      }
      for(uint32_t key = 0; key < n; ++key){
        CHECK(m.erase((actor + round + 1) % T, key) == M::Result::ok);
      }
      CHECK(count(m) == 0);
    }
  }
}

int main(){
  independent_buckets();
  lock_released_on_every_result();
  concurrent_recycling<1, 8, 4>();
  concurrent_recycling<31, 4, 4>();
  concurrent_recycling<65, 8, 1>();
  concurrent_recycling<257, 4, 8>();
  idle_caches<7, 1, 1>();
  idle_caches<4, 2, 1>();
  idle_caches<1, 8, 4>();
  idle_caches<17, 4, 4>();
  idle_caches<65, 8, 1>();
  idle_caches<257, 4, 8>();
  std::puts("WRITERS PASS");
}
