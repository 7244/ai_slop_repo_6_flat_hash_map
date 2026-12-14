#pragma once

#include <bit>
#include <cstdint>
#include <type_traits>
#include <flwb.h>

// LRU modes evict old entries instead of returning full; access also counts hits.
enum class flat_hash_map_lru : uint8_t{
  off,
  write,
  access
};

template<
  typename K,
  typename V,
  uintptr_t Capacity,
  uintptr_t MaxThreads,
  uintptr_t BlockDivisor = 4,
  uintptr_t BucketCount = std::bit_ceil(Capacity),
  flat_hash_map_lru Lru = flat_hash_map_lru::off
>
struct flat_hash_map{
  static_assert(std::is_trivially_copyable_v<K>);
  static_assert(std::is_trivially_copyable_v<V>);
  static_assert(BucketCount > 0 && BucketCount <= UINT32_MAX);
  static_assert(Capacity > 0);

  static constexpr uint32_t EMPTY = UINT32_MAX;
  static constexpr bool lru_enabled = Lru != flat_hash_map_lru::off;

  enum class Result : uint8_t{
    ok,
    exists,
    absent,
    full,
    contention
  };

  // Optional report written by update on every result. `evicted` counts entries
  // this call removed to make room; it is always zero without LRU.
  struct UpdateInfo{
    bool inserted;
    uint32_t evicted;
  };

  struct Entry{
    uint64_t cached_hash;
    K key;
    V value;
    uint32_t next;
  };

  using storage_t = flwb_t<Entry, MaxThreads, Capacity + MaxThreads,
    flwb_settings_t{.block_total_divisor = BlockDivisor, .implement_safe_consume = true, .implement_rotate = true}>;

  storage_t flwb;
  struct Bucket{
    uint32_t head = EMPTY;
    uint32_t sequence = 0;
  }buckets[BucketCount];
  uint32_t locks[BucketCount] = {};
  struct LruOff{};
  struct LruActor{
    uint32_t reserved = EMPTY;
    uint32_t hand = 0;
    uint32_t pending = 0;
  };
  struct alignas(storage_t) Spare : std::conditional_t<lru_enabled, LruActor, LruOff>{
    uint32_t id;
  }spares[MaxThreads];

  // LRU stamps are 31-bit clock ticks kept apart from entries, so a sweep reads
  // 16 per cache line; DEAD marks IDs that are not linked.
  static constexpr uint32_t DEAD = UINT32_MAX;
  static constexpr uint32_t tick_mask = 0x7fffffff;
  static constexpr uintptr_t lru_round = MaxThreads * storage_t::data_per_block;
  static constexpr uintptr_t lru_interval = Capacity >= 256 ? std::bit_floor(Capacity / 128) : 1;
  static constexpr uintptr_t lru_flush =
    lru_interval / MaxThreads == 0 ? 1 : lru_interval / MaxThreads > 64 ? 64 : lru_interval / MaxThreads;
  static_assert(lru_flush <= lru_interval, "a flush advances the clock by at most one tick");
  // Ages are only meaningful below half the tick range; past it a stamp wraps
  // around and reads as fresh. Each tick re-ages a few slots so that a full pass
  // takes at most 2^26 ticks, and caps their age at 2^29: no live stamp ever gets
  // older than 2^29 + 2 * 2^26 ticks (two passes when the clock word wraps).
  static constexpr uint32_t lru_max_age = (tick_mask >> 2) + 1;
  static constexpr uintptr_t lru_clamp_per_tick = (storage_t::data_amount >> 26) + 1;
  static_assert(lru_max_age + 2 * (uint64_t(1) << 26) < tick_mask / 2);
  static constexpr uint32_t lru_bins = 1024;
  static constexpr uintptr_t lru_samples = [] {
    uintptr_t s = 32 * Capacity / lru_round;
    s = s < 1024 ? 1024 : s;
    return s < storage_t::data_amount ? s : storage_t::data_amount;
  }();
  struct LruState{
    alignas(storage_t) uint32_t clock = 0;
    alignas(storage_t) uint64_t inserts = 0;
    alignas(storage_t) uint32_t threshold = DEAD;
    uint32_t threshold_tick = DEAD;
    alignas(storage_t) uint32_t stamps[storage_t::data_amount];
  };
  [[no_unique_address]] mutable std::conditional_t<lru_enabled, LruState, LruOff> lru;

