# SQL, GUC & Operations Reference

Complete API, configuration, privilege, and operational reference for `pgbreaker` on PostgreSQL 14-18.

## Configuration (4 GUCs)

| GUC | Default | Range | Context | Description |
| :--- | :--- | :--- | :--- | :--- |
| `pgbreaker.enabled` | `on` | `bool` | `SIGHUP` | Master bypass switch. When `off`, query enforcement is skipped. |
| `pgbreaker.shadow` | `off` | `bool` | `SIGHUP` | Global shadow mode. Counts would-be rejections in `shadows_total` without rejecting queries. |
| `pgbreaker.max_rules` | `1024` | `16`..`16384` | `POSTMASTER` | Maximum number of rules in shared memory. |
| `pgbreaker.log_rejects` | `off` | `bool` | `SIGHUP` | Emit server `LOG` lines on rejection, rate-limited to 10 lines/second instance-wide. |

`pgbreaker` enables query ID computation automatically when `compute_query_id = 'auto'` (the PostgreSQL default). Across PostgreSQL 14-18, parameterized queries (`$1` via `PREPARE` or Extended Query Protocol) can produce a different `query_id` than queries with literal constants (`WHERE id = 1`); read the exact `query_id` from `pg_stat_activity`, `pg_stat_statements`, or `EXPLAIN (VERBOSE)`.

## Control Functions

All objects live in the `pgbreaker` schema. Control functions are **non-transactional**: mutations apply to shared memory immediately (`trip`, `set_rule`, `remove_rule`, and `clear_rules` also persist to disk; `reset_stats` is memory-only) and do not roll back on `ROLLBACK` or `ROLLBACK TO SAVEPOINT`.

### `pgbreaker.trip(query_id bigint) RETURNS integer`

Installs a persistent circuit breaker rule (`max_concurrency = 0, max_qps = -1, shadow = false`) for `(query_id, 0, 0)` and returns `rule_id`. Applies to subsequent executions; does not cancel already-running queries (use `pg_cancel_backend(pid)`) and does not auto-expire (remove with `remove_rule(rule_id)`). Rejects `0` and `NULL` with `22023` to prevent accidental instance-wide blackouts; use `set_rule(query_id => 0, max_concurrency => 0)` for an intentional wildcard trip.

### `pgbreaker.set_rule(...) RETURNS integer`

```sql
pgbreaker.set_rule(
    query_id        bigint  DEFAULT 0,
    db_name         text    DEFAULT NULL,
    role_name       text    DEFAULT NULL,
    max_concurrency integer DEFAULT -1,
    max_qps         integer DEFAULT -1,
    burst           integer DEFAULT 0,
    shadow          boolean DEFAULT false
) RETURNS integer
```

Idempotent upsert keyed on `(query_id, db_oid, role_oid)` (`db_name` and `role_name` are resolved to OIDs; `NULL` means wildcard `0`). Explicit `NULL` for `query_id`, `max_concurrency`, `max_qps`, `burst`, or `shadow` raises `22023`.

- `max_concurrency`: `-1` unlimited, `0` trip, `> 0` maximum concurrent executions.
- `max_qps`: `-1` unlimited, or `1..1000000000` enforced via smooth GCRA.
- `burst`: token burst tolerance for `max_qps > 0`. `0` defaults to `max(1, max_qps / 10)`; negative values raise `22023`.
- `shadow`: when `true`, would-be rejections increment `shadows_total` without rejecting the query.
- Leaving both `max_concurrency = -1` and `max_qps = -1` is valid and creates a hit-counting or allow-override rule (useful to exempt a specific database or role from a broader rule).
- Calling `set_rule()` with identical settings is a no-op. Changing limits or `shadow` on an existing key updates the rule in place without resetting live `active_count` or GCRA state.

### `pgbreaker.remove_rule(rule_id integer) RETURNS boolean`

Removes the rule matching `rule_id`, persists to disk, and returns `true` if removed (`false` if not found). Rejects `NULL` with `22023`.

### `pgbreaker.clear_rules() RETURNS integer`

Removes all active rules, clears any persistence pause caused by lowering `pgbreaker.max_rules`, persists an empty file, and returns the count cleared.

### `pgbreaker.reset_stats() RETURNS void`

