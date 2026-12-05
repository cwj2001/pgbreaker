# Changelog

All notable changes to `pgbreaker` are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.1.0] - 2026-12-05

Initial release of `pgbreaker` for PostgreSQL 14-18.

### Added

- Integer-key `(query_id, db_oid, role_oid)` circuit breaking (`trip`), concurrency limiting, and smooth GCRA QPS limiting across simple, extended, and prepared queries.
- Minimal SQL surface: 4 GUCs (`enabled`, `shadow`, `max_rules`, `log_rejects`), 5 superuser control functions (`trip`, `set_rule`, `remove_rule`, `clear_rules`, `reset_stats`), and 2 `pg_read_all_stats` views (`rules`, `status`).
- Lock-free steady-state executor hot path with zero-leak lease unwinding across errors, timeouts, cancellations, savepoints, cursors, and backend exits.
- Node-local atomic rule persistence (`$PGDATA/pg_stat/pgbreaker.rules`) with Fail-Open recovery and local `trip()` support on read-only hot standbys.
- Built-in lockout protection (superuser, `pg_use_reserved_connections` on PG 16+, parallel workers, `EXPLAIN`-only, nested queries, maintenance DDL, and `SIGHUP` bypass), least-privilege SQL grants, install-time schema safety checks, and bounded server reject logging.
- Verified bidirectional co-loading with `pg_stat_statements`, PG 14-18 CI matrix, Docker Compose 30-second chaos demo, and prebuilt Debian 12 `.deb`, EL9 `.rpm`, and PGXN `.zip` release packages.

[0.1.0]: https://github.com/cwj2001/pgbreaker/releases/tag/v0.1.0
