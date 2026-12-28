# Blood and Rust, compared

Both versions run the same four example applications: `counter`, `chat`, `assets-d1` and
`queues-workflows`. `bench/` drives either one through its command line, HTTP and WebSockets, so
both get the same checks and the same load.

Measured on 28 December 2026: Cytra at `bc901f7` (release build), Blood 0.0.25 (`--release`), one
machine with 4 virtual CPUs (Xeon, 2.1 GHz) and 15 GB of memory, shared by the nodes, the bucket and
the load generator.

## Correctness

| Suite | Checks | Blood | Rust |
|---|--:|--:|--:|
| `counter`: storage, rollback, SQL limits, alarms, KV, R2, re-entrancy, idle actors, redeployment | 37 | 37 | 37 |
| `failover`: `kill -9` and paused nodes under load, every acknowledged write counted | 9 | 9 | 9 |
| `cron`: a trigger on two nodes runs once | 2 | 2 | 2 |
| `assets`: static assets, `_headers`, `_redirects`, D1 on two nodes | 75 | 75 | 75 |
| `chat`: WebSockets on three nodes, hibernation, lost nodes | 21 | 21 | 21 |
| `queues`: batches, delays, retries, dead letters, concurrency, crashes | 23 | 23 | 23 |
| `workflows`: steps, sleeps, retries, events, pausing, crashes | 49 | 49 | 49 |
| `sandbox`: attacks by a hostile application, in WebAssembly, SQL and native code | 98 | 98 | not run |
| `tls`: https to the bucket and from actors, refused certificates | 17 | 17 | not run |

What this does and does not show:

