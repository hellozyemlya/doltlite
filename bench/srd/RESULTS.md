# DoltLite for srd: benchmark results

The test machine is an Apple M1 Pro (10 cores, 16 GB) running Node v26.14.0. The engine is this fork (v0.51.17 plus the `srd-improvements` changes), through the `doltlite-node` binding with `createFunction` and interrupt support. The table `e_item` has 100,000 rows of about 300 bytes each.

To reproduce:

```sh
DL=../doltlite-node node --expose-gc bench/srd/bench.cjs all --rows 100000 --seconds 3 --dir /tmp/b
```

The raw output is in `results-100k.jsonl`.

## Disk

"Retained" means bytes still in the file after `dolt_gc`.

| What                                                | Cost                                                                                    |
| --------------------------------------------------- | --------------------------------------------------------------------------------------- |
| 100k rows, freshly loaded                           | 209 MiB before GC, **29 MiB after** (303 B/row)                                          |
| A branch                                            | **47 B** retained, 0.18 ms                                                               |
| A tag                                               | **76 B** retained, 0.19 ms                                                               |
| A branch commit with 1 changed row                  | 11 KB retained (one path of prolly nodes), 275 KB of file growth before GC               |
| …with 10 / 100 / 1,000 / 10,000 scattered updates   | 89 KB / 676 KB / 4.2 MB / 19.7 MB retained (8.9 KB / 6.8 KB / 4.2 KB / 2.0 KB per row)   |
| …with 1,000 inserts                                 | 5.8 MB                                                                                   |
| 10 branches with 100 updates each, committed        | 6.9 MB                                                                                   |
| Dropping 99 branches and 100 tags, then GC          | 65 → 58 MiB, GC took 209 ms                                                              |

Branches and tags are free. A change costs one tree path per changed row until neighbouring rows share pages, and it's the same whether the change is on a branch or on `main`. Between GCs the file grows about 2.5× faster than the retained size, so srd should keep running GC (it can now run concurrently, see below).

## RAM

| What                                                     | Cost                                                             |
| -------------------------------------------------------- | ---------------------------------------------------------------- |
| An open connection                                       | ≈0 MiB until it reads; 2 fds; 0.34 ms to open                    |
| 2,000 connections in one process                         | +343 MiB RSS, 4,000 fds                                          |
| A worker thread with its own connection, after a full scan | 8.5 MiB (6 workers) to 21 MiB (16 workers) with the default 64 MiB cache |
| …with `cache_size` at 16 MiB / 4 MiB                     | 4.9 MiB / 1.2–3.8 MiB                                            |

RAM is the page cache. Each connection gets up to 64 MiB, so a pool of N readers costs up to N × 64 MiB at worst. srd should set `cache_size` per role: large for the writer, small for readers.

## Concurrency

Readers use one connection per worker thread.

| Load                              | 1 worker   | 4 workers  | 8 workers | 16 workers |
| --------------------------------- | ---------- | ---------- | --------- | ---------- |
| Point read by id (ops/s)          | 215k       | **579k**   | 495k      | 463k       |
| Range of 20 rows (ops/s)          | 27k        | 103k       | 177k      | 185k       |
| Full aggregate over 100k rows (ops/s) | 41 (24 ms) | 151        | 258       | 219        |

Reads scale nearly linearly up to the core count, with no lock contention (`busy` = 0 everywhere).

Writers: there is one writer at a time, as in SQLite.

| Load (ops/s, p50, p99)    | Busy handler, separate connections   | In-process queue (srd's model)     |
| ------------------------- | ------------------------------------ | ---------------------------------- |
| 1 insert writer           | 5,067, 0.12 ms, 1.9 ms               | —                                  |
| 4 insert writers          | 5,081, **763 ms**, 3,050 ms          | 1,155, 0.26 ms, 61 ms              |
| 8 insert writers          | 4,367, 406 ms, 3,250 ms              | 1,604, 0.24 ms, 124 ms             |
| 1 update writer           | 1,715, 0.46 ms, 3.0 ms               | —                                  |
| 4 update writers          | 1,215, **1,607 ms**, 3,267 ms        | 319, 1.2 ms, 87 ms                 |
| 4 writers on own branches | —                                    | 283, 3.7 ms, 87 ms                 |
| 8 point readers + 1 writer | readers 86k/s (p99 1.8 ms), writer 490/s | —                              |

The busy handler gives throughput to one writer at a time and starves the rest for seconds. srd's single writer is fair but, in this bench, hands the lock between threads through `Atomics.wait`. That handoff is what costs the throughput. srd's real writer is one connection on one thread, so it gets the single-writer column: about 5k inserts/s and 1.7k updates/s, each its own transaction. Writers on different branches still share the one graph lock, so branches don't add write throughput.

## Operations

| Operation                                              | p50                       |
| ------------------------------------------------------ | ------------------------- |
| `dolt_commit` after 1 / 100 updates                    | 0.45 ms / 3.3 ms          |
| Checkpoint (commit + tag)                              | 0.44 ms                   |
| `dolt_branch`, `dolt_branch -D`                        | 0.11 ms                   |
| Open a connection on a branch (`file.db/<branch>`)     | 1.8 ms                    |
| Open a tag detached and read it (`file.db/<tag>`)      | 1.7 ms                    |
| `ATTACH` a branch, read, `DETACH`                      | **0.15 ms**               |
| `dolt_at_e_item('<tag>')` point read                   | 0.18 ms                   |
| `dolt_diff_e_item` between two tags                    | 0.51 ms                   |
| `reset --hard` a branch to `main`                      | 1.5 ms                    |
| `dolt_gc`, idle 100k store: plain / `--concurrent`     | 170 ms / 113 ms           |

## Concurrent GC (this fork)

| Store                 | Plain `dolt_gc`: writers blocked | `dolt_gc('--concurrent')`: longest writer stall |
| --------------------- | -------------------------------- | ----------------------------------------------- |
| 1M rows, 1.5 GB file  | 9.2 s (5.9 s mark, 2.4 s rewrite) | **0.7 s**; integrity ok, every write kept       |
| Idle store            | —                                | about 29 ms under the lock                      |

With `--concurrent`, GC marks and copies everything reachable without holding the lock. It then takes the graph lock only to mark and copy what changed in the meantime, and swaps the file. That makes srd's `gcExclusive` path unnecessary.
