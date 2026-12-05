/*-------------------------------------------------------------------------
 *
 * pgb_matcher.c
 *    Backend-local read-only snapshot builder and deterministic expected O(1)
 *    integer-key rule matcher for pgbreaker.
 *
 * Zero postgres.h dependency (unless -DPGB_USE_PG_ATOMICS), zero malloc,
 * zero string operations.
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_core.h"

#define PGB_MIN_BUCKET_CAP 32u

uint32_t
pgb_snapshot_bucket_cap(uint32_t max_rules)
{
	uint32_t target;
	uint32_t cap;

	if (max_rules == 0u || max_rules > PGB_MAX_RULES_LIMIT)
		return 0u;

	target = max_rules * 2u;
	cap = PGB_MIN_BUCKET_CAP;
	while (cap < target && cap <= (PGB_MAX_RULES_LIMIT * 4u))
		cap <<= 1;
	return cap;
}

static size_t
pgb_align8(size_t n)
{
	return (n + 7u) & ~(size_t) 7u;
}

static inline uint64_t
pgb_mix64(uint64_t x)
{
	x ^= x >> 30;
	x *= 0xbf58476d1ce4e5b9ULL;
	x ^= x >> 27;
	x *= 0x94d049bb133111ebULL;
	x ^= x >> 31;
	return x;
}

static inline uint64_t
pgb_hash_key(PgbRuleKey key)
{
	uint64_t h1;
	uint64_t h2;

	h1 = pgb_mix64((uint64_t) key.query_id);
	h2 = pgb_mix64(((uint64_t) key.db_oid << 32) | (uint64_t) key.role_oid);
	return pgb_mix64(h1 ^ (h2 * 0x9e3779b97f4a7c15ULL));
}

static const PgbRuleSpec *
pgb_ht_find(const PgbLocalSnapshot *snap, PgbRuleKey key)
{
	uint32_t idx;
	uint32_t step;
	int32_t  entry_idx;

	idx = (uint32_t) pgb_hash_key(key) & snap->bucket_mask;
	for (step = 0u; step < snap->bucket_cap; step++)
	{
		entry_idx = snap->buckets[idx];
		if (entry_idx < 0)
			return NULL;
		if (pgb_key_equal(snap->entries[entry_idx].key, key))
			return &snap->entries[entry_idx];
		idx = (idx + 1u) & snap->bucket_mask;
	}
	return NULL;
}

size_t
pgb_snapshot_required_bytes(uint32_t max_rules)
{
	uint32_t bucket_cap;
	size_t   entries_bytes;
	size_t   buckets_bytes;

	bucket_cap = pgb_snapshot_bucket_cap(max_rules);
	if (bucket_cap == 0u)
		return 0u;

	entries_bytes = pgb_align8((size_t) max_rules * sizeof(PgbRuleSpec));
	buckets_bytes = (size_t) bucket_cap * sizeof(int32_t);

	/* Include 8 bytes of alignment headroom for arbitrary allocated buffers. */
	return 8u + entries_bytes + buckets_bytes;
}

bool
pgb_snapshot_init_typed(PgbLocalSnapshot *snap,
						PgbRuleSpec *entries,
						uint32_t max_rules,
						int32_t *buckets,
						uint32_t bucket_cap)
{
	uint32_t min_cap;
	uint32_t i;

	if (snap == NULL || entries == NULL || buckets == NULL)
		return false;

	min_cap = pgb_snapshot_bucket_cap(max_rules);
	if (min_cap == 0u || bucket_cap < min_cap ||
		(bucket_cap & (bucket_cap - 1u)) != 0u)
		return false;

	snap->cached_epoch = 0ULL;
	snap->max_rules = max_rules;
	snap->rule_count = 0u;
	snap->bucket_cap = bucket_cap;
	snap->bucket_mask = bucket_cap - 1u;
	snap->present_mask = 0u;
	snap->entries = entries;
	snap->buckets = buckets;

	for (i = 0u; i < bucket_cap; i++)
		snap->buckets[i] = -1;

	return true;
}

bool
pgb_snapshot_init(PgbLocalSnapshot *snap,
				  void *buf,
				  size_t buf_size,
				  uint32_t max_rules)
{
	uint32_t  bucket_cap;
	size_t    entries_bytes;
	size_t    buckets_bytes;
	uintptr_t raw_addr;
	uintptr_t aligned_addr;
	size_t    pad;
	uint8_t  *base;

	if (snap == NULL || buf == NULL)
		return false;

	bucket_cap = pgb_snapshot_bucket_cap(max_rules);
	if (bucket_cap == 0u)
		return false;

	entries_bytes = pgb_align8((size_t) max_rules * sizeof(PgbRuleSpec));
	buckets_bytes = (size_t) bucket_cap * sizeof(int32_t);

	raw_addr = (uintptr_t) buf;
	aligned_addr = (raw_addr + 7u) & ~(uintptr_t) 7u;
	pad = (size_t) (aligned_addr - raw_addr);

	if (pad + entries_bytes + buckets_bytes > buf_size)
		return false;

	/*
	 * Caller contract (ISO C99 6.5p6): `buf` must be untyped dynamically
	 * allocated storage (malloc / MemoryContextAlloc).
	 */
	base = (uint8_t *) aligned_addr;
	return pgb_snapshot_init_typed(snap,
								   (PgbRuleSpec *) (void *) base,
								   max_rules,
								   (int32_t *) (void *) (base + entries_bytes),
								   bucket_cap);
}

