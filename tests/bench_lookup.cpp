#include <string>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <sys/utsname.h>
#include "bench_lookup_native.h"

struct Config : LookupConfig{
  bool flat_only = false;
  std::string object_path;
};

static void usage(const char* executable){
  std::printf("usage: %s [--flat-only] [--samples N] [--repeat N] [--bpf-object FILE]\n"
    "  repeat must be a positive multiple of 256, at most INT_MAX\n"
    "  default: 9 samples, 4096 batches of 256 lookups per sample\n"
    "  BPF objects are test-run only, never attached or pinned\n", executable);
}

static Config config_from(int argc, char** argv){
  Config config;
  config.object_path = argv[0];
  auto slash = config.object_path.find_last_of('/');
  config.object_path = (slash == std::string::npos ? "" : config.object_path.substr(0, slash + 1)) +
    "bench_lookup.bpf.o";
  for(int i = 1; i < argc; ++i){
    if(std::strcmp(argv[i], "--flat-only") == 0){
      config.flat_only = true;
    }else{
      require(i + 1 < argc, "missing option argument");
      if(std::strcmp(argv[i], "--samples") == 0){
        config.samples = number(argv[++i]);
      }else if(std::strcmp(argv[i], "--repeat") == 0){
        config.repeat = number(argv[++i]);
      }else if(std::strcmp(argv[i], "--bpf-object") == 0){
        config.object_path = argv[++i];
      }else{
        throw std::runtime_error("unknown option (see --help)");
      }
    }
  }
  validate_options(config);
  return config;
}

using BpfObject = std::unique_ptr<bpf_object, decltype(&bpf_object__close)>;

static BpfObject open_object(const char* path){
  bpf_object* object = bpf_object__open_file(path, nullptr);
  if(object == nullptr){
    check(-errno, "open BPF object");
  }
  return BpfObject(object, bpf_object__close);
}

struct KernelMap{
  BpfObject object;
  int state_fd;
  int lookup_fd;
  int control_fd;

  KernelMap(const Config& config, const LookupWorkload& workload, unsigned capacity, unsigned entries)
    : object(open_object(config.object_path.c_str())){
    bpf_map* table = bpf_object__find_map_by_name(object.get(), "table");
    bpf_map* rodata = bpf_object__find_map_by_name(object.get(), ".rodata");
    bpf_map* bss = bpf_object__find_map_by_name(object.get(), ".bss");
    require(table && rodata && bss, "BPF object is missing benchmark maps");
    require(bpf_map__type(table) == BPF_MAP_TYPE_HASH && bpf_map__map_flags(table) == 0 &&
      bpf_map__key_size(table) == 4 && bpf_map__value_size(table) == 4,
      "BPF table must be an ordinary preallocated 4-byte/4-byte hash map");
    require(bpf_map__value_size(rodata) == sizeof(LookupWorkload) &&
      bpf_map__value_size(bss) == sizeof(LookupState), "BPF and host workload/state layouts differ");
    check(bpf_map__set_max_entries(table, capacity), "set BPF capacity");
    check(bpf_map__set_initial_value(rodata, &workload, sizeof(workload)), "initialize BPF queries");
    check(bpf_object__load(object.get()), "load unattached BPF benchmark");
    state_fd = bpf_map__fd(bss);
    lookup_fd = program_fd("lookup_bench");
    control_fd = program_fd("lookup_control");
    std::printf("  bpf preallocated=1 random_seed=1 lookup_jit_bytes=%u control_jit_bytes=%u\n",
      jit_size(lookup_fd), jit_size(control_fd));
    for(uint32_t i = 0; i < entries; ++i){
      uint32_t key = make_key(i);
      uint32_t value = i + 1;
      check(bpf_map_update_elem(bpf_map__fd(table), &key, &value, BPF_NOEXIST), "populate BPF hash map");
    }
  }

  int program_fd(const char* name) const{
    bpf_program* program = bpf_object__find_program_by_name(object.get(), name);
    require(program != nullptr, "BPF object is missing a benchmark program");
    require(bpf_program__type(program) == BPF_PROG_TYPE_XDP, "benchmark program must be XDP");
    return bpf_program__fd(program);
  }

  static unsigned jit_size(int fd){
    bpf_prog_info info{};
    uint32_t size = sizeof(info);
    check(bpf_obj_get_info_by_fd(fd, &info, &size), "query BPF JIT status");
    require(info.jited_prog_len != 0, "BPF JIT is disabled or its status is inaccessible; refusing interpreter timings");
    return info.jited_prog_len;
  }

