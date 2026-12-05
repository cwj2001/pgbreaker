# SQL, GUC & Operations Reference

This document covers the complete `pgbreaker` v0.1.0 SQL API, GUC configuration, deterministic rule matching, rejection error format, and operational runbooks.

---

## Configuration (4 GUCs)

| GUC | Default | Range / Type | Context | Description |
| :--- | :--- | :--- | :--- | :--- |
| `pgbreaker.enabled` | `on` | `bool` | `PGC_SIGHUP` | Master hot bypass switch. When `off`, executor hooks return in `< 5 ns`. |
| `pgbreaker.shadow` | `off` | `bool` | `PGC_SIGHUP` | Global shadow mode. Counts matches in `shadows_total` and tracks live `active_count` without rejecting queries. |
| `pgbreaker.max_rules` | `1024` | `16`..`16384` | `PGC_POSTMASTER` | Preallocated shared-memory rule slot capacity (`< 256 KB` at default `1024`). |
| `pgbreaker.log_rejects` | `off` | `bool` | `PGC_SIGHUP` | Emit server `LOG` lines on rejection, atomically rate-limited to `10` messages/second instance-wide. |

> **Query ID note**: `_PG_init` calls `EnableQueryId()`, so PostgreSQL's default `compute_query_id = 'auto'` enables `query_id` generation automatically. Setting `compute_query_id = 'on'` explicitly is also supported. On PostgreSQL 16+, parameterized queries (`$1` via `PREPARE` or Extended Query Protocol) can produce a different `query_id` than queries with literal constants (`WHERE id = 1`); always read the exact `query_id` from `pg_stat_activity`, `pg_stat_statements`, or `EXPLAIN (VERBOSE) EXECUTE ...`.

---

## SQL Functions (5 Control Functions)

All objects live in the non-relocatable `pgbreaker` schema.

### `pgbreaker.trip`

```sql
pgbreaker.trip(query_id bigint) RETURNS integer
```

Emergency one-shot circuit breaker. Upserts `(query_id, 0, 0)` with `max_concurrency = 0`, `max_qps = -1`, `burst = 0`, `shadow = false`, persists atomically, and returns `rule_id`. Rejects `query_id = 0` with `22023` to prevent accidental instance-wide blackouts (use `pgbreaker.set_rule(query_id => 0, max_concurrency => 0)` if you intentionally want an instance-wide wildcard trip).

### `pgbreaker.set_rule`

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

Idempotent upsert keyed on `(query_id, db_oid, role_oid)`:

- `query_id = 0` matches any query ID (wildcard).
- `db_name = NULL` maps to `db_oid = 0` (wildcard); non-null values are resolved via `get_database_oid`.
- `role_name = NULL` maps to `role_oid = 0` (wildcard); non-null values are resolved via `get_role_oid`.
- `max_concurrency`: `-1` = unlimited, `0` = instant trip (reject all non-exempt executions), `> 0` = maximum concurrent executions.
- `max_qps`: `-1` = unlimited, `> 0` = smooth QPS rate limit enforced via GCRA.
- `burst`: token burst tolerance for `max_qps > 0`. `0` (default) uses `max(1, max_qps / 10)`; negative values raise an error (`22023`).
- `shadow`: when `true`, rule violations increment `shadows_total` without rejecting the query.
- Leaving both `max_concurrency = -1` and `max_qps = -1` is valid and creates a hit-counting or allow-override rule (useful with matching precedence to exempt a specific `(db, role)` from a broader `trip()` or wildcard cap). Returns `rule_id`.

### `pgbreaker.remove_rule`

```sql
pgbreaker.remove_rule(rule_id integer) RETURNS boolean
```

Removes the rule matching `rule_id`, bumps its slot `rule_gen` and global `rule_epoch`, persists atomically, and returns `true` if removed (`false` if not found).

### `pgbreaker.clear_rules`

```sql
pgbreaker.clear_rules() RETURNS integer
```

Removes all active rules, bumps slot generations and `rule_epoch`, persists atomically, and returns the number of rules cleared.

### `pgbreaker.reset_stats`