Zeroes `hits_total`, `rejects_total`, and `shadows_total` in memory across all rules. Never touches `active_count`.

## Views

### `pgbreaker.rules`

| Column | Type | Description |
| :--- | :--- | :--- |
| `rule_id` | `integer` | Unique rule identifier. |
| `query_id` | `bigint` | Target query ID (`0` = wildcard). |
| `db_oid` / `db_name` | `oid` / `text` | Target database (`0` / `NULL` = wildcard; `db_name` is also `NULL` if dropped). |
| `role_oid` / `role_name` | `oid` / `text` | Target role (`0` / `NULL` = wildcard; `role_name` is also `NULL` if dropped). |
| `max_concurrency` | `integer` | `-1` unlimited, `0` trip, `> 0` concurrency cap. |
| `max_qps` | `integer` | `-1` unlimited, `1..1000000000` QPS cap. |
| `burst` | `integer` | Effective GCRA burst tolerance. |
| `shadow` | `boolean` | Per-rule shadow flag. |
| `active_count` | `integer` | Live concurrency leases currently held (including open cursors and shadow concurrency rules; `WITH HOLD` cursors release at `COMMIT`; QPS-only rules do not hold leases; editing `max_concurrency` to `-1` lets existing holders drain to `0`). |
| `hits_total` | `bigint` | Total decisions (`allows + rejects + shadows`). |
| `rejects_total` | `bigint` | Total enforced rejections. |
| `shadows_total` | `bigint` | Total shadow-mode would-be rejections. |

### `pgbreaker.status`

| Column | Type | Description |
| :--- | :--- | :--- |
| `enabled` / `shadow` / `log_rejects` | `boolean` | Current GUC settings. |
| `rule_epoch` | `bigint` | Monotonic in-memory mutation counter (resets on PostgreSQL restart). |
| `rule_count` / `max_rules` | `integer` | Active rule count and configured shared-memory capacity. |
| `persist_path` | `text` | Full `$PGDATA/pg_stat/pgbreaker.rules` path for superusers and `pg_read_all_settings` members (such as `pg_monitor`), or relative `pg_stat/pgbreaker.rules` for `pg_read_all_stats`-only callers. |
| `persisted` | `boolean` | `true` when the latest rule state has been saved to disk and persistence is not paused. |

## Privileges & Exemptions

- **Preload required**: all functions and views raise `55000` if `pgbreaker` is not in `shared_preload_libraries`.
- **Least privilege**: `PUBLIC` has no access to the `pgbreaker` schema, functions, or views. Mutating functions require superuser in both SQL and C. Monitoring views are granted to `pg_read_all_stats` (inherited by `pg_monitor`). Installing the extension requires a clean, superuser-owned `pgbreaker` schema with no non-superuser `CREATE` grants or pre-existing objects.
- **Role exemptions**: checks the current effective role. Superusers and roles inheriting `pg_use_reserved_connections` (PG 16+) are exempt; a superuser running `SET ROLE app_user` is governed by `app_user`'s rules.
- **Execution exemptions**: parallel workers, `EXPLAIN` (without `ANALYZE`), nested queries inside functions or triggers, and utility commands that do not start a query executor (`VACUUM`, `ANALYZE`, `CREATE INDEX`, standard DDL) are exempt. Direct SQL statements inside top-level `DO` blocks, `CALL` procedures, `COPY (SELECT ...)`, `COPY ... TO` under RLS, `CREATE TABLE AS`, `REFRESH MATERIALIZED VIEW`, and event triggers run at top level and are evaluated normally.

## Matching Precedence

Lookups evaluate `(query_id, db_oid, role_oid)` in strict specificity order; the first match wins:

1. `(query_id, db_oid, role_oid)`
2. `(query_id, db_oid, 0)`
3. `(query_id, 0, role_oid)`
4. `(query_id, 0, 0)`
5. `(0, db_oid, role_oid)`
6. `(0, db_oid, 0)`
7. `(0, 0, role_oid)`
8. `(0, 0, 0)`

## Error Format & Server Logging

Rejected queries fail fast with Class 53 SQLSTATE `53P01`:

