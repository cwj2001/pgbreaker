# Contributing to pgbreaker

Bug reports, fixes, tests, and documentation improvements are all welcome.

## Scope & Discuss First

`pgbreaker` implements only fast-fail integer-key `(query_id, db_oid, role_oid)` concurrency/trip control and lock-free GCRA QPS limiting inside PostgreSQL. Before working on a new feature or behavior change, please open an issue and review [Explicit Non-Goals](docs/architecture.md#explicit-non-goals).

## Reporting Bugs

Open a GitHub issue with:

- `pgbreaker` version or commit SHA, PostgreSQL version (`SELECT version();`), and OS/architecture
- Relevant configuration (`shared_preload_libraries`, `compute_query_id`, `pgbreaker.*` GUCs)
- Minimal reproduction steps, expected vs. actual behavior, and relevant server logs

For security issues, follow [SECURITY.md](SECURITY.md) instead of opening a public issue.

## Pull Requests & Coding Standards

- **English only**: write all code, comments, SQL, error messages, tests, commits, and docs in English.
- **C99 & strict PGXS warnings**: compile warning-free under `-Wall -Wextra -Wdeclaration-after-statement -Wmissing-prototypes -Wshadow=compatible-local -Werror=vla`.
- **Core / adapter seam**: keep `src/core/` free of `postgres.h` so it compiles and passes sanitizers standalone; keep warmed `ExecutorStart`/`ExecutorEnd` free of locks, heap allocations, and string operations.
- **Focused PRs**: include regression tests and update [docs/reference.md](docs/reference.md) or [docs/architecture.md](docs/architecture.md) when behavior changes. Leave [CHANGELOG.md](CHANGELOG.md) edits to release prep.

## Running Tests Locally

```bash
make test-core              # C99 & C11 ASan+UBSan, TSan, GCC -O2 (no PostgreSQL needed)
make && sudo make install   # PG 14-18 (pass PG_CONFIG=... if non-default)
SKIP_BENCH=1 make test-pg   # fast integration/chaos/standby/co-loading suite
make test-pg                # full suite including pgbench
```

## License

Contributions are licensed under the [PostgreSQL License](LICENSE).