```sql
pgbreaker.reset_stats() RETURNS void
```

Resets cumulative counters (`hits_total`, `rejects_total`, `shadows_total`) to zero across all active rules. **Never modifies live `active_count`**.

---

## Observability Views (2 Views)

### `pgbreaker.rules`

Returns one row per active rule (backed by `pgbreaker.rules_view()`):

| Column | Type | Description |
| :--- | :--- | :--- |
| `rule_id` | `integer` | Unique rule identifier. |
| `query_id` | `bigint` | Target `query_id` (`0` = wildcard). |
| `db_oid` | `oid` | Target database OID (`0` = wildcard). |
| `db_name` | `text` | Resolved database name (`NULL` if wildcard or dropped). |
| `role_oid` | `oid` | Target role OID (`0` = wildcard). |
| `role_name` | `text` | Resolved role name (`NULL` if wildcard or dropped). |
| `max_concurrency` | `integer` | `-1` unlimited, `0` trip, `> 0` concurrency cap. |
| `max_qps` | `integer` | `-1` unlimited, `> 0` QPS cap. |
| `burst` | `integer` | Effective GCRA burst tolerance. |
| `shadow` | `boolean` | Per-rule shadow flag. |
| `active_count` | `integer` | Live in-flight concurrent executions. |
| `hits_total` | `bigint` | Cumulative rule matches. |
| `rejects_total` | `bigint` | Cumulative enforced rejections. |
| `shadows_total` | `bigint` | Cumulative shadow-mode violations. |

### `pgbreaker.status`

Returns a single summary row (backed by `pgbreaker.status_view()`):

| Column | Type | Description |
| :--- | :--- | :--- |
| `enabled` | `boolean` | Current `pgbreaker.enabled` value. |
| `shadow` | `boolean` | Current `pgbreaker.shadow` value. |
| `log_rejects` | `boolean` | Current `pgbreaker.log_rejects` value. |
| `rule_epoch` | `bigint` | Monotonic control-plane mutation counter. |
| `rule_count` | `integer` | Number of active rules in shared memory. |
| `max_rules` | `integer` | Configured `pgbreaker.max_rules` capacity. |
| `persist_path` | `text` | Resolved persistence file path (`$PGDATA/pg_stat/pgbreaker.rules`). |

---

## Privilege Model

- **Preload requirement**: all functions and views (`pgbreaker.rules`, `pgbreaker.status`) require `shared_preload_libraries = 'pgbreaker'` and raise `ERROR 55000: pgbreaker must be loaded via shared_preload_libraries` if invoked without preloading.
- **Mutating control functions** (`trip`, `set_rule`, `remove_rule`, `clear_rules`, `reset_stats`) have `EXECUTE` revoked from `PUBLIC` in SQL **and** enforce `if (!superuser())` in C. Even if `GRANT EXECUTE` is issued manually, non-superusers cannot mutate rules.
- **Observability views** (`pgbreaker.rules`, `pgbreaker.status`) grant `USAGE` on schema `pgbreaker` and `SELECT` to `PUBLIC`, enabling unprivileged monitoring agents (such as Prometheus `postgres_exporter`).

---

## Statement Scope (`ProcessUtility` Exclusion)

`pgbreaker` attaches to PostgreSQL executor hooks (`ExecutorStart` / `ExecutorEnd`). It intercepts planner/executor statements (`SELECT`, `INSERT`, `UPDATE`, `DELETE`, `MERGE`, `PREPARE`/`EXECUTE`, and the query execution phase of `COPY (SELECT ...)`, `CREATE TABLE AS`, and `REFRESH MATERIALIZED VIEW`).

Pure utility commands (`VACUUM`, `ANALYZE`, `CREATE INDEX`, DDL, `COPY table`) execute through `ProcessUtility` and are intentionally excluded so routine maintenance and recovery operations are never blocked.

---

## Deterministic Matching Precedence

Rules are matched in strict specificity order over `(query_id, db_oid, role_oid)`. A `present_mask` bitmask skips any pattern not currently populated:

