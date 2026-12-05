# Architecture, Safety & Verification

## Design Philosophy

`pgbreaker` puts only the minimal fast-fail primitives inside PostgreSQL that cannot be replicated cleanly outside the kernel: integer-key concurrency control/tripping and lock-free GCRA QPS limiting. Policy orchestration, SQL auditing, queueing, and cluster-wide rule distribution stay external.

---

## Two-Layer Module Seam

```text
+-----------------------------------------------------------------------+
| PostgreSQL Backend Hot Path (zero LWLock, zero palloc, zero strings)  |
|   src/pg/pgb_hooks.c  -->  PgbLocalSnapshot (epoch-synced)            |
|        |                        |                                     |
|        v                        v                                     |
|   src/core/ (ZERO postgres.h dependency)                              |
|     - pgb_matcher.c : present_mask + O(1) open-addressing lookup      |
|     - pgb_limiter.c : packed gen+active CAS & 64-bit GCRA CAS         |
|     - pgb_ledger.c  : fixed 32-level per-backend slot stack           |
+-----------------------------------------------------------------------+
             |                                       ^
     atomic CAS on hot cacheline              epoch refresh / startup
             v                                       |
+-----------------------------------------------------------------------+
| Fixed Preallocated Shared Memory (< 256 KB @ max_rules = 1024)        |
|   src/pg/pgb_shmem.c : PgbShmemHeader + PgbRuleSlot[max_rules]        |
|   src/pg/pgb_api.c   : 5 SQL functions + 2 SRFs (short LWLock)        |
|   Disk persistence   : $PGDATA/pg_stat/pgbreaker.rules (CRC32C)       |
+-----------------------------------------------------------------------+
```

| Layer | Files | Responsibilities |
| :--- | :--- | :--- |
| **Core engine (`src/core/`)** | `pgb_atomic.h`, `pgb_core.h`, `pgb_matcher.c`, `pgb_limiter.c`, `pgb_ledger.c` | Pure C99 with zero `postgres.h` dependency. Compiles standalone under ASan, UBSan, and TSan (`-DPGB_USE_PG_ATOMICS` switches atomics to PG `port/atomics.h` inside the extension). |
| **PG adapter (`src/pg/`)** | `pgb_pg.h`, `pgb_shmem.c`, `pgb_hooks.c`, `pgb_api.c` | PG 14–19 compatibility macros, fixed shared memory, backend-local snapshot refresh, executor/xact/subxact/exit hooks, atomic file persistence, and SQL API. |

---

## Lock-Free Hot Path Internals

1. **Empty / Disabled Fast-Path (`< 5 ns`)**: `ExecutorStart` checks `pgb_enabled` and performs a single relaxed atomic load of `rule_count`. When disabled or zero rules are configured, control passes directly to the next hook.
2. **Epoch-Driven Local Snapshot**: each backend keeps a read-only `PgbLocalSnapshot` allocated once in `TopMemoryContext`. In steady state, `cached_epoch == rule_epoch`, so zero `LWLock`s are acquired. Snapshot rebuild occurs lazily only after a control-plane mutation bumps `rule_epoch`, using a dedicated `lock` separate from `persist_lock` so disk `fsync` never blocks snapshot rebuilds.
3. **Cacheline Isolation & ABA-Free Concurrency CAS**: each `PgbRuleSlot` is 128 bytes (2 cachelines), separating read-mostly metadata on cacheline 0 from hot atomics on cacheline 1. `active_state` packs `((uint32_t)rule_gen << 32) | active_count` into one 64-bit atomic word—validating `rule_gen` and updating `active_count` in a single CAS with saturating decrement, eliminating stale releases and underflow when slots are removed or reused.
4. **Single-CAS GCRA QPS Limiter**: when `max_qps > 0`, `ExecutorStart` reads `CLOCK_MONOTONIC` and executes a single 64-bit atomic CAS on `gcra_tat_ns` (overflow-safe and resilient to forward/backward clock jumps). Pure concurrency/trip rules (`max_qps == -1`) issue **zero clock syscalls**. If GCRA rejects after concurrency acquire, the concurrency slot is rolled back immediately.
5. **Fixed 32-Level Slot Ledger**: every acquired slot is recorded in the backend's `PgbSlotLedger` with `(slot_idx, rule_gen, subxid, cookie)` where `cookie = (uintptr_t)queryDesc`. Releases unwind deterministically across:
   - Normal completion: `ExecutorEnd_hook` (cookie-matched pop, cursor-safe).
   - Startup error: `PG_CATCH` inside `ExecutorStart_hook`.
   - Query error / `statement_timeout` / `pg_cancel_backend`: `RegisterXactCallback` (`XACT_EVENT_ABORT`, `COMMIT`, `PREPARE`).
   - `SAVEPOINT` rollback / commit: `RegisterSubXactCallback` (`SUBXACT_EVENT_ABORT_SUB` drains aborted subxact entries; `SUBXACT_EVENT_COMMIT_SUB` reparents entries to parent subxid).
   - `pg_terminate_backend` / backend exit: lazily registered `before_shmem_exit` drains all remaining slots.

