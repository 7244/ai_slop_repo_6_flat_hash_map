#pragma once

// Fixed-capacity, shared-memory hash map. See README.md for synchronization,
// bytewise key identity, allocator accounting, and returned-pointer contracts.
#include <flwb.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>

#ifndef FLWB_OFFSET_CACHE
#error "flat_hash_map requires flwb.h with offset-based thread caches (FLWB_OFFSET_CACHE)."
#endif

template<
  typename K,
  typename V,
  uintptr_t BucketCount,
  uintptr_t LockCount,
  uintptr_t Capacity,
  uintptr_t MaxThreads,
  uintptr_t BlockDivisor = 4
>
struct flat_hash_map{
  static_assert(!std::is_volatile_v<K> && !std::is_const_v<K>);
  static_assert(!std::is_volatile_v<V> && !std::is_const_v<V>);
  static_assert(std::is_trivially_copyable_v<K>);
  static_assert(std::is_trivially_copyable_v<V>);
  static_assert(BucketCount > 0 && BucketCount <= UINT32_MAX);
  static_assert(LockCount > 0 && LockCount <= BucketCount);
  static_assert(Capacity > 0);
  static_assert(MaxThreads > 0);
  static_assert(BlockDivisor > 0);
  static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr));
  static_assert(__atomic_always_lock_free(sizeof(uint64_t), nullptr));

  static constexpr uint32_t EMPTY = UINT32_MAX;
  static constexpr uintptr_t max_entries = Capacity;

  enum class Result : uint8_t{
    ok,
    exists,
    absent,
    full,
    contention,
    invalid
  };

  struct Entry{
    uint64_t cached_hash;
    K key;
    V value;
    uint32_t next;
  };

  using storage_t = flwb_t<Entry, MaxThreads, Capacity, BlockDivisor>;
  static_assert(storage_t::data_amount < (uintptr_t)EMPTY);

  static constexpr uint64_t Magic = 0x464C42574D4150ULL;
  static constexpr uint64_t Version = 2;

  storage_t flwb;
  uint32_t bucket_heads[BucketCount];
  mutable uint32_t writer_locks[LockCount];
  alignas(storage_t::cache_line) uint32_t pool_lock;
  uint32_t recycled_head;
  struct alignas(storage_t::cache_line) Spare{
    uint32_t id;
  }spares[MaxThreads];
  uint64_t live_count;
  uint64_t hash_seed;
  uint64_t magic;
  uint64_t version;

  static constexpr uint64_t hash_mix64(uint64_t h, uint64_t v) noexcept{
    return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
  }
  template <typename T>
  static uint64_t hash_value(const T& v) noexcept{
    const auto* p = (const unsigned char*)&v;
    uint64_t h = 0xf764ULL;
    for(size_t i = 0; i < sizeof(T); ++i){
      h = hash_mix64(h, p[i]);
    }
    return h;
  }
  template <typename T>
  static bool values_equal(const T& a, const T& b) noexcept{
    return std::memcmp(&a, &b, sizeof(T)) == 0;
  }
  uint64_t hash_for(const K& key) const noexcept{
    uint64_t h = hash_mix64(hash_value(key), hash_seed);
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31;
    return h;
  }
  static constexpr uint32_t bucket_of(uint64_t h) noexcept{
    return (uint32_t)(h % (uint64_t)BucketCount);
  }

  static bool try_lock(uint32_t& word) noexcept{
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&word, &expected, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
  }
  static void unlock(uint32_t& word) noexcept{
    __atomic_store_n(&word, 0, __ATOMIC_RELEASE);
  }
  static void lock(uint32_t& word) noexcept{
    while(!try_lock(word)){
      while(__atomic_load_n(&word, __ATOMIC_RELAXED)){
#if defined(__i386__) || defined(__x86_64__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ volatile("yield");
#endif
      }
    }
  }
  struct LockGuard{
    uint32_t& word;
    explicit LockGuard(uint32_t& w) noexcept : word(w){}
    ~LockGuard(){ unlock(word); }
    LockGuard(const LockGuard&) = delete;
    LockGuard& operator=(const LockGuard&) = delete;
  };

  uint32_t find_locked(uint32_t b, uint64_t h, const K& key, uint32_t* prev_out = nullptr) const noexcept{
    uint32_t prev = EMPTY;
    uint32_t id = bucket_heads[b];
    while(id != EMPTY){
      const Entry& e = flwb.datas[id];
      if(e.cached_hash == h && values_equal(e.key, key)){
        break;
      }
      prev = id;
      id = e.next;
    }
    if(prev_out){
      *prev_out = prev;
    }
    return id;
  }
  template <typename T>
  static void copy_slot(T& dst, const T& src) noexcept{
    __builtin_memcpy(&dst, &src, sizeof(T));
  }

  V* lookup(const K& key) noexcept{
    return const_cast<V*>(static_cast<const flat_hash_map&>(*this).lookup(key));
  }
  const V* lookup(const K& key) const noexcept{
    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    auto& word = writer_locks[b % LockCount];
    lock(word);
    LockGuard guard(word);
    uint32_t id = find_locked(b, h, key);
    if(id == EMPTY){
      return nullptr;
    }
    return &flwb.datas[id].value;
  }
  Result lookup_copy(const K& key, V& out) const noexcept{
    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    auto& word = writer_locks[b % LockCount];
    lock(word);
    LockGuard guard(word);
    uint32_t id = find_locked(b, h, key);
    if(id == EMPTY){
      return Result::absent;
    }
    copy_slot(out, flwb.datas[id].value);
    return Result::ok;
  }

  Result insert(uintptr_t ti, const K& key, const V& value) noexcept{
    return update(ti, key, value, 1);
  }
  Result replace(uintptr_t ti, const K& key, const V& value) noexcept{
    return update(ti, key, value, 2);
  }
  Result upsert(uintptr_t ti, const K& key, const V& value, bool* inserted = nullptr) noexcept{
    return update(ti, key, value, 0, inserted);
  }

  // flags match BPF_ANY (0), BPF_NOEXIST (1), BPF_EXIST (2).
  Result update(uintptr_t ti, const K& key, const V& value, uint64_t flags, bool* inserted = nullptr) noexcept{
    if(ti >= MaxThreads || flags > 2){
      return Result::invalid;
    }
    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    auto& word = writer_locks[b % LockCount];
    if(!try_lock(word)){
      return Result::contention;
    }
    LockGuard guard(word);
    uint32_t prev;
    uint32_t id = find_locked(b, h, key, &prev);
    if(id != EMPTY && flags == 1){
      return Result::exists;
    }
    if(id == EMPTY && flags == 2){
      return Result::absent;
    }

    uint32_t nid;
    if(id == EMPTY){
      if(!try_lock(pool_lock)){
        return Result::contention;
      }
      LockGuard pool_guard(pool_lock);
      if(__atomic_load_n(&live_count, __ATOMIC_RELAXED) == Capacity){
        return Result::full;
      }
      if(recycled_head != EMPTY){
        nid = recycled_head;
        recycled_head = flwb.datas[nid].next;
      }else{
        // Pool lock + reserved capacity guarantee an available flwb block.
        nid = flwb.consume_unsafe(ti);
      }
      __atomic_fetch_add(&live_count, 1, __ATOMIC_RELAXED);
    }else{
      nid = spares[ti].id;
    }

    Entry& ne = flwb.datas[nid];
    ne.cached_hash = h;
    copy_slot(ne.key, key);
    copy_slot(ne.value, value);
    if(id == EMPTY){
      ne.next = bucket_heads[b];
      bucket_heads[b] = nid;
    }else{
      ne.next = flwb.datas[id].next;
      if(prev == EMPTY){
        bucket_heads[b] = nid;
      }else{
        flwb.datas[prev].next = nid;
      }
      spares[ti].id = id;
    }
    if(inserted){
      *inserted = id == EMPTY;
    }
    return Result::ok;
  }

  Result erase(uintptr_t ti, const K& key) noexcept{
    if(ti >= MaxThreads){
      return Result::invalid;
    }
    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    auto& word = writer_locks[b % LockCount];
    if(!try_lock(word)){
      return Result::contention;
    }
    LockGuard guard(word);
    uint32_t prev;
    uint32_t id = find_locked(b, h, key, &prev);
    if(id == EMPTY){
      return Result::absent;
    }
    if(!try_lock(pool_lock)){
      return Result::contention;
    }
    LockGuard pool_guard(pool_lock);
    if(prev == EMPTY){
      bucket_heads[b] = flwb.datas[id].next;
    }else{
      flwb.datas[prev].next = flwb.datas[id].next;
    }
    flwb.datas[id].next = recycled_head;
    recycled_head = id;
    __atomic_fetch_sub(&live_count, 1, __ATOMIC_RELAXED);
    return Result::ok;
  }

  template <typename Fn>
  void iterate(Fn&& fn) const{
    uintptr_t budget = Capacity;
    for(uint32_t b = 0; b < BucketCount && budget; ++b){
      K previous;
      bool has_previous = false;
      while(budget){
        K key;
        V value;
        {
          auto& word = writer_locks[b % LockCount];
          lock(word);
          LockGuard guard(word);
          uint32_t id = bucket_heads[b];
          if(has_previous){
            uint32_t p = find_locked(b, hash_for(previous), previous);
            if(p != EMPTY){
              id = flwb.datas[p].next;
            }
          }
          if(id == EMPTY){
            break;
          }
          copy_slot(key, flwb.datas[id].key);
          copy_slot(value, flwb.datas[id].value);
        }
        copy_slot(previous, key);
        has_previous = true;
        --budget;
        fn(static_cast<const K&>(key), value);
      }
    }
  }

  uint64_t size() const noexcept{
    return __atomic_load_n(&live_count, __ATOMIC_RELAXED);
  }
  static constexpr uintptr_t slot_capacity() noexcept{
    return storage_t::data_amount;
  }
  // Compatibility with v1 callers: recycling is now immediate and lossless.
  static constexpr uint64_t lost() noexcept{ return 0; }
  static constexpr uintptr_t reclaim(uintptr_t) noexcept{ return 0; }

  static constexpr int error_number(Result r) noexcept{
    switch(r){
      case Result::ok: return 0;
      case Result::exists: return EEXIST;
      case Result::absent: return ENOENT;
      case Result::full: return E2BIG;
      case Result::contention: return EAGAIN;
      case Result::invalid: return EINVAL;
    }
    return EINVAL;
  }

  void init_creator(uint64_t seed) noexcept{
    new (&flwb) storage_t();
    for(uintptr_t i = 0; i < BucketCount; ++i){
      bucket_heads[i] = EMPTY;
    }
    for(uintptr_t i = 0; i < LockCount; ++i){
      writer_locks[i] = 0;
    }
    pool_lock = 0;
    recycled_head = EMPTY;
    for(uintptr_t i = 0; i < MaxThreads; ++i){
      spares[i].id = flwb.consume_unsafe(i);
    }
    live_count = 0;
    hash_seed = seed;
    version = Version;
    __atomic_store_n(&magic, Magic, __ATOMIC_RELEASE);
  }
  bool is_initialized() const noexcept{
    if(__atomic_load_n(&magic, __ATOMIC_ACQUIRE) != Magic){
      return false;
    }
    return version == Version;
  }
};