```text
ERROR:  53P01: pgbreaker: query rejected by circuit breaker
DETAIL: pgbreaker rule_id=1 reason=concurrency_limit query_id=-4829103847129384 db_oid=16384 role_oid=16385
```

`reason` is `concurrency_limit` (including when a backend's 32-slot concurrency ledger is full) or `qps_limit`. Retry strategy is left to clients; persistent `trip()` rules reject immediate retries until removed or bypassed.

To prevent log storms, `pgbreaker` suppresses server-side logging of raw `53P01` errors while always returning the full error to clients. When `pgbreaker.log_rejects = off`, zero server lines are logged for rejections; when `on`, at most 10 `LOG` lines/second are emitted instance-wide. Statement logging configured before execution (such as `log_statement = 'all'`) is unaffected.

## Primary & Standby Behavior

- **Cluster setup**: configure `shared_preload_libraries = 'pgbreaker'` on every primary and standby node you want protected, and run `CREATE EXTENSION pgbreaker;` once on the primary (the SQL functions and views replicate to standbys via WAL).
- **Dynamic control on read-only standbys**: all 5 control functions (`trip`, `set_rule`, `remove_rule`, `clear_rules`, `reset_stats`) and `SIGHUP` GUC reloads (`enabled`, `shadow`, `log_rejects`) work dynamically on a read-only hot standby with no restart and survive standby restarts.
- **Failover and switchover**: rules live strictly in node-local shared memory and `$PGDATA/pg_stat/pgbreaker.rules` and never replicate via WAL, so rules added only on the old primary are not automatically present on a newly promoted standby. Apply standing cluster-wide rules across all nodes with your orchestrator (such as a Patroni `on_role_change` hook or Ansible).
- **Initial seeding via `pg_basebackup`**: because `pg_basebackup` copies `$PGDATA/pg_stat/`, any persisted rules file present on the primary at backup time seeds the new standby initially; afterward, primary and standby rules evolve independently.

## Operational Playbooks

### 1. Shadow-First Rollout

Both the rule's `shadow` flag and global `pgbreaker.shadow` must be off to enforce rejections:

```sql
SELECT pgbreaker.set_rule(query_id => 771829301293847, max_concurrency => 20, shadow => true);
SELECT rule_id, active_count, hits_total, shadows_total FROM pgbreaker.rules;

SHOW pgbreaker.shadow;
SELECT pgbreaker.set_rule(query_id => 771829301293847, max_concurrency => 20, shadow => false);
```

### 2. Emergency Hot Bypass

`pg_reload_conf()` signals backends asynchronously; bypass takes effect as each backend processes `SIGHUP`:

```sql
ALTER SYSTEM SET pgbreaker.enabled = off;
SELECT pg_reload_conf();
```

### 3. Persistence, Fail-Open Recovery & Lowered `max_rules`

- Rule changes publish to shared memory immediately, then persist atomically to `$PGDATA/pg_stat/pgbreaker.rules`. If saving fails, `pgbreaker` logs a `WARNING`, sets `status.persisted = false`, and retries saving on the next `trip`, `set_rule`, `remove_rule`, or `clear_rules` call.
- A fresh cluster with no rules file starts silently with zero rules. An unreadable or corrupt file logs a `WARNING` and starts empty (Fail-Open) without blocking PostgreSQL startup.
- If `pgbreaker.max_rules` is lowered below the number of rules on disk, startup loads the first `max_rules` rules with a `WARNING`, sets `persisted = false`, and pauses disk writes (preserving the larger file) until you either raise `max_rules` and restart or run `SELECT pgbreaker.clear_rules()`.

### 4. Cleaning Up Dropped Databases or Roles

```sql
SELECT r.rule_id, r.query_id, r.db_oid, r.role_oid,
       pgbreaker.remove_rule(r.rule_id) AS removed
FROM pgbreaker.rules AS r
WHERE (r.db_oid <> 0 AND r.db_name IS NULL)
   OR (r.role_oid <> 0 AND r.role_name IS NULL);
```

### 5. Dropping the Extension

`DROP EXTENSION pgbreaker` removes only the SQL functions and views in the current database. Active rules remain enforced in shared memory until you run `SELECT pgbreaker.clear_rules()`, set `pgbreaker.enabled = off`, or remove `pgbreaker` from `shared_preload_libraries` and restart.
