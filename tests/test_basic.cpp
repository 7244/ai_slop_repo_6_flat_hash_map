#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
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
    CHECK(m->insert(0, i, i * 10) == Map::Result::ok);
  }
  CHECK(count(*m) == 1000);
  for(int i = 1; i <= 1000; ++i){
    int* v = m->lookup(i);
    CHECK(v && *v == i * 10);
  }
  CHECK(m->lookup(0) == nullptr);
  CHECK(m->lookup(1001) == nullptr);

  CHECK(m->insert(0, 42, 1) == Map::Result::exists);
  CHECK(*m->lookup(42) == 420);

  CHECK(m->replace(0, 42, 4242) == Map::Result::ok);
  CHECK(*m->lookup(42) == 4242);
  CHECK(m->replace(0, 424242, 1) == Map::Result::absent);

  bool ins = false;
  CHECK(m->upsert(0, 2001, 7, &ins) == Map::Result::ok && ins);
  CHECK(*m->lookup(2001) == 7);
  CHECK(m->upsert(0, 2001, 8, &ins) == Map::Result::ok && !ins);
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

  // invalid actor index must fail bounded, never crash
  CHECK(m->insert(99, 5, 5) == Map::Result::invalid);
  CHECK(m->erase(99, 5) == Map::Result::invalid);
  CHECK(m->replace(99, 5, 5) == Map::Result::invalid);
  bool dummy = false;
  CHECK(m->upsert(99, 5, 5, &dummy) == Map::Result::invalid);

  // struct keys: nested aggregates + fixed arrays
  Map2* m2 = new (backing2) Map2();
  Rec r1{{1, 2}, 3, {4, 5, 6}};
  Rec r2{{1, 2}, 3, {4, 5, 7}};
  CHECK(m2->insert(0, r1, 111) == Map2::Result::ok);
  CHECK(m2->insert(0, r1, 222) == Map2::Result::exists);
  CHECK(m2->insert(0, r2, 333) == Map2::Result::ok);
  CHECK(*m2->lookup(r1) == 111);
  CHECK(*m2->lookup(r2) == 333);

  MapArr* m3 = new (backing3) MapArr();
  int k1[4] = {1, 2, 3, 4};
  int k2[4] = {1, 2, 3, 5};
  CHECK(m3->insert(0, k1, 10) == MapArr::Result::ok);
  CHECK(m3->insert(0, k2, 20) == MapArr::Result::ok);
  CHECK(*m3->lookup(k1) == 10);
  CHECK(*m3->lookup(k2) == 20);

  // fill to bounded full, then recycle via erase + insert
  size_t bytes = sizeof(MapSmall);
  alignas(MapSmall) static unsigned char small_backing[sizeof(MapSmall)];
  MapSmall* ms = new (small_backing) MapSmall();
  uintptr_t live = 0;
  MapSmall::Result r = MapSmall::Result::ok;
  for(uintptr_t i = 0; i < MapSmall::slot_capacity() + 1000; ++i){
    r = ms->insert(0, (int)(1000000 + i), (int)i);
    if(r == MapSmall::Result::ok){
      ++live;
    }else{
      break;
    }
  }
  CHECK(r == MapSmall::Result::full);
  CHECK(live >= SmallCapacity && live <= MapSmall::slot_capacity());
  std::printf("small: live=%llu cap=%llu\n", (unsigned long long)live, (unsigned long long)MapSmall::slot_capacity());
  for(uintptr_t i = 0; i < 100; ++i){
    CHECK(ms->erase(0, (int)(1000000 + i)) == MapSmall::Result::ok);
  }
  for(uintptr_t i = 0; i < 100; ++i){
    CHECK(ms->insert(0, (int)(2000000 + i), (int)i) == MapSmall::Result::ok);
  }
  CHECK(count(*ms) == live);

  // two mappings of one segment at different addresses (cross-mapping check)
  char path[] = "/tmp/opencode/fhm_views_XXXXXX";
  int fd = mkstemp(path);
  CHECK(fd >= 0);
  CHECK(ftruncate(fd, (off_t)bytes) == 0);
  void* v1 = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  void* v2 = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(v1 != MAP_FAILED && v2 != MAP_FAILED && v1 != v2);
  std::printf("views: %p vs %p\n", v1, v2);
  MapSmall* a = new (v1) MapSmall;
  MapSmall* b = (MapSmall*)v2;
  CHECK(a->insert(0, 11, 110) == MapSmall::Result::ok);
  int* pv = b->lookup(11);
  CHECK(pv && *pv == 110);
  CHECK(b->insert(1, 12, 120) == MapSmall::Result::ok);
  pv = a->lookup(12);
  CHECK(pv && *pv == 120);
  CHECK(b->replace(1, 11, 111) == MapSmall::Result::ok);
  pv = a->lookup(11);
  CHECK(pv && *pv == 111);
  CHECK(a->erase(0, 12) == MapSmall::Result::ok);
  CHECK(b->lookup(12) == nullptr);

  // Readers must not write shared memory or acquire any writer lock.
  void* v3 = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
  CHECK(v3 != MAP_FAILED);
  const MapSmall* readonly = (const MapSmall*)v3;
  for(auto& word : a->writer_locks){
    CHECK(MapSmall::try_lock(word));
  }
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
  for(auto& word : a->writer_locks){
    MapSmall::unlock(word);
  }
  munmap(v3, bytes);
  munmap(v1, bytes);
  munmap(v2, bytes);
  close(fd);
  unlink(path);

  if(failures == 0){
    std::printf("BASIC PASS\n");
    return 0;
  }
  std::printf("BASIC %d FAILURES\n", failures);
  return 1;
}
