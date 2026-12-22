#pragma once

#if __BPF__
  // data_plane_backend's def.h comes first and gives stdint, std::* and DPB_LOCK_FIELD.
  #define FHM_INLINE __attribute__((always_inline))

  enum class flat_hash_map_lru : uint8_t{
    off,
    write,
    access
  };
#else
  #include <cstdint>
  #include <type_traits>
  #include "flat_hash_map_common.h"

  #define FHM_INLINE
#endif

// Fixed-set hash map, lock-free in native and with one lock per set in bpf.
// Every key has one set of 16 ways, stored as a 64-byte line of 32-bit
// fingerprints followed by the entries in the same page.
// Insertion into a full set fails with Result::set_full, or evicts the set's
// LRU way when an LRU mode is selected.
template<
  typename K,
  typename V,
  uintptr_t Capacity,
  uintptr_t MaxThreads,
  flat_hash_map_lru Lru = flat_hash_map_lru::off
>
struct flat_hash_map_lossy{
  static_assert(__is_trivially_copyable(K));
  static_assert(__is_trivially_copyable(V));
  static_assert(Capacity > 0);

  static constexpr bool lru_enabled = Lru != flat_hash_map_lru::off;
  static constexpr uint32_t Ways = 16;
  static constexpr uint32_t EMPTY_TAG = 0;
  static constexpr uint32_t BUSY_TAG = 1;
  static constexpr uintptr_t set_divisor = lru_enabled ? Ways / 4 : Ways / 2;
  static constexpr uintptr_t min_sets = (Capacity - 1) / set_divisor + 1;
  static constexpr uintptr_t SetCount = min_sets == 1 ? 1 : uintptr_t(1) << (64 - __builtin_clzll(min_sets - 1));
  static_assert(SetCount > 0 && SetCount <= UINT32_MAX);
  static_assert(Ways * sizeof(uint32_t) == 64);
  static constexpr uint64_t initial_order = 0xFEDCBA9876543210ULL;

  struct LruOff{};
  struct LruState{
    mutable uint64_t order;
  };

  enum class Result : uint8_t{
    ok,
    exists,
    absent,
    set_full,
    contention
  };

  struct UpdateInfo{
    bool inserted;
    uint32_t evicted;
  };

  struct Entry{
    uint32_t version;
    K key;
    V value;
  };

  struct alignas(64) Set{
    uint32_t tags[Ways];
    Entry entries[Ways];
    [[no_unique_address]] std::conditional_t<lru_enabled, LruState, LruOff> lru;
  };

  #if __BPF__
    DPB_LOCK_FIELD(shared_lock, SetCount);
    using __dpb_fields = dpb_fields_t<decltype(shared_lock)>;
  #endif

  Set sets[SetCount];

