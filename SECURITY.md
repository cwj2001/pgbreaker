# Security Policy

## Supported Versions

| Version | Supported |
| :--- | :--- |
| `0.1.x` | Yes |
| `< 0.1.0` | No |

## Reporting a Vulnerability

Please do not open public GitHub issues for security vulnerabilities. Report them privately via:

1. **GitHub Security Advisories** (preferred): `https://github.com/cwj2001/pgbreaker/security/advisories/new`
2. **Email**: `2965241316@qq.com` (subject prefix `[pgbreaker security]`)

Include your PostgreSQL version, OS/architecture, `pgbreaker` version or commit SHA, minimal reproduction steps, and impact. Expect an initial response within 3 business days.

## Security Model & Scope

- **Privileges**: `pgbreaker` runs inside PostgreSQL backends. All mutating functions require superuser in both SQL and C. Views grant read-only access only to `pg_read_all_stats` (never `PUBLIC`), and `persist_path` redacts `$PGDATA` unless `pg_read_all_settings` is held.
- **Install & persistence safety**: `CREATE EXTENSION pgbreaker` refuses untrusted or non-empty pre-existing schemas, and startup rule loading fails open on unreadable or corrupt state files.
- **Scope**: `pgbreaker` is an availability and load-shedding extension, not a SQL firewall, auditing tool, or row/table access-control mechanism.
