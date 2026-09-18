# flat hash map

Fixed-capacity concurrent hash map for shared memory, header-only gnu++23.
It uses index-linked bucket chains and embedded `flwb` storage. There are no
heap allocations or process-local pointers in the map's own metadata.

```cpp
using Map = flat_hash_map<MyKey, MyVal,
  /*BucketCount*/ 2048, /*LockCount*/ 64,
  /*Capacity*/ 60000, /*MaxThreads*/ 8>;

// One creator, on fresh shared memory, before publishing it to attachers:
map->init_creator(seed);

// Attachers use the same template instantiation and build/layout:
if (!map->is_initialized()) {
  // Not ready or incompatible. Never re-run init_creator on a live map.
}

auto r = map->insert(actor, key, value);
MyVal* p = map->lookup(key);       // nullptr only when absent
MyVal copy;
r = map->lookup_copy(key, copy);   // ok / absent
map->iterate([](const MyKey& k, MyVal& copied_value) {});
```

## Operations and backend adaptation

- `insert(actor, key, value)`: only when absent.
- `replace(actor, key, value)`: only when present, including at full capacity.
- `upsert(actor, key, value, bool* inserted = nullptr)`: insert or replace.
- `update(actor, key, value, uint64_t flags, bool* inserted = nullptr)`:
  flags match `BPF_ANY=0`, `BPF_NOEXIST=1`, `BPF_EXIST=2`. Other flags are invalid.
- `erase(actor, key)`: delete or report absent.
- `lookup(key)`: return a value pointer; const overload returns `const V*`.
- `lookup_copy(key, out)`: version-validated copy, leaving `out` untouched when
  absent.
- `iterate(callback)`: weakly consistent enumeration of **copies**, with at
  most `Capacity` callbacks.
- `size()`: exact when quiescent; concurrent insertion reservations may be
  counted before publication. `max_entries` is the live-entry limit;
  `slot_capacity()` includes allocator overhead and replacement reserves.

Results are `ok / exists / absent / full / contention / invalid`.
`error_number(result)` maps these to `0 / EEXIST / ENOENT / E2BIG / EAGAIN /
EINVAL`, without changing `errno`. The backend can translate to negative error
codes or set `errno` and return failure as its interface requires.

Mutations use try-locks: contention returns `contention`, with membership,
values, and output arguments unchanged. `full` means the live-entry capacity
is reached, never merely lock contention. The backend must retry contention
where its callers require a completed operation; it must not treat contention
as an existing key, a missing key, or exhausted capacity. Invalid actor IDs and
flags report `invalid` and should not be retried.

## Keys and values

`K` and `V` must be trivially copyable and default constructible; fixed arrays
are supported. Keys are hashed and compared by their **entire object bytes**,
matching BPF hash-map key identity, including padding. Initialize padding
consistently or use padding-free keys. Copying key representations with
`memcpy` preserves their identity. Floating-point keys are bitwise as well:
`+0` and `-0` differ, and identical NaN representations match.

The backend's packed `FiveTuple`, integer-only `RateLimitKey`, and `uint32_t`
keys work directly. Pointers inside keys or values remain the caller's
responsibility when mapping at different addresses.

Key/value arguments must remain stable for the duration of an operation.
Keys stored in the map are immutable while published.

## Synchronization and pointer lifetime

`lookup`, `lookup_copy`, and iteration acquire **no locks** and perform **no
writes to shared memory**. They optimistically traverse atomic bucket heads,
hashes, key bytes, and links, accepting a result only when the bucket's 64-bit
version is the same even number before and after the read. A changed version
or a walk exceeding the maximum live chain length causes a retry, never a
false miss. Only writers acquire the bucket-group and pool locks.

Writers set the bucket version odd before changing any published state, then
even after finishing. Readers can retry indefinitely under continuous writes
or wait for a paused writer's odd version; this is lockless optimistic reading,
not a wait-free or formal lock-free progress guarantee. Merely holding a writer
lock without starting publication does not stop readers. As with any finite
sequence counter, a read must not span a complete wrap (2^63 bucket mutations).

Every shared metadata write uses release ordering, and optimistic metadata
reads use acquire ordering. Key/value copies use bytewise atomic stores and
loads, including when reinitializing a reused slot. If a reader observes any
newly written byte or link, the preceding odd-version store happens before its
final version check, which rejects the old snapshot. Reading the completed
even version first makes preceding publication visible. This also covers
cross-bucket reuse: the previous unlink precedes reuse through the pool lock
or the actor's exclusive ownership of its spare. No pointer/entry reclamation
domain is needed for traversal because the entry array is never freed while
the map is attached. Plain `memcpy` is used only for local/caller-owned copies; version
validation alone would not make concurrent plain shared-memory copies valid
C++ accesses. See [the bytewise atomic-copy rationale](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2020/p1478r5.html).

