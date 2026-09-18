#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include "flat_hash_map.h"

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

template <typename T>
struct Value{
  T data;
};

template <typename T>
static void concurrent_field_update(){
  using M = flat_hash_map<uint32_t, Value<T>, 8, 2, 8, 1>;
  M m{};
  m.init_creator(17);
  CHECK(m.insert(0, 1, {0}) == M::Result::ok);
  auto* p = m.lookup(1);
  CHECK(p);
  constexpr T high = (T)~T{0};
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  std::thread writer([&]{
    __atomic_exchange_n(&p->data, high, __ATOMIC_SEQ_CST);
    ready.store(true, std::memory_order_release);
    while(!stop.load(std::memory_order_relaxed)){
      __atomic_exchange_n(&p->data, T{0}, __ATOMIC_SEQ_CST);
      __atomic_exchange_n(&p->data, high, __ATOMIC_SEQ_CST);
    }
  });
  while(!ready.load(std::memory_order_acquire)){
    std::this_thread::yield();
  }
  unsigned torn_copies = 0;
  unsigned torn_iterations = 0;
  for(unsigned i = 0; i < 100000; ++i){
    Value<T> out;
    CHECK(m.lookup_copy(1, out) == M::Result::ok);
    torn_copies += out.data != 0 && out.data != high;
    unsigned visited = 0;
    m.iterate([&](const uint32_t& key, Value<T>& value){
      CHECK(key == 1);
      torn_iterations += value.data != 0 && value.data != high;
      ++visited;
    });
    CHECK(visited == 1);
  }
  stop.store(true, std::memory_order_relaxed);
  writer.join();
  std::printf("atomic width=%zu torn copies=%u iterations=%u\n", sizeof(T), torn_copies, torn_iterations);
  CHECK(torn_copies == 0);
  CHECK(torn_iterations == 0);
}

struct alignas(8) Padded{
  uint32_t data;
};
static_assert(sizeof(Padded) == 8 && alignof(Padded) == 8);

static void padded_representations(){
  using M = flat_hash_map<Padded, Padded, 1, 1, 2, 1>;
  M m{};
  m.init_creator(3);
  Padded a;
  Padded b;
  std::memset(&a, 0x55, sizeof(a));
  std::memset(&b, 0xaa, sizeof(b));
  a.data = b.data = 7;
  CHECK(m.insert(0, a, b) == M::Result::ok);
  CHECK(m.insert(0, b, a) == M::Result::ok);
  for(unsigned i = 0; i < 100; ++i){
    CHECK(m.replace(0, a, b) == M::Result::ok);
    CHECK(m.replace(0, b, a) == M::Result::ok);
    Padded out;
    CHECK(m.lookup_copy(a, out) == M::Result::ok);
    CHECK(std::memcmp(&out, &b, sizeof(out)) == 0);
    CHECK(m.lookup_copy(b, out) == M::Result::ok);
    CHECK(std::memcmp(&out, &a, sizeof(out)) == 0);
    unsigned visited = 0;
    m.iterate([&](const Padded& key, Padded& value){
      if(std::memcmp(&key, &a, sizeof(key)) == 0){
        CHECK(std::memcmp(&value, &b, sizeof(value)) == 0);
      }else{
        CHECK(std::memcmp(&key, &b, sizeof(key)) == 0);
        CHECK(std::memcmp(&value, &a, sizeof(value)) == 0);
      }
      ++visited;
    });
    CHECK(visited == 2);
  }
}

template <typename T>
static void array_copies(){
  using M = flat_hash_map<T, T, 8, 2, 8, 1>;
  M m{};
  m.init_creator(5);
  T key;
  T value;
  std::memset(&key, 0x55, sizeof(key));
  std::memset(&value, 0xaa, sizeof(value));
  CHECK(m.insert(0, key, value) == M::Result::ok);
  CHECK(m.lookup(key));
  T out;
  CHECK(m.lookup_copy(key, out) == M::Result::ok);
  CHECK(std::memcmp(&out, &value, sizeof(out)) == 0);
  CHECK(m.replace(0, key, key) == M::Result::ok);
  unsigned visited = 0;
  m.iterate([&](const T& k, T& v){
    CHECK(std::memcmp(&k, &key, sizeof(k)) == 0);
    CHECK(std::memcmp(&v, &key, sizeof(v)) == 0);
    ++visited;
  });
  CHECK(visited == 1);
}

struct __attribute__((packed)) Packed{
  uint32_t data;
};
static_assert(sizeof(Packed) == 4 && alignof(Packed) == 1);

static void packed_copies(){
  using M = flat_hash_map<uint8_t, Packed, 8, 2, 8, 1>;
  static_assert(offsetof(M::Entry, value) % alignof(uint32_t) != 0);
  M m{};
  m.init_creator(7);
  CHECK(m.insert(0, 1, {0x12345678}) == M::Result::ok);
  for(uint32_t i = 0; i < 100; ++i){
    CHECK(m.replace(0, 1, {i}) == M::Result::ok);
    Packed out;
    CHECK(m.lookup_copy(1, out) == M::Result::ok);
    CHECK(out.data == i);
  }
}

int main(){
  concurrent_field_update<uint32_t>();
  concurrent_field_update<uint8_t>();
  concurrent_field_update<uint16_t>();
  concurrent_field_update<uint64_t>();
  padded_representations();
  array_copies<uint32_t[1]>();
  array_copies<uint8_t[3]>();
  array_copies<uint8_t[4]>();
  packed_copies();
  std::puts("ATOMIC COPY PASS");
}
