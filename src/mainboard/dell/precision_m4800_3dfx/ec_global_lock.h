/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef M4800_EC_GLOBAL_LOCK_H
#define M4800_EC_GLOBAL_LOCK_H

#include <stdbool.h>
#include <stdint.h>

#define M4800_APM_EC_LOCK_INIT 0xd6
#define EC_GL_PENDING 1u
#define EC_GL_OWNED 2u

/* Nonblocking acquisition: a missed periodic poll needs no release interrupt.
 * Do not set Pending on failure: SMM is not queuing a request or waiting.
 * In particular, never spin waiting for the OS that this SMI interrupted.
 */
static inline bool ec_global_lock_try(volatile uint32_t *lock)
{
	uint32_t old = __atomic_load_n(lock, __ATOMIC_RELAXED);

	if (old & EC_GL_OWNED)
		return false;
	return __atomic_compare_exchange_n(lock, &old,
		(old & ~EC_GL_PENDING) | EC_GL_OWNED, false,
		__ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}

/* The caller must signal BIOS_RLS if the OS marked a pending request. */
static inline bool ec_global_lock_release(volatile uint32_t *lock)
{
	return __atomic_fetch_and(lock, ~(EC_GL_PENDING | EC_GL_OWNED),
				 __ATOMIC_SEQ_CST) & EC_GL_PENDING;
}

#endif
