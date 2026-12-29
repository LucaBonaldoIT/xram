/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Platform layer: the same engine runs in the driver and in user-mode tests. */
#ifndef XR_PORT_H
#define XR_PORT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef _KERNEL_MODE
#include <ntddk.h>

#define XR_TAG 'marX'
typedef KSPIN_LOCK xr_lock_t;
typedef KIRQL xr_irql_t;

static __inline void xr_lock_init(xr_lock_t *l) { KeInitializeSpinLock(l); }
static __inline xr_irql_t xr_lock(xr_lock_t *l)
{
    KIRQL q;
    KeAcquireSpinLock(l, &q);
    return q;
}
static __inline void xr_unlock(xr_lock_t *l, xr_irql_t q) { KeReleaseSpinLock(l, q); }
/* The nested forms are only used while another xr_lock is already held. */
static __inline void xr_lock_nested(xr_lock_t *l) { KeAcquireSpinLockAtDpcLevel(l); }
static __inline int xr_trylock_nested(xr_lock_t *l) { return KeTryToAcquireSpinLockAtDpcLevel(l); }
static __inline void xr_unlock_nested(xr_lock_t *l) { KeReleaseSpinLockFromDpcLevel(l); }

#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

typedef SRWLOCK xr_lock_t;
typedef int xr_irql_t;

static __inline void xr_lock_init(xr_lock_t *l) { InitializeSRWLock(l); }
static __inline xr_irql_t xr_lock(xr_lock_t *l) { AcquireSRWLockExclusive(l); return 0; }
static __inline void xr_unlock(xr_lock_t *l, xr_irql_t q) { (void)q; ReleaseSRWLockExclusive(l); }
static __inline void xr_lock_nested(xr_lock_t *l) { AcquireSRWLockExclusive(l); }
static __inline int xr_trylock_nested(xr_lock_t *l) { return TryAcquireSRWLockExclusive(l); }
static __inline void xr_unlock_nested(xr_lock_t *l) { ReleaseSRWLockExclusive(l); }
#endif

/* Implemented by the host (driver or test). All memory is nonpaged in the
 * driver. xr_block_* may be called with a lock held (DISPATCH_LEVEL).
 * xr_big_alloc returns zeroed memory; xr_block_alloc need not. */
void *xr_big_alloc(size_t bytes);
void xr_big_free(void *p, size_t bytes);
void *xr_block_alloc(void);
void xr_block_free(void *p);
/* Internal bookkeeping is damaged: stop rather than return wrong data. */
void xr_panic(const char *why, uint64_t a, uint64_t b);

#define xr_add64(p, v) InterlockedAdd64((volatile LONG64 *)(p), (LONG64)(v))

#endif
