# flat hash map

Fixed-capacity concurrent hash map for threads of one process, header-only
gnu++23. Index-linked bucket chains over embedded `flwb` storage; no heap
allocations. Readers take no locks and write nothing; writers use per-bucket
try-locks.

## Dependency and editable files

**Editable code is limited to `flat_hash_map*.h` and `tests/*`. Do not modify
other code files.** `README.md` and `.gitignore` may also be maintained.

`flat_hash_map_common.h` holds the shared hash helpers, `flat_hash_map.h` the
chained map below, and `flat_hash_map_lossy.h` the fixed-set lossy map.

`flwb.h` is an external dependency from [7244/flwb](https://github.com/7244/flwb),
used unmodified and kept in `.gitignore`, and needed only by `flat_hash_map.h`.
Tested upstream revision
`77da03d3fa8d725db16ebfe5d4a68d33998417d7`:

```sh
curl -fL https://raw.githubusercontent.com/7244/flwb/77da03d3fa8d725db16ebfe5d4a68d33998417d7/flwb.h -o flwb.h
make -C tests test
```

## Usage

```cpp
using Map = flat_hash_map<MyKey, MyVal,
  /*Capacity*/ 60000, /*MaxThreads*/ 8,
  /*BucketCount*/ 65536>;   // last two optional

// Inserts evict a block of near-least-recently-used entries instead of failing.
using Cache = flat_hash_map<MyKey, MyVal, 60000, 8,
  /*BucketCount*/ 65536, flat_hash_map_lru::access>;

Map* map = new Map;   // construct once, then share with other threads

Map::UpdateInfo info;
auto r = map->update<1>(actor, key, value, &info); // BPF_NOEXIST, inserted/evicted
MyVal* p = map->lookup(key);                       // nullptr when absent
MyVal copy;
r = map->lookup_copy(key, copy);                   // ok / absent
map->iterate([](const MyKey& k, MyVal& copied_value){});
```

- `Capacity`: guaranteed minimum number of live entries.
- `MaxThreads`: number of writer actor indexes.
- `BucketCount`: defaults to `std::bit_ceil(Capacity)`. Fewer buckets save
  memory but lengthen chains and raise writer contention. Each bucket costs 12
  bytes: an 8-byte `{head, sequence}` read by lookups and a 4-byte writer lock.
- `Lru`: `flat_hash_map_lru::off` (default), `write` or `access`; see
  [LRU eviction](#lru-eviction). `off` generates the same code as a map
  without the parameter.

Block sizing is delegated to `flwb`: the map leaves
`flwb_settings_t::block_total_divisor` at its default (16 at the pinned
revision). The resulting block size is `storage_t::data_per_block`; it controls
allocation granularity, slot overhead, and the LRU eviction batch.

The map is ready after construction. It must stay at one address while in use
(never moved, copied, or accessed through a second mapping), because `flwb`
keeps absolute pointers in its per-actor caches.

## Lossy fixed-set map

`flat_hash_map_lossy.h` provides a fixed-set, lock-free alternative for
bounded-loop environments such as eBPF:

```cpp
using Cache = flat_hash_map_lossy<MyKey, MyVal,
  /*Capacity*/ 60000, /*MaxThreads*/ 8,
  flat_hash_map_lru::access>;   // or off / write
```

Each key maps to one set of 16 ways. Without LRU, sets are
`bit_ceil(ceil(Capacity / 8))` (2×–4× physical slots); with `write` or `access`
LRU they are `bit_ceil(ceil(Capacity / 4))` (4×–8× physical slots), giving more
headroom so sets fill less often before eviction. A set is one 64-byte line of
32-bit tags (0 empty, 1 busy, otherwise high hash bits) followed by 16
`{version, key, value}` entries in the same allocation; a miss reads one tag
line, a hit normally reads the tag line and one entry line. `Capacity` is not a
guarantee: a set has only 16 ways, and an insert into a full set either fails
with `set_full` (`off`) or evicts that set's least recently used way (`write` /
`access`). Erase frees a way, and `iterate` visits only stable ways.

There is no `flwb`, no allocator, no bucket lock, and no retry loop. Writers
claim a way with one CAS on its tag (`old -> busy`), write, bump the entry's
32-bit version, and release the tag; a lost CAS or same-tag ABA check returns
`contention` with the map unchanged (or the victim tag restored when evicting).
Readers take no locks and write no map memory except the LRU order word in
`access` mode; after an acquire fence they validate the tag then the version
with ordered acquire loads around their copy, and immediately return
`contention` (or `nullptr` from `lookup`) if either changed or a way is busy,
never retrying. All scans are fixed loops over 16 ways.

LRU keeps a packed 64-bit order word per set: 16 four-bit nibbles holding way
indices MRU to LRU. `write` counts inserts and successful replaces as uses;
`access` also counts `lookup`/`lookup_copy` hits; `iterate` never counts. A
touch is one relaxed CAS; if it loses a race the reorder is skipped, so order
is approximate under contention but always a valid permutation. Insert into a
full set takes the LRU way, claims it, runs the same duplicate rescan, then
overwrites the entry and moves the way to MRU. `Result` adds `set_full`;
`UpdateInfo` is `{bool inserted; uint32_t evicted;}` with `evicted` 1 for a
successful LRU eviction and 0 otherwise. `update`/`erase` keep the `ti` actor
argument for API compatibility, though this path does not use actor state.

## Operations

- `update<Flags>(actor, key, value[, UpdateInfo* info])`, flags checked at
  compile time:
  - `0` (`BPF_ANY`): insert or replace.
  - `1` (`BPF_NOEXIST`): insert only when absent.
  - `2` (`BPF_EXIST`): replace only when present, including at full capacity.

  `UpdateInfo` (nested in the map type) is `{ bool inserted; uint32_t evicted; }`.
  If `info` is given,
  every result writes both fields; it must be non-null (not checked). `inserted`
  is true only for `ok` when a new key was linked; it is false on replaces and
  on `exists`, `absent`, `full`, and `contention`. `evicted` is the number of
  entries this call evicted, on every result, and is always 0 without LRU. If
  `info` is omitted, both writes are compiled out. A backend with runtime flags
  dispatches itself, e.g.
  `switch(flags){ case 0: return m.update<0>(...); ... default: return -EINVAL; }`.
  Templated code needs `m.template update<1>(...)`.
- `erase(actor, key)`: delete or report absent.
- `lookup(key)`: value pointer, `const V*` on a const map (see pointer lifetime).
- `lookup_copy(key, out)`: validated copy straight into `out`. Read `out` only
  after `ok`; after `absent` it may hold bytes from a retried attempt.
- `iterate(callback)`: weakly consistent enumeration of copies.
- `slot_capacity()`: physical slot count, including allocator overhead and
  replacement reserves. Inserts may succeed beyond `Capacity` until the
  allocator is exhausted.

The map keeps no element count; count with `iterate` when quiescent or track it
yourself.

Results are `ok / exists / absent / full / contention`; a BPF backend maps them
to `0 / EEXIST / ENOENT / E2BIG / EAGAIN`. `contention` means the bucket's
writer lock was busy; membership and values did not change, though `info` is
still written. Retry it where a completed operation is required; never treat it
as exists, absent, or full. `full` means upstream safe consume reported
exhaustion, never before `Capacity` live entries. LRU maps never return `full`;
an insert that could not finish its eviction returns `contention` instead. In
LRU maps an insert's `contention` leaves its own key and value unchanged, but
other keys may already have been evicted; `info.evicted` reports them (see
[LRU eviction](#lru-eviction)).

Every concurrent writer needs its own actor index below `MaxThreads`. Indexes
are not checked; an out-of-range index is undefined behavior. An index may be
reused once its previous owner has finished, with synchronization between
owners. Readers need no index.

## LRU eviction

With `Lru` set to `write` or `access`, an insert that finds no free slot
evicts a batch of the least recently used entries, or nearly the least recently
used, and then inserts. eBPF's `BPF_MAP_TYPE_LRU_HASH` evicts a small batch the
same way.

- `write`: inserts and replaces count as uses. Readers stay write-free, but an
  entry that is only read ages out like an unused one.
- `access`: as `write`, and `lookup`/`lookup_copy` hits also count, as in eBPF.
  A hit writes the entry's stamp at most once per clock tick (a CAS that only
  moves it forward), so a hot entry's stamp line is rarely dirtied. `iterate`
  never counts. These readers write map memory, so the read-only-pages property
  below does not hold for `access` maps, and a `const` map is written too.

**Recency** is kept as coarse ticks: a shared clock advances once per
`bit_floor(Capacity/128)` inserts (1 below 256), counted per actor in batches
of at most 64. Each slot has a 32-bit stamp in a separate array (4 bytes per
slot), so entries keep the same layout in every mode and a sweep reads 16
stamps per cache line. Replace, erase, and eviction mark the old slot dead.

Ticks are 31-bit and compared circularly, so a stamp more than 2^30 ticks old
would wrap around and read as fresh. To prevent that, the actor that advances
the clock also checks that tick's share of stamps (one slot per tick below 2^26
slots) and moves any stamp older than 2^29 ticks forward to exactly 2^29, with a
CAS that never revives a dead slot. Every slot is checked once per pass of at
most `min(slot_capacity(), 2^26)` ticks, and at worst two passes apart when the
32-bit clock word wraps, so no live stamp gets
older than about 2^29 + 2^27 ticks. All entries that old count as equally
oldest, which changes nothing for eviction: the threshold sample already lumps
ages of 1023 ticks and more together.

**One eviction round** runs in the inserting actor after it releases its bucket
lock. Starting from its own sweep position, it removes entries stamped at or
before a threshold tick, each one under its bucket lock exactly like `erase`
(unlink, counter increment, unlock, `produce`). It stops as soon as the actor's
own allocation succeeds, keeps that ID reserved, and retries the insert once.
The threshold is an absolute tick, recomputed at most once per tick from a
strided sample of stamps so that it covers about the oldest two rounds of live
entries (at most a quarter of them). An evictor holding a stale clock reading
therefore cannot mistake fresh entries for old ones. If a full lap finds no
victim, the round takes a newer shared threshold, or else halves the
threshold's age against a fresh clock reading.

**Batch size.** At exhaustion `flwb` makes IDs allocatable again only a whole
block at a time, so a round evicts about one block,
`storage_t::data_per_block` entries (at least 1). Rounds in other actors run
concurrently with no global lock, but each stops at its own allocation, so even
with every actor evicting at once the shortfall is about `MaxThreads` blocks,
`lru_round = MaxThreads · data_per_block`. Block size follows `flwb`'s default
`block_total_divisor` (16 at the pinned revision): smaller blocks evict more
precisely and shrink slot-overhead rounding, but make block exchanges more
frequent. A round that evicts two blocks without allocating, or that cannot
find a victim, returns `contention`. The inserted key is then still absent, but
the entries this round already evicted stay evicted and are reported in
`info.evicted`. A round that does allocate still returns `contention` if the
bucket lock is busy on the retry; it keeps the reserved ID, and its evictions
likewise stay.

**Reporting evictions.** `UpdateInfo::evicted` counts what a call removed, on
every result. If a call evicts and then returns `ok` for a replace, `contention`,
`exists`, or `absent`, it still reports the victims it already removed, so
summing over calls is exact: with no erases, successful inserts of new keys
minus live entries equals reported evictions. An insert that finds a slot
reports 0; an insert into a full map reports its whole round, normally about one
block and up to two. Sum it over a window to measure eviction pressure; the map
keeps no clock or window of its own.

Eviction is approximate: ticks are coarse, threshold samples are statistical,
and a reader's stamp can race with recycling and refresh another key. In tests,
one actor streaming unique keys evicts in insertion order, and entries refreshed
more often than every few percent of `Capacity` inserts are never evicted.

Only inserts that lack a slot evict. `update<2>`, replaces, `exists`/`absent`
results, and inserts after erases that left fewer than `Capacity` entries live
behave as in an `off` map. If the key appeared while an actor was evicting, the
retry reports `exists` (or replaces, for `update<0>`) after the evictions, which
`info.evicted` reports, and the actor keeps its reserved ID (at most one per
actor) for its next insert.

## Keys and values

`K` and `V` must be trivially copyable and default constructible; fixed arrays
work. Keys are hashed and compared by their **entire object bytes**, including
padding, matching BPF key identity: initialize padding consistently, `+0` and
`-0` differ, identical NaN bytes match. Key/value arguments must stay stable
during an operation, and stored keys never change while published.

Hashing is an in-header, fixed-key-size specialization of
[rapidhash V3 Nano](https://github.com/Nicoshev/rapidhash/tree/1ae7842f59f25929a338e5a76e3fa350673e48e1)
with a compile-time seed of zero. Short keys use bounded `memcpy` word loads, so
packed and unaligned keys work; 12/13-byte keys reuse 32-bit words to avoid wide
loads across freshly stored fields. Words are read in native byte order: values
match upstream on little-endian targets and differ (with equal quality) on
big-endian ones. Hash values never leave the process.

## Synchronization

Readers (`lookup`, `lookup_copy`, `iterate`) take **no locks** and **write no map
memory** (except LRU stamps in `access` maps). They walk the chain optimistically and accept a result only if the
bucket's 32-bit mutation counter is the same at the start and end. The counter is
also checked before every chain step, so a walk that strays into a recycled
entry stops at once. A change causes a retry, never a false miss. Readers never
wait for writers, not even a paused one, but can retry indefinitely under
continuous writes (lockless, not wait-free). A single read must not span 2^32
writes to its bucket.

Each write makes exactly one shared link store (head or `next`), then increments
the bucket counter once, before the old slot can be recycled. Insert and replace
fully initialize the new entry first; inserts go at the chain tail. A reader thus
sees the chain either before or after that store, and both are valid.

Memory ordering:

- Links and counters use release stores; reader loads of them use acquire.
- A new entry's hash and `next` are relaxed stores after a release fence. The
  fence does not publish the entry (the release link store does). It ensures a
  reader still holding a recycled slot that sees new hash or `next` values also
  sees the earlier counter increment, so its validation fails.
- Keys and values are copied and compared with plain `memcpy`/`memcmp`; only
  links, hashes, and counters are atomic, so an index is never torn. Readers
  issue an acquire fence before the final counter check, so a torn copy always
  fails validation.
- Concurrent plain copies of a slot being rewritten are formally a C++ data race.
  The map relies on GCC/Clang behavior on supported targets, as typical seqlocks
  do. ThreadSanitizer reports these by design and is not used.

Recycling needs no reclamation scheme: the unlink always precedes reuse, through
`flwb`'s block exchange or the spare returned by `rotate`, and entries are never
freed while the map exists.

**Pointer lifetime.** A `lookup()` pointer stays a valid address, but its
contents can change after replace, erase, and reuse, and can then show another
key's value. There is no grace period. In LRU maps any insert that evicts,
including the caller's own next insert, can also recycle the slot behind a
pointer, so every insert must be treated as a possible erase of any key. In-place writes through such a pointer
bypass the counter, so `lookup_copy` and `iterate` may see them torn even when
they are atomic; the caller synchronizes those.

**Iteration** validates each key/value copy before the callback. The callback
may reenter the map or throw; changing its copy does not change the map, and
references to its arguments must not escape (copying them is fine). Each step
re-finds the previous key and restarts the bucket if it was deleted, so under
mutation entries may be missed or repeated; there are at most `slot_capacity()`
callbacks, and a quiescent pass visits every entry once. Long chains make
iteration quadratic.

## Storage and capacity

```text
buckets[BucketCount]   { head entry ID, 32-bit mutation counter }
locks[BucketCount]     writer lock per bucket, kept apart from readers' lines
flwb<Entry>            preallocated entries + per-actor allocation/recycling
spares[MaxThreads]     replacement entry ID per actor, one cache line each
                       (LRU modes add reserved ID, sweep position, insert count)
Entry                  { cached_hash, key, value, next }
lru (LRU modes only)   clock, insert counter, threshold (own cache lines),
                       stamps[slot_capacity()]
```

Links are 32-bit entry IDs; `UINT32_MAX` marks empty/end.

- **Insert** consumes an ID from `flwb` under the bucket lock. If safe consume
  returns `flwb_t::invalid`, it reports `full` without changing the map.
- **Replace** fills the actor's spare, links it where the old entry was,
  increments the counter, releases the bucket lock, and hands the old ID to
  upstream `rotate`, keeping the returned ID as the new spare. `rotate` parks
  the old ID in the actor's produce block and returns one from its consume
  block, which has been free longer; when that block is empty and fewer than
  `T` full blocks are shared, it returns the old ID itself. Replace never
  allocates, so it works when full.
- **Erase** unlinks, increments the counter, releases the bucket lock, and
  returns the ID with `produce`. No reader has to finish first. A block exchange
  may spin after the unlink, while readers already see the updated bucket and
  other writers can already lock it.

With `rotate` enabled, each actor consumes from one cached block and produces
into another; a produce block is shared only once full. Freed IDs, from erase or
replace, are therefore never reused by the same actor straight away, not even
at exhaustion: after `full`, an erase guarantees room for another insert only
once fewer than `Capacity` entries are live.

With `T=MaxThreads` and `C=Capacity` the map uses
`flwb_t<Entry,T,C+T,{.implement_rotate=true}>`: `C` live entries plus one spare
per actor. Upstream sizes blocks and slots from its default divisor (16 at the
pinned revision; `storage_t::data_per_block` and `slot_capacity()` expose the
result), guarantees `C+T` IDs, and with its default safe consume makes
`consume` return `invalid` instead of spinning when fewer than `T` full blocks
remain shared. The `T` spares are taken at construction with `consume_unsafe`
(each from its actor's initial cache, so it cannot fail), so at least `C`
inserts succeed; more may succeed depending on how free IDs sit in actor
caches. Block
exchanges use upstream's atomic rings and depend on other writers finishing
theirs. Do not touch the embedded allocator directly.

Lock ownership is not recoverable by resetting a lock after a timeout.

Supported targets: 64-bit GCC/Clang with native lock-free 8/32/64-bit atomics
and `__uint128_t`.

## Verification

`make -C tests test` uses Clang. For GCC, pin upstream's
`std::hardware_destructive_interference_size` to the tested 64 bytes (this also
silences `-Winterference-size` under `-Werror`). Use a separate `BUILD`
directory per compiler or flag set:

```sh
make -C tests test CXX=g++ BUILD=build-gcc CXXFLAGS='--param destructive-interference-size=64'
make -C tests test BUILD=build-asan CXXFLAGS='-g -fsanitize=address,undefined'
```

The tests cover allocator behavior, safe-consume exhaustion with idle actor
caches and the capacity guarantee under produce/consume churn, the `rotate`
contract at exhaustion and its delayed reuse, CRUD/flag semantics, byte-identity and backend key types, upstream hash
vectors and distribution, unaligned keys, contention, collision-chain mutation,
reentrant iteration, lock release on every result, concurrent copied-value integrity, padding and
array/underaligned copies, spare reuse, reads on read-only pages while all writer
locks are held, independent bucket writers, and concurrent full-capacity
allocation/recycling. LRU tests cover unchanged `off` layout, insertion-order
eviction and the live-count floor when streaming, survival of rewritten keys
(both modes) and of read-only keys (`access` only), unchanged non-inserting
semantics at exhaustion, exact eviction accounting across every result
(including rounds that end in `contention`), stamp ages staying bounded and
untouched keys staying evictable while the clock runs past full wraps, tiny
maps, and concurrent writers with value-checking readers at 4 and 32 actors.
Lossy-map tests cover set sizing/layout, CRUD flags, set-local `set_full`,
busy-tag contention, bytewise/unaligned keys, iteration on copies, concurrent
writers with validated readers, LRU write/access recency and eviction
accounting, LRU headroom sizing, permutation integrity under concurrent
updates, and concurrent insert/erase churn with duplicate checks.

## Benchmarks

All are opt-in and pin threads to the first available CPUs. When comparing
header versions, build identical benchmark sources with the same flags, run them
alternately on one machine, and compare medians.

- `make -C tests bench`: writer throughput and contention retries at 1/4/8
  writers. Map workloads use 4/8/12/packed-13-byte keys with 24-byte values,
  replace-only and erase/insert, building keys inside the timed loop. Allocator
  workloads compare upstream `flwb` (with the map's settings) with a tagged CAS
  free stack, for single allocate/return pairs and 1024-ID bursts that force
  block exchanges.
- `make -C tests bench-hash`: hash and successful `lookup_copy` cost for
  4/8/12/13/24/64-byte keys over 8192 precomputed keys.
- `make -C tests bench-lru`: `off` against `write`/`access` LRU at 2^20 entries
  and 4 actors, using flwb's default block sizing: inserts below capacity,
  replaces, hit/skewed/miss lookups, streaming into a full map with 1 and 4
  writers (mean and per-insert p50/p99/p99.9/max; `off` erases the oldest key
  itself), and 2 readers beside 2 streaming writers. Needs 4 CPUs;
  `BENCH_LRU_ARGS='--samples N'` (default 3).
- `make -C tests bench-lookup-flat`: native lookup only, no libbpf or
  privileges. `BENCH_LOOKUP_ARGS='--samples 3 --repeat 256'` gives a short run.
  A static binary for another machine of the same architecture:
  `make -C tests BUILD=build-static LDFLAGS=-static build-static/bench_lookup_flat`
  (needs static libc/libstdc++; avoid `-march=native`).
- `make -C tests bench-lookup`: compares `lookup()` plus a 4-byte value read
  against `bpf_map_lookup_elem()` **inside a JIT-compiled BPF program**. Needs
  libbpf ≥ 1.0 headers/libraries, `pkg-config`, Clang with a BPF target, and
  permission to load BPF programs. Build, then run with privileges:

  ```sh
  make -C tests build/bench_lookup build/bench_lookup.bpf.o
  sudo tests/build/bench_lookup   # --bpf-object FILE, --flat-only
  ```

The lookup benchmarks use 4-byte keys and values, one reader and no writers,
8,192 and 65,536 buckets, 50% and 100% occupancy, and separate all-hit and
all-miss streams. Both maps get the same insertion order and the same shuffled,
precomputed queries (disjoint hit/miss key sets); the kernel map is a
preallocated `BPF_MAP_TYPE_HASH` with a random seed. Queries run in batches of
256 and walk the whole stream. The default is one warmup plus nine samples of
1,048,576 lookups per case (`--samples N`; `--repeat N` batches, a positive
multiple of 256). Checksums, hit counts, and cursors are verified outside
timing. Output gives median ns/op, Mops/s, min/max, and a no-lookup control; the
`bpf/flat` ratio uses raw medians (above one means the native map is faster).
BPF time is the kernel's average invocation time divided by 256. The benchmark
never attaches programs, sends traffic, changes sysctls or limits, or accepts
interpreted BPF, and fails on permission errors. These are warmed throughput
numbers, not single-call latency or performance under concurrent writes.
