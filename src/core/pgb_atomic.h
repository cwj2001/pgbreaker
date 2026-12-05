/*-------------------------------------------------------------------------
 *
 * pgb_atomic.h
 *    Thin atomic and cacheline-alignment abstraction for pgbreaker core.
 *
 * Build modes:
 *   1. -DPGB_USE_PG_ATOMICS: wraps PostgreSQL port/atomics.h
 *      (must be passed uniformly via compiler flags to all translation units).
 *   2. C11 (<stdatomic.h>): standard C11 atomics (zero PostgreSQL dependency).
 *   3. GCC / Clang __atomic builtins: strict C99 fallback (zero PG dependency,
 *      fully instrumented by ASan, UBSan, and TSan).
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#ifndef PGB_ATOMIC_H
#define PGB_ATOMIC_H

#ifdef PGB_USE_PG_ATOMICS
/*
 * postgres.h must be included before any other header when compiling against
 * PostgreSQL server headers.
 */
#include "postgres.h"
#include "port/atomics.h"
#else
#include <stdbool.h>
#include <stdint.h>
#endif

#ifndef PGB_CACHELINE_SIZE
#define PGB_CACHELINE_SIZE 64
#endif

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define PGB_ALIGNAS(n) _Alignas(n)
#elif defined(__GNUC__) || defined(__clang__)
#define PGB_ALIGNAS(n) __attribute__((aligned(n)))
#else
#error "pgb_atomic.h requires C11 _Alignas or GCC/Clang __attribute__((aligned))"
#endif

/* -------------------------------------------------------------------------
 * Mode 1: PostgreSQL native atomics (PG 14 - 18)
 * -------------------------------------------------------------------------
 */
#if defined(PGB_USE_PG_ATOMICS)

#ifdef PG_HAVE_ATOMIC_U64_SIMULATION
#error "pgbreaker requires native lock-free 64-bit atomics (PG_HAVE_ATOMIC_U64_SIMULATION is unsupported)"
#endif

typedef struct pgb_atomic_u32
{
	pg_atomic_uint32 pg;
} pgb_atomic_u32;

typedef struct pgb_atomic_u64
{
	pg_atomic_uint64 pg;
} pgb_atomic_u64;

static inline void
pgb_atomic_init_u32(pgb_atomic_u32 *ptr, uint32_t val)
{
	pg_atomic_init_u32(&ptr->pg, (uint32) val);
}

static inline uint32_t
pgb_atomic_load_relaxed_u32(pgb_atomic_u32 *ptr)
{
	return (uint32_t) pg_atomic_read_u32(&ptr->pg);
}

static inline uint32_t
pgb_atomic_load_acquire_u32(pgb_atomic_u32 *ptr)
{
	uint32 val;

	val = pg_atomic_read_u32(&ptr->pg);
	pg_memory_barrier();
	return (uint32_t) val;
}

static inline void
pgb_atomic_store_relaxed_u32(pgb_atomic_u32 *ptr, uint32_t val)
{
	pg_atomic_write_u32(&ptr->pg, (uint32) val);
}

static inline void
pgb_atomic_store_release_u32(pgb_atomic_u32 *ptr, uint32_t val)
{
	pg_memory_barrier();
	pg_atomic_write_u32(&ptr->pg, (uint32) val);
}

static inline bool
pgb_atomic_cas_u32(pgb_atomic_u32 *ptr, uint32_t *expected, uint32_t desired)
{
	uint32 exp;
	bool   ok;

	exp = (uint32) (*expected);
	ok = pg_atomic_compare_exchange_u32(&ptr->pg, &exp, (uint32) desired);
	*expected = (uint32_t) exp;
	return ok;
}

static inline uint32_t
pgb_atomic_fetch_add_u32(pgb_atomic_u32 *ptr, uint32_t delta)
{
	return (uint32_t) pg_atomic_fetch_add_u32(&ptr->pg, (int32) delta);
}

static inline void
pgb_atomic_init_u64(pgb_atomic_u64 *ptr, uint64_t val)
{
	pg_atomic_init_u64(&ptr->pg, (uint64) val);
}

static inline uint64_t
pgb_atomic_load_relaxed_u64(pgb_atomic_u64 *ptr)
{
	return (uint64_t) pg_atomic_read_u64(&ptr->pg);
}

