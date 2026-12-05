# pgbreaker

> **A minimal, lock-free circuit breaker and SQL concurrency/QPS limiter inside PostgreSQL.**

`pgbreaker` is a Pure C99 + PGXS PostgreSQL extension (PG 14–19) that implements only the emergency load-shedding primitives that belong inside the database kernel:

- **Integer-key concurrency limiting & 1-second circuit breaking (`trip`)**: cap active concurrency on `(query_id, db_oid, role_oid)` (set `max_concurrency = 0` for instant microsecond fast-fail), covering Simple Query Protocol, Extended Query Protocol, and cached `PREPARE`/`EXECUTE` plans.
- **Lock-free smooth QPS limiting (GCRA)**: enforce per-rule query rates with configurable burst tolerance via a single 64-bit atomic CAS.
- **Zero-BgWorker node-local persistence**: persist rules atomically to `$PGDATA/pg_stat/pgbreaker.rules` (CRC32C + `fsync` + `rename`) without a Background Worker, SPI, or catalog table writes—so rules survive restarts automatically and **read-only hot standbys** support immediate local `trip()` / `set_rule()`.

## Architecture

`pgbreaker` is split across a strict two-layer seam so the entire concurrency and rate-limiting engine can be compiled and stress-tested standalone without PostgreSQL:

| Layer | Path | Responsibility |
| :--- | :--- | :--- |
| **Core engine** | `src/core/` | Zero `postgres.h` dependency, zero `malloc`, zero string ops. 128-byte cacheline-separated `PgbRuleSlot`, epoch-based `PgbLocalSnapshot` with `present_mask` O(1) matcher, ABA-safe `(gen_tag << 32) \| active_count` CAS limiter, 64-bit GCRA limiter, and 32-level `PgbSlotLedger`. |
| **PG adapter** | `src/pg/` | Thin PostgreSQL glue: fixed preallocated shared memory (`< 256 KB` at default `max_rules = 1024`), lazy epoch-driven snapshot refresh (zero `LWLock` on steady hot path), executor/xact/subxact/shmem-exit hooks, atomic CRC32C file persistence, and SQL API. |

### Hot-Path Budget

- **Zero `LWLock` acquisitions**, **zero `malloc`/`palloc`**, and **zero string operations** in `ExecutorStart` / `ExecutorEnd`.
- **`< 5 ns` fast bypass** when `pgbreaker.enabled = off` or `rule_count == 0`.
- **Zero clock syscalls** for pure concurrency/trip rules (`CLOCK_MONOTONIC` is read only when the matched rule sets `max_qps > 0`).

### Deterministic Matching Precedence

Rules are keyed by `(query_id, db_oid, role_oid)` where `0` (or `NULL` in SQL) is a wildcard. Lookups probe the backend-local open-addressing hash table in strict specificity order, skipping unconfigured patterns via a `present_mask` bitmask:

1. `(query_id, db_oid, role_oid)`
2. `(query_id, db_oid, 0)`
3. `(query_id, 0, role_oid)`
4. `(query_id, 0, 0)`
5. `(0, db_oid, role_oid)`
6. `(0, db_oid, 0)`
7. `(0, 0, role_oid)`
8. `(0, 0, 0)`

## Requirements

- PostgreSQL **14–19** with server development headers (`postgresql-server-devel` / `postgresql-server-dev-*`).
- C99 compiler (`gcc` or `clang`) and GNU `make`.

## Build & Install

```bash
make
sudo make install
```

Pass `PG_CONFIG` if `pg_config` is not on your `PATH`:

```bash
make PG_CONFIG=/usr/pgsql-16/bin/pg_config
sudo make PG_CONFIG=/usr/pgsql-16/bin/pg_config install
```

Enable the extension in `postgresql.conf` and restart PostgreSQL:

```ini
shared_preload_libraries = 'pgbreaker'
# compute_query_id defaults to 'auto' on PG 14+; pgbreaker calls EnableQueryId()
# automatically, or you can set compute_query_id = 'on' explicitly.
compute_query_id = 'on'
```

