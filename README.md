# flat hash map

Fixed-capacity concurrent hash map for shared memory, header-only gnu++23.
It uses index-linked bucket chains and embedded `flwb` storage, with no heap
allocations. The map rebinds upstream allocator cache pointers when a writer
uses a different shared-memory mapping.

## Dependency and editable files

**Editable code is limited to `flat_hash_map.h` and `tests/*`. Do not modify
other code files.** Documentation and dependency ignore rules may be maintained
in `README.md` and `.gitignore`.

`flwb.h` is an external dependency from [7244/flwb](https://github.com/7244/flwb).
Use the original upstream header without modifications and keep it in
`.gitignore`. All hash-map-specific adaptation belongs in `flat_hash_map.h`.
The tested upstream revision is `6a364d4291400ac39210f1c3049e3dee128e0c75`:

```sh
curl -fL https://raw.githubusercontent.com/7244/flwb/6a364d4291400ac39210f1c3049e3dee128e0c75/flwb.h -o flwb.h
make -C tests test
```

## Usage

```cpp
using Map = flat_hash_map<MyKey, MyVal,
  /*Capacity*/ 60000, /*MaxThreads*/ 8>;

// One creator, on fresh shared memory, before publishing it to attachers:
Map* map = new (shared_memory) Map;

auto r = map->insert(actor, key, value);
MyVal* p = map->lookup(key);       // nullptr only when absent
MyVal copy;
r = map->lookup_copy(key, copy);   // ok / absent
map->iterate([](const MyKey& k, MyVal& copied_value) {});
```

The bucket count defaults to `std::bit_ceil(Capacity)`, rounding the guaranteed
live-entry capacity up to a power of two (65,536 buckets in this example).
`BlockDivisor` defaults to 4 and is passed to upstream as
`flwb_settings_t::block_total_divisor`. For explicit sizing, the full template
argument order is:

```cpp
using TunedMap = flat_hash_map<MyKey, MyVal,
  /*Capacity*/ 60000, /*MaxThreads*/ 8,
  /*BlockDivisor*/ 4, /*BucketCount*/ 2048>;
```

`BucketCount` previously preceded `Capacity`; move it to the final position when
migrating explicit instantiations. Fewer buckets save metadata space but increase
average collision-chain length and potential writer contention. The three bucket
arrays use 16 bytes per bucket, excluding surrounding alignment padding.

Ordinary objects are ready after default construction (`Map map;`); no separate
initialization call is needed. The constructor initializes the embedded allocator
and map metadata.

## Operations and backend adaptation

- `insert(actor, key, value)`: only when absent.
- `replace(actor, key, value)`: only when present, including at full capacity.
- `upsert(actor, key, value, bool* inserted = nullptr)`: insert or replace.
- `update(actor, key, value, uint64_t flags, bool* inserted = nullptr)`:
  flags match `BPF_ANY=0`, `BPF_NOEXIST=1`, `BPF_EXIST=2`. Other flags are invalid.
- `erase(actor, key)`: delete or report absent.
- `lookup(key)`: return a value pointer; const overload returns `const V*`.
- `lookup_copy(key, out)`: sequence-validated copy, leaving `out` untouched when
  absent.
- `iterate(callback)`: weakly consistent enumeration of **copies**, with at
  most `slot_capacity()` callbacks.
- `size()`: exact when quiescent; concurrent insertions and deletions may be
  counted shortly after publication/unlink. `Capacity` is the guaranteed
  minimum number of live entries; inserts can succeed beyond it until
  the allocator reports exhaustion. `slot_capacity()` is the physical slot
  count, including allocator overhead and replacement reserves.

Results are `ok / exists / absent / full / contention / invalid`.
`error_number(result)` maps these to `0 / EEXIST / ENOENT / E2BIG / EAGAIN /
EINVAL`, without changing `errno`. The backend can translate to negative error
codes or set `errno` and return failure as its interface requires.

Mutations use try-locks: contention returns `contention`, with membership,
values, and output arguments unchanged. `full` means upstream safe consume
reported allocator exhaustion (never before `Capacity` live entries), never
merely lock contention. The backend must retry contention
where its callers require a completed operation; it must not treat contention
as an existing key, a missing key, or exhausted capacity. Invalid actor IDs and
flags report `invalid` and should not be retried.

Each bucket has its own writer lock.
Allocation and recycling call upstream `consume` / `produce`, with
`implement_safe_consume` enabled. These usually access only the actor's cache;
whole-block exchanges use the upstream atomic rings and may spin behind another
writer's unfinished exchange. The map has no capacity reservation of its own.
`contention` reports a busy bucket lock; there is no global allocation or
block-exchange lock.

## Keys and values

`K` and `V` must be trivially copyable and default constructible; fixed arrays
are supported. Keys are hashed and compared by their **entire object bytes**,
matching BPF hash-map key identity, including padding. Initialize padding
consistently or use padding-free keys. Copying key representations with
`memcpy` preserves their identity. Floating-point keys are bitwise as well:
`+0` and `-0` differ, and identical NaN representations match.

Hashing uses an in-header, fixed-key-size specialization of
[rapidhash V3 Nano](https://github.com/Nicoshev/rapidhash/tree/1ae7842f59f25929a338e5a76e3fa350673e48e1).
The parameterless constructor prepares a fixed seed of zero; the seed
participates in hashing the key bytes. Short keys use bounded `memcpy` word
loads, including packed and unaligned keys. The 12/13-byte paths reuse 32-bit
words to avoid wide loads across freshly stored fields while producing the same
upstream hash values.

The backend's packed `FiveTuple`, integer-only `RateLimitKey`, and `uint32_t`
keys work directly. Pointers inside keys or values remain the caller's
responsibility when mapping at different addresses.

Key/value arguments must remain stable for the duration of an operation.
Keys stored in the map are immutable while published.

## Synchronization and pointer lifetime

`lookup`, `lookup_copy`, and iteration acquire **no locks** and perform **no
writes to shared memory**. They optimistically traverse atomic bucket heads,
hashes, key bytes, and links, accepting a result only when the bucket's 64-bit
mutation counter is the same even number before and after the read. A changed
counter or a walk exceeding `slot_capacity()` steps causes a retry, never
a false miss. Only writers acquire bucket locks or use the allocator.

Writers initialize the unpublished entry before setting the bucket sequence odd,
then publish its index and restore an even sequence. Deletion brackets the
unlink with the same counter changes and immediately returns the old index to
the deleting actor's allocator cache. Readers can retry indefinitely under
continuous writes or wait for a paused writer's odd sequence; this is lockless
optimistic reading, not a wait-free or formal lock-free progress guarantee.
Merely holding a writer lock without starting publication does not stop readers.
As with any finite sequence counter, a read must not span a complete wrap
(2^63 bucket mutations).

Every shared metadata write uses release ordering, and optimistic metadata
reads use acquire ordering. Key/value copies use whole-object atomic stores and
loads for native lock-free 1/2/4/8-byte types whose alignment is at least their
size, including scalar wrappers and fixed arrays meeting those requirements.
Other types use bytewise atomic copies. Key comparison uses the same access
width as key publication. Release-publishing an index makes the initialized
entry visible. A reader observing a changed link also observes the preceding
odd-sequence store, causing its old snapshot to fail validation. Reading the
completed even sequence first makes preceding publication visible.

For reuse, the old unlink precedes new slot initialization through `flwb`'s
block exchange or the actor's exclusive ownership of its cache/spare. A reader
holding an old index that observes newly initialized bytes must therefore reject
the old bucket sequence. No pointer/entry reclamation domain is needed for
traversal because the entry array is never freed while the map is attached.
Plain `memcpy` is used only for local/caller-owned copies; sequence
validation alone would not make concurrent plain shared-memory copies valid
C++ accesses. See [the bytewise atomic-copy rationale](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2020/p1478r5.html).

Returned pointers retain an allocated address, but their contents may change
after replacement, deletion, and reuse. There is **no read-section or grace-
period guarantee**. Unsynchronized access through an old pointer can race with
slot initialization and can observe another key's value. This is the accepted
`flwb` value-memory contract, not a promise of a race-free C++ value snapshot.

`lookup_copy` and iteration validate their copied values against map
insert/replace/delete operations. For a value satisfying `whole_atomic_copy<V>`,
each copy is also a single atomic load: an in-place atomic update of the same
width over the entire value cannot tear. This includes a struct containing only
one `uint32_t`, updated through that member with a 32-bit atomic operation.
Such updates still bypass the bucket mutation counter and require the caller to keep
the entry present and unreplaced while using its pointer.

Smaller field updates within a whole-atomically copied value, or wider field
updates within a bytewise-copied value, do not meet this matching-width contract.
The caller owns synchronization for those cases and any multi-field snapshot
protocol. Coordinate such writes with copying or use a caller-owned field-wise
snapshot. A multi-byte value using bytewise copies is not an atomic snapshot of
in-place writes, even when those writes are individually atomic.

Iteration validates a copied key/value pair before calling the callback,
without acquiring a lock. The callback may reenter the map or throw;
changes to its value copy do not update the map. References/pointers to the
arguments must not escape the callback; copying the arguments into caller-owned
storage is allowed. Each next step searches for the previous key; if it was
deleted, traversal restarts that bucket. Under mutation, entries may be missed
or repeated. There are at most `slot_capacity()` callbacks; a quiescent traversal
visits every live entry once. Long collision chains can make iteration
quadratic, so size the bucket array for the workload.

## Storage and capacity accounting

```text
bucket_heads[BucketCount] -> Entry IDs
bucket_sequences[BucketCount] even = stable, odd = publication in progress
writer_locks[BucketCount] one writer per bucket, independent across buckets
flwb<Entry>              preallocated entries + per-actor allocation/recycling
spares[MaxThreads]       replacement Entry ID + allocator mapping base per actor
live_count, prepared hash_seed

Entry = { cached_hash, key, value, next_entry_id }
```

Bucket links and allocator free IDs are 32-bit indexes (`UINT32_MAX` is empty/end
for bucket links). Upstream's per-actor cache cursors are pointers. Every
concurrent mutation actor needs its own index below `MaxThreads`, unique across
processes. Reads do not need an actor index. Actor indexes can be reused after
the previous owner has finished all operations, with synchronization between
owners. Before using a cache through another mapping, the map rebases that
actor's four pointers using a recorded block-array base. This requires no
access to the old mapping and no reader registration or reader writes.

- An insert consumes an ID from `flwb` under the bucket lock. If upstream safe
  consume returns `flwb_t::invalid`, the insert reports `full` without changing
  the map; otherwise it publishes the entry and increments the live count.
- Replacement initializes the actor's spare, publishes it in the old entry's
  position, and makes the old ID that actor's new spare. It neither allocates
  nor changes the live count, so full-capacity replacement keeps working.
- Deletion unlinks the entry, restores an even bucket sequence, returns its ID
  with `produce`, then decrements the live count. No reader must finish
  before the entry is recycled. A required block exchange can spin after unlink;
  readers can already traverse the updated bucket during that exchange.
- IDs are never dropped, and there is no retirement queue.

Let `T=MaxThreads` and `C=Capacity`. The map instantiates
`flwb_t<Entry,T,C+T,{.block_total_divisor=BlockDivisor,.implement_safe_consume=true}>`,
requesting `C` live entries plus one replacement spare per actor. Upstream
selects the block size and physical slot count, guarantees that `C+T` IDs can be
consumed, and makes `consume` return `invalid` instead of spinning when fewer
than `T` full blocks remain shared. The `T` spares are taken at construction, so
at least `C` inserts succeed; how many more succeed depends on how free IDs are
distributed among actor caches. The map needs no allocator sizing calculation or
exhaustion proof of its own. Exchanges still depend on other writers completing
their ring operations. Do not access or mutate the embedded allocator
independently.

## Shared-memory lifecycle

Read-only participants may use `PROT_READ` mappings; only writers need
read/write mappings. Different mapping base addresses are supported by the
map's writer-cache rebasing, with the original upstream `flwb.h`. The creator
placement-constructs the map once before publishing it; attachers never construct
or reinitialize the object. The backend owns segment lifetime,
layout/build fingerprint validation, and process-death recovery. Lock ownership
is not recoverable by resetting a lock after a timeout.

Participants use the same template instantiation and build/layout. Supported
targets must have native lock-free 8/32/64-bit atomics and `__uint128_t`
(64-bit GCC/Clang targets).

## Verification

`make -C tests test` uses Clang by default. The GCC example pins upstream's
`std::hardware_destructive_interference_size` to the tested 64-byte alignment,
which also resolves GCC's `-Winterference-size` diagnostic under `-Werror`.
All participants in a shared map must agree on this alignment and layout.
Use a separate `BUILD` directory when changing compiler or sanitizer flags:

```sh
make -C tests test CXX=g++ BUILD=build-gcc CXXFLAGS='--param destructive-interference-size=64'
make -C tests test BUILD=build-asan CXXFLAGS='-g -fsanitize=address,undefined'
make -C tests test BUILD=build-tsan CXXFLAGS='-g -fsanitize=thread'
```

The tests cover allocator behavior, capacity, and safe-consume exhaustion with
full idle-actor caches,
CRUD/flag/error semantics, bytewise and
backend key types, upstream hash vectors across short/tail/block boundaries,
unaligned hashing, sequential-key distribution and a 4096-key former collision
family, guaranteed capacity and `full` reporting with idle actors, repeated full-map
replacement, forced contention, collision-chain mutation, reentrant iteration,
concurrent copied-value integrity, in-place 8/16/32/64-bit atomic updates during
copy lookup and iteration, padding preservation, underaligned/array copies,
cross-bucket spare reuse, read-only traversal while writer locks are held,
independent bucket writers, concurrent full-capacity allocation/recycling,
cache rebasing with the previous mapping inaccessible, capacity races, and
independently mapped processes doing insert/replace/delete/reuse. Shared-mapping
tests use temporary files under `/tmp/opencode` (create that directory before
running elsewhere).

## Writer benchmarks

`make -C tests bench` builds and runs an opt-in benchmark. It pins workers to
the first available CPUs and reports aggregate operations per second and
contention retries at 1, 4, and 8 writers (skipping unavailable CPU counts).
Upstream allocator spins are internal and are not counted as retries.
Map workloads use 4-, 8-, 12-, and packed 13-byte keys and 24-byte values, with
replacement-only and erase/insert traffic. Keys are constructed in the timed
loop to include the cost of hashing freshly written fields.
Allocator workloads compare unmodified upstream `flwb`
with a tagged CAS free stack, both for individual allocate/return pairs and
1024-ID bursts that force
`flwb` block exchanges. Run binaries sequentially on the same machine when
comparing builds; timings are workload- and topology-dependent.

`make -C tests bench-hash` separately measures hash throughput and successful
`lookup_copy` operations for 4/8/12/13/24/64-byte keys. It pins execution to the
first available CPU and uses 8192 precomputed keys, reporting ns/op, Mops/s, and
a checksum. For before/after comparisons, compile identical benchmark sources
against each header version with the same flags, alternate sequential runs,
discard a warmup run, and compare medians. Hash throughput is not single-call
latency; the map benchmarks capture the additional traversal and mutation costs.

## Lookup comparison with kernel eBPF

`make -C tests bench-lookup` compares `flat_hash_map<uint32_t,uint32_t,...>::lookup()`
plus a 4-byte value read with `bpf_map_lookup_elem()` **inside a JIT-compiled BPF
program**, not a userspace map-lookup syscall. It requires libbpf development
headers/libraries, `pkg-config`, Clang with a BPF target, and permission to load
BPF programs. Libbpf 1.0 or newer is required. These dependencies are opt-in;
ordinary tests are unchanged.

Build without running, then launch only the benchmark with suitable privileges:

```sh
make -C tests build/bench_lookup build/bench_lookup.bpf.o
sudo tests/build/bench_lookup
```

The `.bpf.o` file defaults to the executable's directory; override it with
`--bpf-object FILE`.

### Standalone native lookup benchmark

`bench_lookup_flat` runs only the native lookup benchmark. It shares the workload,
timing, and validation code with the comparison benchmark, but does not include
or link libbpf, build/load a BPF object, or require BPF permissions. The original
comparison executable also retains its `--flat-only` option.

```sh
make -C tests bench-lookup-flat
# Short correctness/smoke run:
make -C tests bench-lookup-flat BENCH_LOOKUP_ARGS='--samples 3 --repeat 256'
```

Build a fully static executable without running it, then copy just the binary
to another Linux PC with the same CPU architecture and a compatible kernel:

```sh
make -C tests BUILD=build-static LDFLAGS=-static build-static/bench_lookup_flat
# Run on the other PC:
./bench_lookup_flat
# Or a shorter run:
./bench_lookup_flat --samples 3 --repeat 256
```

The build machine needs static libc and C++ runtime libraries; the destination
does not need libbpf, shared runtime libraries, or `bench_lookup.bpf.o`. Avoid
`-march=native` unless the destination supports the build machine's instruction
set. The default build does not enable it. Use a separate `BUILD` directory when
changing link/compiler flags so an existing dynamic binary is not reused.

### Workloads and measurements

The benchmark uses 4-byte keys and 4-byte values, one reader, no writers, 8,192
and 65,536 buckets/max entries, 50% and 100% occupancy, and separate all-hit and
all-miss workloads. Both maps receive the same insertion order and deterministic,
shuffled, precomputed query stream; a bijective integer mixer makes hit and miss
key sets disjoint. The kernel map is ordinary `BPF_MAP_TYPE_HASH`, with default
preallocation and a random hash seed. The native map retains its normal fixed
seed and default bucket count. Different hash functions and layouts are part of
the comparison; repeat entire launches to assess kernel seed variation.

Both paths are pinned to the first available CPU and process 256 queries per
batch. BPF queries use direct global-data access, with no extra helper call per
query. The cursor advances between program invocations, visiting the **whole**
query stream rather than repeatedly timing a tiny subset. Kernel `BPF_PROG_TEST_RUN`
repeats execution without live-frame flags; programs/maps are never attached or
pinned, no network traffic is sent, and closing the object releases its FDs.
No sysctls or resource limits are changed (libbpf's automatic memlock-limit bump
is disabled). The benchmark refuses unverified/interpreted BPF execution
and fails explicitly on permission errors rather than inventing comparative results.

The default is one excluded warmup and nine samples of 1,048,576 operations per
path/case. Native/BPF order and lookup/control order alternate. `--samples N`
changes the sample count; `--repeat N` changes the number of 256-query batches
(a positive multiple of 256, at most `INT_MAX`, so every sample covers complete
query-stream cycles). Checksums, hit counts, and cursor positions are verified
after every measurement, outside timing.

Output reports median ns/op, Mops/s, lookup minimum/maximum, and separate no-lookup
controls that read the same keys and expected values. The `bpf/flat` ratio uses
**raw** medians; greater than one means the native map is faster. Controls are
diagnostics, not an exact subtractable lookup latency. Native timing uses elapsed
`steady_clock` time; BPF timing uses the kernel's average program-invocation
duration divided by 256, excluding syscall/setup and kernel rescheduling gaps.
These are warmed, amortized throughput measurements, not single-call latency or
performance under concurrent mutation. CPU/kernel/compiler/libbpf versions and
JIT code sizes are printed for reproducibility.
