# pgbreaker Agent Guidelines

## Language

Write all source code, comments, error messages, SQL definitions and comments, tests, commit messages, `README.md`, and public documentation in **English**. Existing Chinese architecture and research notes under `docs/` remain as historical archive only.

## Architectural Redlines

`pgbreaker` is a minimal, lock-free PostgreSQL circuit breaker and SQL concurrency/QPS limiter in Pure C99 + PGXS.

- **Kernel scope**: implement only fast-fail integer-key `(query_id, db_oid, role_oid)` concurrency/trip control, lock-free GCRA QPS limiting, and (v0.2) explicit opt-in adaptive shedding. Leave SQL auditing, string/regex/AST matching, wait queues, cross-node rule sync, business scoring, and TTL scheduling to proxies or external control planes.
- **Hard core seam**: keep `src/core/` free of `postgres.h` and PG headers so it compiles standalone under ASan, UBSan, and TSan. Keep `src/pg/` as a thin adapter for PG hooks, fixed shared memory, atomic file persistence, and SQL functions.
- **Hot-path budget**: execute `ExecutorStart`/`ExecutorEnd` with zero `LWLock` acquisitions, zero `malloc`/`palloc`, and zero string operations; read a backend-local snapshot refreshed only on `rule_epoch` change, and read `CLOCK_MONOTONIC` only when the matched rule sets `max_qps > 0`.
- **Node-local state**: persist rules atomically to `$PGDATA/pg_stat/pgbreaker.rules` (temp file + `fsync` + `rename` with CRC32C) without a Background Worker, SPI, or catalog table writes, so primary and read-only hot standby nodes both support immediate local `trip()` and restart recovery.
- **Safety invariants**:
  - **No self-lock**: exempt superusers, `pg_use_reserved_connections` members (PG 16+), parallel workers, `EXPLAIN`-only execution, and nested statements; keep `pgbreaker.enabled = off` (`SIGHUP`) as an immediate hot bypass.
  - **Zero slot leaks**: record every acquired slot in the fixed-depth per-backend ledger and release across `ExecutorEnd`, xact/subxact abort callbacks, and `before_shmem_exit` with `rule_gen` validation and saturating decrement.
  - **Fail-Open**: on missing or corrupt persistence files, emit `WARNING` and start with zero rules—never block PostgreSQL startup. Rate-limit rejection logs.
  - **Control-plane discipline**: enforce `superuser()` in C (plus SQL `REVOKE` from `PUBLIC`) on all mutating SQL functions; `reset_stats()` clears cumulative counters only and preserves `active_count`.

## Verification Commands

- **Core tests (ASan+UBSan, TSan, `-O2` release; no PostgreSQL required)**: `make test-core` (override compilers with `SAN_CC=clang CORE_CC=gcc`).
- **Extension PGXS build & install**: `make && make install` (pass `PG_CONFIG=/path/to/pg_config` when non-default).
- **PostgreSQL integration, chaos, and benchmark suite**: `make test-pg`.

## Reference Pointers

- **Architecture & v2.0 spec** — read before modifying shared memory layout, matching precedence, SQL/GUC surface, or persistence format: `docs/architecture/pgbreaker-design.md` (archive, Chinese).
- **Prior art & scope rationale** — read when evaluating feature boundaries or Non-Goals: `docs/research/pg-circuit-breaker-market-and-tech-research.md` (archive, Chinese).