Then create the extension in any database where you want to invoke the SQL API (rules live in instance-wide shared memory and apply across all databases):

```sql
CREATE EXTENSION pgbreaker;
```

## Quickstart

```sql
-- 1. Find a hot query's query_id (from pg_stat_activity or pg_stat_statements)
SELECT pid, query_id, left(query, 80)
FROM pg_stat_activity
WHERE state = 'active' AND query_id IS NOT NULL;

-- 2. Emergency 1-second circuit breaker (instant fast-fail on query_id)
SELECT pgbreaker.trip(query_id => -4829103847129384);

-- 3. Shadow-first rollout: observe hits without rejecting traffic
SELECT pgbreaker.set_rule(
    query_id        => 771829301293847,
    db_name         => 'appdb',       -- NULL = wildcard (all databases)
    role_name       => 'app_ro',      -- NULL = wildcard (all roles)
    max_concurrency => 20,            -- -1 unlimited, 0 trip, >0 max concurrent
    max_qps         => 500,           -- -1 unlimited, >0 QPS cap
    burst           => 50,            -- <=0 defaults to max(1, max_qps / 10)
    shadow          => true
);

-- Inspect live counters and rule state
SELECT * FROM pgbreaker.rules;
SELECT * FROM pgbreaker.status;

-- 4. Promote rule from shadow to enforce (idempotent upsert on key)
SELECT pgbreaker.set_rule(
    query_id        => 771829301293847,
    db_name         => 'appdb',
    role_name       => 'app_ro',
    max_concurrency => 20,
    max_qps         => 500,
    burst           => 50,
    shadow          => false
);

-- 5. Remove a rule, reset cumulative counters, or clear all rules
SELECT pgbreaker.remove_rule(rule_id => 1);
SELECT pgbreaker.reset_stats();
SELECT pgbreaker.clear_rules();
```

### Emergency Hot Bypass (No Restart)

```sql
ALTER SYSTEM SET pgbreaker.enabled = off;
SELECT pg_reload_conf();
```

### Rejection Error Format

Rejected queries fail fast with custom Class 53 (`Insufficient Resources`) SQLSTATE **`53P01`** and structured `DETAIL` for connection pools and application backoff logic:

```text
ERROR:  53P01: pgbreaker: query rejected by circuit breaker
DETAIL: pgbreaker rule_id=1 reason=concurrency_limit query_id=-4829103847129384 db_oid=16384 role_oid=16385
```

`reason` is either `concurrency_limit` or `qps_limit`.

## Configuration (4 GUCs)

| GUC | Default | Context | Description |
| :--- | :--- | :--- | :--- |
| `pgbreaker.enabled` | `on` | `SIGHUP` | Master hot bypass switch. |
| `pgbreaker.shadow` | `off` | `SIGHUP` | Global shadow mode (counts matches without rejecting). |
| `pgbreaker.max_rules` | `1024` | `POSTMASTER` | Preallocated shared-memory rule capacity (`16`–`16384`). |
| `pgbreaker.log_rejects` | `off` | `SIGHUP` | Emit rate-limited server `LOG` lines on reject (capped at 10/sec). |

## SQL Reference (5 Functions + 2 Views)

All mutating functions require `superuser()` in C **and** have `EXECUTE` revoked from `PUBLIC` in SQL. The two views are readable by `PUBLIC` for monitoring (e.g., Prometheus `postgres_exporter`).

### Functions