static inline uint64_t
pgb_atomic_load_acquire_u64(pgb_atomic_u64 *ptr)
{
	uint64 val;

	val = pg_atomic_read_u64(&ptr->pg);
	pg_memory_barrier();
	return (uint64_t) val;
}

static inline void
pgb_atomic_store_relaxed_u64(pgb_atomic_u64 *ptr, uint64_t val)
{
	pg_atomic_write_u64(&ptr->pg, (uint64) val);
}

static inline void
pgb_atomic_store_release_u64(pgb_atomic_u64 *ptr, uint64_t val)
{
	pg_memory_barrier();
	pg_atomic_write_u64(&ptr->pg, (uint64) val);
}

static inline bool
pgb_atomic_cas_u64(pgb_atomic_u64 *ptr, uint64_t *expected, uint64_t desired)
{
	uint64 exp;
	bool   ok;

	exp = (uint64) (*expected);
	ok = pg_atomic_compare_exchange_u64(&ptr->pg, &exp, (uint64) desired);
	*expected = (uint64_t) exp;
	return ok;
}

static inline uint64_t
pgb_atomic_fetch_add_u64(pgb_atomic_u64 *ptr, uint64_t delta)
{
	return (uint64_t) pg_atomic_fetch_add_u64(&ptr->pg, (int64) delta);
}

/* -------------------------------------------------------------------------
 * Mode 2: Standard C11 <stdatomic.h> (standalone)
 * -------------------------------------------------------------------------
 */
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(__STDC_NO_ATOMICS__)

#include <stdatomic.h>

typedef struct pgb_atomic_u32
{
	_Atomic uint32_t v;
} pgb_atomic_u32;

typedef struct pgb_atomic_u64
{
	_Atomic uint64_t v;
} pgb_atomic_u64;

static inline void
pgb_atomic_init_u32(pgb_atomic_u32 *ptr, uint32_t val)
{
	atomic_init(&ptr->v, val);
}

static inline uint32_t
pgb_atomic_load_relaxed_u32(pgb_atomic_u32 *ptr)
{
	return atomic_load_explicit(&ptr->v, memory_order_relaxed);
}

static inline uint32_t
pgb_atomic_load_acquire_u32(pgb_atomic_u32 *ptr)
{
	return atomic_load_explicit(&ptr->v, memory_order_acquire);
}

static inline void
pgb_atomic_store_relaxed_u32(pgb_atomic_u32 *ptr, uint32_t val)
{
	atomic_store_explicit(&ptr->v, val, memory_order_relaxed);
}

static inline void
pgb_atomic_store_release_u32(pgb_atomic_u32 *ptr, uint32_t val)
{
	atomic_store_explicit(&ptr->v, val, memory_order_release);
}

static inline bool
pgb_atomic_cas_u32(pgb_atomic_u32 *ptr, uint32_t *expected, uint32_t desired)
{
	return atomic_compare_exchange_strong_explicit(
		&ptr->v, expected, desired,
		memory_order_acq_rel, memory_order_acquire);
}

static inline uint32_t
pgb_atomic_fetch_add_u32(pgb_atomic_u32 *ptr, uint32_t delta)
{
	return atomic_fetch_add_explicit(&ptr->v, delta, memory_order_relaxed);
}

static inline void
pgb_atomic_init_u64(pgb_atomic_u64 *ptr, uint64_t val)
{
	atomic_init(&ptr->v, val);
}

static inline uint64_t
pgb_atomic_load_relaxed_u64(pgb_atomic_u64 *ptr)
{
	return atomic_load_explicit(&ptr->v, memory_order_relaxed);
}

static inline uint64_t
pgb_atomic_load_acquire_u64(pgb_atomic_u64 *ptr)
{
	return atomic_load_explicit(&ptr->v, memory_order_acquire);
}

static inline void
pgb_atomic_store_relaxed_u64(pgb_atomic_u64 *ptr, uint64_t val)
{
	atomic_store_explicit(&ptr->v, val, memory_order_relaxed);
}

static inline void
pgb_atomic_store_release_u64(pgb_atomic_u64 *ptr, uint64_t val)
{
	atomic_store_explicit(&ptr->v, val, memory_order_release);
}