  template <uintptr_t N>
  FHM_INLINE static uint64_t read_word(const unsigned char* p){
    uint64_t w = 0;
    __builtin_memcpy(&w, p, N);
    return w;
  }
  FHM_INLINE static constexpr uint64_t hash_round(uint64_t h, uint64_t m){
    h *= m;
    return h ^ (h >> 32);
  }
  // bpf has no 128 bit multiply, so flat_hash_map_detail::hash_for can't be used here.
  template <typename T>
  FHM_INLINE static uint64_t hash_for(const T& v){
    constexpr uintptr_t n = sizeof(T);
    const auto* p = (const unsigned char*)&v;
    uint64_t h = 0x243f6a8885a308d3ULL ^ n;
    for(uintptr_t i = 0; i < n / 8; ++i){
      h = hash_round(h ^ read_word<8>(p + i * 8), 0xbf58476d1ce4e5b9ULL);
    }
    if constexpr(n % 8 != 0){
      h = hash_round(h ^ read_word<n % 8>(p + n / 8 * 8), 0xbf58476d1ce4e5b9ULL);
    }
    return hash_round(h, 0x94d049bb133111ebULL);
  }
  template <typename T>
  FHM_INLINE static bool values_equal(const T& a, const T& b){
    #if __BPF__
      // clang calls memcmp here instead of expanding it.
      constexpr uintptr_t n = sizeof(T);
      const auto* pa = (const unsigned char*)&a;
      const auto* pb = (const unsigned char*)&b;
      uint64_t diff = 0;
      for(uintptr_t i = 0; i < n / 8; ++i){
        diff |= read_word<8>(pa + i * 8) ^ read_word<8>(pb + i * 8);
      }
      if constexpr(n % 8 != 0){
        diff |= read_word<n % 8>(pa + n / 8 * 8) ^ read_word<n % 8>(pb + n / 8 * 8);
      }
      return diff == 0;
    #else
      return __builtin_memcmp(&a, &b, sizeof(T)) == 0;
    #endif
  }
  template <typename T>
  FHM_INLINE static void copy_slot(T& dst, const T& src){
    __builtin_memcpy(&dst, &src, sizeof(T));
  }
  FHM_INLINE static constexpr uint32_t tag_of(uint64_t h){
    uint32_t tag = (uint32_t)(h >> 32);
    return tag <= BUSY_TAG ? tag + 2 : tag;
  }
  FHM_INLINE static constexpr uint32_t set_of(uint64_t h){
    return (uint32_t)(h % (uint64_t)SetCount);
  }