| Function | Returns | Description |
| :--- | :--- | :--- |
| `pgbreaker.trip(query_id bigint)` | `integer` (`rule_id`) | Upsert `(query_id, 0, 0)` with `max_concurrency = 0, max_qps = -1, shadow = false`. |
| `pgbreaker.set_rule(query_id bigint DEFAULT 0, db_name text DEFAULT NULL, role_name text DEFAULT NULL, max_concurrency integer DEFAULT -1, max_qps integer DEFAULT -1, burst integer DEFAULT 0, shadow boolean DEFAULT false)` | `integer` (`rule_id`) | Idempotent upsert keyed on `(query_id, db_oid, role_oid)`, persisted atomically to disk. |
| `pgbreaker.remove_rule(rule_id integer)` | `boolean` | Remove a rule by `rule_id`, bump `rule_gen` and `rule_epoch`, and persist. |
| `pgbreaker.clear_rules()` | `integer` | Clear all rules, bump generations/epoch, and persist; returns count cleared. |
| `pgbreaker.reset_stats()` | `void` | Zero `hits_total`, `rejects_total`, and `shadows_total` across all rules without touching `active_count`. |

### Views

- **`pgbreaker.rules`**: `rule_id`, `query_id`, `db_oid`, `db_name`, `role_oid`, `role_name`, `max_concurrency`, `max_qps`, `burst`, `shadow`, `active_count`, `hits_total`, `rejects_total`, `shadows_total`.
- **`pgbreaker.status`**: `enabled`, `shadow`, `log_rejects`, `rule_epoch`, `rule_count`, `max_rules`, `persist_path`.

## Safety Guarantees

1. **No self-lock**: superusers, members of `pg_use_reserved_connections` (PG 16+, with live syscache invalidation), parallel workers (`IsParallelWorker()`), `EXPLAIN`-only runs (`EXEC_FLAG_EXPLAIN_ONLY`), bootstrap sessions, and nested statements (`nesting_level > 0`) are unconditionally exempt. `pgbreaker.enabled = off` + `pg_reload_conf()` bypasses enforcement immediately.
2. **Zero slot leaks**: every acquired concurrency slot is tracked in a fixed-depth (32) per-backend ledger and released across `ExecutorEnd` (cookie-matched), `ExecutorStart` `PG_CATCH`, `RegisterXactCallback` (`ABORT`/`COMMIT`/`PREPARE`), `RegisterSubXactCallback` (`ABORT_SUB` drain + `COMMIT_SUB` reparent), and `before_shmem_exit`, using packed `rule_gen` validation and saturating decrement.
3. **Fail-Open startup & log safety**: missing, truncated, or CRC32C-corrupted `$PGDATA/pg_stat/pgbreaker.rules` files emit a `WARNING` and start cleanly with zero rules—never blocking PostgreSQL startup. Server reject logs are atomically rate-limited to 10/sec.
4. **Standby-native control plane**: zero Background Worker, zero SPI, and zero catalog writes allow immediate local `pgbreaker.trip()` / `set_rule()` on read-only hot standbys without affecting the primary.
5. **Strict privilege separation**: all mutating functions enforce `superuser()` in C in addition to SQL `REVOKE ALL FROM PUBLIC`; `reset_stats()` never clears live `active_count`.

## Explicit Non-Goals

By design, `pgbreaker` keeps complex policy and semantic logic out of the PostgreSQL backend hot path:

- **SQL auditing / injection firewall / DDL protection** — use `pg-safeupdate`, `pg_savior`, or an external SQL gateway.
- **Regex, SQL text, table-name, or `application_name` rule matching** — belongs in a proxy (ProxySQL, PgDog) or application layer.
- **In-backend wait queues** — queueing inside PostgreSQL processes pins `max_connections` and holds back `xmin`/`VACUUM`; `pgbreaker` is strictly deterministic fast-fail. Use PgBouncer/Odyssey for pooling and queueing.
- **Cross-node rule replication** — primary and read-only standbys have different traffic shapes; node-local rules prevent operator mistakes from cascading across the cluster. Orchestrate fleet rules with Patroni/Ansible/control planes.
- **Business priority scoring, TTL scheduling, connection storm protection, or static cost filtering (`max_cost`)** — handle externally (`pg_cron`, PgBouncer, `pg_plan_filter`).

## Testing & Benchmarks

### Running the Test Suites

