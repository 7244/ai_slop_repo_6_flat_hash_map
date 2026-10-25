#include <sys/utsname.h>
#include "bench_lookup_native.h"

static void usage(const char* executable){
  std::printf("usage: %s [--samples N] [--repeat N]\n"
    "  repeat must be a positive multiple of 256, at most INT_MAX\n"
    "  default: 9 samples, 4096 batches of 256 lookups per sample\n", executable);
}

static LookupConfig config_from(int argc, char** argv){
  LookupConfig config;
  for(int i = 1; i < argc; ++i){
    require(i + 1 < argc, "missing option argument");
    if(std::strcmp(argv[i], "--samples") == 0){
      config.samples = number(argv[++i]);
    }else if(std::strcmp(argv[i], "--repeat") == 0){
      config.repeat = number(argv[++i]);
    }else{
      throw std::runtime_error("unknown option (see --help)");
    }
  }
  validate_options(config);
  return config;
}

template <unsigned Capacity>
static void bench(const LookupConfig& config){
  lookup_cases<Capacity>([&](const auto& map, const LookupWorkload& workload, unsigned, bool hit){
    measure_flat<false>(map, workload, config, hit);
    measure_flat<true>(map, workload, config, hit);
    std::vector<double> times, controls;
    for(unsigned sample = 0; sample < config.samples; ++sample){
      sample_flat(map, workload, config, hit, sample, times, controls);
    }
    report("flat", times, controls);
    std::puts("  checksums and hit counts verified");
  });
}

int main(int argc, char** argv){
  if(argc == 2 && std::strcmp(argv[1], "--help") == 0){
    usage(argv[0]);
    return 0;
  }
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  try{
    LookupConfig config = config_from(argc, argv);
    int cpu = pin_cpu();
    utsname host;
    if(uname(&host) != 0){
      check(-errno, "uname");
    }
    std::printf("cpu=%d kernel=%s machine=%s compiler=%s\n", cpu, host.release, host.machine, __VERSION__);
    std::printf("key_bytes=4 value_bytes=4 readers=1 writers=0 batch=%u repeat=%u samples=%u operations/sample=%llu\n",
      LOOKUP_BENCH_BATCH, config.repeat, config.samples, (unsigned long long)config.repeat * LOOKUP_BENCH_BATCH);
    std::puts("Pointer lookup + value read; amortized throughput, not single-call latency. One warmup excluded.");
    std::puts("mode=flat-only: no eBPF measurements or comparative speed ratios");
    bench<8192>(config);
    bench<65536>(config);
  }catch(const std::exception& error){
    std::fprintf(stderr, "Benchmark failed: %s\n", error.what());
    return 1;
  }
}
