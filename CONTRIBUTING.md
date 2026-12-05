# Contributing to pgbreaker

Contributions are welcome—bug reports, fixes, tests, and documentation improvements all help keep `pgbreaker` tight and reliable.

## Scope & Discuss First

`pgbreaker` is intentionally minimal: it implements only fast-fail integer-key `(query_id, db_oid, role_oid)` concurrency/trip control and lock-free GCRA QPS limiting inside PostgreSQL.

Before writing code for a new feature or behavioral change, please open a GitHub issue to discuss the design and check [Explicit Non-Goals](docs/architecture.md#explicit-non-goals). Changes that add SQL auditing/firewalls, regex or SQL-text matching, in-backend wait queues, cross-node rule replication, or adaptive heuristics are out of scope.

## Reporting Bugs

Open an issue on GitHub and include:

- `pgbreaker` version or commit SHA
- PostgreSQL version (`SELECT version();`) and OS/architecture
- Relevant configuration (`shared_preload_libraries`, `compute_query_id`, and `pgbreaker.*` GUCs)
- Minimal reproduction SQL or script, expected behavior, and actual behavior
- Relevant PostgreSQL server log output (redact sensitive values)

For security vulnerabilities, **do not** open a public issue—follow [SECURITY.md](SECURITY.md) instead.

## Pull Requests & Coding Standards

- **Language**: Write all source code, comments, error messages, SQL, tests, commit messages, and documentation in English.
- **C99 & strict PGXS warnings**: Keep code Pure C99 and compile cleanly with zero warnings under PGXS flags (`-Wall -Wextra -Wdeclaration-after-statement -Wmissing-prototypes -Wshadow=compatible-local -Werror=vla`).
- **Core / adapter seam**: Keep `src/core/` completely free of `postgres.h` and PostgreSQL headers so it compiles and passes sanitizers standalone.
- **Hot-path budget**: Warmed `ExecutorStart` / `ExecutorEnd` must perform zero `LWLock` acquisitions, zero `malloc` / `palloc`, and zero string operations, and must preserve zero-leak lease unwinding across errors and cancellations.
- **Tests, docs & commits**: Keep PRs and commits focused. Add regression tests for every bug fix or behavior change, update [docs/reference.md](docs/reference.md) or [docs/architecture.md](docs/architecture.md) when user-visible behavior changes, and leave [CHANGELOG.md](CHANGELOG.md) edits to release preparation.

## Running Tests Locally

Run the core sanitizer suite and PostgreSQL integration suite before opening a PR:

```bash
# 1. Standalone core suite (C99 & C11 ASan+UBSan, TSan, GCC -O2; no PostgreSQL required)
make test-core

# 2. Build and install against PostgreSQL 14-18 (pass PG_CONFIG=... if non-default)
make && sudo make install

# 3. PostgreSQL integration, chaos, hot-standby, and pg_stat_statements co-loading tests
SKIP_BENCH=1 make test-pg   # fast CI mode (~16s)
make test-pg                # full suite including pgbench
```

CI runs `make test-core`, PostgreSQL 14–18 integration/chaos tests (including default LLVM bitcode on PG 16), and the Docker chaos demo smoke test on every pull request.

## License

By submitting a pull request or patch, you agree that your contribution will be licensed under the [PostgreSQL License](LICENSE).
