# pgbreaker 30-Second Chaos Demo

Demonstrates a runaway slow query exhausting a fixed PostgreSQL connection pool (10 app slots, 4 reserved superuser slots), followed by live recovery via `pgbreaker.trip()` without a restart.

## Run

Requires Docker Compose v2 (`>= 2.20`). PostgreSQL binds only to loopback (`127.0.0.1`) inside the container with no exposed host ports; rerunning clears existing demo rules.

```bash
cd demo && ./run_demo.sh
docker compose -p "pgbreaker-demo-$(id -u)" down -v   # tear down
```

## What You Will See

1. **Healthy baseline**: core OLTP lookups (`SELECT amount FROM orders WHERE id = 1`) run smoothly as `app_user`.
2. **Poison query storm**: 12 slow queries (`pg_sleep(1.5)`) fill all 10 app slots and starve core OLTP traffic.
3. **Live circuit breaker**: `postgres` connects on a reserved slot, finds the poison `query_id` in `pg_stat_activity`, and calls `pgbreaker.trip(query_id)`. Poison queries fail fast with `53P01` and core OLTP recovers while the storm continues.
4. **Live telemetry**: `pgbreaker.rules` displays the rejection count before the demo disarms the rule.
