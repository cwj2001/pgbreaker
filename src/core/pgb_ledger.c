/*-------------------------------------------------------------------------
 *
 * pgb_ledger.c
 *    Fixed-depth (32) per-backend slot ledger for leak-free unwinding across
 *    normal execution end, subtransaction aborts, transaction aborts, and
 *    backend exit.
 *
 * Zero postgres.h dependency (unless -DPGB_USE_PG_ATOMICS), zero malloc.
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_core.h"

void
pgb_ledger_init(PgbSlotLedger *ledger)
{
	if (ledger == NULL)
		return;
	memset(ledger, 0, sizeof(*ledger));
}

bool
pgb_ledger_push(PgbSlotLedger *ledger,
				uint32_t slot_idx,
				uint64_t rule_gen,
				uint32_t subxid)
{
	return pgb_ledger_push_tagged(ledger, slot_idx, rule_gen, subxid, 0ULL);
}

bool
pgb_ledger_push_tagged(PgbSlotLedger *ledger,
					   uint32_t slot_idx,
					   uint64_t rule_gen,
					   uint32_t subxid,
					   uint64_t cookie)
{
	PgbLedgerEntry *e;

	if (ledger == NULL)
		return false;

	if (ledger->depth >= PGB_LEDGER_MAX_DEPTH)
	{
		ledger->overflow_count++;
		return false;
	}

	e = &ledger->entries[ledger->depth];
	e->slot_idx = slot_idx;
	e->rule_gen = rule_gen;
	e->subxid = subxid;
	e->cookie = cookie;
	ledger->depth++;
	return true;
}

bool
pgb_ledger_pop(PgbSlotLedger *ledger, PgbLedgerEntry *out)
{
	if (ledger == NULL || ledger->depth == 0u)
		return false;

	ledger->depth--;
	if (out != NULL)
		*out = ledger->entries[ledger->depth];
	return true;
}

bool
pgb_ledger_pop_by_cookie(PgbSlotLedger *ledger,
						 uint64_t cookie,
						 PgbLedgerEntry *out)
{
	uint32_t i;
	uint32_t pos;
	uint32_t j;

	if (ledger == NULL || ledger->depth == 0u)
		return false;

	/* Search top-down so standard LIFO execution terminates on first check. */
	for (i = ledger->depth; i > 0u; i--)
	{
		pos = i - 1u;
		if (ledger->entries[pos].cookie == cookie)
		{
			if (out != NULL)
				*out = ledger->entries[pos];
			for (j = pos + 1u; j < ledger->depth; j++)
				ledger->entries[j - 1u] = ledger->entries[j];
			ledger->depth--;
			return true;
		}
	}

	return false;
}

void
pgb_ledger_reparent_subxact(PgbSlotLedger *ledger,
							uint32_t from_subxid,
							uint32_t to_subxid)
{
	uint32_t i;

	if (ledger == NULL)
		return;

	for (i = 0u; i < ledger->depth; i++)
	{
		if (ledger->entries[i].subxid == from_subxid)
			ledger->entries[i].subxid = to_subxid;
	}
}

uint32_t
pgb_ledger_drain_subxact(PgbSlotLedger *ledger,
						 uint32_t subxid,
						 PgbLedgerReleaseFn release_fn,
						 void *ctx)
{
	PgbLedgerEntry to_release[PGB_LEDGER_MAX_DEPTH];
	uint32_t       release_cnt;
	uint32_t       write_idx;
	uint32_t       i;

	if (ledger == NULL || ledger->depth == 0u)
		return 0u;

	release_cnt = 0u;
	write_idx = 0u;

	for (i = 0u; i < ledger->depth; i++)
	{
		if (ledger->entries[i].subxid == subxid)
		{
			to_release[release_cnt++] = ledger->entries[i];
		}
		else
		{
			if (write_idx != i)
				ledger->entries[write_idx] = ledger->entries[i];
			write_idx++;
		}
	}

	/* Commit compacted depth before invoking callbacks (reentrancy-safe). */
	ledger->depth = write_idx;

	if (release_fn != NULL)
	{
		for (i = release_cnt; i > 0u; i--)
		{
			release_fn(to_release[i - 1u].slot_idx,
					   to_release[i - 1u].rule_gen,
					   ctx);
		}
	}

	return release_cnt;
}

uint32_t
pgb_ledger_drain_all(PgbSlotLedger *ledger,
					 PgbLedgerReleaseFn release_fn,
					 void *ctx)
{
	PgbLedgerEntry to_release[PGB_LEDGER_MAX_DEPTH];
	uint32_t       count;
	uint32_t       i;

	if (ledger == NULL || ledger->depth == 0u)
		return 0u;

	count = ledger->depth;
	if (count > PGB_LEDGER_MAX_DEPTH)
		count = PGB_LEDGER_MAX_DEPTH;

	for (i = 0u; i < count; i++)
		to_release[i] = ledger->entries[i];

	/* Reset depth before invoking callbacks (reentrancy-safe). */
	ledger->depth = 0u;

	if (release_fn != NULL)
	{
		for (i = count; i > 0u; i--)
		{
			release_fn(to_release[i - 1u].slot_idx,
					   to_release[i - 1u].rule_gen,
					   ctx);
		}
	}

	return count;
}