bool
pgb_snapshot_rebuild(PgbLocalSnapshot *snap,
					 PgbRuleSlot *slots,
					 uint32_t slot_count,
					 uint64_t epoch)
{
	uint32_t     i;
	uint32_t     idx;
	uint32_t     step;
	int32_t      existing;
	uint64_t     gen;
	uint64_t     eval_st;
	bool         complete;
	bool         placed;
	PgbRuleSpec *dst;

	if (snap == NULL || snap->entries == NULL || snap->buckets == NULL)
		return false;

	snap->cached_epoch = 0ULL;
	snap->rule_count = 0u;
	snap->present_mask = 0u;

	for (i = 0u; i < snap->bucket_cap; i++)
		snap->buckets[i] = -1;

	if (slots == NULL || slot_count == 0u)
	{
		snap->cached_epoch = epoch;
		return true;
	}

	complete = true;
	for (i = 0u; i < slot_count; i++)
	{
		if (!slots[i].in_use)
			continue;

		eval_st = pgb_atomic_load_acquire_u64(&slots[i].eval_state);
		if (pgb_unpack_eval_retired(eval_st))
			continue;

		gen = pgb_atomic_load_acquire_u64(&slots[i].rule_gen);
		if ((uint32_t) gen == 0u)
			continue;

		placed = false;
		idx = (uint32_t) pgb_hash_key(slots[i].key) & snap->bucket_mask;
		for (step = 0u; step < snap->bucket_cap; step++)
		{
			existing = snap->buckets[idx];
			if (existing < 0)
			{
				if (snap->rule_count >= snap->max_rules)
				{
					complete = false;
					break;
				}

				dst = &snap->entries[snap->rule_count];
				dst->key = slots[i].key;
				dst->rule_gen = gen;
				dst->slot_idx = i;
				dst->rule_id = slots[i].rule_id;
				dst->max_concurrency = slots[i].max_concurrency;
				dst->max_qps = slots[i].max_qps;
				dst->burst = slots[i].burst;
				dst->shadow = slots[i].shadow;

				snap->buckets[idx] = (int32_t) snap->rule_count;
				snap->rule_count++;
				snap->present_mask |=
					(uint8_t) (1u << pgb_key_pattern(slots[i].key));
				placed = true;
				break;
			}

			if (pgb_key_equal(snap->entries[existing].key, slots[i].key))
			{
				/* Defensive duplicate handling: prefer newer generation. */
				if (gen >= snap->entries[existing].rule_gen)
				{
					dst = &snap->entries[existing];
					dst->rule_gen = gen;
					dst->slot_idx = i;
					dst->rule_id = slots[i].rule_id;
					dst->max_concurrency = slots[i].max_concurrency;
					dst->max_qps = slots[i].max_qps;
					dst->burst = slots[i].burst;
					dst->shadow = slots[i].shadow;
				}
				placed = true;
				break;
			}

			idx = (idx + 1u) & snap->bucket_mask;
		}

		if (!placed)
			complete = false;
	}

	if (!complete)
	{
		snap->cached_epoch = 0ULL;
		return false;
	}

	snap->cached_epoch = epoch;
	return true;
}

const PgbRuleSpec *
pgb_match(const PgbLocalSnapshot *snap, PgbRuleKey key)
{
	uint8_t            mask;
	uint8_t            p;
	PgbRuleKey         probe;
	const PgbRuleSpec *found;

	if (snap == NULL || snap->present_mask == 0u ||
		snap->rule_count == 0u || snap->buckets == NULL)
		return NULL;

	/*
	 * Filter present_mask to patterns compatible with `key`:
	 *   query_id == 0 -> only patterns 4..7 (0xF0)
	 *   db_oid   == 0 -> only patterns 2,3,6,7 (0xCC)
	 *   role_oid == 0 -> only patterns 1,3,5,7 (0xAA)
	 */
	mask = snap->present_mask;
	if (key.query_id == 0)
		mask &= 0xF0u;
	if (key.db_oid == 0u)
		mask &= 0xCCu;
	if (key.role_oid == 0u)
		mask &= 0xAAu;

	if (mask == 0u)
		return NULL;

	/* Probe strictly in precedence order: 0=(q,d,r) .. 7=(0,0,0). */
	for (p = 0u; p < 8u; p++)
	{
		if ((mask & (uint8_t) (1u << p)) == 0u)
			continue;

		probe.query_id = (p & 4u) ? 0 : key.query_id;
		probe.db_oid = (p & 2u) ? 0u : key.db_oid;
		probe.role_oid = (p & 1u) ? 0u : key.role_oid;

		found = pgb_ht_find(snap, probe);
		if (found != NULL)
			return found;
	}

	return NULL;
}