static inline bool
pgb_atomic_cas_u64(pgb_atomic_u64 *ptr, uint64_t *expected, uint64_t desired)
{
	return atomic_compare_exchange_strong_explicit(
		&ptr->v, expected, desired,
		memory_order_acq_rel, memory_order_acquire);
}

static inline uint64_t
pgb_atomic_fetch_add_u64(pgb_atomic_u64 *ptr, uint64_t delta)
{
	return atomic_fetch_add_explicit(&ptr->v, delta, memory_order_relaxed);
}

/* -------------------------------------------------------------------------
 * Mode 3: Strict C99 with GCC / Clang __atomic builtins (standalone)
 * -------------------------------------------------------------------------
 */
#elif defined(__GNUC__) || defined(__clang__)

typedef struct pgb_atomic_u32
{
	uint32_t v;
} pgb_atomic_u32;

typedef struct pgb_atomic_u64
{
	uint64_t v;
} pgb_atomic_u64;

static inline void
pgb_atomic_init_u32(pgb_atomic_u32 *ptr, uint32_t val)
{
	__atomic_store_n(&ptr->v, val, __ATOMIC_RELAXED);
}

static inline uint32_t
pgb_atomic_load_relaxed_u32(pgb_atomic_u32 *ptr)
{
	return __atomic_load_n(&ptr->v, __ATOMIC_RELAXED);
}

static inline uint32_t
pgb_atomic_load_acquire_u32(pgb_atomic_u32 *ptr)
{
	return __atomic_load_n(&ptr->v, __ATOMIC_ACQUIRE);
}

static inline void
pgb_atomic_store_relaxed_u32(pgb_atomic_u32 *ptr, uint32_t val)
{
	__atomic_store_n(&ptr->v, val, __ATOMIC_RELAXED);
}

static inline void
pgb_atomic_store_release_u32(pgb_atomic_u32 *ptr, uint32_t val)
{
	__atomic_store_n(&ptr->v, val, __ATOMIC_RELEASE);
}

static inline bool
pgb_atomic_cas_u32(pgb_atomic_u32 *ptr, uint32_t *expected, uint32_t desired)
{
	return __atomic_compare_exchange_n(
		&ptr->v, expected, desired, false,
		__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline uint32_t
pgb_atomic_fetch_add_u32(pgb_atomic_u32 *ptr, uint32_t delta)
{
	return __atomic_fetch_add(&ptr->v, delta, __ATOMIC_RELAXED);
}

static inline void
pgb_atomic_init_u64(pgb_atomic_u64 *ptr, uint64_t val)
{
	__atomic_store_n(&ptr->v, val, __ATOMIC_RELAXED);
}

static inline uint64_t
pgb_atomic_load_relaxed_u64(pgb_atomic_u64 *ptr)
{
	return __atomic_load_n(&ptr->v, __ATOMIC_RELAXED);
}

static inline uint64_t
pgb_atomic_load_acquire_u64(pgb_atomic_u64 *ptr)
{
	return __atomic_load_n(&ptr->v, __ATOMIC_ACQUIRE);
}

static inline void
pgb_atomic_store_relaxed_u64(pgb_atomic_u64 *ptr, uint64_t val)
{
	__atomic_store_n(&ptr->v, val, __ATOMIC_RELAXED);
}

static inline void
pgb_atomic_store_release_u64(pgb_atomic_u64 *ptr, uint64_t val)
{
	__atomic_store_n(&ptr->v, val, __ATOMIC_RELEASE);
}

static inline bool
pgb_atomic_cas_u64(pgb_atomic_u64 *ptr, uint64_t *expected, uint64_t desired)
{
	return __atomic_compare_exchange_n(
		&ptr->v, expected, desired, false,
		__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline uint64_t
pgb_atomic_fetch_add_u64(pgb_atomic_u64 *ptr, uint64_t delta)
{
	return __atomic_fetch_add(&ptr->v, delta, __ATOMIC_RELAXED);
}

#else
#error "pgb_atomic.h requires PGB_USE_PG_ATOMICS, C11 <stdatomic.h>, or GCC/Clang __atomic builtins"
#endif

#endif /* PGB_ATOMIC_H */
