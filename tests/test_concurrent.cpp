#include <cstdio>
#include <cstdint>
#include <thread>
#include <atomic>
#include "flat_hash_map.h"

static std::atomic<int> failures{0};
#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } }while(0)

static constexpr uintptr_t TN = 8;
static constexpr int PER = 5000;
using Map = flat_hash_map<int, int, 2048, 64, 60000, TN>;
alignas(Map) static unsigned char backing[sizeof(Map)];
static Map* m;

static std::atomic<uint64_t> contention_count{0};
static std::atomic<uint64_t> full_count{0};

static Map::Result run_insert(uintptr_t ti, int k, int v){
  for(int i = 0; i < 1000000; ++i){
    Map::Result r = m->insert(ti, k, v);
    if(r == Map::Result::contention){
      ++contention_count;
      continue;
    }
    if(r == Map::Result::full){
      ++full_count;
    }
    return r;
  }
  return Map::Result::contention;
}

static void worker(uintptr_t t){
  int base = (int)(t * 100000);
  for(int i = 0; i < PER; ++i){
    Map::Result r = run_insert(t, base + i, i);
    if(r != Map::Result::ok){
      std::printf("worker %llu insert %d -> %d\n", (unsigned long long)t, base + i, (int)r);
      ++failures;
      return;
    }
  }
  // shared-key race: exactly one thread overall must see ok
  Map::Result r = run_insert(t, 1000000000, (int)t);
  if(r != Map::Result::ok && r != Map::Result::exists){
    std::printf("worker %llu race -> %d\n", (unsigned long long)t, (int)r);
    ++failures;
  }
  // replace own range, then erase evens
  for(int i = 0; i < PER; ++i){
    for(int k = 0; k < 1000000; ++k){
      Map::Result rr = m->replace(t, base + i, i + 1);
      if(rr == Map::Result::contention){
        ++contention_count;
        continue;
      }
      if(rr != Map::Result::ok){
        std::printf("worker %llu replace %d -> %d\n", (unsigned long long)t, base + i, (int)rr);
        ++failures;
      }
      break;
    }
  }
  for(int i = 0; i < PER; i += 2){
    for(int k = 0; k < 1000000; ++k){
      Map::Result rr = m->erase(t, base + i);
      if(rr == Map::Result::contention){
        ++contention_count;
        continue;
      }
      if(rr != Map::Result::ok){
        std::printf("worker %llu erase %d -> %d\n", (unsigned long long)t, base + i, (int)rr);
        ++failures;
      }
      break;
    }
  }
}

static std::atomic<bool> stop_readers{false};
static void reader(){
  uint64_t hits = 0;
  uint64_t tries = 0;
  while(!stop_readers.load()){
    for(int t = 0; t < (int)TN && !stop_readers.load(); ++t){
      int base = t * 100000;
      for(int i = 1; i < PER; i += 2){
        if(m->lookup(base + i)){
          ++hits;
        }
        ++tries;
        if((tries & 1023) == 0 && stop_readers.load()){
          break;
        }
      }
    }
  }
  std::printf("reader hits=%llu tries=%llu\n", (unsigned long long)hits, (unsigned long long)tries);
}

int main(){
  m = new (backing) Map();
  m->init_creator(20260717);
  std::printf("cap=%llu dpb=%llu\n",
    (unsigned long long)Map::slot_capacity(),
    (unsigned long long)Map::storage_t::data_per_block);

  // shared-key race counted separately first: run with all threads at once
  std::thread rs[TN];
  std::atomic<int> race_ok{0};
  for(uintptr_t t = 0; t < TN; ++t){
    rs[t] = std::thread([t,&race_ok]{
      for(int i = 0; i < 1000000; ++i){
        Map::Result r = m->insert(t, 777777777, (int)t);
        if(r == Map::Result::ok){
          ++race_ok;
          return;
        }
        if(r == Map::Result::exists){
          return;
        }
        ++contention_count;
      }
      ++failures;
    });
  }
  for(auto& t : rs){ t.join(); }
  CHECK(race_ok.load() == 1);
  CHECK(m->erase(0, 777777777) == Map::Result::ok);

  std::thread rd[2];
  rd[0] = std::thread(reader);
  rd[1] = std::thread(reader);
  std::thread ws[TN];
  for(uintptr_t t = 0; t < TN; ++t){
    ws[t] = std::thread(worker, t);
  }
  for(auto& t : ws){ t.join(); }
  stop_readers.store(true);
  rd[0].join();
  rd[1].join();

  // 40000 inserted + 1 race key, 20000 evens erased
  CHECK(m->size() == (uint64_t)(TN * (PER / 2) + 1));
  uint64_t cnt = 0;
  long long ksum = 0;
  long long vsum = 0;
  m->iterate([&](const int& k, int& v){ ++cnt; ksum += k; vsum += v; });
  CHECK(cnt == m->size());
  long long exp_k = 0;
  long long exp_v = 0;
  for(uintptr_t t = 0; t < TN; ++t){
    int base = (int)(t * 100000);
    for(int i = 1; i < PER; i += 2){
      exp_k += base + i;
      exp_v += i + 1;
    }
  }
  int* rv = m->lookup(1000000000);
  CHECK(rv != nullptr);
  exp_k += 1000000000;
  exp_v += *rv;
  CHECK(ksum == exp_k);
  CHECK(vsum == exp_v);
  CHECK(m->lost() == 0);
  CHECK(full_count.load() == 0);
  std::printf("contentions=%llu fulls=%llu\n",
    (unsigned long long)contention_count.load(), (unsigned long long)full_count.load());

  if(failures == 0){
    std::printf("CONCURRENT PASS\n");
    return 0;
  }
  std::printf("CONCURRENT %d FAILURES\n", failures.load());
  return 1;
}
