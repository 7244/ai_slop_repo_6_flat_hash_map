// Multiprocess test: parent creates a shared segment, then re-executes
// itself as N children. Each exec'd child maps the file independently, so
// base addresses differ per process (printed as proof).
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include "flat_hash_map.h"

static constexpr uintptr_t TN = 4;
static constexpr int PER = 2000;
static constexpr int RACE_KEY = 555555555;
using Map = flat_hash_map<int, int, 1024, 32, 16384, TN>;

struct Aux{
  uint64_t child_hits[TN];
  uint32_t race_ok[TN];
};

static size_t seg_bytes(){
  size_t s = sizeof(Map);
  size_t a = alignof(Aux) > alignof(Map) ? alignof(Aux) : alignof(Map);
  s = (s + a - 1) & ~(a - 1);
  return s + sizeof(Aux);
}
static Aux* aux_of(void* base){
  size_t s = sizeof(Map);
  size_t a = alignof(Aux) > alignof(Map) ? alignof(Aux) : alignof(Map);
  s = (s + a - 1) & ~(a - 1);
  return (Aux*)((char*)base + s);
}

static Map::Result run_op(Map* m, uintptr_t ti, int kind, int k, int v){
  for(int i = 0; i < 1000000; ++i){
    Map::Result r;
    if(kind == 0){
      r = m->insert(ti, k, v);
    }else if(kind == 1){
      r = m->replace(ti, k, v);
    }else{
      r = m->erase(ti, k);
    }
    if(r != Map::Result::contention){
      return r;
    }
  }
  return Map::Result::contention;
}

static int child_main(const char* path, int idx){
  int fd = open(path, O_RDWR);
  if(fd < 0){
    std::perror("child open");
    return 2;
  }
  size_t n = seg_bytes();
  void* base = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if(base == MAP_FAILED){
    std::perror("child mmap");
    return 2;
  }
  std::printf("child %d base=%p\n", idx, base);
  std::fflush(stdout);
  Map* m = (Map*)base;
  if(!m->is_initialized()){
    std::printf("child %d not initialized\n", idx);
    return 2;
  }
  Aux* aux = aux_of(base);
  int start = idx * 100000;
  for(int i = 0; i < PER; ++i){
    if(run_op(m, (uintptr_t)idx, 0, start + i, i) != Map::Result::ok){
      std::printf("child %d insert failed at %d\n", idx, i);
      return 2;
    }
  }
  Map::Result r = run_op(m, (uintptr_t)idx, 0, RACE_KEY, idx);
  if(r == Map::Result::ok){
    __atomic_store_n(&aux->race_ok[idx], 1u, __ATOMIC_RELEASE);
  }else if(r != Map::Result::exists){
    std::printf("child %d race -> %d\n", idx, (int)r);
    return 2;
  }
  uint64_t hits = 0;
  for(int i = 0; i < PER; ++i){
    int* v = m->lookup(start + i);
    if(v && *v == i){
      ++hits;
    }
  }
  __atomic_store_n(&aux->child_hits[idx], hits, __ATOMIC_RELEASE);
  // other children read our keys too (cross-process visibility)
  for(uintptr_t o = 0; o < TN; ++o){
    if((int)o == idx){
      continue;
    }
    int k = (int)(o * 100000);
    for(int i = 0; i < 100; ++i){
      (void)m->lookup(k + i);
    }
  }
  for(int i = 0; i < PER; ++i){
    if(run_op(m, (uintptr_t)idx, 1, start + i, i + 1) != Map::Result::ok){
      std::printf("child %d replace failed at %d\n", idx, i);
      return 2;
    }
  }
  for(int i = 0; i < PER; i += 2){
    if(run_op(m, (uintptr_t)idx, 2, start + i, 0) != Map::Result::ok ||
       run_op(m, (uintptr_t)idx, 0, start + PER + i, i + 2) != Map::Result::ok){
      std::printf("child %d recycle failed at %d\n", idx, i);
      return 2;
    }
  }
  munmap(base, n);
  return 0;
}

