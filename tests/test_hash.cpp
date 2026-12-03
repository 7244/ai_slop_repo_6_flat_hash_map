#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include "flat_hash_map.h"

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

template <size_t Bytes>
static void vectors(uint64_t expected){
  using Key = std::array<unsigned char, Bytes>;
  using M = flat_hash_map<Key, uint32_t, 1, 1>;
  auto key = std::make_unique<Key>();
  for(size_t i = 0; i < Bytes; ++i){
    (*key)[i] = (unsigned char)(i * 131 + 17);
  }
  M m;
  uint64_t h = M::hash_for(*key);
  // Upstream values assume little-endian word loads; big-endian hashes differ.
  if constexpr(std::endian::native == std::endian::little){
    CHECK(h == expected);
  }
  unsigned char storage[Bytes + 7];
  for(size_t offset = 0; offset < 8; ++offset){
    auto* unaligned = new (storage + offset) Key(*key);
    CHECK(M::hash_for(*unaligned) == h);
  }
  for(auto& byte : *key){
    byte ^= 0x80;
    CHECK(M::hash_for(*key) != h);
    byte ^= 0x80;
  }
  CHECK(m.template update<1>(0, *key, 42) == M::Result::ok);
  uint32_t out = 0;
  CHECK(m.lookup_copy(*key, out) == M::Result::ok && out == 42);
}

static void distribution(std::vector<uint64_t>& hashes, unsigned max_bucket){
  std::array<unsigned, 4096> buckets{};
  for(auto hash : hashes){
    ++buckets[hash % buckets.size()];
  }
  CHECK(*std::max_element(buckets.begin(), buckets.end()) < max_bucket);
  std::sort(hashes.begin(), hashes.end());
  CHECK(std::adjacent_find(hashes.begin(), hashes.end()) == hashes.end());
}

static void sequential_keys(){
  using M = flat_hash_map<uint32_t, uint32_t, 1, 1>;
  CHECK(M::hash_for(uint32_t{9}) != M::hash_for(uint32_t{1771}));
  std::vector<uint64_t> hashes;
  for(uint32_t key = 0; key < 65536; ++key){
    hashes.push_back(M::hash_for(key));
  }
  distribution(hashes, 64);
}

static void former_collisions(){
  // Each pair choice reaches the same old hash state: 4^6 colliding keys.
  static constexpr unsigned char pairs[6][4][2] = {
    {{0x2a, 0xcc}, {0x2b, 0x8d}, {0x2c, 0x4e}, {0x2d, 0x0f}},
    {{0x48, 0x34}, {0x4c, 0xc1}, {0x4d, 0x80}, {0x4e, 0x43}},
    {{0x61, 0xdc}, {0x63, 0x5e}, {0x64, 0x9f}, {0xd5, 0x57}},
    {{0x5c, 0xda}, {0x5e, 0x58}, {0x5f, 0x99}, {0xd5, 0x01}},
    {{0x00, 0x00}, {0x01, 0x41}, {0x02, 0x82}, {0x1b, 0x74}},
    {{0x3a, 0x98}, {0x3b, 0xd9}, {0x84, 0x00}, {0x85, 0x41}}
  };
  using Key = std::array<unsigned char, 12>;
  using M = flat_hash_map<Key, uint32_t, 4096, 1>;
  std::vector<Key> keys(4096);
  for(size_t i = 0; i < keys.size(); ++i){
    for(size_t pair = 0; pair < 6; ++pair){
      std::memcpy(keys[i].data() + pair * 2, pairs[pair][(i >> (pair * 2)) & 3], 2);
    }
  }
  std::vector<uint64_t> hashes;
  for(const auto& key : keys){
    hashes.push_back(M::hash_for(key));
  }
  distribution(hashes, 16);
  auto m = std::make_unique<M>();
  for(uint32_t i = 0; i < keys.size(); ++i){
    CHECK(m->update<1>(0, keys[i], i) == M::Result::ok);
  }
  for(uint32_t i = 0; i < keys.size(); ++i){
    uint32_t value;
    CHECK(m->lookup_copy(keys[i], value) == M::Result::ok && value == i);
  }
}

int main(){
  // Generated with upstream rapidhashNano_withSeed, revision
  // 1ae7842f59f25929a338e5a76e3fa350673e48e1, for seed 0 and byte[i] = i*131+17.
  vectors<1>(0x46911692db77b8aaULL);
  vectors<2>(0x2fe388953a79680eULL);
  vectors<3>(0x4681631b0268bdaeULL);
  vectors<4>(0xffd257fe10b451ddULL);
  vectors<5>(0x51c72df2e6156c92ULL);
  vectors<7>(0x9aea172b6dd14b40ULL);
  vectors<8>(0xcb63385f26fb064eULL);
  vectors<9>(0x69727c5eb48b255bULL);
  vectors<12>(0x70b853e3b525d4bdULL);
  vectors<13>(0x7cf3dc22628bc573ULL);
  vectors<15>(0x04448b895e0f96afULL);
  vectors<16>(0xddd5b9d42bf20f35ULL);
  vectors<17>(0x4d3c0b9b9c4ed98eULL);
  vectors<24>(0xfab593cd576d5b75ULL);
  vectors<31>(0xbab1ae1d477c6a63ULL);
  vectors<32>(0x7b1a19ca6d34cd0dULL);
  vectors<33>(0xfc208bc3eb0bb07eULL);
  vectors<47>(0x569020dacb7e99f3ULL);
  vectors<48>(0xf07d49050a3c34eeULL);
  vectors<49>(0xa4899997e3d92539ULL);
  vectors<63>(0xe6129a734dd267fbULL);
  vectors<64>(0xe876a73ae2e97b2fULL);
  vectors<65>(0x7f7ef7cf9121869cULL);
  vectors<95>(0xf20e95d85f47de3fULL);
  vectors<96>(0xe3fa9db0a593b126ULL);
  vectors<97>(0x55bbaabebf09cab5ULL);
  vectors<127>(0x2f5c3b3014aaff88ULL);
  vectors<128>(0xf5ef3a09add2c704ULL);
  vectors<129>(0xcecf6357d08d1bc8ULL);
  vectors<255>(0xeee79bb44d7de018ULL);
  vectors<256>(0xca42d30303216748ULL);
  vectors<257>(0x53504db14bf3cfbaULL);
  sequential_keys();
  former_collisions();
  std::puts("HASH PASS");
}
