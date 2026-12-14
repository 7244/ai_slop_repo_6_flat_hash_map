#include <cstdio>
#include <cstdint>
#include <cstddef>
#include <thread>
#include <atomic>
#include "flwb.h"

static std::atomic<int> failures{0};
#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } }while(0)

// Upstream flwb with safe consume (the default) and rotate; D varies block sizing.
template <uintptr_t C, uintptr_t T, uintptr_t D, bool Rotate = true>
using pool_t = flwb_t<uint64_t, T, C, flwb_settings_t{.block_total_divisor = D, .implement_rotate = Rotate}>;

constexpr uintptr_t TN = 4;
constexpr uintptr_t CAP = 20000;
constexpr uintptr_t DIV = 4;
using F = pool_t<CAP, TN, DIV>;
alignas(F) static unsigned char backing[sizeof(F)];

template <uintptr_t C, uintptr_t T, uintptr_t D, bool Rotate>
static void idle_cache_capacity(){
  using Pool = pool_t<C, T, D, Rotate>;
  Pool pool;
  // Fill both caches of every other actor (with rotate: a full consume block and
  // a full produce block), with no outstanding allocations.
  for(uintptr_t actor = 1; actor < T; ++actor){
    for(uintptr_t i = 0; i < Pool::data_per_block; ++i){
      auto id = pool.consume(0);
      CHECK(id != Pool::invalid);
      pool.produce(actor, id);
    }
  }
  bool seen[Pool::data_amount]{};
  for(uintptr_t i = 0; i < C; ++i){
    auto id = pool.consume(0);
    CHECK(id < Pool::data_amount);
    if(id < Pool::data_amount){
      CHECK(!seen[id]);
      seen[id] = true;
    }
  }
  // Safe consume reports exhaustion instead of spinning.
  uint32_t last = Pool::invalid;
  uintptr_t extra = 0;
  for(; extra <= Pool::data_amount; ++extra){
    auto id = pool.consume(0);
    if(id == Pool::invalid){
      break;
    }
    CHECK(id < Pool::data_amount && !seen[id]);
    if(id < Pool::data_amount){
      seen[id] = true;
    }
    last = id;
  }
  CHECK(extra <= Pool::data_amount - C);
  if(last == Pool::invalid){
    last = 0;
    while(!seen[last]){
      ++last;
    }
  }
  pool.produce(0, last);
  if constexpr(Rotate){
    // Produced IDs go to a separate block that is shared only once full, so the
    // actor's own consume cannot take it back at exhaustion.
    CHECK(pool.consume(0) == Pool::invalid);
  }else{
    CHECK(pool.consume(0) == last);
    CHECK(pool.consume(0) == Pool::invalid);
    pool.produce(0, last);
  }
  seen[last] = false;
  uintptr_t held = C + extra - 1;
  // Return held IDs one at a time; consume may fail only while C are still held.
  uint32_t next = 0;
  for(uintptr_t round = 0; round < 4 * Pool::data_amount; ++round){
    while(!seen[next]){
      next = (next + 1) % Pool::data_amount;
    }
    seen[next] = false;
    --held;
    pool.produce(round % T, next);
    auto id = pool.consume(0);
    if(id == Pool::invalid){
      CHECK(held >= C);
      continue;
    }
    CHECK(id < Pool::data_amount && !seen[id]);
    if(id < Pool::data_amount){
      seen[id] = true;
      ++held;
    }
  }
}

// The map takes one spare per actor with consume_unsafe, then hands each replaced
// ID to rotate and keeps the result as the spare. rotate must never return
// invalid or an ID that is still held, even when safe consume reports exhaustion.
template <uintptr_t C, uintptr_t T, uintptr_t D>
static void rotate_contract(){
  using Pool = pool_t<C, T, D>;
  Pool pool;
  bool held[Pool::data_amount]{};
  uint32_t ids[Pool::data_amount];
  uintptr_t n = 0;
  auto take = [&](uint32_t id){
    CHECK(id < Pool::data_amount);
    if(id < Pool::data_amount){
      CHECK(!held[id]);
      held[id] = true;
      ids[n++] = id;
    }
  };
  for(uintptr_t actor = 0; actor < T; ++actor){
    take(pool.consume_unsafe(actor));
  }
  while(n < Pool::data_amount){
    auto id = pool.consume(0);
    if(id == Pool::invalid){
      break;
    }
    take(id);
  }
  CHECK(n >= C);
  // At exhaustion actor 0 has an empty consume block and too few shared blocks,
  // so rotate gives the ID back.
  {
    uint32_t old = ids[n - 1];
    CHECK(pool.rotate(0, old) == old);
  }
  for(int pass = 0; pass < 3; ++pass){
    for(uintptr_t i = 0; i < n; ++i){
      uint32_t old = ids[i];
      held[old] = false;
      uint32_t id = pool.rotate(i % T, old);
      CHECK(id < Pool::data_amount);
      if(id < Pool::data_amount){
        CHECK(!held[id]);
        held[id] = true;
        ids[i] = id;
      }
    }
  }
}

