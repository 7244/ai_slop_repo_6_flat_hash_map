#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <sys/mman.h>
#include "flat_hash_map.h"

static int failures = 0;
#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } }while(0)

template <typename M>
static uint64_t count(const M& m){
  uint64_t n = 0;
  m.iterate([&](const auto&, const auto&){ ++n; });
  return n;
}

using Map = flat_hash_map<int, int, 4096, 4>;
alignas(Map) static unsigned char backing[sizeof(Map)];

struct Point{
  int x;
  int y;
};
struct Rec{
  Point p;
  int tag;
  int vals[3];
};
using Map2 = flat_hash_map<Rec, int, 1024, 4>;
alignas(Map2) static unsigned char backing2[sizeof(Map2)];

using MapArr = flat_hash_map<int[4], int, 1024, 4>;
alignas(MapArr) static unsigned char backing3[sizeof(MapArr)];

static constexpr uintptr_t SmallCapacity = 512;
using MapSmall = flat_hash_map<int, int, SmallCapacity, 2>;

int main(){
  std::memset(backing, 0xa5, sizeof(backing));
  Map* m = new (backing) Map;
  CHECK(count(*m) == 0);
  CHECK(m->lookup(0) == nullptr);
  int empty_copy = -1;
  CHECK(m->lookup_copy(0, empty_copy) == Map::Result::absent && empty_copy == -1);
  m->iterate([](const int&, int&){ CHECK(false); });

  for(int i = 1; i <= 1000; ++i){
    CHECK(m->update<1>(0, i, i * 10) == Map::Result::ok);
  }
  CHECK(count(*m) == 1000);
  for(int i = 1; i <= 1000; ++i){
    int* v = m->lookup(i);
    CHECK(v && *v == i * 10);
  }
  CHECK(m->lookup(0) == nullptr);
  CHECK(m->lookup(1001) == nullptr);

  Map::UpdateInfo info{true, 1};
  CHECK(m->update<1>(0, 42, 1, &info) == Map::Result::exists);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(*m->lookup(42) == 420);

  CHECK(m->update<2>(0, 42, 4242, &info) == Map::Result::ok);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(*m->lookup(42) == 4242);
  CHECK(m->update<2>(0, 424242, 1, &info) == Map::Result::absent);
  CHECK(!info.inserted && info.evicted == 0);

  CHECK(m->update<0>(0, 2001, 7, &info) == Map::Result::ok);
  CHECK(info.inserted && info.evicted == 0);
  CHECK(*m->lookup(2001) == 7);
  CHECK(m->update<0>(0, 2001, 8, &info) == Map::Result::ok);
  CHECK(!info.inserted && info.evicted == 0);
  CHECK(*m->lookup(2001) == 8);

  CHECK(m->erase(0, 2001) == Map::Result::ok);
  CHECK(m->lookup(2001) == nullptr);
  CHECK(m->erase(0, 2001) == Map::Result::absent);
  CHECK(count(*m) == 1000);

  uint64_t cnt = 0;
  long long sum = 0;
  m->iterate([&](const int& k, int& v){ ++cnt; sum += k; sum += v; });
  CHECK(cnt == 1000);
  CHECK(sum == 500500LL + 5005000LL - 420LL + 4242LL);

  // struct keys: nested aggregates + fixed arrays
  Map2* m2 = new (backing2) Map2();
  Rec r1{{1, 2}, 3, {4, 5, 6}};
  Rec r2{{1, 2}, 3, {4, 5, 7}};
  CHECK(m2->update<1>(0, r1, 111) == Map2::Result::ok);
  CHECK(m2->update<1>(0, r1, 222) == Map2::Result::exists);
  CHECK(m2->update<1>(0, r2, 333) == Map2::Result::ok);
  CHECK(*m2->lookup(r1) == 111);
  CHECK(*m2->lookup(r2) == 333);

  MapArr* m3 = new (backing3) MapArr();
  int k1[4] = {1, 2, 3, 4};
  int k2[4] = {1, 2, 3, 5};
  CHECK(m3->update<1>(0, k1, 10) == MapArr::Result::ok);
  CHECK(m3->update<1>(0, k2, 20) == MapArr::Result::ok);
  CHECK(*m3->lookup(k1) == 10);
  CHECK(*m3->lookup(k2) == 20);

  // fill to bounded full, then recycle via erase + insert
  size_t bytes = sizeof(MapSmall);
  alignas(MapSmall) static unsigned char small_backing[sizeof(MapSmall)];
  MapSmall* ms = new (small_backing) MapSmall();
  uintptr_t live = 0;
  MapSmall::Result r = MapSmall::Result::ok;
  for(uintptr_t i = 0; i < MapSmall::slot_capacity() + 1000; ++i){
    r = ms->update<1>(0, (int)(1000000 + i), (int)i);
    if(r == MapSmall::Result::ok){
      ++live;
    }else{
      break;
    }
  }
  CHECK(r == MapSmall::Result::full);
  CHECK(live >= SmallCapacity && live <= MapSmall::slot_capacity());
  std::printf("small: live=%llu cap=%llu\n", (unsigned long long)live, (unsigned long long)MapSmall::slot_capacity());
  // Erased IDs wait in the actor's produce block until it fills, so only the
  // Capacity guarantee holds: erase down to Capacity - 100, then refill to it.
  uintptr_t erased = live - SmallCapacity + 100;
  for(uintptr_t i = 0; i < erased; ++i){
    CHECK(ms->erase(0, (int)(1000000 + i)) == MapSmall::Result::ok);
  }
  for(uintptr_t i = 0; i < 100; ++i){
    CHECK(ms->update<1>(0, (int)(2000000 + i), (int)i) == MapSmall::Result::ok);
  }
  CHECK(count(*ms) == SmallCapacity);

  // Readers must not write map memory or acquire any writer lock.
  void* region = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(region != MAP_FAILED);
  MapSmall* a = new (region) MapSmall;
  CHECK(a->update<1>(0, 11, 110) == MapSmall::Result::ok);
  CHECK(a->update<1>(1, 12, 120) == MapSmall::Result::ok);
  CHECK(a->update<2>(1, 11, 111) == MapSmall::Result::ok);
  CHECK(a->erase(0, 12) == MapSmall::Result::ok);
  for(auto& word : a->locks){
    CHECK(MapSmall::try_lock(word));
  }
  CHECK(mprotect(region, bytes, PROT_READ) == 0);
  const MapSmall* readonly = a;
  CHECK(readonly->lookup(11) && *readonly->lookup(11) == 111);
  CHECK(readonly->lookup(12) == nullptr);
  int copied = -1;
  CHECK(readonly->lookup_copy(12, copied) == MapSmall::Result::absent && copied == -1);
  CHECK(readonly->lookup_copy(11, copied) == MapSmall::Result::ok && copied == 111);
  unsigned readonly_count = 0;
  readonly->iterate([&](const int& k, int& v){
    CHECK(k == 11 && v == 111);
    ++readonly_count;
  });
  CHECK(readonly_count == 1);
  CHECK(mprotect(region, bytes, PROT_READ | PROT_WRITE) == 0);
  for(auto& word : a->locks){
    MapSmall::unlock(word);
  }
  munmap(region, bytes);

  if(failures == 0){
    std::printf("BASIC PASS\n");
    return 0;
  }
  std::printf("BASIC %d FAILURES\n", failures);
  return 1;
}