  #if !__BPF__
    static bool claim_tag(uint32_t& tag, uint32_t expected){
      return __atomic_compare_exchange_n(&tag, &expected, BUSY_TAG, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
  #endif

  FHM_INLINE static constexpr uint32_t lru_way_at(uint64_t order, uint32_t pos){
    return (uint32_t)((order >> (pos * 4)) & 0xFu);
  }
  FHM_INLINE static constexpr uint64_t lru_mask(uint32_t count){
    return count >= Ways ? ~uint64_t(0) : (uint64_t(1) << (count * 4)) - 1;
  }
  FHM_INLINE static constexpr uint64_t lru_move_front(uint64_t order, uint32_t way){
    uint32_t pos = 0;
    for(; pos + 1 < Ways; ++pos){
      if(lru_way_at(order, pos) == way){
        break;
      }
    }
    if(pos == 0){
      return order;
    }
    uint64_t low = order & lru_mask(pos);
    uint64_t high = order & ~lru_mask(pos + 1);
    return (low << 4) | (uint64_t)way | high;
  }
  FHM_INLINE static constexpr uint32_t lru_victim(uint64_t order){
    return lru_way_at(order, Ways - 1);
  }
  FHM_INLINE void lru_touch(uint32_t si, uint32_t way) const{
    if constexpr(lru_enabled){
      auto& order = sets[si].lru.order;
      #if __BPF__
        // zeroed map memory never ran the constructor. 0 is not a valid order.
        order = lru_move_front(order == 0 ? initial_order : order, way);
      #else
        uint64_t snapshot = __atomic_load_n(&order, __ATOMIC_RELAXED);
        uint64_t next = lru_move_front(snapshot, way);
        if(next != snapshot){
          __atomic_compare_exchange_n(&order, &snapshot, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        }
      #endif
    }
  }

  #if __BPF__
    // caller holds shared_lock of the set. returns Ways when key is not there.
    FHM_INLINE static uint32_t find_way(const Set& s, uint32_t tag, const K& key){
      for(uint32_t i = 0; i < Ways; ++i){
        if(s.tags[i] == tag && values_equal(s.entries[i].key, key)){
          return i;
        }
      }
      return Ways;
    }
  #else
    struct Scan{
      Result result;
      uint32_t way;
      uint32_t version;
    };

    // Finds a stable match and copies its value if asked; any unstable observation
    // ends the operation with contention instead of retrying. own_way is a way the
    // caller holds BUSY.
    Scan scan_set(uint32_t si, uint32_t tag, const K& key, V* value = nullptr, uint32_t own_way = Ways) const{
      const Set& s = sets[si];
      bool busy = false;
      for(uint32_t i = 0; i < Ways; ++i){
        uint32_t current = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
        if(current == BUSY_TAG){
          busy |= i != own_way;
          continue;
        }
        if(current != tag){
          continue;
        }
        const Entry& e = s.entries[i];
        uint32_t version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
        bool equal = values_equal(e.key, key);
        if(equal && value){
          copy_slot(*value, e.value);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t after_tag = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
        uint32_t after_version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
        if(after_tag != current || after_version != version){
          return Scan{Result::contention, 0, 0};
        }
        if(equal){
          return Scan{Result::ok, i, version};
        }
      }
      return Scan{busy ? Result::contention : Result::absent, 0, 0};
    }
  #endif

  FHM_INLINE V* lookup(const K& key){
    return const_cast<V*>(static_cast<const flat_hash_map_lossy&>(*this).lookup(key));
  }
  FHM_INLINE const V* lookup(const K& key) const{
    uint64_t h = hash_for(key);
    uint32_t si = set_of(h);

    #if __BPF__
      const V* r = nullptr;
      auto l = shared_lock.lock(si);
      uint32_t way = find_way(sets[si], tag_of(h), key);
      if(way != Ways){
        if constexpr(Lru == flat_hash_map_lru::access){
          lru_touch(si, way);
        }
        r = &sets[si].entries[way].value;
      }
      shared_lock.unlock(l);
      return r;
    #else
      Scan scan = scan_set(si, tag_of(h), key);
      if(scan.result != Result::ok){
        return nullptr;
      }
      if constexpr(Lru == flat_hash_map_lru::access){
        lru_touch(si, scan.way);
      }
      return &sets[si].entries[scan.way].value;
    #endif
  }
  FHM_INLINE Result lookup_copy(const K& key, V& out) const{
    uint64_t h = hash_for(key);
    uint32_t si = set_of(h);

    #if __BPF__
      auto r = Result::absent;
      auto l = shared_lock.lock(si);
      uint32_t way = find_way(sets[si], tag_of(h), key);
      if(way != Ways){
        copy_slot(out, sets[si].entries[way].value);
        if constexpr(Lru == flat_hash_map_lru::access){
          lru_touch(si, way);
        }
        r = Result::ok;
      }
      shared_lock.unlock(l);
      return r;
    #else
      Scan scan = scan_set(si, tag_of(h), key, &out);
      if constexpr(Lru == flat_hash_map_lru::access){
        if(scan.result == Result::ok){
          lru_touch(si, scan.way);
        }
      }
      return scan.result;
    #endif
  }

  template <uint64_t Flags, typename Info = decltype(nullptr)>
  FHM_INLINE Result update(uintptr_t ti, const K& key, const V& value, [[maybe_unused]] Info info = nullptr){
    static_assert(Flags <= 2, "flags must be BPF_ANY (0), BPF_NOEXIST (1) or BPF_EXIST (2)");
    static_assert(std::is_same_v<Info, decltype(nullptr)> || std::is_same_v<Info, UpdateInfo*>,
      "info must be UpdateInfo* or nullptr");
    constexpr bool has_info = !std::is_same_v<Info, decltype(nullptr)>;
    [[maybe_unused]] uintptr_t actor = ti;

    uint64_t h = hash_for(key);
    uint32_t si = set_of(h);
    uint32_t tag = tag_of(h);
    Set& s = sets[si];

    #if __BPF__
      auto r = Result::ok;
      bool inserted = false;
      uint32_t evicted = 0;
      auto l = shared_lock.lock(si);
      uint32_t way = find_way(s, tag, key);
      if(way != Ways){
        if constexpr(Flags == 1){
          r = Result::exists;
        }
        else{
          copy_slot(s.entries[way].value, value);
          lru_touch(si, way);
        }
      }
      else if constexpr(Flags == 2){
        r = Result::absent;
      }
      else{
        for(way = 0; way < Ways && s.tags[way] != EMPTY_TAG; ++way);
        if constexpr(lru_enabled){
          if(way == Ways){
            way = lru_victim(s.lru.order);
            evicted = 1;
          }
        }
        if(way == Ways){
          r = Result::set_full;
        }
        else{
          s.tags[way] = tag;
          copy_slot(s.entries[way].key, key);
          copy_slot(s.entries[way].value, value);
          lru_touch(si, way);
          inserted = true;
        }
      }
      shared_lock.unlock(l);
      if constexpr(has_info){
        *info = UpdateInfo{inserted, evicted};
      }
      return r;
    #else
      uint32_t evicted = 0;
      auto report = [&](Result result, bool inserted){
        if constexpr(has_info){
          *info = UpdateInfo{inserted, evicted};
        }
        return result;
      };
      auto finish_insert = [&](uint32_t way, uint32_t restore_tag, uint32_t evict_count, bool claimed_live, uint32_t version){
        Entry& e = s.entries[way];
        if(claimed_live && values_equal(e.key, key)){
          if constexpr(Flags == 1){
            __atomic_store_n(&s.tags[way], restore_tag, __ATOMIC_RELEASE);
            return report(Result::exists, false);
          }
          else{
            copy_slot(e.value, value);
            __atomic_store_n(&e.version, version + 1, __ATOMIC_RELEASE);
            __atomic_store_n(&s.tags[way], restore_tag, __ATOMIC_RELEASE);
            lru_touch(si, way);
            return report(Result::ok, false);
          }
        }
        // another writer may have added the same key before we claimed this way.
        Result duplicate = scan_set(si, tag, key, nullptr, way).result;
        if(duplicate != Result::absent){
          __atomic_store_n(&s.tags[way], restore_tag, __ATOMIC_RELEASE);
          if constexpr(Flags == 1){
            if(duplicate == Result::ok){
              return report(Result::exists, false);
            }
          }
          return report(Result::contention, false);
        }
        copy_slot(e.key, key);
        copy_slot(e.value, value);
        __atomic_store_n(&e.version, version + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s.tags[way], tag, __ATOMIC_RELEASE);
        lru_touch(si, way);
        evicted = evict_count;
        return report(Result::ok, true);
      };

      Scan scan = scan_set(si, tag, key);
      if(scan.result == Result::contention){
        return report(Result::contention, false);
      }
      if(scan.result == Result::ok){
        if constexpr(Flags == 1){
          return report(Result::exists, false);
        }
        uint32_t way = scan.way;
        if(!claim_tag(s.tags[way], tag)){
          return report(Result::contention, false);
        }
        Entry& e = s.entries[way];
        uint32_t version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
        if(version != scan.version){
          __atomic_store_n(&s.tags[way], tag, __ATOMIC_RELEASE);
          return report(Result::contention, false);
        }
        copy_slot(e.value, value);
        __atomic_store_n(&e.version, version + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s.tags[way], tag, __ATOMIC_RELEASE);
        lru_touch(si, way);
        return report(Result::ok, false);
      }
      if constexpr(Flags == 2){
        return report(Result::absent, false);
      }
      for(uint32_t way = 0; way < Ways; ++way){
        uint32_t current = __atomic_load_n(&s.tags[way], __ATOMIC_ACQUIRE);
        if(current > BUSY_TAG){
          continue;
        }
        if(current == BUSY_TAG || !claim_tag(s.tags[way], EMPTY_TAG)){
          return report(Result::contention, false);
        }
        uint32_t version = __atomic_load_n(&s.entries[way].version, __ATOMIC_ACQUIRE);
        return finish_insert(way, EMPTY_TAG, 0, false, version);
      }
      if constexpr(!lru_enabled){
        return report(Result::set_full, false);
      }
      else{
        uint64_t order = __atomic_load_n(&s.lru.order, __ATOMIC_RELAXED);
        uint32_t way = lru_victim(order);
        const Entry& victim = s.entries[way];
        uint32_t old_version = __atomic_load_n(&victim.version, __ATOMIC_ACQUIRE);
        uint32_t old_tag = __atomic_load_n(&s.tags[way], __ATOMIC_ACQUIRE);
        if(old_tag == EMPTY_TAG || old_tag == BUSY_TAG){
          return report(Result::contention, false);
        }
        if(!claim_tag(s.tags[way], old_tag)){
          return report(Result::contention, false);
        }
        uint32_t version = __atomic_load_n(&victim.version, __ATOMIC_ACQUIRE);
        if(version != old_version){
          __atomic_store_n(&s.tags[way], old_tag, __ATOMIC_RELEASE);
          return report(Result::contention, false);
        }
        return finish_insert(way, old_tag, 1, true, version);
      }
    #endif
  }

  FHM_INLINE Result erase(uintptr_t ti, const K& key){
    [[maybe_unused]] uintptr_t actor = ti;
    uint64_t h = hash_for(key);
    uint32_t si = set_of(h);
    uint32_t tag = tag_of(h);
    Set& s = sets[si];

    #if __BPF__
      auto r = Result::absent;
      auto l = shared_lock.lock(si);
      uint32_t way = find_way(s, tag, key);
      if(way != Ways){
        s.tags[way] = EMPTY_TAG;
        r = Result::ok;
      }
      shared_lock.unlock(l);
      return r;
    #else
      Scan scan = scan_set(si, tag, key);
      if(scan.result != Result::ok){
        return scan.result;
      }
      uint32_t way = scan.way;
      if(!claim_tag(s.tags[way], tag)){
        return Result::contention;
      }
      Entry& e = s.entries[way];
      uint32_t version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
      if(version != scan.version){
        __atomic_store_n(&s.tags[way], tag, __ATOMIC_RELEASE);
        return Result::contention;
      }
      __atomic_store_n(&e.version, version + 1, __ATOMIC_RELEASE);
      __atomic_store_n(&s.tags[way], EMPTY_TAG, __ATOMIC_RELEASE);
      return Result::ok;
    #endif
  }

  template <typename Fn>
  FHM_INLINE void iterate(Fn&& fn) const{
    for(uint32_t si = 0; si < SetCount; ++si){
      const Set& s = sets[si];
      for(uint32_t i = 0; i < Ways; ++i){
        #if __BPF__
          K key;
          V value;
          auto l = shared_lock.lock(si);
          bool used = s.tags[i] != EMPTY_TAG;
          copy_slot(key, s.entries[i].key);
          copy_slot(value, s.entries[i].value);
          shared_lock.unlock(l);
          if(!used){
            continue;
          }
        #else
          uint32_t tag = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
          if(tag == EMPTY_TAG || tag == BUSY_TAG){
            continue;
          }
          const Entry& e = s.entries[i];
          uint32_t version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
          K key;
          V value;
          copy_slot(key, e.key);
          copy_slot(value, e.value);
          __atomic_thread_fence(__ATOMIC_ACQUIRE);
          uint32_t after_tag = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
          uint32_t after_version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
          if(after_tag != tag || after_version != version){
            continue;
          }
        #endif
        fn(static_cast<const K&>(key), value);
      }
    }
  }

  static constexpr uintptr_t slot_capacity(){
    return SetCount * Ways;
  }

  flat_hash_map_lossy(){
    for(auto& set : sets){
      for(auto& tag : set.tags){
        tag = EMPTY_TAG;
      }
      for(auto& entry : set.entries){
        entry.version = 0;
      }
      if constexpr(lru_enabled){
        set.lru.order = initial_order;
      }
    }
  }
};

#undef FHM_INLINE