// While enough full blocks are shared, rotate returns an ID from the actor's
// consume block and parks the given one in its produce block, which is shared
// only once full and then queues behind the other full blocks. In a fresh pool a
// chain of rotations by one actor therefore never returns an ID it handed in.
template <uintptr_t C, uintptr_t T, uintptr_t D>
static void rotate_delays_reuse(){
  using Pool = pool_t<C, T, D>;
  static_assert(Pool::data_amount / Pool::data_per_block >= 2 * T + 3);
  Pool pool;
  bool returned[Pool::data_amount]{};
  uint32_t id = pool.consume_unsafe(0);
  returned[id] = true;
  for(uintptr_t i = 0; i < 2 * Pool::data_per_block + 1; ++i){
    uint32_t next = pool.rotate(0, id);
    CHECK(next < Pool::data_amount && next != id);
    if(next < Pool::data_amount){
      CHECK(!returned[next]);
      returned[next] = true;
    }
    id = next;
  }
}

int main(){
  idle_cache_capacity<16, 4, 4, true>();
  idle_cache_capacity<65, 8, 1, true>();
  idle_cache_capacity<65, 8, 64, true>();
  idle_cache_capacity<7, 1, 1, true>();
  idle_cache_capacity<16, 2, 4, true>();
  idle_cache_capacity<1, 8, 4, true>();
  idle_cache_capacity<16, 4, 4, false>();
  idle_cache_capacity<65, 8, 1, false>();
  rotate_contract<16, 4, 4>();
  rotate_contract<65, 8, 1>();
  rotate_contract<7, 1, 1>();
  rotate_contract<1, 8, 4>();
  rotate_delays_reuse<4096, 4, 4>();
  rotate_delays_reuse<65, 8, 1>();

  F* f = new (backing) F();
  std::printf("dpb=%llu da=%llu\n",
    (unsigned long long)F::data_per_block, (unsigned long long)F::data_amount);

  static uint32_t ids[F::data_amount];
  uintptr_t n = 0;
  while(n < F::data_amount){
    uint32_t id = f->consume(0);
    if(id == F::invalid){
      break;
    }
    ids[n++] = id;
  }
  CHECK(n >= CAP && n < F::data_amount);
  static unsigned char seen[F::data_amount];
  for(uintptr_t i = 0; i < n; ++i){
    CHECK(ids[i] < F::data_amount);
    CHECK(!seen[ids[i]]);
    seen[ids[i]] = 1;
    f->datas[ids[i]] = (uint64_t)ids[i] * 3 + 1;
  }
  // Other actors retain their initial blocks.
  for(uintptr_t i = 0; i < n; ++i){
    CHECK(f->datas[ids[i]] == (uint64_t)ids[i] * 3 + 1);
    f->produce(0, ids[i]);
  }
  for(uintptr_t i = 0; i < n; ++i){
    uint32_t x = f->consume(1);
    CHECK(x < F::data_amount);
    f->datas[x] = x;
    f->produce(1, x);
  }

  std::atomic<uint64_t> ok{0};
  static std::atomic<bool> owned[F::data_amount];
  std::thread ts[TN];
  for(uintptr_t t = 0; t < TN; ++t){
    ts[t] = std::thread([t, f, &ok]{
      uint32_t batch[2 * F::data_per_block + 1];
      for(int k = 0; k < 100; ++k){
        for(auto& x : batch){
          x = f->consume(t);
          CHECK(x < F::data_amount);
          CHECK(!owned[x].exchange(true));
          f->datas[x] = t;
        }
        for(auto x : batch){
          CHECK(f->datas[x] == t);
          CHECK(owned[x].exchange(false));
          f->produce(t, x);
          ++ok;
        }
      }
    });
  }
  for(auto& t : ts){
    t.join();
  }
  CHECK(ok.load() == TN * 100 * (2 * F::data_per_block + 1));
  std::printf("ok=%llu\n", (unsigned long long)ok.load());

  if(failures == 0){
    std::printf("FLWB PASS\n");
    return 0;
  }
  std::printf("FLWB %d FAILURES\n", failures.load());
  return 1;
}
