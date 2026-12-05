/*-------------------------------------------------------------------------
 *
 * pgb_pg.h
 *    Internal PostgreSQL adapter declarations and version compatibility
 *    macros shared across src/pg/ source files (PG 14 - 18).
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#ifndef PGB_PG_H
#define PGB_PG_H

/* postgres.h must always be included first in PG extension translation units. */
#include "postgres.h"

#include "pgb_core.h"

#include "catalog/pg_authid_d.h"
#include "pgstat.h"
#include "port/pg_crc32c.h"
#include "storage/lwlock.h"
#include "utils/errcodes.h"

/* -------------------------------------------------------------------------
 * Extension Identity & Constants
 * -------------------------------------------------------------------------
 */
#define PGB_VERSION                 "0.1.0"
#define PGB_TRANCHE_NAME            "pgbreaker"
#define PGB_SHMEM_NAME              "pgbreaker"
#define PGB_NUM_LWLOCKS             2

#define PGB_PERSIST_MAGIC           0x50474252u  /* "PGBR" */
#define PGB_PERSIST_VERSION         1u
#define PGB_PERSIST_REL_PATH        PGSTAT_STAT_PERMANENT_DIRECTORY "/pgbreaker.rules"
#define PGB_PERSIST_TMP_REL_PATH    PGSTAT_STAT_PERMANENT_DIRECTORY "/pgbreaker.rules.tmp"

/* Cap reject log lines to avoid flooding server logs during traffic storms. */
#define PGB_MAX_REJECT_LOGS_PER_SEC 10u

/*
 * Custom Class 53 (Insufficient Resources) SQLSTATE for circuit breaker
 * rejections: "53P01". Clients and pools recognize class 53 as retryable
 * resource exhaustion and can inspect DETAIL for rule_id/reason.
 */
#define PGB_ERRCODE_REJECTED        MAKE_SQLSTATE('5', '3', 'P', '0', '1')

/* -------------------------------------------------------------------------
 * PostgreSQL 14 - 18 Version Compatibility Macros
 * -------------------------------------------------------------------------
 */
#if PG_VERSION_NUM >= 150000
#define PGB_HAS_SHMEM_REQUEST_HOOK    1
#define PGB_HAS_INIT_MATERIALIZED_SRF 1
#else
#define PGB_HAS_SHMEM_REQUEST_HOOK    0
#define PGB_HAS_INIT_MATERIALIZED_SRF 0
#endif

#if PG_VERSION_NUM >= 160000 && defined(ROLE_PG_USE_RESERVED_CONNECTIONS)
#define PGB_HAS_RESERVED_CONNECTIONS_ROLE 1
#else
#define PGB_HAS_RESERVED_CONNECTIONS_ROLE 0
#endif

/* -------------------------------------------------------------------------
 * Fixed Shared Memory Header (precedes CACHELINEALIGN'd PgbRuleSlot array)
 * -------------------------------------------------------------------------
 */
typedef struct PgbShmemHeader
{
	/* Cacheline 0: control-plane locks and configuration. */
	LWLock         *lock;                       /* short rule-table & snapshot lock */
	LWLock         *persist_lock;               /* serializes atomic disk persistence */
	uint32_t        max_rules;
	uint32_t        next_rule_id;
	bool            persist_truncated;          /* lock: startup file > max_rules */
	bool            persist_save_pending;       /* lock: explicit mutation awaiting save */
	bool            persist_parent_sync_pending;/* persist_lock: $PGDATA dir needs fsync */

	/* Cacheline 1: hot read-mostly atomics checked on every query. */
	PGB_ALIGNAS(PGB_CACHELINE_SIZE)
	pgb_atomic_u64  rule_epoch;        /* incremented on every rule mutation */
	pgb_atomic_u64  persisted_epoch;   /* last rule_epoch durably persisted */
	pgb_atomic_u32  rule_count;        /* active rule count; 0 => fast skip */

	/* Cacheline 2: isolated reject log rate-limiter (no false sharing). */
	PGB_ALIGNAS(PGB_CACHELINE_SIZE)
	pgb_atomic_u64  log_window_state;  /* packed (sec48 << 16) | count16 */
} PgbShmemHeader;

/* -------------------------------------------------------------------------
 * On-Disk Persistence Record Format (native-endian, fixed-width, zero pad)
 * -------------------------------------------------------------------------
 */
typedef struct PgbPersistHeader
{
	uint32_t  magic;
	uint32_t  version;
	uint32_t  rule_count;
	uint32_t  next_rule_id;
	pg_crc32c crc;
} PgbPersistHeader;

typedef struct PgbPersistRule
{
	uint32_t rule_id;
	int32_t  max_concurrency;
	int32_t  max_qps;
	int32_t  burst;
	int64_t  query_id;
	uint32_t db_oid;
	uint32_t role_oid;
	uint8_t  shadow;
	uint8_t  reserved[7];
} PgbPersistRule;

StaticAssertDecl(sizeof(PgbPersistHeader) == 20,
				 "PgbPersistHeader must have deterministic 20-byte layout");
StaticAssertDecl(sizeof(PgbPersistRule) == 40,
				 "PgbPersistRule must have deterministic 40-byte layout");

/* -------------------------------------------------------------------------
 * Global GUC Variables (defined in pgb_hooks.c)
 * -------------------------------------------------------------------------
 */
extern bool pgb_enabled;
extern bool pgb_global_shadow;
extern int  pgb_max_rules;
extern bool pgb_log_rejects;

/* -------------------------------------------------------------------------
 * Shared Memory Pointers (defined in pgb_shmem.c)
 * -------------------------------------------------------------------------
 */
extern PgbShmemHeader *pgb_shmem;
extern PgbRuleSlot    *pgb_slots;

/* -------------------------------------------------------------------------
 * Shared Memory, Snapshot & Persistence API (pgb_shmem.c)
 * -------------------------------------------------------------------------
 */
extern Size pgb_shmem_size(int max_rules);
extern void pgb_shmem_install_hooks(void);
extern PgbLocalSnapshot *pgb_snapshot_get(bool force_refresh);
extern void pgb_persist_flush(uint64_t target_epoch);

#endif /* PGB_PG_H */
