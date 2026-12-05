# Architecture, Safety & Testing

## Two-Layer Design

`pgbreaker` separates pure concurrency/rate-limiting logic from PostgreSQL hooks so the entire core engine compiles and runs under sanitizers without PostgreSQL headers:

```text
+-------------------------------------------------------------------+
| PostgreSQL Backend Hot Path (lock-free, zero heap allocation)     |
|   src/pg/pgb_hooks.c  -->  Backend-local snapshot (epoch-synced)  |
|        |                        |                                 |
|        v                        v                                 |
|   src/core/ (zero postgres.h dependency)                          |
|     - pgb_matcher.c : bitmask-filtered open-addressing lookup     |
|     - pgb_limiter.c : generation-pinned CAS & 64-bit GCRA         |
|     - pgb_ledger.c  : fixed 32-level per-backend slot stack       |
+-------------------------------------------------------------------+
             |                                   ^
       atomic CAS                         epoch refresh / startup
             v                                   |
+-------------------------------------------------------------------+
| Fixed Shared Memory (< 256 KB at max_rules = 1024)                |
|   src/pg/pgb_shmem.c : shared rule slots & atomic persistence     |
|   src/pg/pgb_api.c   : 5 SQL functions & 2 views                  |
|   Disk state         : $PGDATA/pg_stat/pgbreaker.rules (CRC32C)   |
+-------------------------------------------------------------------+
```

## Hot Path & Concurrency Model

- **Fast bypass**: when `pgbreaker.enabled = off` or no rules are configured, executor hooks skip enforcement after a single atomic check while keeping executor nesting balanced.
- **Epoch-driven local snapshots**: each backend keeps a read-only local hash table refreshed under a brief shared lock only after a rule mutation bumps `rule_epoch`. Steady-state lookups take expected O(1) time with zero locks and skip unconfigured key patterns via a bitmask.
- **Cacheline-isolated slots & ABA-free CAS**: each rule slot separates read-mostly metadata from hot atomics on distinct cachelines. Evaluators and releases pin a generation-tagged state word before updating counters, concurrency counts, or GCRA timestamps, and retired slots are only reused once quiescent. Each query decision increments a single mutually exclusive counter (`allows`, `rejects`, or `shadows`).
- **Clock-free concurrency & single-word GCRA**: pure concurrency/trip rules never read the system clock on allowed queries. Rules with `max_qps > 0` read a monotonic clock and execute a single 64-bit atomic GCRA CAS (rolling back any concurrency slot immediately if QPS rejects).
- **Fixed 32-level slot ledger**: every acquired concurrency lease is tracked per backend and released deterministically across normal completion, startup/run/finish errors, failed `NO SCROLL` cursors, deferred `refcursor` fetches, `SAVEPOINT` rollbacks, `pg_cancel_backend`, `pg_terminate_backend`, and backend exit. If all 32 entries are occupied, enforced concurrency rules fail closed with `53P01` while shadow mode skips slot acquisition.

## Node-Local Persistence

`pgbreaker` requires no background worker, SPI, or catalog tables. Control functions publish updates to shared memory immediately under a short lock, then persist outside the hot-path lock under a separate I/O lock using a unique temp file, `fsync`, atomic `rename`, and parent-directory `fsync` with a host-endian v1 CRC32C format. On startup, stale temp files are cleaned up, valid rules load before client connections are accepted, and unreadable or corrupt files fail open with a `WARNING`.

## Safety Invariants

1. **No self-lock**: exempts effective superusers, roles inheriting `pg_use_reserved_connections` (PG 16+), parallel workers, `EXPLAIN`-only runs, nested executor queries, and maintenance utility commands; `pgbreaker.enabled = off` (`SIGHUP`) bypasses immediately.
2. **Zero slot leaks**: multi-exit lease unwinding across executor errors, portal cleanup, transaction/subtransaction callbacks, and backend exit with generation-validated saturating release.
3. **Fail-Open startup & bounded logs**: missing or corrupt state files never block startup; raw `53P01` server error spam is suppressed and extension `LOG` output is capped at 10 lines/second.
4. **Standby-safe control plane**: node-local state lets read-only standbys trip queries independently of the primary.
5. **Least privilege**: install-time schema validation, `REVOKE ALL FROM PUBLIC`, C-level superuser enforcement on mutators, and `pg_read_all_stats` access for views.

## Explicit Non-Goals

| Out of Scope | Recommended Layer / Alternative |
| :--- | :--- |
| SQL auditing, injection firewall, DDL guards | `pg-safeupdate`, `pg_savior`, SQL gateway |
| Regex, SQL text, table-name, or `application_name` matching | ProxySQL, PgDog, application middleware |
| In-backend wait queues | PgBouncer, Odyssey (queuing in PG holds `max_connections` and `xmin`) |
| Cross-node rule replication | Patroni, Ansible, external control plane |
| Adaptive heuristics, business priority scoring, TTL scheduling | External orchestrator, `pg_cron` |
| Connection storm protection | PgBouncer, Odyssey |
| Static planner cost filtering (`max_cost`) | `pg_plan_filter` |

## Testing

```bash
# 1. Standalone core suite (C99 & C11 Clang ASan+UBSan, TSan, GCC -O2; no PG needed)
make test-core

# 2. Extension build and PostgreSQL integration, chaos, standby & co-loading suite
make && sudo make install
SKIP_BENCH=1 make test-pg    # fast CI mode (11 suites)
make test-pg                 # full suite including pgbench (12 suites)
```

- **Core engine**: 17 standalone unit and 64-thread stress suites covering matching precedence, quiescent slot reuse, ABA-free concurrency release, GCRA accuracy/overflow, log rate-limiting, and ledger unwinding under ASan, UBSan, and TSan.
- **PostgreSQL 14-18 CI**: Unix-socket isolated clusters testing control APIs, privileges, `SIGHUP` bypass, shadow mode, exemptions, Extended Query (`PQexecParams`) and `PREPARE`/`EXECUTE`, zero-leak error/cancel/terminate/cursor/savepoint chaos, crash/corrupt-file recovery, read-only hot standby, and bidirectional `pg_stat_statements` co-loading (plus PG 16 default LLVM bitcode and Docker chaos demo smoke tests).
- **Benchmarks**: see [README.md](../README.md#performance) for `pgbench` results.