- The checks cover what both versions have. Streaming, outbound WebSockets and the other things in
  [What is missing](../README.md#what-is-missing) are not tested, because the Blood version lacks
  them.
- The Rust version has much more evidence behind it: a TLA+ specification, a deterministic
  simulator, fuzzers and its own tests. The Blood version has these checks and a few unit tests.
- The checks were written with the Blood version and found real faults in it. The worst: a node that
  was paused for longer than its lease answered 317 of 320 reads from its old copy after it woke up.
  The Rust version exits in that case. The Blood version now fences its actors.
- `tls` is not run on the Rust version because it accepts only the public authorities that are built
  into it, and the checks make their own. The Blood version also passes the other seven suites with
  its bucket behind https (`--tls`).
- The Blood version also passes every suite with its bucket in Moto and in MinIO, over https, and with
  a `local_s3` that refuses one request in five.
- `sandbox` is not run on the Rust version because its attacks use the interface of the Blood version's
  modules. In both versions a crash in application code ends one WebAssembly instance.

## Performance

Medians of three runs of 2 seconds per workload, one node unless the name says otherwise. No request
failed. Compare the columns, not the absolute numbers, which are this machine's.

**The tables against Rust are from before the Blood version had a sandbox.** Its actors were native
code then. [What the sandbox costs](#what-the-sandbox-costs) is measured separately below; expect the
Blood columns to be lower by about that much.

### A bucket next door

The bucket is the Rust version's own S3 server on the same machine, with objects in memory. This
shows the cost of the software itself.

| Workload | Blood req/s | Rust req/s | Blood p50 / p99, ms | Rust p50 / p99, ms |
|---|--:|--:|--:|--:|
| Entry point only, 32 clients | 92,791 | 9,266 | 0.33 / 0.62 | 3.38 / 6.59 |
| Read one actor, 1 client | 5,260 | 3,329 | 0.19 / 0.28 | 0.29 / 0.47 |
| Read 64 actors, 32 clients | 35,562 | 5,645 | 0.85 / 1.83 | 5.56 / 11 |
| Write one actor, 1 client | 2,028 | 540 | 0.41 / 0.80 | 1.75 / 2.82 |
| Write one actor, 32 clients | 3,733 | 759 | 6.00 / 38 | 41 / 54 |
| Write 64 actors, 64 clients | 11,785 | 2,294 | 4.06 / 59 | 19 / 124 |
| KV put, 32 clients | 11,358 | 1,065 | 2.18 / 11 | 29 / 40 |
| First write of 1024 new actors, 32 clients | 722 | 350 | 41 / 91 | 86 / 189 |
| Static asset, 32 clients | 188,804 | 102,086 | 0.16 / 0.38 | 0.29 / 0.88 |
| D1 point query, 32 clients | 42,893 | 6,260 | 0.65 / 1.95 | 4.99 / 9.75 |
| D1 update, 32 clients | 9,305 | 699 | 2.55 / 14 | 44 / 57 |
| WebSocket message, stored and sent back, 1 client | 2,336 | 602 | 0.35 / 0.70 | 1.60 / 2.71 |
| 3 nodes: write one actor, 1 client | 1,884 | 519 | 0.44 / 0.88 | 1.87 / 3.01 |
| 3 nodes: write one actor every 100 ms | — | — | 1.59 / 2.09 | 3.91 / 5.12 |
| 3 nodes: write 64 actors, 64 clients | 9,085 | 1,718 | 5.50 / 59 | 25 / 173 |

### A bucket 15 ms away

Every answer of the bucket is delayed by 15 ms, which is closer to a real one. The bucket is
`local_s3 --memory --delay-ms 15`.

| Workload | Blood req/s | Rust req/s | Blood p50 / p99, ms | Rust p50 / p99, ms |
|---|--:|--:|--:|--:|
| Entry point only, 32 clients | 92,863 | 9,000 | 0.34 / 0.62 | 3.48 / 6.62 |
| Read one actor, 1 client | 5,064 | 3,190 | 0.19 / 0.30 | 0.30 / 0.53 |
| Read 64 actors, 32 clients | 34,965 | 5,562 | 0.86 / 1.86 | 5.64 / 11 |
| Write one actor, 1 client | 31 | 30 | 31 / 32 | 33 / 35 |
| Write one actor, 32 clients | 517 | 30 | 62 / 63 | 1,037 / 1,047 |
| Write 64 actors, 64 clients | 1,527 | 1,014 | 33 / 62 | 47 / 215 |
| KV put, 32 clients | 372 | 29 | 62 / 309 | 1,023 / 1,166 |
| First write of 1024 new actors, 32 clients | 359 | 140 | 84 / 146 | 219 / 280 |
| Static asset, 32 clients | 187,028 | 108,187 | 0.16 / 0.39 | 0.27 / 0.94 |
| D1 point query, 32 clients | 39,675 | 6,208 | 0.68 / 2.06 | 5.04 / 9.58 |
| D1 update, 32 clients | 476 | 31 | 62 / 185 | 1,026 / 1,031 |
| WebSocket message, stored and sent back, 1 client | 31 | 30 | 31 / 32 | 33 / 33 |
| 3 nodes: write one actor, 1 client | 31 | 29 | 32 / 32 | 34 / 37 |
| 3 nodes: write one actor every 100 ms | — | — | 32 / 32 | 4.55 / 6.04 |
| 3 nodes: write 64 actors, 64 clients | 1,527 | 886 | 33 / 62 | 42 / 411 |

### A bucket behind https

The Blood version alone, with `local_s3` in memory and no delay; medians of three runs of 1.5
seconds. Connections are kept open, so what is left is the encryption. The other workloads differ
by less than their runs do.

| Workload | http, req/s | https, req/s |
|---|--:|--:|
| Write one actor, 1 client | 2,362 | 2,298 |
| Write 64 actors, 64 clients | 14,810 | 13,954 |
| 3 nodes: write one actor, 1 client | 2,082 | 1,919 |
| 3 nodes: write 64 actors, 64 clients | 11,312 | 11,027 |

### What the sandbox costs

The Blood version at `6667f1c`, where the application is a native process, against the version with the
sandbox. Three runs of each in turn, 1.5 seconds per workload, on another machine with 4 virtual CPUs.
The bucket is `local_s3 --memory`. Runs of the same program differ by 10 to 15%, so smaller differences
mean nothing.

| Workload | Native req/s | Sandbox req/s | Native p50 / p99, ms | Sandbox p50 / p99, ms |
|---|--:|--:|--:|--:|
| Entry point only, 32 clients | 77,561 | 57,339 | 0.37 / 1.00 | 0.54 / 1.20 |
| Read one actor, 1 client | 2,155 | 2,075 | 0.45 / 0.79 | 0.46 / 0.85 |
| Read 64 actors, 32 clients | 24,076 | 19,325 | 1.21 / 3.23 | 1.54 / 3.81 |
| Write one actor, 1 client | 1,165 | 1,089 | 0.75 / 1.42 | 0.80 / 1.60 |
| Write one actor, 32 clients | 2,757 | 2,335 | 7.75 / 54 | 9.33 / 63 |
| Write 64 actors, 64 clients | 8,979 | 8,088 | 6.53 / 16 | 7.42 / 18 |
| KV put, 32 clients | 6,922 | 6,373 | 3.57 / 26 | 4.03 / 18 |
| First write of 1024 new actors, 32 clients | 959 | 612 | 31 / 62 | 50 / 101 |
| D1 point query, 32 clients | 17,977 | 19,453 | 1.46 / 5.70 | 1.37 / 4.82 |
| 3 nodes: write 64 actors, 64 clients | 7,259 | 8,361 | 8.45 / 17 | 7.16 / 16 |

Start to first answer goes from 13 to 17 ms, and memory with about 1,100 actors resident from 334 to
428 MB. `cytra deploy` takes 6 seconds for `counter`, nearly all of it in clang.

The system call filter, the time limit for SQL and the check of fetched addresses came later. In four
runs in turn against the version before them, no workload got measurably slower. In the SQL engine by
itself, scans, joins and updates over 100,000 rows take up to 5% longer.

### Size and start

| | Blood | Rust |
|---|--:|--:|
| `cytra` program | 7.3 MB | 61.2 MB |
| `counter` application | 531 kB (native); now 339 kB (WebAssembly) | 173 kB (WebAssembly) |
| Start to first answer, bucket next door | 12 ms | 91 ms |
| Memory after start | 14 MB | 41 MB |
| Memory after the runs, about 1,100 actors resident | 347 MB | 382 MB |
| Restart after `kill -9` with an empty disk, to the first write | 15 s | 12 s |

The restart is nearly all waiting: both versions wait for the lease of the killed run to end, 15
seconds here.

### Why

- **Entry point and reads.** Both versions now run WebAssembly and give each request to the entry point
  a new instance, and the sandbox takes away only a part of the Blood version's lead. One reason may be
  that it does not map a new instance's memory but copies the few pages back that the last request
  wrote. Where the Rust version spends its time was not measured.
- **Many writers on one actor.** Both versions do the same work for a lone write: one upload, then one
  read of the ownership record. The Rust version finishes that before the actor takes its next event,
  so writes to one actor go one at a time. The Blood version runs the next events meanwhile, holds
  their answers, and uploads them together. KV and D1 databases are single actors too, so they gain
  the same way.
- **Lone writes on several nodes.** Here the Rust version is far ahead when the bucket is far:
  4.6 ms against 32 ms. It acknowledges a write once another node has it on disk, and uploads it
  afterwards. The next write to the same actor waits for that upload, so the gain shows only when
  writes to an actor are spaced out.
- **The local S3 server matters.** With `local_s3` from this repository and no delay, the Rust version
  did 1.3 to 7 times fewer writes per second than with its own server; the cause is unknown. That is
  why the first table uses the Rust server for both. The second table has to use `local_s3`, for its
  delay.

## Run it yourself

```sh
# The Blood version
bin/bench check
bin/bench load --s3-memory --s3-delay-ms 15

# The Rust version, after building it and its examples
bin/bench check --cytra ../cytra/target/release/cytra --examples ../cytra/examples --migrate
bin/bench load --cytra ../cytra/target/release/cytra --examples ../cytra/examples --migrate --s3-memory --s3-delay-ms 15
```

`--migrate` runs `cytra d1 migrations apply`, which is a command in the Rust version only. `--s3`
takes another S3 server; it gets the arguments of `local_s3`.
