#include <bit>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

// Count invalid-argument calls instead of aborting, to test the hook.
static unsigned invalid_calls = 0;
#define FLAT_HASH_MAP_ABORT() (++invalid_calls)
#include "flat_hash_map.h"

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

template <typename M>
static uint64_t count(const M& m){
  uint64_t n = 0;
  m.iterate([&](const auto&, const auto&){ ++n; });
  return n;
}

// The backend's three hash-map key/value layouts, independent of BPF headers.
struct __attribute__((packed)) FiveTuple{
  uint32_t srcip;
  uint32_t dstip;
  uint16_t srcport;
  uint16_t dstport;
  uint8_t protocol;
};
struct RuleData{
  uint32_t id;
  uint32_t action;
};
struct RateLimitKey{
  uint32_t src_ip;
  uint32_t dst_ip;
  uint32_t id;
};
struct RateLimitData{
  uint64_t last_token_refill;
  uint64_t tokens;
  uint32_t limit;
};
struct InneripQueryData{
  uint32_t id;
};
static_assert(sizeof(FiveTuple) == 13);
static_assert(sizeof(RateLimitKey) == 12);

template <uintptr_t C, uintptr_t T, uintptr_t D>
static void capacity_test(){
  using M = flat_hash_map<int, int, C, T, D>;
  M m;
  for(uintptr_t actor = 0; actor < T; ++actor){
    for(int round = 0; round < 8; ++round){
      for(int k = 0; k < (int)C; ++k){
        CHECK(m.insert(actor, k, k) == M::Result::ok);
      }
      // Capacity is a guaranteed minimum; insert until safe consume reports full.
      int n = (int)C;
      while((uintptr_t)n < M::slot_capacity() && m.insert(actor, n, n) == M::Result::ok){
        ++n;
      }
      CHECK((uintptr_t)n < M::slot_capacity());
      CHECK(count(m) == (uint64_t)n);
      CHECK(m.insert(actor, n, 0) == M::Result::full);
      CHECK(m.insert(actor, 0, 123) == M::Result::exists);
      CHECK(m.replace(actor, n, 123) == M::Result::absent);
      bool inserted = true;
      CHECK(m.upsert(actor, n, 123, &inserted) == M::Result::full);
      CHECK(inserted);
      for(int pass = 0; pass < 4; ++pass){
        for(int k = 0; k < n; ++k){
          CHECK(m.replace(actor, k, k + pass) == M::Result::ok);
          CHECK(*m.lookup(k) == k + pass);
          CHECK(m.upsert(actor, k, k + pass + 1, &inserted) == M::Result::ok);
          CHECK(!inserted);
        }
      }
      CHECK(count(m) == (uint64_t)n);
      for(int k = 0; k < n; ++k){
        CHECK(m.erase((actor + 1) % T, k) == M::Result::ok);
      }
      CHECK(count(m) == 0);
    }
  }
}

static void collisions_and_contention(){
  using M = flat_hash_map<int, int, 4, 2, 4, 1>;
  M m{};
  for(int k = 0; k < 4; ++k){
    CHECK(m.insert(0, k, k) == M::Result::ok);
  }
  // Replace and delete head, middle, tail, and the final singleton.
  for(int k : {3, 1, 0, 2}){
    CHECK(m.replace(1, k, k + 10) == M::Result::ok);
    CHECK(*m.lookup(k) == k + 10);
    CHECK(m.erase(1, k) == M::Result::ok);
    CHECK(!m.lookup(k));
  }
  CHECK(m.insert(0, 1, 10) == M::Result::ok);
  CHECK(m.replace(0, 1, 11) == M::Result::ok);
  CHECK(count(m) == 1);
  CHECK(m.insert(0, 2, 20) == M::Result::ok);
  CHECK(*m.lookup(1) == 11);

  CHECK(M::try_lock(m.writer_locks[0]));
  CHECK(m.insert(0, 3, 30) == M::Result::contention);
  CHECK(m.replace(0, 1, 111) == M::Result::contention);
  CHECK(m.erase(0, 1) == M::Result::contention);
  M::unlock(m.writer_locks[0]);
  CHECK(*m.lookup(1) == 11);
  CHECK(count(m) == 2);

  // Callbacks run on copies outside locks and may reenter or throw.
  unsigned visited = 0;
  m.iterate([&](const int& k, int& v){
    CHECK(m.lookup(k));
    v = 999;
    CHECK(*m.lookup(k) != v);
    CHECK(m.erase(0, k) == M::Result::ok);
    ++visited;
  });
  CHECK(visited == 2 && count(m) == 0);
  CHECK(m.insert(0, 3, 30) == M::Result::ok);
  try{
    m.iterate([](const int&, int&){ throw std::runtime_error("callback"); });
    CHECK(false);
  }catch(const std::runtime_error&){
  }
  CHECK(m.replace(0, 3, 31) == M::Result::ok);

  int out = -1;
  CHECK(m.lookup_copy(99, out) == M::Result::absent);
  CHECK(out == -1);
  // Invalid flags or actor IDs call FLAT_HASH_MAP_ABORT and leave the map unchanged.
  invalid_calls = 0;
  m.update(0, 3, 99, 3);
  m.update(0, 3, 99, 1ULL << 32);
  m.replace(2, 3, 99);
  m.insert(2, 4, 99);
  bool dummy = false;
  m.upsert(2, 4, 99, &dummy);
  m.erase(2, 3);
  CHECK(invalid_calls == 6 && !dummy);
  CHECK(m.lookup_copy(3, out) == M::Result::ok && out == 31);
  CHECK(m.lookup_copy(4, out) == M::Result::absent);
}

