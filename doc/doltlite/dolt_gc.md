# dolt_gc

Reclaim chunks no branch, tag, commit, or working set can reach. Dolt:
[dolt_gc](https://docs.dolthub.com/sql-reference/version-control/dolt-sql-procedures#dolt_gc).

## Synopsis

```sql
SELECT dolt_gc();
-- 12 chunks removed, 45 chunks kept
SELECT dolt_gc('--concurrent');    -- writers wait only for the final pass
VACUUM;                            -- same thing
VACUUM INTO '/path/compact.db';    -- compacted copy, source untouched
```

## Behaviour

Stop-the-world mark and sweep over every ref, commit, catalog, working set,
and prolly node, then a rewrite of the file holding only live chunks. Safe to
run at any time and idempotent. Deleted history becomes unreachable when its
last ref goes (`dolt_branch('-D')`, `dolt_tag('-d')`, `dolt_reset('--hard')`),
so space returns on the next `dolt_gc`. Collection is manual: unreachable
chunks occupy space until then. Automatic chunk-WAL checkpoints are separate
from GC.

Traversal queues each reachable chunk once and reuses consumed queue slots.
Its queue buffers stay below 64 MiB; larger frontiers spill to a temporary
file and continue within the same operation. This bounds traversal buffering,
not total GC memory: the visited hashes and chunk indexes still scale with
the number of chunks. The original database remains authoritative until the
complete compacted replacement is ready.

`VACUUM` on a DoltLite database runs the same collection; `PRAGMA
wal_checkpoint` does too. `VACUUM INTO` writes a compacted DoltLite-format
copy; `:memory:` as the destination is refused. On an in-memory database the
result is `0 chunks removed, 0 chunks kept (in-memory)`.

| Error | Cause |
|---|---|
| `gc requires exclusive access`, `database is locked by another connection` | a peer holds a write transaction; retry after it commits |
| `cannot VACUUM from within a transaction` | as in SQLite |
| `attempt to write a readonly database` | `query_only` or `immutable=1` |

An open reader in another process finishes safely while GC runs; readers
never see a half-rewritten file.

`dolt_gc()` only marks chunks reachable from this database's own refs and is
unaware of external `--lazy` clones. If an origin rewrites or drops history
(for example with `dolt_reset('--hard', ...)` or `dolt_push(..., '--force', ...)`)
and then runs `dolt_gc()`, uncached chunks still referenced by existing lazy
clones are reclaimed and become unreadable there. See
[Lazy Clones and Origin Garbage Collection](remotes.md#lazy-clones-and-origin-garbage-collection).

## `--concurrent`

`dolt_gc('--concurrent')` marks and copies what the refs reach at one moment
without holding the graph lock, so writers in this and other processes go on
meanwhile. It then takes the lock, marks and copies only what changed since,
and replaces the file. What a peer dropped between the two passes is kept
until the next collection. On a 1.5 GB store writers waited 0.7 s instead of
9.2 s.

The copy is `<db>-gc-ctmp`, guarded by `.<db>-gc-ctmp-lock`, both removed
when it finishes. A copy left by a crash is reused by the next concurrent
collection. A second concurrent collection that finds the copy taken, or a
first pass that fails or cannot account for every chunk, falls back to the
stop-the-world collection. One interrupted before the final pass, or without
room for its copy, ends there instead, with the database as it was. The copy
is synced as it's written, so the final pass syncs only what it adds, and
writers don't wait for one large sync. With a statement or transaction open on the
connection it refuses exactly as `dolt_gc()` does. Any other option is
`dolt_gc: unknown option`.

A program that queues its own writers registers
`doltlite_gc_hook(db, xHook, pArg)` on the collecting connection. It's told
when the first pass has its starting point (`DOLTLITE_GC_STARTED`: writers
may go on) and before the final pass takes the lock (`DOLTLITE_GC_LOCKING`,
with the first pass's result: other than `SQLITE_OK`, a stop-the-world
collection follows). It may block, and a nonzero answer ends the collection
with `SQLITE_ABORT`.

Building with `-DDOLTLITE_GC_CONCURRENT_DEFAULT` makes `dolt_gc()` concurrent;
`test/run_gc_concurrent_variant.sh <build-dir>` runs every suite that calls
`dolt_gc()` against such a build.

## See also

[concurrency.md](concurrency.md), [storage-format.md](storage-format.md),
`test/doltlite_vacuum.sh`, `test/doltlite_gc_concurrent.test`,
`test/gc_concurrent_test.c`.
