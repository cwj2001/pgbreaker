# pgbreaker 30-Second Chaos Demo

Demonstrates a runaway slow query saturating a fixed PostgreSQL connection pool (`max_connections = 14`, `superuser_reserved_connections = 4`, leaving `10` app slots), followed by live recovery via `SELECT pgbreaker.trip(query_id)` with zero restart.

## Run

Requires Docker with Compose v2 (`docker compose`). No local `psql` installation needed.

```bash
cd demo
./run_demo.sh
```

Tear down when finished:

```bash
docker compose down -v
```

## What Happens

1. **Healthy baseline**: core OLTP lookups (`SELECT amount FROM orders WHERE id = 1`) run as `app_user` with `20/20` success.
2. **Poison query storm (unprotected)**: 12 concurrent slow queries (`pg_sleep(1.5)`) saturate all 10 non-superuser connection slots, starving core OLTP queries.
3. **1-second circuit breaker**: `postgres` connects via a reserved superuser slot, reads the poison `query_id` from `pg_stat_activity`, and calls `SELECT pgbreaker.trip(query_id)`. Poison queries immediately fail fast with `SQLSTATE 53P01` while core OLTP recovers to `20/20` success.
4. **Verification**: prints `pgbreaker.rules` showing live `rejects_total` and `active_count = 0`.
