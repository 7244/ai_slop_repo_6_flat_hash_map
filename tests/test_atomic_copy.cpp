#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "flat_hash_map.h"

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

struct alignas(8) Padded{
  uint32_t data;
};
static_assert(sizeof(Padded) == 8 && alignof(Padded) == 8);

static void padded_representations(){
  using M = flat_hash_map<Padded, Padded, 2, 1, 4, 1>;
  M m{};
  Padded a;
  Padded b;
  std::memset(&a, 0x55, sizeof(a));
  std::memset(&b, 0xaa, sizeof(b));
  a.data = b.data = 7;
  CHECK(m.update<1>(0, a, b) == M::Result::ok);
  CHECK(m.update<1>(0, b, a) == M::Result::ok);
  for(unsigned i = 0; i < 100; ++i){
    CHECK(m.update<2>(0, a, b) == M::Result::ok);
    CHECK(m.update<2>(0, b, a) == M::Result::ok);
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
  using M = flat_hash_map<T, T, 8, 1>;
  M m{};
  T key;
  T value;
  std::memset(&key, 0x55, sizeof(key));
  std::memset(&value, 0xaa, sizeof(value));
  CHECK(m.template update<1>(0, key, value) == M::Result::ok);
  CHECK(m.lookup(key));
  T out;
  CHECK(m.lookup_copy(key, out) == M::Result::ok);
  CHECK(std::memcmp(&out, &value, sizeof(out)) == 0);
  CHECK(m.template update<2>(0, key, key) == M::Result::ok);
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
  using M = flat_hash_map<uint8_t, Packed, 8, 1>;
  static_assert(offsetof(M::Entry, value) % alignof(uint32_t) != 0);
  M m{};
  CHECK(m.update<1>(0, 1, {0x12345678}) == M::Result::ok);
  for(uint32_t i = 0; i < 100; ++i){
    CHECK(m.update<2>(0, 1, {i}) == M::Result::ok);
    Packed out;
    CHECK(m.lookup_copy(1, out) == M::Result::ok);
    CHECK(out.data == i);
  }
}

int main(){
  padded_representations();
  array_copies<uint32_t[1]>();
  array_copies<uint8_t[3]>();
  array_copies<uint8_t[4]>();
  packed_copies();
  std::puts("ATOMIC COPY PASS");
}