1. `(query_id, db_oid, role_oid)`
2. `(query_id, db_oid, 0)`
3. `(query_id, 0, role_oid)`
4. `(query_id, 0, 0)`
5. `(0, db_oid, role_oid)`
6. `(0, db_oid, 0)`
7. `(0, 0, role_oid)`
8. `(0, 0, 0)`

The first matching rule wins. Queries with `query_id = 0` still match wildcard patterns (`5`–`8`).

---

## Rejection Error Format

When a query is rejected, `pgbreaker` fails fast in `ExecutorStart` with custom Class 53 (`Insufficient Resources`) SQLSTATE **`53P01`**:

```text
ERROR:  53P01: pgbreaker: query rejected by circuit breaker
DETAIL: pgbreaker rule_id=1 reason=concurrency_limit query_id=-4829103847129384 db_oid=16384 role_oid=16385
```

- `SQLSTATE`: `53P01` (Class 53 signals retryable resource exhaustion to clients and pools).
- `reason`: `concurrency_limit` or `qps_limit`.
- When `pgbreaker.log_rejects = on`, server logs emit matching entries capped at `10` lines/second across the instance:
  ```text
  LOG:  pgbreaker: rejected query (rule_id=1 reason=concurrency_limit query_id=-4829103847129384 db_oid=16384 role_oid=16385)
  ```

---

## Operational Playbooks

### 1. Safe Shadow-First Rollout

Validate impact before blocking live traffic by creating a rule with `shadow => true` (or enabling `pgbreaker.shadow = on` globally via `SIGHUP`):

```sql
SELECT pgbreaker.set_rule(
    query_id        => 771829301293847,
    max_concurrency => 20,
    shadow          => true
);

-- Watch active_count and shadows_total under real traffic
SELECT rule_id, active_count, hits_total, shadows_total
FROM pgbreaker.rules;

-- Upsert the same key with shadow => false to enforce
SELECT pgbreaker.set_rule(
    query_id        => 771829301293847,
    max_concurrency => 20,
    shadow          => false
);
```

### 2. Emergency Hot Bypass (`SIGHUP`)

Immediately bypass all `pgbreaker` enforcement without restarting PostgreSQL or losing persisted rules:

```sql
ALTER SYSTEM SET pgbreaker.enabled = off;
SELECT pg_reload_conf();
```

Re-enable once the incident is resolved:

```sql
ALTER SYSTEM SET pgbreaker.enabled = on;
SELECT pg_reload_conf();
```

### 3. Read-Only Hot Standby Local Trip

Because `pgbreaker` stores state in node-local shared memory and `$PGDATA/pg_stat/pgbreaker.rules` (with zero catalog writes and zero SPI), you can trip a runaway reporting query directly on a read-only hot standby without touching the primary:

```sql
-- Run directly on the standby as superuser
SELECT pgbreaker.trip(query_id => -4829103847129384);
```

The rule applies only to that standby and survives standby restarts automatically.

### 4. Persistence & Fail-Open Recovery

- Every mutating call writes `$PGDATA/pg_stat/pgbreaker.rules.tmp`, calls `pg_fsync`, and atomically renames it into `$PGDATA/pg_stat/pgbreaker.rules` with a 20-byte magic/version/CRC32C header and fixed 40-byte records.
- On restart, `shmem_startup_hook` reloads all rules before PostgreSQL accepts client connections.
- If the file is missing, truncated, corrupt (CRC32C mismatch), or has an incompatible version, `pgbreaker` logs a `WARNING` and starts cleanly with zero rules (**Fail-Open**)—it never blocks PostgreSQL startup.

### 5. `DROP EXTENSION pgbreaker` Semantics

`DROP EXTENSION pgbreaker` drops only the SQL functions and views in the current database. Because active rules live in instance-wide shared memory and `$PGDATA/pg_stat/pgbreaker.rules`, existing rules remain enforced until you run `SELECT pgbreaker.clear_rules()` before dropping, bypass with `pgbreaker.enabled = off`, or remove `pgbreaker` from `shared_preload_libraries` and restart PostgreSQL.
