#pragma once

#include <cstdint>

// LRU modes evict old entries instead of returning full; access also counts hits.
enum class flat_hash_map_lru : uint8_t{
  off,
  write,
  access
};

namespace flat_hash_map_detail{

inline constexpr uint64_t hash_secret[3] = {
  0x2d358dccaa6c78a5ULL, 0x8bb84b93962eacc9ULL, 0x4b33a62ed433d4a3ULL
};

constexpr void hash_multiply(uint64_t& a, uint64_t& b) noexcept{
  __uint128_t product = (__uint128_t)a * b;
  a = (uint64_t)product;
  b = (uint64_t)(product >> 64);
}

constexpr uint64_t hash_mix64(uint64_t a, uint64_t b) noexcept{
  hash_multiply(a, b);
  return a ^ b;
}

inline constexpr uint64_t hash_seed = hash_mix64(hash_secret[2], hash_secret[1]);

template <typename Word>
Word hash_read(const unsigned char* p) noexcept{
  Word word;
  __builtin_memcpy(&word, p, sizeof(word));
  return word;
}

template <typename T>
uint64_t hash_for(const T& v) noexcept{
  uint64_t seed = hash_seed;
  const auto* p = (const unsigned char*)&v;
  uint64_t a;
  uint64_t b;
  auto remaining = sizeof(T);
  if constexpr(sizeof(T) <= 16){
    if constexpr(sizeof(T) == 12 || sizeof(T) == 13){
      // Reuse the middle word to avoid wide loads across freshly stored fields.
      seed ^= sizeof(T);
      uint64_t middle = hash_read<uint32_t>(p + 4);
      a = hash_read<uint32_t>(p) | (middle << 32);
      b = middle | ((uint64_t)hash_read<uint32_t>(p + 8) << 32);
      if constexpr(sizeof(T) == 13){
        b = (b >> 8) | ((uint64_t)p[12] << 56);
      }
    }else if constexpr(sizeof(T) >= 8){
      seed ^= sizeof(T);
      a = hash_read<uint64_t>(p);
      b = hash_read<uint64_t>(p + sizeof(T) - 8);
    }else if constexpr(sizeof(T) >= 4){
      seed ^= sizeof(T);
      a = hash_read<uint32_t>(p);
      b = hash_read<uint32_t>(p + sizeof(T) - 4);
    }else{
      a = ((uint64_t)p[0] << 45) | p[sizeof(T) - 1];
      b = p[sizeof(T) >> 1];
    }
  }else{
    if constexpr(sizeof(T) > 48){
      uint64_t see1 = seed;
      uint64_t see2 = seed;
      do{
        seed = hash_mix64(hash_read<uint64_t>(p) ^ hash_secret[0], hash_read<uint64_t>(p + 8) ^ seed);
        see1 = hash_mix64(hash_read<uint64_t>(p + 16) ^ hash_secret[1], hash_read<uint64_t>(p + 24) ^ see1);
        see2 = hash_mix64(hash_read<uint64_t>(p + 32) ^ hash_secret[2], hash_read<uint64_t>(p + 40) ^ see2);
        p += 48;
        remaining -= 48;
      }while(remaining > 48);
      seed ^= see1 ^ see2;
    }
    if(remaining > 16){
      seed = hash_mix64(hash_read<uint64_t>(p) ^ hash_secret[2], hash_read<uint64_t>(p + 8) ^ seed);
      if(remaining > 32){
        seed = hash_mix64(hash_read<uint64_t>(p + 16) ^ hash_secret[2], hash_read<uint64_t>(p + 24) ^ seed);
      }
    }
    a = hash_read<uint64_t>(p + remaining - 16) ^ remaining;
    b = hash_read<uint64_t>(p + remaining - 8);
  }
  a ^= hash_secret[1];
  b ^= seed;
  hash_multiply(a, b);
  return hash_mix64(a ^ 0xaaaaaaaaaaaaaaaaULL, b ^ hash_secret[1] ^ remaining);
}

template <typename T>
bool values_equal(const T& a, const T& b) noexcept{
  return __builtin_memcmp(&a, &b, sizeof(T)) == 0;
}

template <typename T>
void copy_slot(T& dst, const T& src) noexcept{
  __builtin_memcpy(&dst, &src, sizeof(T));
}

}
