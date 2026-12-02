#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include "flat_hash_map.h"

#define CHECK(c) do{ if(!(c)){ std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } }while(0)

static constexpr uint64_t Seeds[] = {0, 31, UINT64_MAX};

template <size_t Bytes>
static void vectors(const std::array<uint64_t, 3>& expected){
  using Key = std::array<unsigned char, Bytes>;
  using M = flat_hash_map<Key, uint32_t, 1, 1>;
  auto key = std::make_unique<Key>();
  for(size_t i = 0; i < Bytes; ++i){
    (*key)[i] = (unsigned char)(i * 131 + 17);
  }
  M m;
  CHECK(m.hash_for(*key) == expected[0]);
  CHECK(M::hash_value(*key) == expected[0]);
  for(size_t s = 0; s < expected.size(); ++s){
    CHECK(M::hash_value(*key, Seeds[s]) == expected[s]);
    unsigned char storage[Bytes + 7];
    for(size_t offset = 0; offset < 8; ++offset){
      auto* unaligned = new (storage + offset) Key(*key);
      CHECK(M::hash_value(*unaligned, Seeds[s]) == expected[s]);
    }
    for(auto& byte : *key){
      byte ^= 0x80;
      CHECK(M::hash_value(*key, Seeds[s]) != expected[s]);
      byte ^= 0x80;
    }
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
  for(auto seed : Seeds){
    CHECK(M::hash_value(uint32_t{9}, seed) != M::hash_value(uint32_t{1771}, seed));
    std::vector<uint64_t> hashes;
    for(uint32_t key = 0; key < 65536; ++key){
      hashes.push_back(M::hash_value(key, seed));
    }
    distribution(hashes, 64);
  }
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
  for(auto seed : Seeds){
    std::vector<uint64_t> hashes;
    for(const auto& key : keys){
      hashes.push_back(M::hash_value(key, seed));
    }
    distribution(hashes, 16);
  }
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
  // 1ae7842f59f25929a338e5a76e3fa350673e48e1, for Seeds and byte[i] = i*131+17.
  vectors<1>({0x46911692db77b8aaULL, 0xf8541f7d99ffa0a3ULL, 0x255dd6d3c9690828ULL});
  vectors<2>({0x2fe388953a79680eULL, 0xf33c6decada4fa05ULL, 0x149792d90c0364feULL});
  vectors<3>({0x4681631b0268bdaeULL, 0x13d6ec29d39fa87aULL, 0x69187b975052ebe9ULL});
  vectors<4>({0xffd257fe10b451ddULL, 0x02bd1e28cca3a907ULL, 0x551ec1d8718942b8ULL});
  vectors<5>({0x51c72df2e6156c92ULL, 0xbabf83e5342e72b0ULL, 0x6ef0df7e8db46521ULL});
  vectors<7>({0x9aea172b6dd14b40ULL, 0xeca188046ccd8390ULL, 0x738bbe54d0fe187eULL});
  vectors<8>({0xcb63385f26fb064eULL, 0xd5d363f6e49b9388ULL, 0x4b10259d251648fbULL});
  vectors<9>({0x69727c5eb48b255bULL, 0x335b241493134365ULL, 0xe47b0a69833d8deeULL});
  vectors<12>({0x70b853e3b525d4bdULL, 0x1cf391d9526424daULL, 0x530220fb666d6cdaULL});
  vectors<13>({0x7cf3dc22628bc573ULL, 0x38e29ce5a351d2bbULL, 0xcbb2bb2e39ca254bULL});
  vectors<15>({0x04448b895e0f96afULL, 0x47382f9f3888e38eULL, 0x5a4a3ddc4f601525ULL});
  vectors<16>({0xddd5b9d42bf20f35ULL, 0x0044ba50606429a4ULL, 0x2ee28f09d70112d5ULL});
  vectors<17>({0x4d3c0b9b9c4ed98eULL, 0x7a06f2c3f8f3937fULL, 0x57d932e5794929e6ULL});
  vectors<24>({0xfab593cd576d5b75ULL, 0x04dc076cf024df09ULL, 0x9f320090ef5b631bULL});
  vectors<31>({0xbab1ae1d477c6a63ULL, 0xc0029832a7246972ULL, 0x94077ea8ef18d080ULL});
  vectors<32>({0x7b1a19ca6d34cd0dULL, 0x4cf221cda52696ecULL, 0xbeed935f8f602503ULL});
  vectors<33>({0xfc208bc3eb0bb07eULL, 0xadb9b2fd66ef3445ULL, 0x194c1c232abe20cbULL});
  vectors<47>({0x569020dacb7e99f3ULL, 0xb0cefb7608a80ec3ULL, 0x78d2c8e904ca4c2bULL});
  vectors<48>({0xf07d49050a3c34eeULL, 0x6439a6ff7c1710d1ULL, 0x79bde7e322cf5c40ULL});
  vectors<49>({0xa4899997e3d92539ULL, 0xcf8c6bf21f47e7dcULL, 0x5dcf04d613a25008ULL});
  vectors<63>({0xe6129a734dd267fbULL, 0x17ebf4f2fe89517fULL, 0xa882bd5f284d40b6ULL});
  vectors<64>({0xe876a73ae2e97b2fULL, 0x7647ff46afb0e203ULL, 0xb0840db956df2ceeULL});
  vectors<65>({0x7f7ef7cf9121869cULL, 0x41a3f29a655c3f8cULL, 0x5bec89b3ffc86a9fULL});
  vectors<95>({0xf20e95d85f47de3fULL, 0x5432c29629ca992dULL, 0x7bdd282629bba108ULL});
  vectors<96>({0xe3fa9db0a593b126ULL, 0x485c74a98bc1c287ULL, 0xa7e6c3c994857993ULL});
  vectors<97>({0x55bbaabebf09cab5ULL, 0x472ced1fe7b3b5b1ULL, 0x17c605f65e924ee0ULL});
  vectors<127>({0x2f5c3b3014aaff88ULL, 0xbe74ba6a743c6abdULL, 0xa5099f3e03ce4430ULL});
  vectors<128>({0xf5ef3a09add2c704ULL, 0xc859cd2bef93460eULL, 0x4bc618520031a0d2ULL});
  vectors<129>({0xcecf6357d08d1bc8ULL, 0x9f962a109de03b4aULL, 0xbe0e9498a2e19172ULL});
  vectors<255>({0xeee79bb44d7de018ULL, 0xcd81a90856b60dcbULL, 0xb7c59f59710a64ebULL});
  vectors<256>({0xca42d30303216748ULL, 0x9cbe7ce31057e85dULL, 0x9d1d0adafd63ea12ULL});
  vectors<257>({0x53504db14bf3cfbaULL, 0x1fdd5c1a7c4ad490ULL, 0x0467341ddc52037dULL});
  sequential_keys();
  former_collisions();
  std::puts("HASH PASS");
}