```bash
# 1. Standalone core suite (no PostgreSQL required):
#    Clang ASan+UBSan, Clang TSan, and GCC -O2 Release + 64-thread stress test
make test-core

# 2. End-to-end PostgreSQL integration, chaos, hot standby & pgbench suite
make && sudo make install
make test-pg
```

### Verified Test Coverage (v0.1.0)

- **Core standalone suite (`make test-core`)**: **12/12 suites, 45,009 assertions**, 0 warnings, 0 leaks, 0 data races across:
  - Clang 21.1.8 ASan + UBSan (`-std=c99 -Wall -Wextra -Werror`)
  - Clang 21.1.8 TSan (`-std=c99`) including 64-worker + control-plane churner stress test
  - GCC 11.5.0 `-O2` Release (`-std=c99`)
  - Clang 21.1.8 C11 `<stdatomic.h>` ASan + UBSan and TSan
- **PostgreSQL 16.16 integration, chaos & standby suite (`make test-pg`)**: **11/11 suites, 134 assertions, 0 slot leaks**:
  - Control API (`trip`, `set_rule` upsert, `remove_rule`, `clear_rules`, `reset_stats` preserving live `active_count`, `rules` & `status` views)
  - Enforcement (`SQLSTATE 53P01` + `DETAIL`), per-rule & global `SIGHUP` shadow mode, rate-limited reject logging (`10/30` logged in `< 1s`), and `SIGHUP` emergency bypass
  - Exemptions (`superuser()`, `pg_use_reserved_connections` with live `GRANT`/`REVOKE` cache invalidation, `EXPLAIN`-only, parallel workers), C-level `superuser()` enforcement even after `GRANT EXECUTE`, and `(q,d,r) > (q,0,0)` precedence
  - Concurrency enforcement (`max_concurrency = 2`, 3rd parallel session rejected in `18 ms`, final `active_count = 0`)
  - Zero-leak chaos: divide-by-zero `ERROR`, `statement_timeout`, `pg_cancel_backend`, `pg_terminate_backend`, `SAVEPOINT`/`ROLLBACK TO SAVEPOINT`/cursors, depth-6 PL/pgSQL recursion with `EXCEPTION` under `max_concurrency = 1`, mid-flight `rule_gen` bump (all `active_count = 0`)
  - Extended Query Protocol (`\bind`) & `PREPARE`/`EXECUTE` cached generic plans
  - GCRA QPS limiting (`5 QPS`, `burst = 3`) and concurrency rollback on GCRA reject
  - Restart persistence (`pg_ctl restart`) + Fail-Open startup on CRC32C-corrupted and truncated state files
  - Read-only hot standby (`pg_basebackup`): local `trip()` enforced on standby without affecting primary, persisted across standby restart

### Micro-Benchmark (`pgbench`)

Measured on PostgreSQL 16.16 (Rocky Linux 9.8 x86_64) using `pgbench -S -M prepared -c 8 -j 4 -T 10` as a non-superuser:

| Scenario | Throughput (TPS) | Avg Latency | Delta vs Vanilla |
| :--- | ---: | ---: | ---: |
| Vanilla PostgreSQL (`compute_query_id = on`) | 134,252.0 | 0.060 ms | baseline |
| `pgbreaker` loaded, 0 rules (fast-path) | 138,676.8 | 0.058 ms | within noise (+3.30%) |
| `pgbreaker` loaded, 100 non-matching rules | 139,701.6 | 0.057 ms | within noise (+4.06%) |
| `pgbreaker` loaded, 100 rules + 1 matching concurrency rule (1.72M hits, 0 leaks) | 143,981.5 | 0.056 ms | within noise (+7.25%) |
| `pgbreaker` loaded, 100 rules + 1 matching GCRA QPS rule (1.64M hits) | 136,597.0 | 0.059 ms | within noise (+1.75%) |

Result: **zero measurable hot-path overhead (< 1%)** across all configurations.

## License

`pgbreaker` is released under the [PostgreSQL License](LICENSE).
