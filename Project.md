# Lock-Free Order Matching Engine Project

## 1. Project Summary

This project is a low-latency order matching engine prototype written in modern C++. It was built in five phases:

1. Phase 1: fixed-size memory foundation
2. Phase 2: single-threaded matching engine
3. Phase 3: lock-free communication layer
4. Phase 4: non-blocking networking gateway
5. Phase 5: latency measurement and profiling hooks

The central goal is to minimize latency on the hot path by:

- avoiding heap allocation for `Order` objects during steady-state execution,
- keeping critical data aligned to cache-line boundaries,
- using lock-free single-producer/single-consumer communication,
- using non-blocking Linux networking with `epoll`,
- pinning hot threads to dedicated CPUs,
- measuring internal and end-to-end latency with nanosecond timestamps.

## 2. End-to-End Data Flow

```text
TCP client
  -> epoll network thread (CPU 1)
  -> parse 32-byte BinaryOrderMessage
  -> enqueue EngineCommand into lock-free SPSC queue
  -> polling matching-engine thread (CPU 2)
  -> submit/cancel on MatchingEngine
  -> produce MatchEvent + EngineCommandResult
  -> latency histogram + report
```

## 3. Core Design Choices and Their Numerical Impact

| Item | Value | Impact |
| --- | ---: | --- |
| `Order` size | 64 bytes | Exactly 1 cache line per order |
| `Order` alignment | 64 bytes | Reduces false sharing risk |
| `PriceLevel` size | 64 bytes | Exactly 1 cache line per price level |
| `PriceLevel` alignment | 64 bytes | Cleaner cache behavior for book state |
| Wire message size | 32 bytes | Fixed-size hot-path parser |
| Benchmark pool size | 1,048,576 orders | Large steady-state allocation benchmark |
| Profile queue raw slots | 65,536 | Ring buffer backing array size |
| Profile queue usable slots | 65,535 | One slot sacrificed to distinguish full vs empty |
| Histogram bucket width | 64 ns | Fine-grained latency buckets |
| Histogram bucket count | 16,384 | Tracks up to 1,048,576 ns before overflow |
| Profile workload | 20,000 matched pairs | 40,000 accepted orders total |
| CPU pinning | network: CPU 1, engine: CPU 2 | Prevents migration between hot threads |

## 4. Phase-by-Phase Explanation

### Phase 1: High-Performance Memory Foundation

Files:

- `include/order_matching/order.hpp`
- `include/order_matching/fixed_object_pool.hpp`
- `benchmarks/allocation_benchmark.cpp`

What was built:

- `Order` is `alignas(64)` and occupies exactly 64 bytes.
- `FixedObjectPool<T>` pre-allocates contiguous storage and reuses objects with a pointer stack.
- Benchmark compares `new Order()` against `FixedObjectPool<Order>::acquire()`.

Measured impact on this machine:

| Allocation path | CPU time |
| --- | ---: |
| `new Order()` | 17.7 ns |
| `pool.acquire()` | 3.71 ns |

Derived impact:

- Absolute savings: `17.7 - 3.71 = 13.99 ns` per allocation
- Relative reduction: `13.99 / 17.7 = 79.0%`
- Speedup: `17.7 / 3.71 = 4.77x`

Interpretation:

- The object pool is materially faster than the general-purpose allocator for this hot object.
- Keeping `Order` at exactly 64 bytes means one order maps to one cache line, which improves locality and reduces cross-thread cache interference later in the pipeline.

### Phase 2: Core Matching Engine

Files:

- `include/order_matching/matching_engine.hpp`
- `tests/matching_engine_tests.cpp`

What was built:

- Two books: `std::map<Price, PriceLevel>` for bids and asks
- Each `PriceLevel` keeps a FIFO doubly-linked list of `Order*`
- Matching logic for limit orders
- Cancellation support

Operational complexity:

| Operation | Complexity |
| --- | --- |
| Best bid / best ask lookup | `O(1)` from `map.begin()` |
| Book non-crossing limit order | `O(log P) + O(1)` |
| Cancel order | average `O(1)` id lookup + `O(log P)` level lookup + `O(1)` unlink |
| Match incoming order | `O(F)` over fills, plus `O(log P)` when price levels are erased |

Where:

- `P` = number of active price levels
- `F` = number of resting orders actually matched

Interpretation:

- The engine is efficient for price-time-priority matching.
- FIFO fairness is preserved inside each price level by linked-list order.

### Phase 3: Lock-Free Communication Layer

Files:

- `include/order_matching/spsc_queue.hpp`
- `include/order_matching/engine_loop.hpp`
- `tests/communication_layer_tests.cpp`

What was built:

- Ring-buffer SPSC queue
- Cache-line-separated atomic `head` and `tail`
- Acquire/release memory ordering
- Busy-spin engine polling loop with no mutexes and no sleeps

Numerical impact:

- Queue usable capacity = `Capacity - 1`
- In the profiling binary, usable command capacity is `65,535`
- No lock acquisition on the gateway-to-engine hot path

Interpretation:

- The communication path removes mutex contention between the network producer and engine consumer.
- The tradeoff is deliberate CPU burn while idle in exchange for lower wake-up latency.

### Phase 4: Networking Gateway

Files:

- `include/order_matching/network_protocol.hpp`
- `include/order_matching/network_gateway.hpp`
- `include/order_matching/cpu_affinity.hpp`
- `tests/network_gateway_tests.cpp`

What was built:

- Linux-native `epoll` TCP gateway
- 32-byte binary message format
- Non-blocking socket accept/read path
- CPU pinning with `pthread_setaffinity_np`

Binary message layout:

- `type`: 1 byte
- `side`: 1 byte
- `order_type`: 1 byte
- `flags`: 1 byte
- `instrument_id`: 4 bytes
- `order_id`: 8 bytes
- `price_ticks`: 8 bytes
- `quantity`: 4 bytes
- `reserved`: 4 bytes

Total: `32 bytes`

Interpretation:

- A fixed-width protocol avoids variable-length parse overhead.
- Pinning the network thread to CPU 1 and the engine thread to CPU 2 reduces scheduler-induced migration and cross-core jitter.

### Phase 5: Measurement and Latency Profiling

Files:

- `include/order_matching/timing.hpp`
- `include/order_matching/latency_histogram.hpp`
- `tools/latency_profile.cpp`
- `tests/latency_measurement_tests.cpp`

What was built:

- Nanosecond timestamp at network ingress
- Nanosecond timestamp at engine dequeue/start
- Nanosecond timestamp at command completion
- Fixed-bucket histogram with percentile reporting

Latency definitions:

- End-to-end latency = `completion_timestamp_ns - ingress_timestamp_ns`
- Internal matching latency = `completion_timestamp_ns - engine_start_timestamp_ns`

## 5. Current Measured Results

### Environment

From the latest benchmark run:

- CPU threads reported: `8 x 2419.2 MHz`
- L1 data cache: `48 KiB x4`
- L1 instruction cache: `32 KiB x4`
- L2 cache: `1280 KiB x4`
- L3 cache: `8192 KiB x1`
- OS: Ubuntu 24.04.4 LTS inside WSL2
- Kernel: `6.6.87.2-microsoft-standard-WSL2`

### Allocation Benchmark

Latest release benchmark:

- `BM_NewOrder`: `17.7 ns`
- `BM_PoolAcquire`: `3.71 ns`

Impact:

- Pool acquisition is `4.77x` faster than heap allocation for this object.
- Allocation latency drops by `79.0%`.

### Latency Profile

Latest release profile run:

- `matched_orders`: `20000`
- `accepted_orders`: `40000`
- `rejected_orders`: `0`
- `trade_events`: `20000`
- `network_affinity`: pinned
- `engine_affinity`: pinned
- `observed_network_cpu`: `1`
- `observed_engine_cpu`: `2`

End-to-end latency:

- average: `119,977.92 ns`
- minimum: `174 ns`
- p50: `256 ns`
- p90: `452,352 ns`
- p99: `1,775,725 ns`
- maximum: `1,775,725 ns`

Internal matching latency:

- average: `69.77 ns`
- minimum: `45 ns`
- p50: `64 ns`
- p90: `128 ns`
- p99: `128 ns`
- maximum: `10,471 ns`

Target comparison:

- Desired internal target: `< 1,000 ns`
- Measured internal p99: `128 ns`
- Headroom to target: `1,000 - 128 = 872 ns`
- Internal p99 is `1000 / 128 = 7.81x` better than the 1 microsecond target

Histogram overflow impact:

- Histogram tracks up to `1,048,576 ns`
- Latest run overflow count: `1,120`
- Overflow share: `1,120 / 20,000 = 5.60%`

Interpretation:

- Internal engine work is very fast and comfortably below the 1 microsecond target.
- End-to-end latency is much noisier in this WSL2 environment. The large tail is dominated by the platform and network/virtualization behavior, not by the matching logic itself.

## 6. Verification Status

Latest verification:

- `5 / 5` tests passed
- Total test time: `0.03 sec`

Test coverage includes:

- object pool behavior
- matching behavior
- communication layer behavior
- network gateway behavior
- latency instrumentation behavior

## 7. Practical Impact of the Architecture

### What the numbers say clearly

1. The custom pool is worth keeping.
   It removes roughly `13.99 ns` from every hot allocation and gives a `4.77x` speedup over `new`.

2. The matching engine itself is already very fast.
   Internal p99 is `128 ns`, which is well inside the `< 1 us` target.

3. The real bottleneck is not the matcher.
   The end-to-end tail in WSL2 grows into hundreds of microseconds and even milliseconds, while internal matching stays sub-microsecond.

4. CPU pinning is functioning.
   The network thread stayed on CPU `1` and the engine thread stayed on CPU `2` in the measured run.

5. The current prototype is strong for engine research, but not yet a production exchange stack.
   It demonstrates the right low-latency structure, but several remaining container allocations and environment constraints still matter.

## 8. Current Limitations

1. `std::map` and `std::unordered_map` still allocate container nodes dynamically.
   This means the project does not yet fully satisfy the strongest possible “no OS allocation anywhere in execution” requirement.

2. The wire format is host-endian.
   It is fast locally, but not portable across architectures without explicit byte-order handling.

3. `perf` is unavailable in this environment.
   The current WSL2 image has no working `perf` binary installed for kernel `6.6.87.2-microsoft-standard-WSL2`.

4. End-to-end latency on WSL2 is noisy.
   The internal engine measurements are trustworthy for code-path cost, but the network-facing tail latency is strongly affected by virtualization and host scheduling.

## 9. Recommended Next Improvements

1. Replace `std::map` and `std::unordered_map` with allocator-aware or arena-backed containers.
2. Add explicit network byte-order encoding/decoding.
3. Run the same profile on native Linux with `perf` available.
4. Add market order support and richer exchange semantics.
5. Add a standalone daemon mode so the gateway can be exercised externally by another client process.

## 10. How to Run the Project

Build:

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j
```

Run tests:

```bash
ctest --test-dir build-release --output-on-failure
```

Run the allocation benchmark:

```bash
./build-release/allocation_benchmark --benchmark_min_time=0.1s
```

Run the latency profile:

```bash
./build-release/latency_profile --pairs 20000
```

If `perf` becomes available on a native Linux machine:

```bash
perf record -F 999 -g -- ./build-release/latency_profile --pairs 20000
perf report --stdio
```