  static constexpr uint64_t hash_secret[3] = {
    0x2d358dccaa6c78a5ULL, 0x8bb84b93962eacc9ULL, 0x4b33a62ed433d4a3ULL
  };
  static constexpr void hash_multiply(uint64_t& a, uint64_t& b) noexcept{
    __uint128_t product = (__uint128_t)a * b;
    a = (uint64_t)product;
    b = (uint64_t)(product >> 64);
  }
  static constexpr uint64_t hash_mix64(uint64_t a, uint64_t b) noexcept{
    hash_multiply(a, b);
    return a ^ b;
  }
  static constexpr uint64_t hash_seed = hash_mix64(hash_secret[2], hash_secret[1]);
  template <typename Word>
  static Word hash_read(const unsigned char* p) noexcept{
    Word word;
    __builtin_memcpy(&word, p, sizeof(word));
    return word;
  }
  template <typename T>
  static uint64_t hash_for(const T& v) noexcept{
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
  static bool values_equal(const T& a, const T& b) noexcept{
    return __builtin_memcmp(&a, &b, sizeof(T)) == 0;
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

  bool read_valid(uint32_t b, uint64_t sequence) const noexcept{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&buckets[b].sequence, __ATOMIC_RELAXED) == sequence;
  }

  // A failed/changed walk is retried, never reported as a missing key.
  bool find_read(uint32_t b, uint64_t h, const K& key, uint64_t sequence, uint32_t& id) const noexcept{
    id = __atomic_load_n(&buckets[b].head, __ATOMIC_ACQUIRE);
    while(id != EMPTY){
      if(!read_valid(b, sequence)){
        return false;
      }
      const Entry& e = flwb.datas[id];
      if(__atomic_load_n(&e.cached_hash, __ATOMIC_ACQUIRE) == h && values_equal(e.key, key)){
        return true;
      }
      id = __atomic_load_n(&e.next, __ATOMIC_ACQUIRE);
    }
    return true;
  }

  uint32_t* find_locked(uint32_t b, uint64_t h, const K& key) noexcept{
    uint32_t* link = &buckets[b].head;
    while(*link != EMPTY){
      Entry& e = flwb.datas[*link];
      if(e.cached_hash == h && values_equal(e.key, key)){
        break;
      }
      link = &e.next;
    }
    return link;
  }
  template <typename T>
  static void copy_slot(T& dst, const T& src) noexcept{
    __builtin_memcpy(&dst, &src, sizeof(T));
  }

  // One shared link store, then one counter increment; the caller unlocks.
  void unlink_locked(uint32_t b, uint32_t* link, uint32_t id) noexcept{
    __atomic_store_n(link, flwb.datas[id].next, __ATOMIC_RELEASE);
    __atomic_store_n(&buckets[b].sequence, __atomic_load_n(&buckets[b].sequence, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
  }

  uint32_t lru_now() const noexcept{
    return __atomic_load_n(&lru.clock, __ATOMIC_RELAXED) & tick_mask;
  }
  // Ticks are circular: `a` is at or before `b` when b - a is under half the range.
  static bool lru_not_after(uint32_t a, uint32_t b) noexcept{
    return ((b - a) & tick_mask) <= tick_mask / 2;
  }
  // A stamp newer than this thread's clock reading is fresh, not ancient.
  static uint32_t lru_age(uint32_t now, uint32_t stamp) noexcept{
    return lru_not_after(stamp, now) ? (now - stamp) & tick_mask : 0;
  }
  // Eviction compares stamps with an absolute tick, so an evictor holding a stale
  // clock reading can never mistake fresh entries for old ones.
  static bool lru_old(uint32_t stamp, uint32_t threshold) noexcept{
    return stamp != DEAD && lru_not_after(stamp, threshold);
  }
  // Stamps a newly linked entry with the current tick, or marks an unlinked one DEAD.
  void lru_mark(uint32_t id, bool live) noexcept{
    if constexpr(lru_enabled){
      __atomic_store_n(&lru.stamps[id], live ? lru_now() : DEAD, __ATOMIC_RELAXED);
    }
  }
  // Moves a live stamp forward at most once per tick; the CAS stops a reader with a
  // stale clock from moving it back. Touching a recycled slot is harmless.
  void lru_touch(uint32_t id) const noexcept{
    if constexpr(Lru == flat_hash_map_lru::access){
      uint32_t now = lru_now();
      uint32_t stamp = __atomic_load_n(&lru.stamps[id], __ATOMIC_RELAXED);
      if(stamp != DEAD && stamp != now && lru_not_after(stamp, now)){
        __atomic_compare_exchange_n(&lru.stamps[id], &stamp, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
      }
    }
  }
  // Pulls a stamp older than lru_max_age forward to exactly that age. A stamp that
  // reads as newer than `now` is fresh and left alone; the CAS only moves a live
  // stamp forward and fails if the slot was marked DEAD or restamped meanwhile.
  void lru_clamp(uint32_t id, uint32_t now) noexcept{
    uint32_t stamp = __atomic_load_n(&lru.stamps[id], __ATOMIC_RELAXED);
    if(stamp != DEAD && lru_age(now, stamp) > lru_max_age){
      __atomic_compare_exchange_n(&lru.stamps[id], &stamp, (now - lru_max_age) & tick_mask, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
  }
  // The clock advances once per lru_interval inserts; actors batch their counts.
  // The actor that advances it re-ages that tick's share of slots.
  void lru_count_insert(uintptr_t ti) noexcept{
    auto& actor = spares[ti];
    if(++actor.pending != lru_flush){
      return;
    }
    actor.pending = 0;
    uint64_t old = __atomic_fetch_add(&lru.inserts, lru_flush, __ATOMIC_RELAXED);
    if((old + lru_flush) / lru_interval == old / lru_interval){
      return;
    }
    uint32_t clock = __atomic_add_fetch(&lru.clock, 1, __ATOMIC_RELAXED);
    uint64_t first = (uint64_t)clock * lru_clamp_per_tick;
    for(uintptr_t i = 0; i < lru_clamp_per_tick; ++i){
      lru_clamp((uint32_t)((first + i) % storage_t::data_amount), clock & tick_mask);
    }
  }
  // From a strided sample of stamps, picks the tick at or before which lie about
  // the oldest two eviction rounds of live entries (at most a quarter of them).
  uint32_t lru_sample_threshold(uint32_t now) const noexcept{
    constexpr uintptr_t stride = storage_t::data_amount / lru_samples;
    uint32_t hist[lru_bins] = {};
    uint64_t live = 0;
    for(uintptr_t i = now % stride; i < storage_t::data_amount; i += stride){
      uint32_t stamp = __atomic_load_n(&lru.stamps[i], __ATOMIC_RELAXED);
      if(stamp == DEAD){
        continue;
      }
      uint32_t age = lru_age(now, stamp);
      ++hist[age < lru_bins ? age : lru_bins - 1];
      ++live;
    }
    uint64_t need = live * 2 * lru_round / Capacity;
    need = need < live / 4 ? need : live / 4;
    need = need ? need : 1;
    uint32_t age = lru_bins - 1;
    uint64_t covered = hist[age];
    while(covered < need && age){
      covered += hist[--age];
    }
    return (now - age) & tick_mask;
  }
  // Recomputed by at most one evictor per tick; others reuse the last result.
  uint32_t lru_threshold(uint32_t now) noexcept{
    uint32_t tick = __atomic_load_n(&lru.threshold_tick, __ATOMIC_RELAXED);
    if(tick != now && __atomic_compare_exchange_n(&lru.threshold_tick, &tick, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)){
      uint32_t threshold = lru_sample_threshold(now);
      __atomic_store_n(&lru.threshold, threshold, __ATOMIC_RELAXED);
      return threshold;
    }
    uint32_t threshold = __atomic_load_n(&lru.threshold, __ATOMIC_RELAXED);
    return threshold != DEAD ? threshold : lru_sample_threshold(now);
  }
  // Removes `id` only if it is still linked in its bucket and still old enough.
  bool lru_try_evict(uintptr_t ti, uint32_t id, uint32_t threshold) noexcept{
    uint32_t b = bucket_of(__atomic_load_n(&flwb.datas[id].cached_hash, __ATOMIC_RELAXED));
    auto& word = locks[b];
    if(!try_lock(word)){
      return false;
    }
    uint32_t* link = &buckets[b].head;
    while(*link != id && *link != EMPTY){
      link = &flwb.datas[*link].next;
    }
    uint32_t stamp = __atomic_load_n(&lru.stamps[id], __ATOMIC_RELAXED);
    if(*link != id || !lru_old(stamp, threshold)){
      unlock(word);
      return false;
    }
    unlink_locked(b, link, id);
    unlock(word);
    lru_mark(id, false);
    flwb.produce(ti, id);
    return true;
  }
  // Evicts from this actor's sweep position until its own consume succeeds, about
  // one flwb block. Actors may evict at once; each victim is taken under its lock.
  template <bool Count>
  bool lru_evict(uintptr_t ti, [[maybe_unused]] uint32_t& evicted) noexcept{
    auto& actor = spares[ti];
    uint32_t threshold = lru_threshold(lru_now());
    uint32_t laps = 0;
    for(uintptr_t victims = 0;; ++victims){
      uint32_t nid = flwb.consume(ti);
      if(nid != storage_t::invalid){
        actor.reserved = nid;
        return true;
      }
      if(victims == 2 * storage_t::data_per_block){
        return false;
      }
      for(uintptr_t scanned = 1;; ++scanned){
        uint32_t id = actor.hand;
        actor.hand = id + 1 == storage_t::data_amount ? 0 : id + 1;
        if(lru_old(__atomic_load_n(&lru.stamps[id], __ATOMIC_RELAXED), threshold) && lru_try_evict(ti, id, threshold)){
          if constexpr(Count){
            ++evicted;
          }
          break;
        }
        // A lap without a victim: adopt a later shared threshold if time has moved,
        // else halve the threshold's age against a fresh clock reading.
        if(scanned % storage_t::data_amount == 0){
          uint32_t now = lru_now();
          uint32_t shared = lru_threshold(now);
          if(++laps == 32 || (threshold == now && lru_not_after(shared, threshold))){
            return false;
          }
          threshold = lru_not_after(shared, threshold) ? (now - lru_age(now, threshold) / 2) & tick_mask : shared;
        }
      }
    }
  }

  V* lookup(const K& key) noexcept{
    return const_cast<V*>(static_cast<const flat_hash_map&>(*this).lookup(key));
  }
  const V* lookup(const K& key) const noexcept{
    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    for(;;){
      uint64_t sequence = __atomic_load_n(&buckets[b].sequence, __ATOMIC_ACQUIRE);
      uint32_t id;
      if(!find_read(b, h, key, sequence, id) || !read_valid(b, sequence)){
        continue;
      }
      if(id == EMPTY){
        return nullptr;
      }
      lru_touch(id);
      return &flwb.datas[id].value;
    }
  }
  Result lookup_copy(const K& key, V& out) const noexcept{
    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    for(;;){
      uint64_t sequence = __atomic_load_n(&buckets[b].sequence, __ATOMIC_ACQUIRE);
      uint32_t id;
      if(!find_read(b, h, key, sequence, id)){
        continue;
      }
      if(id != EMPTY){
        copy_slot(out, flwb.datas[id].value);
      }
      if(!read_valid(b, sequence)){
        continue;
      }
      if(id == EMPTY){
        return Result::absent;
      }
      lru_touch(id);
      return Result::ok;
    }
  }

  template <uint64_t Flags, typename Info = decltype(nullptr)>
  Result update(uintptr_t ti, const K& key, const V& value, [[maybe_unused]] Info info = nullptr) noexcept{
    static_assert(Flags <= 2, "flags must be BPF_ANY (0), BPF_NOEXIST (1) or BPF_EXIST (2)");
    static_assert(std::is_same_v<Info, decltype(nullptr)> || std::is_same_v<Info, UpdateInfo*>,
      "info must be UpdateInfo* or nullptr");
    constexpr bool has_info = !std::is_same_v<Info, decltype(nullptr)>;

    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    auto& word = locks[b];
    uint32_t evicted = 0;
    auto report = [&](Result result, bool inserted) noexcept{
      if constexpr(has_info){
        *info = UpdateInfo{inserted, evicted};
      }
      return result;
    };
  [[maybe_unused]] retry:  // at most once, after an eviction that left a reserved ID
    if(!try_lock(word)){
      return report(Result::contention, false);
    }
    uint32_t* link = find_locked(b, h, key);
    uint32_t id = *link;
    if(id != EMPTY && Flags == 1){
      unlock(word);
      return report(Result::exists, false);
    }
    if(id == EMPTY && Flags == 2){
      unlock(word);
      return report(Result::absent, false);
    }

    uint32_t nid;
    uint32_t next = EMPTY;
    if(id == EMPTY){
      if constexpr(lru_enabled){
        nid = spares[ti].reserved;
        spares[ti].reserved = EMPTY;
      }
      if(!lru_enabled || nid == EMPTY){
        nid = flwb.consume(ti);
      }
      if(nid == storage_t::invalid){
        unlock(word);
        if constexpr(lru_enabled){
          if(lru_evict<has_info>(ti, evicted)){
            goto retry;
          }
          return report(Result::contention, false);
        }
        return report(Result::full, false);
      }
    }else{
      nid = spares[ti].id;
      next = flwb.datas[id].next;
    }

    Entry& ne = flwb.datas[nid];
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&ne.cached_hash, h, __ATOMIC_RELAXED);
    copy_slot(ne.key, key);
    copy_slot(ne.value, value);
    __atomic_store_n(&ne.next, next, __ATOMIC_RELAXED);
    lru_mark(nid, true);
    __atomic_store_n(link, nid, __ATOMIC_RELEASE);
    __atomic_store_n(&buckets[b].sequence, __atomic_load_n(&buckets[b].sequence, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
    unlock(word);
    if(id != EMPTY){
      lru_mark(id, false);
      spares[ti].id = flwb.rotate(ti, id);
    }else if constexpr(lru_enabled){
      lru_count_insert(ti);
    }
    return report(Result::ok, id == EMPTY);
  }

  Result erase(uintptr_t ti, const K& key) noexcept{
    uint64_t h = hash_for(key);
    uint32_t b = bucket_of(h);
    auto& word = locks[b];
    if(!try_lock(word)){
      return Result::contention;
    }
    uint32_t* link = find_locked(b, h, key);
    uint32_t id = *link;
    if(id == EMPTY){
      unlock(word);
      return Result::absent;
    }
    unlink_locked(b, link, id);
    unlock(word);
    lru_mark(id, false);
    flwb.produce(ti, id);
    return Result::ok;
  }

  bool next_copy(uint32_t b, const K* previous, K& key, V& value) const noexcept{
    for(;;){
      uint64_t sequence = __atomic_load_n(&buckets[b].sequence, __ATOMIC_ACQUIRE);
      uint32_t id = __atomic_load_n(&buckets[b].head, __ATOMIC_ACQUIRE);
      if(previous){
        uint32_t p;
        if(!find_read(b, hash_for(*previous), *previous, sequence, p)){
          continue;
        }
        if(p != EMPTY){
          id = __atomic_load_n(&flwb.datas[p].next, __ATOMIC_ACQUIRE);
        }
      }
      if(id != EMPTY){
        copy_slot(key, flwb.datas[id].key);
        copy_slot(value, flwb.datas[id].value);
      }
      if(read_valid(b, sequence)){
        return id != EMPTY;
      }
    }
  }

  template <typename Fn>
  void iterate(Fn&& fn) const{
    uintptr_t budget = storage_t::data_amount;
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

  static constexpr uintptr_t slot_capacity() noexcept{
    return storage_t::data_amount;
  }

  flat_hash_map() noexcept{
    for(auto i = MaxThreads; i--;){
      spares[i].id = flwb.consume_unsafe(i);
      if constexpr(lru_enabled){
        spares[i].hand = (uint32_t)(i * storage_t::data_amount / MaxThreads);
      }
    }
    if constexpr(lru_enabled){
      for(auto& stamp : lru.stamps){
        stamp = DEAD;
      }
    }
  }
};
