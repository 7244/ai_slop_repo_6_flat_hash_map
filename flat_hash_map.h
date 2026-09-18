#pragma once

// Fixed-capacity, shared-memory hash map. See README.md for synchronization,
// bytewise key identity, allocator accounting, and returned-pointer contracts.
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
#include <flwb.h>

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
  static_assert(__atomic_always_lock_free(sizeof(unsigned char), nullptr));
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

  static constexpr uintptr_t allocator_block_size = flwb_t<Entry, MaxThreads, Capacity, BlockDivisor>::data_per_block;
  static constexpr uintptr_t allocator_block_group = allocator_block_size * MaxThreads;
  static constexpr uintptr_t allocator_min_slots =
    Capacity + MaxThreads + 2 * allocator_block_size * (MaxThreads - 1);
  static constexpr uintptr_t allocator_divisor =
    (allocator_min_slots - 1) / allocator_block_group > 0 ?
      (allocator_min_slots - 1) / allocator_block_group : 1;
  using storage_t = flwb_t<Entry, MaxThreads, allocator_divisor * allocator_block_group, allocator_divisor>;
  static_assert(storage_t::data_per_block == allocator_block_size);
  static_assert(storage_t::data_amount >= allocator_min_slots);
  static_assert(storage_t::data_amount < (uintptr_t)EMPTY);

  static constexpr uint64_t Magic = 0x464C42574D4150ULL;
  static constexpr uint64_t Version = 6;

  storage_t flwb;
  uint32_t bucket_heads[BucketCount];
  uint64_t bucket_versions[BucketCount];
  uint32_t writer_locks[BucketCount];
  struct alignas(storage_t) Spare{
    uintptr_t blocks_base;
    uint32_t id;
  }spares[MaxThreads];
  alignas(storage_t) uint64_t live_count;
  alignas(storage_t) uint64_t hash_seed;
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
  static void spin_pause() noexcept{
#if defined(__i386__) || defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield");
#endif
  }
  struct LockGuard{
    uint32_t& word;
    explicit LockGuard(uint32_t& w) noexcept : word(w){}
    ~LockGuard(){ unlock(word); }
    LockGuard(const LockGuard&) = delete;
    LockGuard& operator=(const LockGuard&) = delete;
  };

  struct VersionGuard{
    uint64_t& word;
    uint64_t before;
    explicit VersionGuard(uint64_t& w) noexcept : word(w), before(__atomic_load_n(&w, __ATOMIC_RELAXED)){
      __atomic_store_n(&word, before + 1, __ATOMIC_RELEASE);
    }
    ~VersionGuard(){ __atomic_store_n(&word, before + 2, __ATOMIC_RELEASE); }
    VersionGuard(const VersionGuard&) = delete;
    VersionGuard& operator=(const VersionGuard&) = delete;
  };

  uint64_t read_begin(uint32_t b) const noexcept{
    for(;;){
      uint64_t v = __atomic_load_n(&bucket_versions[b], __ATOMIC_ACQUIRE);
      if(!(v & 1)){
        return v;
      }
      spin_pause();
    }
  }
  bool read_valid(uint32_t b, uint64_t v) const noexcept{
    return __atomic_load_n(&bucket_versions[b], __ATOMIC_ACQUIRE) == v;
  }

  template <typename T>
  static constexpr bool whole_atomic_copy =
    (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8) &&
    alignof(T) >= sizeof(T) && __atomic_always_lock_free(sizeof(T), nullptr);

  template <typename T>
  static void load_shared(T& dst, const T& src) noexcept{
    if constexpr(whole_atomic_copy<T>){
      __atomic_load(&src, &dst, __ATOMIC_ACQUIRE);
    }else{
      auto* d = reinterpret_cast<unsigned char*>(&dst);
      const auto* s = reinterpret_cast<const unsigned char*>(&src);
      for(size_t i = 0; i < sizeof(T); ++i){
        d[i] = __atomic_load_n(&s[i], __ATOMIC_ACQUIRE);
      }
    }
  }
  template <typename T>
  static void store_shared(T& dst, const T& src) noexcept{
    if constexpr(whole_atomic_copy<T>){
      // Clang requires a non-const pointer for this read-only operand.
      __atomic_store(&dst, const_cast<T*>(&src), __ATOMIC_RELEASE);
    }else{
      auto* d = reinterpret_cast<unsigned char*>(&dst);
      const auto* s = reinterpret_cast<const unsigned char*>(&src);
      for(size_t i = 0; i < sizeof(T); ++i){
        __atomic_store_n(&d[i], s[i], __ATOMIC_RELEASE);
      }
    }
  }
  static bool shared_key_equal(const K& shared, const K& key) noexcept{
    K snapshot;
    load_shared(snapshot, shared);
    return values_equal(snapshot, key);
  }

  // A failed/changed walk is retried, never reported as a missing key.
  bool find_read(uint32_t b, uint64_t h, const K& key, uint64_t v, uint32_t& id) const noexcept{
    id = __atomic_load_n(&bucket_heads[b], __ATOMIC_ACQUIRE);
    for(uintptr_t steps = 0; id != EMPTY && steps < Capacity; ++steps){
      if(!read_valid(b, v)){
        return false;
      }
      const Entry& e = flwb.datas[id];
      if(__atomic_load_n(&e.cached_hash, __ATOMIC_ACQUIRE) == h && shared_key_equal(e.key, key)){
        return true;
      }
      id = __atomic_load_n(&e.next, __ATOMIC_ACQUIRE);
    }
    return id == EMPTY;
  }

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
    for(;;){
      uint64_t v = read_begin(b);
      uint32_t id;
      if(!find_read(b, h, key, v, id) || !read_valid(b, v)){
        continue;
      }
      if(id == EMPTY){
        return nullptr;
      }
      return &flwb.datas[id].value;
    }
  }
  Result lookup_copy(const K& key, V& out) const noexcept{
    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    for(;;){
      uint64_t v = read_begin(b);
      uint32_t id;
      if(!find_read(b, h, key, v, id)){
        continue;
      }
      V snapshot;
      if(id != EMPTY){
        load_shared(snapshot, flwb.datas[id].value);
      }
      if(!read_valid(b, v)){
        continue;
      }
      if(id == EMPTY){
        return Result::absent;
      }
      copy_slot(out, snapshot);
      return Result::ok;
    }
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

  void bind_writer(uintptr_t ti) noexcept{
    uintptr_t base = reinterpret_cast<uintptr_t>(&flwb.blocks);
    uintptr_t old_base = spares[ti].blocks_base;
    if(base == old_base){
      return;
    }
    // Only this actor owns these pointers. The old mapping may no longer exist.
    auto rebase = [base, old_base](uint32_t*& p){
      p = reinterpret_cast<uint32_t*>(base + (reinterpret_cast<uintptr_t>(p) - old_base));
    };
    auto& td = flwb.thread_data[ti];
    rebase(td.current_block_ptr);
    rebase(td.block_index_ptr[0]);
    rebase(td.block_index_ptr[1]);
    rebase(td.block_size_ptr);
    spares[ti].blocks_base = base;
  }

  Result allocate_entry(uintptr_t ti, uint32_t& id) noexcept{
    uint64_t count = __atomic_load_n(&live_count, __ATOMIC_RELAXED);
    for(;;){
      if(count == Capacity){
        return Result::full;
      }
      if(__atomic_compare_exchange_n(&live_count, &count, count + 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)){
        break;
      }
    }
    bind_writer(ti);
    id = flwb.consume_unsafe(ti);
    return Result::ok;
  }

  // flags match BPF_ANY (0), BPF_NOEXIST (1), BPF_EXIST (2).
  Result update(uintptr_t ti, const K& key, const V& value, uint64_t flags, bool* inserted = nullptr) noexcept{
    if(ti >= MaxThreads || flags > 2){
      return Result::invalid;
    }
    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    auto& word = writer_locks[b];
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
      Result r = allocate_entry(ti, nid);
      if(r != Result::ok){
        return r;
      }
    }else{
      nid = spares[ti].id;
    }

    Entry& ne = flwb.datas[nid];
    __atomic_store_n(&ne.cached_hash, h, __ATOMIC_RELEASE);
    store_shared(ne.key, key);
    store_shared(ne.value, value);
    __atomic_store_n(&ne.next, id == EMPTY ? bucket_heads[b] : flwb.datas[id].next, __ATOMIC_RELEASE);
    VersionGuard version_guard(bucket_versions[b]);
    if(id == EMPTY){
      __atomic_store_n(&bucket_heads[b], nid, __ATOMIC_RELEASE);
    }else{
      if(prev == EMPTY){
        __atomic_store_n(&bucket_heads[b], nid, __ATOMIC_RELEASE);
      }else{
        __atomic_store_n(&flwb.datas[prev].next, nid, __ATOMIC_RELEASE);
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
    auto& word = writer_locks[b];
    if(!try_lock(word)){
      return Result::contention;
    }
    LockGuard guard(word);
    uint32_t prev;
    uint32_t id = find_locked(b, h, key, &prev);
    if(id == EMPTY){
      return Result::absent;
    }
    bind_writer(ti);
    {
      VersionGuard version_guard(bucket_versions[b]);
      if(prev == EMPTY){
        __atomic_store_n(&bucket_heads[b], flwb.datas[id].next, __ATOMIC_RELEASE);
      }else{
        __atomic_store_n(&flwb.datas[prev].next, flwb.datas[id].next, __ATOMIC_RELEASE);
      }
    }
    flwb.produce_unsafe(ti, id);
    __atomic_fetch_sub(&live_count, 1, __ATOMIC_RELAXED);
    return Result::ok;
  }

  bool next_copy(uint32_t b, const K* previous, K& key, V& value) const noexcept{
    for(;;){
      uint64_t v = read_begin(b);
      uint32_t id = __atomic_load_n(&bucket_heads[b], __ATOMIC_ACQUIRE);
      if(previous){
        uint32_t p;
        if(!find_read(b, hash_for(*previous), *previous, v, p)){
          continue;
        }
        if(p != EMPTY){
          id = __atomic_load_n(&flwb.datas[p].next, __ATOMIC_ACQUIRE);
        }
      }
      if(id != EMPTY){
        load_shared(key, flwb.datas[id].key);
        load_shared(value, flwb.datas[id].value);
      }
      if(read_valid(b, v)){
        return id != EMPTY;
      }
    }
  }

  template <typename Fn>
  void iterate(Fn&& fn) const{
    uintptr_t budget = Capacity;
    for(uint32_t b = 0; b < BucketCount && budget; ++b){
      K previous;
      const K* previous_ptr = nullptr;
      while(budget){
        K key;
        V value;
        if(!next_copy(b, previous_ptr, key, value)){
          break;
        }
        copy_slot(previous, key);
        previous_ptr = &previous;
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
      bucket_versions[i] = 0;
      writer_locks[i] = 0;
    }
    for(uintptr_t i = 0; i < MaxThreads; ++i){
      spares[i].blocks_base = reinterpret_cast<uintptr_t>(&flwb.blocks);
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