int main(int argc, char** argv){
  if(argc == 4 && std::strcmp(argv[1], "child") == 0){
    return child_main(argv[3], std::atoi(argv[2]));
  }
  char path[] = "/tmp/opencode/fhm_multi_XXXXXX";
  int fd = mkstemp(path);
  if(fd < 0){
    std::perror("mkstemp");
    return 2;
  }
  size_t n = seg_bytes();
  if(ftruncate(fd, (off_t)n) != 0){
    std::perror("ftruncate");
    return 2;
  }
  void* base = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if(base == MAP_FAILED){
    std::perror("parent mmap");
    return 2;
  }
  std::printf("parent base=%p\n", base);
  Map* m = (Map*)base;
  m->init_creator(31337);
  Aux* aux = aux_of(base);
  for(uintptr_t i = 0; i < TN; ++i){
    aux->child_hits[i] = 0;
    aux->race_ok[i] = 0;
  }
  pid_t kids[TN];
  for(uintptr_t i = 0; i < TN; ++i){
    pid_t p = fork();
    if(p == 0){
      char idx[16];
      std::snprintf(idx, sizeof(idx), "%llu", (unsigned long long)i);
      execl(argv[0], argv[0], "child", idx, path, (char*)nullptr);
      std::perror("execl");
      _exit(3);
    }
    kids[i] = p;
  }
  int rc = 0;
  for(uintptr_t i = 0; i < TN; ++i){
    int st = 0;
    if(waitpid(kids[i], &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0){
      std::printf("child %llu failed st=%d\n", (unsigned long long)i, st);
      rc = 1;
    }
  }
  int failures = 0;
  uint32_t race = 0;
  uint64_t got_hits[TN];
  for(uintptr_t i = 0; i < TN; ++i){
    race += __atomic_load_n(&aux->race_ok[i], __ATOMIC_ACQUIRE);
    got_hits[i] = __atomic_load_n(&aux->child_hits[i], __ATOMIC_ACQUIRE);
  }
  for(uintptr_t i = 0; i < TN; ++i){
    if(got_hits[i] != (uint64_t)PER){
      std::printf("child %llu hits=%llu\n", (unsigned long long)i, (unsigned long long)got_hits[i]);
      ++failures;
    }
  }
  if(race != 1){
    std::printf("race_ok=%u\n", race);
    ++failures;
  }
  if(m->size() != (uint64_t)(TN * PER + 1)){
    std::printf("size=%llu\n", (unsigned long long)m->size());
    ++failures;
  }
  uint64_t cnt = 0;
  m->iterate([&](const int&, int&){ ++cnt; });
  if(cnt != m->size()){
    std::printf("iter=%llu size=%llu\n", (unsigned long long)cnt, (unsigned long long)m->size());
    ++failures;
  }
  for(uintptr_t i = 0; i < TN; ++i){
    int k = (int)(i * 100000) + PER - 1;
    int* v = m->lookup(k);
    if(!v || *v != PER){
      std::printf("verify %d failed\n", k);
      ++failures;
    }
    for(int j = 0; j < PER; j += 2){
      int old_key = (int)(i * 100000) + j;
      int value = -1;
      if(m->lookup(old_key) || m->lookup_copy(old_key + PER, value) != Map::Result::ok || value != j + 2){
        std::printf("verify recycled %d failed\n", old_key);
        ++failures;
      }
    }
  }
  if(m->lost() != 0){
    std::printf("lost=%llu\n", (unsigned long long)m->lost());
    ++failures;
  }
  munmap(base, n);
  close(fd);
  unlink(path);
  if(rc == 0 && failures == 0){
    std::printf("MULTIPROC PASS\n");
    return 0;
  }
  std::printf("MULTIPROC rc=%d failures=%d\n", rc, failures);
  return 1;
}
