#pragma once

#include <bit>
#include <cstdint>
#include <type_traits>
#include "flat_hash_map_common.h"

// Fixed-set lock-free hash map. Every key has one set of 16 ways, stored as a
// 64-byte line of 32-bit fingerprints followed by the entries in the same page.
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
  static_assert(std::is_trivially_copyable_v<K>);
  static_assert(std::is_trivially_copyable_v<V>);
  static_assert(Capacity > 0);

  static constexpr bool lru_enabled = Lru != flat_hash_map_lru::off;
  static constexpr uint32_t Ways = 16;
  static constexpr uint32_t EMPTY_TAG = 0;
  static constexpr uint32_t BUSY_TAG = 1;
  static constexpr uintptr_t set_divisor = lru_enabled ? Ways / 4 : Ways / 2;
  static constexpr uintptr_t SetCount = std::bit_ceil(
    Capacity / set_divisor + (Capacity % set_divisor != 0));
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

  Set sets[SetCount];

  template <typename T>
  static uint64_t hash_for(const T& v) noexcept{
    return flat_hash_map_detail::hash_for(v);
  }
  template <typename T>
  static bool values_equal(const T& a, const T& b) noexcept{
    return flat_hash_map_detail::values_equal(a, b);
  }
  template <typename T>
  static void copy_slot(T& dst, const T& src) noexcept{
    flat_hash_map_detail::copy_slot(dst, src);
  }
  static constexpr uint32_t tag_of(uint64_t h) noexcept{
    uint32_t tag = (uint32_t)(h >> 32);
    return tag <= BUSY_TAG ? tag + 2 : tag;
  }
  static constexpr uint32_t set_of(uint64_t h) noexcept{
    return (uint32_t)(h % (uint64_t)SetCount);
  }

  static bool claim_tag(uint32_t& tag, uint32_t expected) noexcept{
    return __atomic_compare_exchange_n(&tag, &expected, BUSY_TAG, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }

  static constexpr uint32_t lru_way_at(uint64_t order, uint32_t pos) noexcept{
    return (uint32_t)((order >> (pos * 4)) & 0xFu);
  }
  static constexpr uint64_t lru_mask(uint32_t count) noexcept{
    return count >= Ways ? ~uint64_t(0) : (uint64_t(1) << (count * 4)) - 1;
  }
  static constexpr uint64_t lru_move_front(uint64_t order, uint32_t way) noexcept{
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
  static constexpr uint32_t lru_victim(uint64_t order) noexcept{
    return lru_way_at(order, Ways - 1);
  }
  void lru_touch(uint32_t si, uint32_t way) const noexcept{
    if constexpr(lru_enabled){
      auto& order = sets[si].lru.order;
      uint64_t snapshot = __atomic_load_n(&order, __ATOMIC_RELAXED);
      uint64_t next = lru_move_front(snapshot, way);
      if(next != snapshot){
        __atomic_compare_exchange_n(&order, &snapshot, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
      }
    }
  }

  struct Scan{
    Result result;
    uint32_t way;
    uint32_t version;
    uint32_t empty_way;
    bool has_empty;
  };

  // Finds a stable match or the first empty way; any unstable observation ends
  // the operation with contention instead of retrying.
  Scan scan_set(uint32_t si, uint32_t tag, const K& key) const noexcept{
    const Set& s = sets[si];
    Scan out{Result::absent, 0, 0, 0, false};
    bool busy = false;
    for(uint32_t i = 0; i < Ways; ++i){
      uint32_t current = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
      if(current == BUSY_TAG){
        busy = true;
        continue;
      }
      if(current == EMPTY_TAG){
        if(!out.has_empty){
          out.has_empty = true;
          out.empty_way = i;
        }
        continue;
      }
      if(current != tag){
        continue;
      }
      const Entry& e = s.entries[i];
      uint32_t version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
      bool equal = values_equal(e.key, key);
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      uint32_t after_tag = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
      uint32_t after_version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
      if(after_tag != current || after_version != version){
        return Scan{Result::contention, 0, 0, 0, false};
      }
      if(equal){
        out.result = Result::ok;
        out.way = i;
        out.version = version;
        return out;
      }
    }
    if(busy){
      out.result = Result::contention;
    }
    return out;
  }

  // Called while holding claimed_way BUSY after claiming it from EMPTY. Scans
  // the other ways for a concurrent copy of the key or another writer. Returns
  // ok when a duplicate exists, contention on an unstable/busy way, else absent.
  Result find_duplicate(uint32_t si, uint32_t tag, const K& key, uint32_t claimed_way) const noexcept{
    const Set& s = sets[si];
    bool busy = false;
    for(uint32_t i = 0; i < Ways; ++i){
      if(i == claimed_way){
        continue;
      }
      uint32_t current = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
      if(current == BUSY_TAG){
        busy = true;
        continue;
      }
      if(current == EMPTY_TAG || current != tag){
        continue;
      }
      const Entry& e = s.entries[i];
      uint32_t version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
      bool equal = values_equal(e.key, key);
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      uint32_t after_tag = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
      uint32_t after_version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
      if(after_tag != current || after_version != version){
        return Result::contention;
      }
      if(equal){
        return Result::ok;
      }
    }
    return busy ? Result::contention : Result::absent;
  }

  Result find_read(uint32_t si, uint32_t tag, const K& key, uint32_t& way, V* out) const noexcept{
    const Set& s = sets[si];
    bool busy = false;
    for(uint32_t i = 0; i < Ways; ++i){
      uint32_t current = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
      if(current == BUSY_TAG){
        busy = true;
        continue;
      }
      if(current != tag){
        continue;
      }
      const Entry& e = s.entries[i];
      uint32_t version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
      bool equal = values_equal(e.key, key);
      if(equal && out){
        copy_slot(*out, e.value);
      }
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      uint32_t after_tag = __atomic_load_n(&s.tags[i], __ATOMIC_ACQUIRE);
      uint32_t after_version = __atomic_load_n(&e.version, __ATOMIC_ACQUIRE);
      if(after_tag != current || after_version != version){
        return Result::contention;
      }
      if(equal){
        way = i;
        return Result::ok;
      }
    }
    return busy ? Result::contention : Result::absent;
  }

  V* lookup(const K& key) noexcept{
    return const_cast<V*>(static_cast<const flat_hash_map_lossy&>(*this).lookup(key));
  }
  const V* lookup(const K& key) const noexcept{
    uint64_t h = hash_for(key);
    uint32_t si = set_of(h);
    uint32_t way;
    if(find_read(si, tag_of(h), key, way, nullptr) != Result::ok){
      return nullptr;
    }
    if constexpr(Lru == flat_hash_map_lru::access){
      lru_touch(si, way);
    }
    return &sets[si].entries[way].value;
  }
  Result lookup_copy(const K& key, V& out) const noexcept{
    uint64_t h = hash_for(key);
    uint32_t si = set_of(h);
    uint32_t way;
    Result result = find_read(si, tag_of(h), key, way, &out);
    if constexpr(Lru == flat_hash_map_lru::access){
      if(result == Result::ok){
        lru_touch(si, way);
      }
    }
    return result;
  }

  template <uint64_t Flags, typename Info = decltype(nullptr)>
  Result update(uintptr_t ti, const K& key, const V& value, [[maybe_unused]] Info info = nullptr) noexcept{
    static_assert(Flags <= 2, "flags must be BPF_ANY (0), BPF_NOEXIST (1) or BPF_EXIST (2)");
    static_assert(std::is_same_v<Info, decltype(nullptr)> || std::is_same_v<Info, UpdateInfo*>,
      "info must be UpdateInfo* or nullptr");
    constexpr bool has_info = !std::is_same_v<Info, decltype(nullptr)>;
    [[maybe_unused]] uintptr_t actor = ti;

    uint64_t h = hash_for(key);
    uint32_t si = set_of(h);
    uint32_t tag = tag_of(h);
    Set& s = sets[si];
    uint32_t evicted = 0;
    auto report = [&](Result result, bool inserted) noexcept{
      if constexpr(has_info){
        *info = UpdateInfo{inserted, evicted};
      }
      return result;
    };
    auto finish_insert = [&](uint32_t way, uint32_t restore_tag, uint32_t evict_count, bool claimed_live, uint32_t version) noexcept{
      Entry& e = s.entries[way];
      if(claimed_live && values_equal(e.key, key)){
        if constexpr(Flags == 1){
          __atomic_store_n(&s.tags[way], restore_tag, __ATOMIC_RELEASE);
          return report(Result::exists, false);
        }else{
          copy_slot(e.value, value);
          __atomic_store_n(&e.version, version + 1, __ATOMIC_RELEASE);
          __atomic_store_n(&s.tags[way], restore_tag, __ATOMIC_RELEASE);
          lru_touch(si, way);
          return report(Result::ok, false);
        }
      }
      Result duplicate = find_duplicate(si, tag, key, way);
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
    if(scan.has_empty){
      uint32_t way = scan.empty_way;
      if(!claim_tag(s.tags[way], EMPTY_TAG)){
        return report(Result::contention, false);
      }
      uint32_t version = __atomic_load_n(&s.entries[way].version, __ATOMIC_ACQUIRE);
      return finish_insert(way, EMPTY_TAG, 0, false, version);
    }
    if constexpr(!lru_enabled){
      return report(Result::set_full, false);
    }else{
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
  }

  Result erase(uintptr_t ti, const K& key) noexcept{
    [[maybe_unused]] uintptr_t actor = ti;
    uint64_t h = hash_for(key);
    uint32_t si = set_of(h);
    uint32_t tag = tag_of(h);
    Set& s = sets[si];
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
  }

  template <typename Fn>
  void iterate(Fn&& fn) const{
    for(uint32_t si = 0; si < SetCount; ++si){
      const Set& s = sets[si];
      for(uint32_t i = 0; i < Ways; ++i){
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
        fn(static_cast<const K&>(key), value);
      }
    }
  }

  static constexpr uintptr_t slot_capacity() noexcept{
    return SetCount * Ways;
  }

  flat_hash_map_lossy() noexcept{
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
