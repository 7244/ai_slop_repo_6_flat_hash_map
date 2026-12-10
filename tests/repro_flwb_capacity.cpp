#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <flwb.h>

static constexpr uintptr_t Writers = 4;
static constexpr uintptr_t Requested = 16;
using Pool = flwb_t<uint64_t, Writers, Requested, flwb_settings_t{.block_total_divisor = 4}>;
static_assert(Pool::data_per_block == 1);

static void dump_free_ids(const Pool& pool){
  for(uintptr_t actor = 0; actor < Writers; ++actor){
    const auto& td = pool.thread_data[actor];
    uintptr_t cached = td.block_size_ptr - td.current_block_ptr;
    if(td.current_block_ptr != td.block_index_ptrs[0]){
      cached += Pool::data_per_block;
    }
    std::printf("writer %zu cached free IDs: %zu\n", actor, cached);
  }
  uintptr_t full_blocks = 0;
  for(auto block : pool.ring_full_cold_data.data){
    full_blocks += block != Pool::invalid;
  }
  std::printf("shared free IDs: %zu; ring producer=%llu consumer=%llu\n",
    full_blocks * Pool::data_per_block,
    (unsigned long long)pool.ring_full.producer,
    (unsigned long long)pool.ring_full.consumer);
}

int main(int argc, char** argv){
  if(argc != 2 || (std::strcmp(argv[1], "fresh") != 0 && std::strcmp(argv[1], "recycled") != 0)){
    std::fprintf(stderr, "usage: %s fresh|recycled\n", argv[0]);
    return 2;
  }
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  Pool pool;
  std::printf("flwb_t<uint64_t, 4, 16, {.block_total_divisor = 4}>: data_per_block=%zu data_amount=%zu\n",
    Pool::data_per_block, Pool::data_amount);

  if(std::strcmp(argv[1], "recycled") == 0){
    // Each ID is returned exactly once; at most one is outstanding here.
    for(uintptr_t actor = 1; actor < Writers; ++actor){
      uint32_t id = pool.consume(0);
      pool.produce(actor, id);
      std::printf("warmup: writer 0 consumed ID %u; writer %zu returned it\n", id, actor);
    }
  }
  std::puts("outstanding allocations after setup: 0");
  dump_free_ids(pool);

  bool allocated[Pool::data_amount]{};
  for(uintptr_t outstanding = 0; outstanding < Requested; ++outstanding){
    std::printf("request %zu/%zu; outstanding before call=%zu\n",
      outstanding + 1, Requested, outstanding);
    if(pool.ring_full.producer == pool.ring_full.consumer){
      dump_free_ids(pool);
    }
    uint32_t id = pool.consume(0);
    if(id == Pool::invalid){
      std::fprintf(stderr, "safe consume reported exhaustion\n");
      return 1;
    }
    if(id >= Pool::data_amount || allocated[id]){
      std::fprintf(stderr, "invalid or duplicate allocation: %u\n", id);
      std::abort();
    }
    allocated[id] = true;
    std::printf("returned ID %u; outstanding after call=%zu\n", id, outstanding + 1);
  }
  std::printf("completed all %zu outstanding allocations\n", Requested);
}
