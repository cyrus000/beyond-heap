# Beyond Heap

An experimental native, off-V8-heap key-value store for Node.js. Beyond Heap is
intended for large binary datasets where keeping stored payloads outside the
V8 heap and getting zero-copy Buffer views matter more than raw map speed.

> **Status:** early development. The first implementation is a single-process,
> single-threaded prototype using a native C++ hash table. It is not yet a
> production database; benchmark results are workload-specific and do not imply
> a universal performance advantage.

## Why use Beyond Heap?

For ordinary JavaScript key-value workloads, prefer the built-in `Map`: it is
simpler and was faster than Beyond Heap in our tested regular string-key
workloads. Beyond Heap is for a different tradeoff:

- Stored Buffer/Uint8Array payloads are copied into native memory, outside the
  V8 heap. This can preserve V8 heap headroom and reduce pressure from large
  binary payloads. It can make datasets larger than the V8 heap limit practical;
  on a 64-bit host with enough available memory, that could mean tens or even
  hundreds of gigabytes.
- `get()` returns a zero-copy Buffer view of the stored bytes, avoiding a
  payload copy on reads.
- The fixed-width packed API can ingest and query batches of binary records
  through one native call.

This does **not** reduce the process's total memory requirement: native
allocations still consume RAM and contribute to process RSS. Actual capacity
depends on physical memory, OS/process address-space limits, allocation success,
and the current generic map's limit of about 67 million live entries. Beyond
Heap also adds native-boundary and ownership costs, so it is not a
general-purpose replacement for `Map` or a speed optimization for every
workload. Choose it when V8 heap capacity or zero-copy binary access is the
constraint; otherwise use `Map`.

## Requirements

- Node.js 24.15 or newer
- A C++17 compiler and Python 3 (required by `node-gyp`)

## Install and build

```sh
npm install
npm run build
```

## Usage

```js
const { BeyondMap } = require('beyond-heap');

const store = new BeyondMap();
store.set('user:123', Buffer.from('hello'));
store.set('user:123:name', 'Ada');

console.log(store.get('user:123')); // <Buffer 68 65 6c 6c 6f>
console.log(store.get('user:123:name')); // 'Ada'
console.log(store.has('user:123')); // true
console.log(store.memoryUsage());

store.delete('user:123');
store.delete('user:123:name');
store.clear();
store.close();
```

For string workloads, `setMany(keys, values)` and `getMany(keys)` amortize the
JavaScript/native call boundary. `setMany` currently accepts strings only; its
arrays must have equal lengths. `getMany` returns values in key order, with
`undefined` for missing keys.

For fixed-width binary data, `setManyPacked(keyBytes, valueBytes, keyWidth,
valueWidth)` ingests records from two `Buffer`s in one native call. The key
buffer is concatenated fixed-width keys; values are concatenated fixed-width
values. Packed keys are binary byte sequences (including any padding), and
packed values are read back as `Buffer`s through `get`. Packed and regular
entries cannot be mixed in one instance; `clear()` releases the packed table
and returns it to regular mode.
In packed mode, `getManyPacked(keyBytes, output)` fills a caller-owned buffer
with one presence byte followed by the fixed-width value for each key; missing
records are zero-filled. The output buffer must be exactly
`keyCount * (valueWidth + 1)` bytes and must not overlap the key buffer.
`hasManyPacked(keyBytes, output)` similarly fills one presence byte per key,
with a caller-owned output buffer exactly `keyCount` bytes long.

In regular mode keys are strings and values may be strings or `Buffer`/`Uint8Array` instances.
String values are copied into native-owned memory on `set` and copied into V8
strings on `get`; ASCII strings use a Latin-1 fast path and non-ASCII strings
use UTF-8.
Binary values are copied into native-owned memory on `set`; `get` returns an
external `Buffer` view without copying. Mutating that view mutates the stored
value. A returned buffer safely keeps its old native storage alive if the key
is later updated, deleted, or the map is closed. `memoryUsage()` reports
current stored payload bytes and entry count; allocator/hash-table overhead
and old values retained by returned buffers are not included. Use `getCopy()`
when an independent Buffer is preferred; mutations to that result do not affect
the stored value. Call `close()` when finished. Operations after `close()` throw.

This prototype stores entries outside the V8 heap, but returned values and
input arguments still use JavaScript memory. Native allocation is not a promise
that the operating system has enough RAM or virtual address space.

## Benchmarks

The benchmark section reports **Beyond Heap throughput only**. Rates are
operations per second; comparison-package rates and memory figures are omitted.
The public API class is named `BeyondMap`.

Run the operation and scaling benchmarks:

```sh
npm run bench -- --size 100000 --iterations 7
npm run bench:megahash -- --size 1000000 --iterations 5
npm run bench:megahash -- --size 2000000 --iterations 5
```

`npm run bench` also runs comparisons internally, but the summary below includes
only Beyond Heap's rates. `npm run bench:megahash` reproduces the ideal
base-36/one-byte and standard decimal-key/96–127-byte Buffer shapes. Reports
use medians after one warmup. `get()` returns a shared zero-copy Buffer view;
`has` rates are shown separately from `get`.

### Operations at 100K entries

Apple M4, Node 26.13.1; 16-byte string values; 7 measured runs. Rates are the
median in millions of operations per second. Batch and packed operations use
different APIs and should be read separately from single-operation calls.

![Beyond Heap throughput by operation at 100K entries](docs/beyond-heap-operations.svg)

| API operation | Ops/s |
|---|---:|
| Insert | 6,751,758 |
| Overwrite | 6,161,350 |
| Successful lookup | 7,108,141 |
| Miss lookup | 9,140,837 |
| Successful `has` | 10,094,000 |
| Miss `has` | 8,865,477 |
| Delete | 6,458,193 |
| Buffer lookup | 2,327,950 |
| `setMany` | 7,234,385 |
| `getMany` | 6,481,791 |
| Packed insert | 71,892,897 |
| Packed lookup | 68,632,201 |
| Packed `has` | 70,598,584 |

### Scaling on matched workloads

Apple M4, Node 26.13.1. Rates are the median in millions of operations per
second: 5 measured runs at each size, after one warmup.

![Beyond Heap insert and get throughput at 1M and 2M entries](docs/beyond-heap-scaling.svg)

| Entries | Workload | Insert ops/s | Zero-copy `get()` ops/s |
|---:|---|---:|---:|
| 1M | Ideal: base-36 keys, 1-byte Buffer values | 5,296,996 | 2,912,914 |
| 1M | Standard: decimal keys, 96–127-byte Buffer values | 4,103,432 | 2,659,230 |
| 2M | Ideal: base-36 keys, 1-byte Buffer values | 4,928,656 | 2,761,365 |
| 2M | Standard: decimal keys, 96–127-byte Buffer values | 3,841,094 | 2,517,633 |

These are local microbenchmarks, not universal performance guarantees. Results
depend on key/value shape, Node version, hardware, and allocator behavior. The
regular API uses string keys; packed calls use fixed-width binary records in a
single native call, so their higher rates are not directly comparable.

## Development

```sh
npm test
npm run lint
```

The regular map uses linear probing over a bucket index with paged dense
entries; packed mode uses compact fixed-width records with an open-addressed
index. Optimization
decisions should follow profiling and reproducible benchmark results. Planned
work:

- Capacity and memory limits, robust allocation-failure behavior
- Better hash table and allocator designs evaluated against this baseline
- Throughput benchmarks across more workload shapes, Node versions, and platforms
- Thread-safety and worker-thread design, only after the core API is stable
- CI builds and prebuilt binaries for supported platforms

## License

MIT