Returned pointers retain an allocated address, but their contents may change
after replacement, deletion, and reuse. There is **no read-section or grace-
period guarantee**. Unsynchronized access through an old pointer can race with
slot initialization and can observe another key's value. This is the accepted
`flwb` value-memory contract, not a promise of a race-free C++ value snapshot.

`lookup_copy` validates its copied value against map insert/replace/delete
operations. It does not synchronize in-place writes through previously returned
pointers: those bypass the bucket version. The caller owns field atomics/locking
and any multi-field snapshot protocol. In particular, wider field atomics are
not a portable substitute for synchronization with bytewise value copies;
coordinate such writes with copying or use a caller-owned field-wise snapshot.

Iteration validates a copied key/value pair before calling the callback,
without acquiring a lock. The callback may reenter the map or throw;
changes to its value copy do not update the map. References/pointers to the
arguments must not escape the callback; copying the arguments into caller-owned
storage is allowed. Each next step searches for the previous key; if it was
deleted, traversal restarts that bucket. Under mutation, entries may be missed
or repeated. There are at most `Capacity` callbacks; a quiescent traversal
visits every live entry once. Long collision chains can make iteration
quadratic, so size the bucket array for the workload.

## Storage and capacity accounting

```text
bucket_heads[BucketCount] -> Entry IDs
bucket_versions[BucketCount] even = stable, odd = publication in progress
writer_locks[LockCount]   writer-only, shared by groups of buckets
flwb<Entry>              preallocated entries + initial free-slot allocator
spares[MaxThreads]       one reserved replacement Entry ID per actor
pool_lock, recycled_head deleted entries available for reinsertion
live_count, hash_seed, initialization header

Entry = { cached_hash, key, value, next_entry_id }
```

Links and caches contain 32-bit indexes (`UINT32_MAX` is empty/end). Every
concurrent mutation actor needs its own index below `MaxThreads`, unique
across processes. Reads do not need an actor index. Actor indexes can be reused
after the previous owner has finished all operations.

- An insert takes a recycled ID or consumes an initial `flwb` slot. The pool
  lock serializes allocation and capacity accounting.
- Replacement initializes the actor's spare, publishes it in the old entry's
  position, and makes the old ID that actor's new spare. It neither allocates
  nor changes the live count, so full-capacity replacement keeps working.
- Deletion acquires the pool lock **before** unlinking, then pushes the ID onto
  the recycled chain. Its `next` field is reused with an atomic store; any
  reader following the old link must reject that bucket's changed version.
- IDs are never dropped, and there is no retirement queue. The v1 compatibility
  methods `reclaim(actor)` and `lost()` both return zero.

`flwb` is consume-only inside this map; recycled IDs are not returned to its
per-actor caches. Let `B=flwb::data_per_block`, `T=MaxThreads`, `C=Capacity`.
It allocates `D=round_up(C,B)+B*T` slots. After reserving each actor's spare,
an idle actor can cache at most `B-1` unused slots. When the allocating actor's
cache and the recycled chain are empty and `L<C` slots are live/reserved for
insertion, at least `D-L-T-(T-1)*(B-1) >= B` slots remain in the global block
ring. Thus `consume_unsafe` has a full block available. Only the pool-lock owner
consumes blocks, so its internal ring operations do not wait for another map
actor. Do not access or mutate the embedded allocator independently.

## Shared-memory lifecycle

Read-only participants may use `PROT_READ` mappings; only writers need
read/write mappings. Different mapping base addresses are supported by the
vendored offset-cache `flwb.h`. The creator initializes once before publishing readiness; attachers
never construct or reinitialize the object. The backend owns segment lifetime,
layout/build fingerprint validation, and process-death recovery. Lock ownership
is not recoverable by resetting a lock after a timeout.

Layout version 3 adds bucket versions and is incompatible with v1/v2; recreate
old shared segments. The initialization header is a readiness/version check,
not a complete type/build
fingerprint. Supported targets must have native lock-free 8/32/64-bit atomics.

## Verification

`make -C tests test` uses Clang by default; `make -C tests test CXX=g++` is supported.
Use a separate `BUILD` directory when changing compiler or sanitizer flags:

```sh
make -C tests test CXX=g++ BUILD=build-gcc
make -C tests test BUILD=build-asan CXXFLAGS='-g -fsanitize=address,undefined'
make -C tests test BUILD=build-tsan CXXFLAGS='-g -fsanitize=thread'
```

The tests cover allocator behavior, CRUD/flag/error semantics, bytewise and
backend key types, exact capacity with idle actors, repeated full-map
replacement, forced contention, collision-chain mutation, reentrant iteration,
concurrent copied-value integrity, cross-bucket spare reuse, read-only traversal
while writer locks are held, capacity races, and independently mapped
processes doing insert/replace/delete/reuse. Shared-mapping tests use temporary
files under `/tmp/opencode` (create that directory before running elsewhere).