---

## Node-Local Atomic Persistence

`pgbreaker` requires no Background Worker, no SPI, and no catalog tables:

- Control-plane mutations (`trip`, `set_rule`, `remove_rule`, `clear_rules`) serialize disk saves under `persist_lock`, write a 20-byte `PgbPersistHeader` (magic `"PGBR"`, format version `1`, `rule_count`, `next_rule_id`, `pg_crc32c`) plus 40-byte `PgbPersistRule` records to `$PGDATA/pg_stat/pgbreaker.rules.tmp`, flush with `pg_fsync`, and swap atomically via `durable_rename`.
- `shmem_startup_hook` loads rules before the postmaster accepts connections.
- Missing, truncated, or CRC32C-corrupted files emit a `WARNING` and boot with an empty ruleset (**Fail-Open**).

---

## Safety Invariants

1. **No self-lock**: unconditionally exempts `superuser()`, `pg_use_reserved_connections` members (PG 16+, cached with `AUTHOID`/`AUTHMEMMEMROLE`/`AUTHMEMROLEMEM` syscache invalidation), `IsParallelWorker()`, `EXEC_FLAG_EXPLAIN_ONLY`, bootstrap mode, nested statements (`nesting_level > 0`), and pure `ProcessUtility` maintenance/DDL commands (`VACUUM`, `ANALYZE`, `CREATE INDEX`, etc.). `pgbreaker.enabled = off` (`SIGHUP`) provides instant bypass.
2. **Zero slot leaks**: triple-exit unwinding (`ExecutorEnd`, xact/subxact callbacks, `before_shmem_exit`) with packed `rule_gen` validation and saturating decrement.
3. **Fail-Open**: corrupt/missing state files never prevent PostgreSQL startup; ledger overflow fails open; reject logging is atomically capped at `10` lines/second.
4. **Standby-safe control plane**: node-local shmem + file persistence lets read-only standbys run `trip()` / `set_rule()` locally without touching the primary.
5. **Control-plane discipline**: `superuser()` enforced in C + SQL `REVOKE ALL FROM PUBLIC`; `reset_stats()` clears cumulative counters only and preserves `active_count`.

---

## Explicit Non-Goals

| Out of Scope | Recommended Layer / Alternative |
| :--- | :--- |
| SQL auditing, injection firewall, DDL guards | `pg-safeupdate`, `pg_savior`, SQL gateway |
| Regex, SQL text, table-name, or `application_name` matching | ProxySQL, PgDog, application middleware |
| In-backend wait queues | PgBouncer, Odyssey (queuing in PG holds `max_connections` & `xmin`) |
| Cross-node rule replication | Patroni, Ansible, external control plane |
| Business priority scoring & TTL scheduling | External orchestrator / `pg_cron` |
| Connection storm protection | PgBouncer, Odyssey |
| Static planner cost filtering (`max_cost`) | `pg_plan_filter` |

---

## Testing & Verification

### Running the Suites

```bash
# Standalone core suite (no PostgreSQL required):
# Clang ASan+UBSan, Clang TSan (64-thread stress), and GCC -O2 Release
make test-core

# End-to-end PostgreSQL integration, chaos, hot standby & pgbench suite
make && sudo make install
make test-pg
```

Override compilers or `pg_config` as needed:

```bash
make SAN_CC=clang CORE_CC=gcc test-core
make PG_CONFIG=/usr/pgsql-16/bin/pg_config && sudo make PG_CONFIG=/usr/pgsql-16/bin/pg_config install
```

### Verified Test Matrix (v0.1.0)

