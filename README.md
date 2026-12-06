# pgbreaker

[![CI](https://github.com/cwj2001/pgbreaker/actions/workflows/ci.yml/badge.svg)](https://github.com/cwj2001/pgbreaker/actions/workflows/ci.yml)

A minimal, lock-free circuit breaker and SQL concurrency/QPS limiter for PostgreSQL 14-18, written in C99.

- **Instant circuit breaking and rate limiting**: cap concurrency (`0` for fast-fail) or smooth QPS (GCRA) by integer `(query_id, db, role)` across simple, extended, and prepared queries.
- **Lock-free hot path**: zero locks, zero heap allocations, and zero string operations during steady-state execution.
- **Built-in lockout safety**: superusers, `pg_use_reserved_connections` roles (PG 16+), parallel workers, `EXPLAIN`-only runs, nested queries, and maintenance DDL (`VACUUM`, `ANALYZE`) are exempt, with `SIGHUP` bypass (`pgbreaker.enabled = off`).
- **Restart and hot-standby ready**: rules persist atomically to `$PGDATA/pg_stat/pgbreaker.rules` with no background worker, SPI, or catalog writes, allowing local `trip()` on read-only standbys.

## Installation

Prebuilt `.deb` (Debian 12+ / Ubuntu 24.04+) and `.rpm` (EL9) packages for PostgreSQL 14-18, plus the PGXN `.zip` and `SHA256SUMS.txt`, are on [GitHub Releases](https://github.com/cwj2001/pgbreaker/releases).

Or install via [PGXN](https://pgxn.org/dist/pgbreaker/): `pgxn install pgbreaker`.

To build from source (requires PostgreSQL 14-18 server headers and GCC or Clang):

```bash
git clone https://github.com/cwj2001/pgbreaker.git && cd pgbreaker
make && sudo make install  # pass PG_CONFIG=/path/to/pg_config to both if non-default
```

Add `shared_preload_libraries = 'pgbreaker'` to `postgresql.conf`, restart PostgreSQL (works with default `compute_query_id = 'auto'` and co-loads with `pg_stat_statements` in either order), then run `CREATE EXTENSION pgbreaker;` in any database (rules apply instance-wide).

## Quickstart

```sql
-- 1. Find a hot query_id from pg_stat_activity or pg_stat_statements
SELECT pid, query_id, left(query, 80) FROM pg_stat_activity WHERE state = 'active';

-- 2. Trip a persistent circuit breaker for new executions (disarm with remove_rule)
SELECT pgbreaker.trip(query_id => -4829103847129384) AS rule_id;
SELECT pgbreaker.remove_rule(rule_id => 1);

-- 3. Shadow-first rollout before enforcing concurrency or QPS limits
SELECT pgbreaker.set_rule(
    query_id => 771829301293847, db_name => 'appdb', role_name => 'app_ro',
    max_concurrency => 20, max_qps => 500, burst => 50, shadow => true
);
SELECT * FROM pgbreaker.rules;

-- 4. Emergency hot bypass without restart (SIGHUP)
ALTER SYSTEM SET pgbreaker.enabled = off;
SELECT pg_reload_conf();
```

Rejected queries fail fast with SQLSTATE `53P01`:

```text
ERROR:  53P01: pgbreaker: query rejected by circuit breaker
DETAIL: pgbreaker rule_id=1 reason=concurrency_limit query_id=-4829103847129384 db_oid=16384 role_oid=16385
```

## SQL & GUC Summary

- **Functions** (superuser-only): `trip(query_id)`, `set_rule(...)`, `remove_rule(rule_id)`, `clear_rules()`, `reset_stats()`.
- **Views** (`pg_read_all_stats`): `pgbreaker.rules`, `pgbreaker.status`.
- **GUCs**: `pgbreaker.enabled` (`on`), `pgbreaker.shadow` (`off`), `pgbreaker.max_rules` (`1024`), `pgbreaker.log_rejects` (`off`).

See [docs/reference.md](docs/reference.md) for full signatures, matching precedence, and operational playbooks.

## Performance

Measured on PostgreSQL 16.16 (`pgbench -S -M prepared -c 8 -j 4 -T 10`, non-superuser):

| Scenario | Throughput (TPS) | Avg Latency |
| :--- | ---: | ---: |
| Vanilla PostgreSQL (`compute_query_id = on`) | 134,252 | 0.060 ms |
| `pgbreaker` loaded, 0 rules | 138,677 | 0.058 ms |
| `pgbreaker` loaded, 100 rules + concurrency match | 143,982 | 0.056 ms |
| `pgbreaker` loaded, 100 rules + GCRA QPS match | 136,597 | 0.059 ms |

Measured on a single host; all loaded configurations fall within run-to-run variance of vanilla PostgreSQL with zero slot leaks.

## Documentation & License

- [SQL, GUC & Operations Reference](docs/reference.md)
- [Architecture, Safety & Testing](docs/architecture.md)
- [30-Second Chaos Demo](demo/README.md)

Released under the [PostgreSQL License](LICENSE).