  double measure(bool lookup, const Config& config, unsigned entries, bool hit) const{
    uint32_t zero = 0;
    LookupState state{};
    check(bpf_map_update_elem(state_fd, &zero, &state, BPF_ANY), "reset BPF benchmark state");
    unsigned char packet[64]{};
    bpf_test_run_opts options{};
    options.sz = sizeof(options);
    options.data_in = packet;
    options.data_size_in = sizeof(packet);
    options.repeat = (int)config.repeat;
    check(bpf_prog_test_run_opts(lookup ? lookup_fd : control_fd, &options), "test-run unattached BPF program");
    require(options.retval == XDP_PASS && options.duration > 0, "invalid BPF test-run result or duration");
    check(bpf_map_lookup_elem(state_fd, &zero, &state), "read BPF benchmark state");
    validate(state, (uint64_t)config.repeat * LOOKUP_BENCH_BATCH, entries, hit);
    // duration is already the average ns per program invocation, not the total.
    return (double)options.duration / LOOKUP_BENCH_BATCH;
  }
};

template <unsigned Capacity>
static void bench(const Config& config){
  lookup_cases<Capacity>([&](const auto& map, const LookupWorkload& workload, unsigned entries, bool hit){
    std::unique_ptr<KernelMap> kernel;
    if(!config.flat_only){
      kernel = std::make_unique<KernelMap>(config, workload, Capacity, entries);
    }
    measure_flat<false>(map, workload, config, hit);
    measure_flat<true>(map, workload, config, hit);
    if(kernel){
      kernel->measure(false, config, entries, hit);
      kernel->measure(true, config, entries, hit);
    }
    std::vector<double> flat_times, flat_controls, bpf_times, bpf_controls;
    for(unsigned sample = 0; sample < config.samples; ++sample){
      auto flat_run = [&]{
        sample_flat(map, workload, config, hit, sample, flat_times, flat_controls);
      };
      auto bpf_run = [&]{
        if(sample % 2){
          bpf_times.push_back(kernel->measure(true, config, entries, hit));
          bpf_controls.push_back(kernel->measure(false, config, entries, hit));
        }else{
          bpf_controls.push_back(kernel->measure(false, config, entries, hit));
          bpf_times.push_back(kernel->measure(true, config, entries, hit));
        }
      };
      if(kernel && sample % 2){
        bpf_run();
        flat_run();
      }else{
        flat_run();
        if(kernel){
          bpf_run();
        }
      }
    }
    double flat_ns = report("flat", flat_times, flat_controls);
    if(kernel){
      double bpf_ns = report("bpf", bpf_times, bpf_controls);
      std::printf("  bpf/flat=%.3fx (>1 means flat is faster; raw medians, controls not subtracted)\n", bpf_ns / flat_ns);
    }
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
    Config config = config_from(argc, argv);
    if(!config.flat_only){
      check(libbpf_set_memlock_rlim(0), "disable libbpf memlock-limit adjustment");
    }
    int cpu = pin_cpu();
    utsname host;
    if(uname(&host) != 0){
      check(-errno, "uname");
    }
    std::printf("cpu=%d kernel=%s compiler=%s libbpf=%s\n", cpu, host.release, __VERSION__, libbpf_version_string());
    std::printf("key_bytes=4 value_bytes=4 readers=1 writers=0 batch=%u repeat=%u samples=%u operations/sample=%llu\n",
      LOOKUP_BENCH_BATCH, config.repeat, config.samples, (unsigned long long)config.repeat * LOOKUP_BENCH_BATCH);
    std::puts("Pointer lookup + value read; amortized throughput, not single-call latency. One warmup excluded.");
    if(config.flat_only){
      std::puts("mode=flat-only: no eBPF measurements or comparative speed ratios");
    }else{
      std::puts("mode=flat-vs-bpf: kernel test-run duration excludes syscall/setup; nothing attached or pinned");
    }
    bench<8192>(config);
    bench<65536>(config);
  }catch(const std::exception& error){
    std::fprintf(stderr, "Benchmark failed: %s\n"
      "No complete comparison was produced. BPF loading requires sufficient permissions and an enabled JIT.\n"
      "Use --flat-only for native-only results, or launch the benchmark with suitable privileges.\n", error.what());
    return 1;
  }
}