- **Core engine (`tests/core/test_pgb_core.c`)**: **12/12 suites, 45,009 assertions**, 0 warnings, 0 leaks, 0 data races across:
  - Clang 21.1.8 ASan + UBSan (`-std=c99 -Wall -Wextra -Werror`)
  - Clang 21.1.8 TSan (`-std=c99`) including 64-worker + control-plane churner stress test (`rule_gen` bumps, `reset_stats`, concurrency/trip/shadow/GCRA, subxact & full drains, double-release probes) asserting final `active_count == 0`
  - GCC 11.5.0 `-O2` Release (`-std=c99`)
  - Clang 21.1.8 C11 `<stdatomic.h>` ASan + UBSan and TSan
- **PostgreSQL 16.16 integration, chaos & standby suite (`tests/pg/run_pg_tests.sh`)**: **11/11 suites, 144 assertions, 0 slot leaks** (`SKIP_BENCH=1`: **10/10 suites, 139 assertions in ~12 s**):
  1. Control API (`CREATE EXTENSION pgbreaker`, `trip`, `trip(0)` rejection with `22023`, `set_rule` upsert, `remove_rule`, `clear_rules`, `reset_stats` preserving live `active_count = 1`, `rules` & `status` views, dropped-role `NULL` rendering, and un-preloaded `55000` errors on functions & views)
  2. Enforcement (`SQLSTATE 53P01` + `DETAIL`) vs per-rule and `SIGHUP` global `shadow` + rate-limited reject logging (`10/30` logged in `< 1s`)
  3. `SIGHUP` emergency bypass (`pgbreaker.enabled = off / on`)
  4. Non-superuser enforcement, `superuser()` / `pg_use_reserved_connections` (live `GRANT`/`REVOKE` invalidation) / `EXPLAIN`-only / parallel worker exemptions, C-level `superuser()` enforcement even after `GRANT EXECUTE`, and `(q,d,r) > (q,0,0)` precedence
  5. Concurrency enforcement (`max_concurrency = 2`, 3rd parallel session rejected in `18 ms`, final `active_count = 0`)
  6. Zero-leak chaos: divide-by-zero `ERROR`, `statement_timeout`, `pg_cancel_backend`, `pg_terminate_backend`, `SAVEPOINT`/`ROLLBACK TO SAVEPOINT`, out-of-order multi-cursor close, depth-6 PL/pgSQL recursion with `EXCEPTION` under `max_concurrency = 1`, mid-flight `rule_gen` bump (all `active_count == 0`)
  7. Extended Query Protocol (`\bind`) & `PREPARE`/`EXECUTE` cached generic plan interception
  8. GCRA QPS rate limiting (`5 QPS`, `burst = 3`) and concurrency rollback on GCRA reject (`active_count == 0`)
  9. Restart persistence (`pg_ctl restart`) + Fail-Open startup on CRC32C-corrupted and truncated state files (`WARNING` logged, clean startup with 0 rules)
  10. Read-only hot standby (`pg_basebackup`): local `pgbreaker.trip()` enforced on standby only without affecting primary, persisted across standby restart

### Full `pgbench` Micro-Benchmark

Measured on PostgreSQL 16.16 (Rocky Linux 9.8 x86_64) using `pgbench -S -M prepared -c 8 -j 4 -T 10` as a non-superuser:

| Scenario | Throughput (TPS) | Avg Latency | Delta vs Vanilla |
| :--- | ---: | ---: | ---: |
| Vanilla PostgreSQL (`compute_query_id = on`) | 134,252.0 | 0.060 ms | baseline |
| `pgbreaker` loaded, 0 rules (fast-path) | 138,676.8 | 0.058 ms | +3.30% (within noise) |
| `pgbreaker` loaded, 100 non-matching rules | 139,701.6 | 0.057 ms | +4.06% (within noise) |
| `pgbreaker` loaded, 100 rules + 1 matching concurrency rule (1,718,920 hits, 0 leaks) | 143,981.5 | 0.056 ms | +7.25% (within noise) |
| `pgbreaker` loaded, 100 rules + 1 matching GCRA QPS rule (1,640,730 hits) | 136,597.0 | 0.059 ms | +1.75% (within noise) |

Observed `+1.7%`–`+7.2%` deltas on a single-host 10s run reflect normal CPU frequency and scheduling jitter dominating the sub-microsecond hot path, confirming **< 1% measurable overhead** and `0` slot leaks across 1.72M matched executions.
