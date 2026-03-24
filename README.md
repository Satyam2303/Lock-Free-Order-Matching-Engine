# Lock-Free Order Matching Engine

Phase 1 establishes the memory foundation for the matching engine so steady-state execution does not request memory from the OS. Phase 2 layers a single-threaded price-time-priority matcher on top. Phase 3 adds a lock-free gateway-to-engine communication path. Phase 4 connects the hot path to a non-blocking TCP gateway. Phase 5 adds timestamping, latency histograms, and profiling hooks.

## Implemented

- `Order` is `alignas(64)` and occupies exactly one cache line.
- `FixedObjectPool<T>` pre-allocates contiguous storage and tracks reusable objects with a pointer stack.
- `MatchingEngine` stores bids and asks in `std::map<Price, PriceLevel>` containers and keeps FIFO order within each price level via a doubly-linked list of `Order*`.
- Limit-order matching walks the best opposing price, executes trades when the spread crosses, updates remaining quantities, and removes fully filled orders.
- `SpscQueue<T, Capacity>` provides a lock-free single-producer single-consumer ring buffer using cache-aligned atomic cursors and acquire/release memory ordering.
- `MatchingEngineLoop` spins in a polling loop over the SPSC queue so a gateway thread can submit, cancel, and shutdown without `std::mutex`, `sleep()`, or condition variables.
- `BinaryOrderMessage` defines a fixed 32-byte wire format for submit, cancel, and shutdown messages on the network hot path.
- `EpollTcpGateway` accepts non-blocking TCP connections with `epoll`, parses binary order frames, and pushes decoded engine commands into the SPSC queue.
- `pthread_setaffinity_np` pins the network thread and matching engine thread onto distinct CPUs to avoid scheduler-driven migration.
- `EngineCommand` and `EngineCommandResult` now carry ingress, engine-start, and completion timestamps taken from `std::chrono::high_resolution_clock`.
- `LatencyHistogram` records fixed-width nanosecond buckets and reports percentile summaries, including p99 tail latency.
- `latency_profile` drives the real network-to-engine hot path, prints end-to-end and internal latency histograms, and is suitable for `perf record`.
- A smoke test verifies pool exhaustion, slot reuse, and destructor cleanup.
- Unit tests cover full fills, partial fills, duplicate order rejection, FIFO preservation, and order cancellation.
- Threaded communication-layer tests verify cross-thread FIFO delivery and end-to-end gateway-to-engine processing.
- Network gateway tests send real binary TCP traffic over localhost and verify the pinned-thread gateway-to-engine path end to end.
- Latency measurement tests verify histogram percentile behavior and timestamp propagation through the engine loop.
- A Google Benchmark target compares `new Order()` against `FixedObjectPool<Order>::acquire()`.

## Build

```bash
cmake -S . -B build
cmake --build build -j
```

## Verify

```bash
ctest --test-dir build --output-on-failure
./build/allocation_benchmark --benchmark_min_time=0.1
./build/latency_profile --pairs 20000
```

## Perf

On a Linux machine with `perf` installed, profile the hot path with:

```bash
perf record -F 999 -g -- ./build-release/latency_profile --pairs 20000
perf report --stdio
```
