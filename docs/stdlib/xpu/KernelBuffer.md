# KernelBuffer\<T\>

`cajeta.xpu.KernelBuffer` — unified handle to device memory, the cross-cutting
type higher-level libraries write against. Backends tag the underlying storage
handle (CUdeviceptr / hipDeviceptr_t / VkBuffer); from the user's perspective
it is one opaque type with a length and the standard upload/download/free
operations. The device memory is an owned resource tied to the handle's
lifetime via RAII: the constructor acquires it and `~KernelBuffer()` releases
it at scope exit, so forgetting to `free()` cannot leak VRAM. A launch borrows
each `KernelBuffer` argument until the next `KernelStream.sync()`; letting a
buffer reach its drop (or an explicit `free()`) while a launch still
references it is a compile error (XPU-K02). Indexing `buf[i]` is only legal
inside `@Kernel` or `@Device` functions; on the host, use the explicit
upload/download paths.

```cajeta
uint32 n = 1024;
float32[] hx = heap float32[n];
KernelBuffer<float32> x = heap KernelBuffer<float32>(n);   // allocates device memory
x.upload(hx);
// ... launch kernels that read/write x, then stream.sync() ...
x.download(hx);
// device memory freed automatically when x drops at scope exit
```

## Methods

| Signature | |
|---|---|
| `KernelBuffer(uint64 elementCount)` ⚑ | RAII constructor: allocate device storage for `elementCount` elements — the idiomatic form |
| `static #KernelBuffer<T> alloc(uint64 n)` ⚑ | Allocate a device buffer of `n` elements and return a heap handle (factory-style escape) |
| `uint64 length()` | Element count |
| `void allocate()` | Allocate device storage for this buffer's `length()` elements (pairs with direct construction) |
| `void allocate(int32 kind)` | Allocate with a chosen memory residency (a `MemoryKind` ordinal: `Device`, `Pinned`, `Unified`) |
| `void upload(T[] host)` | Host → device transfer; the host array's element count must equal `length()` |
| `void download(T[] host)` | Device → host transfer |
| `void uploadAsync(T[] host, KernelStream stream)` | Asynchronous host → device upload, enqueued on `stream`; completes by the next `stream.sync()` |
| `void downloadAsync(T[] host, KernelStream stream)` | Asynchronous device → host download, the twin of `uploadAsync` |
| `void hostStore(T[] host)` | Zero-copy host → buffer write for a host-accessible buffer (`MemoryKind.Unified` / `.Pinned`); no device transfer |
| `void hostLoad(T[] host)` | Zero-copy buffer → host read, the twin of `hostStore` |
| `void free()` | Explicit early release — idempotent escape hatch; the destructor then no-ops |
| `#KernelBuffer<T> slice(uint64 offset, uint64 count)` | Non-owning sub-buffer view over `count` elements starting at `offset`; shares this buffer's storage, which must outlive the view. Throws `RecoverableException` when `offset + count` is past this buffer's end |

⚑ = `@EntryPoint`

## Fresh memory is unspecified, and a lever makes it loud

A new buffer's contents are whatever the allocator left there: a zero page
on first touch, a previous allocation's bytes on a recycled chunk, on every
backend. A kernel that reads a region nothing wrote therefore answers
differently from run to run, and a defect of that shape can hide behind a
zero page for weeks and surface only when some unrelated code ran first.
`CAJETA_XPU_POISON=1` fills every fresh buffer with `0xFF` bytes (NaN as a
float or half, `-1` as an integer) before it is handed out, so such a read
answers NaN deterministically; `CAJETA_XPU_POISON_MIN` and
`CAJETA_XPU_POISON_MAX` (bytes, inclusive) confine the fill to a size range,
which finds the culprit buffer by its size, and `CAJETA_XPU_POISON_LOG=1`
prints each filled allocation. `MALLOC_PERTURB_` cannot stand in for this:
its allocation fill is the complement of the byte, never `0xFF`, and it
does not reach a GPU. Run a suite under the lever before trusting a
nondeterministic red to be flaky.

## Freed blocks are cached

A `Device`-kind block freed on the hip, cuda or vulkan backend is not returned
to the driver. It is kept in a per-process cache and handed to the next
allocation of its size class: requests round up to 512-byte steps below 1 MB
and 2 MB steps above, and a freed block serves any request that rounds to its
class. The driver's allocate and free cost about 0.7 ms for a 16 MB block on
gfx1151 through hip, and a fresh 64 MB block costs about 2.5 ms on RADV, which
was most of the time of every op that returned a fresh tensor; a cache hit
costs a table lookup. A cached block is idle when it is reused, because a
buffer a launch borrowed cannot be freed before its stream synced (XPU-K02).
The cpu backend keeps only its mapped blocks (1 MB and up), up to 64 MB.
Pinned and unified blocks go to the backend each time.

A block's contents are unspecified until something writes them, on every
backend. A fresh vulkan block used to arrive zeroed from the driver; a reused
one holds what its last owner left.

The cache holds at most 2 GB by default; `CAJETA_XPU_ALLOC_CACHE_MB` sets the
cap and `CAJETA_XPU_ALLOC_CACHE=0` turns the cache off for a process. A
backend allocation that fails flushes the cache and tries once more. In code,
`Device.setDeviceCache(false)` turns it off (and flushes),
`Device.setDeviceCacheLimit(bytes)` caps it, `Device.deviceCacheFlush()`
returns every cached block to the backend, and `Device.deviceCacheBytes()`
says what it holds. `Device.deviceAllocationCount()` keeps counting every
allocation, cached or not, so a test that asserts an op allocates nothing
still means that; `Device.deviceRawAllocationCount()` counts the allocations
that reached the backend, which is how a test sees a cache hit.

## See also

- Tour: [XpuTour](../../../samples/tour/xpu/src/tour/xpu/XpuTour.cajeta)
- [KernelStream](KernelStream.md) — the borrow-scope anchor for launched buffers
- [Device](Device.md) — host-side capability queries
- Source: [`runtime/src/cajeta/xpu/KernelBuffer.cajeta`](../../../runtime/src/cajeta/xpu/KernelBuffer.cajeta)
