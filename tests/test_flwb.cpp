#include <cstdio>
#include <cstdint>
#include <thread>
#include <atomic>
#include "flwb.h"

static int failures = 0;
#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } }while(0)

constexpr uintptr_t TN = 4;
constexpr uintptr_t CAP = 20000;
constexpr uintptr_t DIV = 4;
using F = flwb_t<uint64_t, TN, CAP, DIV>;
alignas(F) static unsigned char backing[sizeof(F)];

int main(){
  F* f = new (backing) F();
  std::printf("dpb=%llu da=%llu\n",
    (unsigned long long)F::data_per_block, (unsigned long long)F::data_amount);

  static uint32_t ids[F::data_amount];
  uintptr_t n = 0;
  uint32_t id;
  while(f->try_consume_unsafe(0, &id)){
    ids[n++] = id;
  }
  CHECK(n > 0);
  static unsigned char seen[F::data_amount];
  for(uintptr_t i = 0; i < n; ++i){
    CHECK(ids[i] < F::data_amount);
    CHECK(!seen[ids[i]]);
    seen[ids[i]] = 1;
    f->datas[ids[i]] = (uint64_t)ids[i] * 3 + 1;
  }
  // exhausted pool reports false instead of spinning
  CHECK(!f->try_consume_unsafe(0, &id));
  for(uintptr_t i = 0; i < n; ++i){
    CHECK(f->datas[ids[i]] == (uint64_t)ids[i] * 3 + 1);
    CHECK(f->try_produce_unsafe(0, ids[i]));
  }
  // unsafe API still works on top
  for(uintptr_t i = 0; i < n; ++i){
    uint32_t x = f->consume_unsafe(1);
    f->datas[x] = x;
    f->produce_unsafe(1, x);
  }

  std::atomic<uint64_t> ok{0};
  std::atomic<uint64_t> fail{0};
  std::thread ts[TN];
  for(uintptr_t t = 0; t < TN; ++t){
    ts[t] = std::thread([t, f, &ok, &fail]{
      for(int k = 0; k < 20000; ++k){
        uint32_t x;
        if(f->try_consume_unsafe(t, &x)){
          f->datas[x] = t;
          if(f->try_produce_unsafe(t, x)){
            ++ok;
          }else{
            ++fail;
          }
        }else{
          ++fail;
        }
      }
    });
  }
  for(auto& t : ts){
    t.join();
  }
  CHECK(ok.load() > 0);
  std::printf("ok=%llu fail=%llu\n", (unsigned long long)ok.load(), (unsigned long long)fail.load());

  if(failures == 0){
    std::printf("FLWB PASS\n");
    return 0;
  }
  std::printf("FLWB %d FAILURES\n", failures);
  return 1;
}