static void backend_types(){
  using Rules = flat_hash_map<FiveTuple, RuleData, 32, 2>;
  Rules rules{};
  FiveTuple key{0x01020304, 0x05060708, 1234, 443, 6};
  CHECK(rules.update(0, key, {17, 3}, 1) == Rules::Result::ok);
  CHECK(rules.update(0, key, {18, 4}, 1) == Rules::Result::exists);
  CHECK(rules.update(1, key, {18, 4}, 2) == Rules::Result::ok);
  RuleData rule;
  CHECK(rules.lookup_copy(key, rule) == Rules::Result::ok);
  CHECK(rule.id == 18 && rule.action == 4);

  using Rates = flat_hash_map<RateLimitKey, RateLimitData, 32, 2>;
  Rates rates{};
  RateLimitKey rk{1, 2, 18};
  CHECK(rates.insert(0, rk, {123, 1, 1000}) == Rates::Result::ok);
  RateLimitData* rate = rates.lookup(rk);
  CHECK(rate);
  __atomic_fetch_add(&rate->tokens, 1, __ATOMIC_RELAXED);
  CHECK(rates.lookup(rk)->tokens == 2);

  using Queries = flat_hash_map<uint32_t, InneripQueryData, 32, 2>;
  Queries queries{};
  CHECK(queries.insert(0, 123, {UINT32_MAX}) == Queries::Result::ok);
  __atomic_store_n(&queries.lookup(123)->id, 7u, __ATOMIC_RELEASE);
  CHECK(queries.lookup(123)->id == 7);
}

static void bytewise_keys(){
  using Floats = flat_hash_map<double, int, 8, 1>;
  Floats f{};
  CHECK(f.insert(0, 0.0, 1) == Floats::Result::ok);
  CHECK(f.insert(0, -0.0, 2) == Floats::Result::ok);
  double nan = std::bit_cast<double>(UINT64_C(0x7ff8000000000001));
  CHECK(f.insert(0, nan, 3) == Floats::Result::ok);
  CHECK(f.insert(0, nan, 4) == Floats::Result::exists);
  CHECK(*f.lookup(nan) == 3);
  CHECK(*f.lookup(0.0) == 1 && *f.lookup(-0.0) == 2);

  struct Padded{ uint8_t a; uint32_t b; };
  using M = flat_hash_map<Padded, int, 8, 1>;
  static_assert(offsetof(Padded, b) > 1);
  M m{};
  Padded a;
  Padded b;
  std::memset(&a, 0, sizeof(a));
  a.a = 1;
  a.b = 2;
  std::memcpy(&b, &a, sizeof(b));
  reinterpret_cast<unsigned char*>(&b)[1] = 1;
  CHECK(m.insert(0, a, 10) == M::Result::ok);
  CHECK(m.insert(0, b, 20) == M::Result::ok);
  CHECK(*m.lookup(a) == 10 && *m.lookup(b) == 20);
}

int main(){
  capacity_test<1, 1, 4>();
  capacity_test<4, 1, 4>();
  capacity_test<4, 2, 1>();
  capacity_test<1, 8, 4>();
  capacity_test<17, 4, 4>();
  capacity_test<65, 8, 1>();
  capacity_test<257, 4, 8>();
  collisions_and_contention();
  backend_types();
  bytewise_keys();
  std::puts("BACKEND PASS");
}
