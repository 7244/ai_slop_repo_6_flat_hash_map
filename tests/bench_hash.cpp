#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sched.h>
#include <flat_hash_map.h>

static constexpr unsigned Entries = 8192;
static constexpr unsigned Rounds = 1024;

template <size_t Bytes>
struct alignas(Bytes == 8 ? 8 : Bytes % 4 == 0 ? 4 : 1) Key{
  unsigned char data[Bytes];
};

template <typename Fn>
static void measure(const char* operation, size_t bytes, Fn&& fn){
  auto begin = std::chrono::steady_clock::now();
  uint64_t checksum = fn();
  double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  std::printf("%-11s bytes=%zu ns/op=%.3f Mops/s=%.3f checksum=%llu\n", operation, bytes,
    seconds * 1e9 / (Rounds * Entries), Rounds * Entries / seconds / 1e6,
    (unsigned long long)checksum);
}

template <size_t Bytes>
static void bench(){
  using M = flat_hash_map<Key<Bytes>, uint64_t, Entries, Entries, 1>;
  auto map = std::make_unique<M>();
  map->init_creator(31);
  auto keys = std::make_unique<std::array<Key<Bytes>, Entries>>();
  uint64_t random = 1;
  for(uint32_t i = 0; i < Entries; ++i){
    for(auto& byte : (*keys)[i].data){
      random = random * UINT64_C(6364136223846793005) + 1;
      byte = random >> 56;
    }
    std::memcpy((*keys)[i].data, &i, sizeof(i));
    if(map->insert(0, (*keys)[i], i) != M::Result::ok){
      std::abort();
    }
  }
  measure("hash", Bytes, [&]{
    uint64_t checksum = 0;
    for(unsigned round = 0; round < Rounds; ++round){
      for(const auto& key : *keys){
        uint64_t h = map->hash_for(key);
        __asm__ volatile("" : "+r"(h));
        checksum += h;
      }
    }
    return checksum;
  });
  measure("lookup_copy", Bytes, [&]{
    uint64_t checksum = 0;
    for(unsigned round = 0; round < Rounds; ++round){
      for(const auto& key : *keys){
        uint64_t value;
        if(map->lookup_copy(key, value) != M::Result::ok){
          std::abort();
        }
        checksum += value;
      }
    }
    return checksum;
  });
}

int main(){
  cpu_set_t available;
  if(sched_getaffinity(0, sizeof(available), &available) != 0){
    std::abort();
  }
  for(int cpu = 0; cpu < CPU_SETSIZE; ++cpu){
    if(CPU_ISSET(cpu, &available)){
      cpu_set_t selected;
      CPU_ZERO(&selected);
      CPU_SET(cpu, &selected);
      if(sched_setaffinity(0, sizeof(selected), &selected) != 0){
        std::abort();
      }
      std::printf("cpu=%d entries=%u rounds=%u\n", cpu, Entries, Rounds);
      break;
    }
  }
  bench<4>();
  bench<8>();
  bench<12>();
  bench<13>();
  bench<24>();
  bench<64>();
}
