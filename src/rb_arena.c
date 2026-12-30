// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_arena.c
/// \brief Fixed-address contiguous memory arena with boundary-tag coalescing
///        allocator and dirty-page snapshot/undo (Linux mprotect+SIGSEGV,
///        Windows MEM_WRITE_WATCH, and full-copy fallback).

#include "rb_arena.h"

#include "doomdef.h"
#include "i_system.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

// =========================================================================
// Internal allocator layout (stored inside the contiguous slab itself!)
// =========================================================================
// Every block is 16-byte aligned with a 16-byte header and an 8-byte footer:
//   [ rb_blk_hdr_t (16B) | payload (aligned >= 16B) | rb_blk_ftr_t (8B) ]
// Total block stride is always a multiple of 16 bytes, minimum 32 bytes.
// Free blocks store intrusive prev/next pointers in the first 16 bytes of payload.

#define RB_ALIGN           16u
#define RB_MIN_BLK_SIZE    48u  // 16B hdr + 16B free links + 8B ftr -> rounded up to 48B (16B aligned)
#define RB_COMMIT_STEP     (1024u * 1024u) // Commit in 1 MB increments
#define RB_NUM_CLASSES     32u
#define RB_BLK_INUSE       ((size_t)1u)
#define RB_BLK_SIZE_MASK   (~((size_t)0xFu))
#define RB_BLK_MAGIC       0x5242414Cu // 'RBAL'
#define RB_MAX_ARENAS      4u

typedef struct rb_blk_hdr_s
{
	size_t size_flags; // Total block bytes (multiple of 16) | RB_BLK_INUSE
	uint32_t magic;
	uint32_t pad;
} rb_blk_hdr_t;

typedef struct rb_free_links_s
{
	struct rb_blk_hdr_s *prev;
	struct rb_blk_hdr_s *next;
} rb_free_links_t;

typedef struct rb_blk_ftr_s
{
	size_t size_flags;
} rb_blk_ftr_t;

// Header stored at offset 0 of the arena slab so snapshot/restore automatically rolls back
// every free-list pointer, non-empty bin bitmask, watermark, and live-allocation counter in lockstep.
typedef struct rb_slab_hdr_s
{
	uint32_t magic;
	uint32_t nonempty_bins;  // Bitmask of non-empty bins[0..31] for O(1) free-block lookup
	size_t brk;              // High-water offset inside slab (multiple of 16)
	size_t live_bytes;       // Sum of requested payload sizes
	uint32_t live_count;
	uint32_t pad2;
	rb_blk_hdr_t *bins[RB_NUM_CLASSES];
} rb_slab_hdr_t;

struct rb_arena_s
{
	char name[32];
	uint8_t *base;
	size_t reserve_bytes;
	size_t committed_bytes;
	size_t page_size;
	size_t total_pages;

	// Snapshot / dirty-page tracking state (stored outside the slab)
	dboolean snapshot_active;
	rb_arena_mode_t active_mode;
	size_t snap_used_bytes;     // brk rounded up to page_size at snapshot time
	size_t snap_raw_brk;        // exact brk at snapshot time
	size_t snap_protected_bytes;

	// Undo buffer for pagefault mode (or baseline image for fullcopy / Windows write-watch)
	uint8_t *undo_buf;
	size_t undo_cap_pages;
	uint32_t *dirty_pages;
	uint8_t *dirty_bitmap;
	size_t dirty_bitmap_bytes;
	volatile uint32_t dirty_count;
	volatile dboolean undo_overflow;
	volatile unsigned char fault_lock;

	uint8_t *full_snap_buf;
	size_t full_snap_cap;

	// Speculative-head swap buffers (allocated lazily on first Head Swap)
	dboolean head_valid;
	dboolean head_is_full;
	size_t head_used_bytes;
	uint8_t *head_full_buf;
	size_t head_full_cap;
	uint8_t *head_pages_buf;
	size_t head_pages_cap;
	uint32_t *head_dirty_pages;
	uint32_t head_dirty_count;
	uint8_t *head_tail_buf;
	size_t head_tail_cap;
	size_t head_tail_off;
	size_t head_tail_bytes;

#ifdef _WIN32
	void **win_watch_addrs;
	size_t win_watch_cap;
	size_t win_baseline_bytes; // persistent clean baseline synced with MEM_WRITE_WATCH
#endif

	// Telemetry & adaptive mode EMA
	uint32_t last_snap_us;
	uint32_t last_restore_us;
	uint32_t last_dirty_pages;
	uint32_t ema_pf_dirty_pages;
	dboolean ema_pf_valid;
	uint32_t total_snapshots;
	uint32_t total_restores;
	volatile uint32_t page_faults_handled;
	uint64_t total_alloc_bytes; // Monotonic allocation churn counter (lives outside slab for profiler)
};

static rb_arena_t *g_arenas[RB_MAX_ARENAS];
static uint32_t g_arena_count = 0;
static uint32_t g_memcpy_us_per_mb = 0;

static inline uint32_t RB_Ctz32(uint32_t v)
{
#if defined(__GNUC__) || defined(__clang__)
	return (uint32_t)__builtin_ctz(v);
#else
	uint32_t c = 0;
	while ((v & 1u) == 0)
	{
		v >>= 1u;
		c++;
	}
	return c;
#endif
}

static inline size_t RB_AlignUp(size_t v, size_t align)
{
	return (v + align - 1u) & ~(align - 1u);
}

static uint32_t RB_PreciseToUs(precise_t ticks)
{
	uint64_t freq = I_GetPrecisePrecision();
	if (freq == 0)
		return 0;
	return (uint32_t)(((uint64_t)ticks * 1000000ULL) / freq);
}

static inline rb_slab_hdr_t *RB_SlabHdr(const rb_arena_t *a)
{
	return (rb_slab_hdr_t *)(void *)a->base;
}

static inline size_t RB_HdrStartOffset(void)
{
	return RB_AlignUp(sizeof(rb_slab_hdr_t), RB_ALIGN);
}

static inline size_t RB_BlkSize(const rb_blk_hdr_t *b)
{
	return b->size_flags & RB_BLK_SIZE_MASK;
}

static inline dboolean RB_BlkInUse(const rb_blk_hdr_t *b)
{
	return (b->size_flags & RB_BLK_INUSE) != 0;
}

static inline rb_blk_ftr_t *RB_BlkFooter(rb_blk_hdr_t *b, size_t blk_size)
{
	return (rb_blk_ftr_t *)(void *)((uint8_t *)b + blk_size - sizeof(rb_blk_ftr_t));
}

static inline rb_free_links_t *RB_BlkLinks(rb_blk_hdr_t *b)
{
	return (rb_free_links_t *)(void *)((uint8_t *)b + sizeof(rb_blk_hdr_t));
}

static inline void RB_BlkSetSizeFlags(rb_blk_hdr_t *b, size_t blk_size, dboolean in_use)
{
	size_t sf = (blk_size & RB_BLK_SIZE_MASK) | (in_use ? RB_BLK_INUSE : 0u);
	b->size_flags = sf;
	b->magic = RB_BLK_MAGIC;
	b->pad = 0;
	RB_BlkFooter(b, blk_size)->size_flags = sf;
}

static inline uint32_t RB_SizeClass(size_t blk_size)
{
	// Classes 0..15: exact 16B steps from 48B..288B; classes 16..31: powers of 2 above 288B
	if (blk_size <= 288u)
	{
		uint32_t idx = (blk_size <= RB_MIN_BLK_SIZE) ? 0u : (uint32_t)((blk_size - RB_MIN_BLK_SIZE) / 16u);
		return (idx < 16u) ? idx : 15u;
	}
	{
		uint32_t c = 16u;
		size_t cap = 512u;
		while (c < RB_NUM_CLASSES - 1u && blk_size > cap)
		{
			cap <<= 1u;
			c++;
		}
		return c;
	}
}

static void RB_FreeListInsert(rb_slab_hdr_t *hdr, rb_blk_hdr_t *b)
{
	uint32_t cls = RB_SizeClass(RB_BlkSize(b));
	rb_blk_hdr_t *head = hdr->bins[cls];
	rb_free_links_t *bl = RB_BlkLinks(b);

	bl->prev = NULL;
	bl->next = head;
	if (head)
		RB_BlkLinks(head)->prev = b;
	hdr->bins[cls] = b;
	hdr->nonempty_bins |= (1u << cls);
}

static void RB_FreeListRemove(rb_slab_hdr_t *hdr, rb_blk_hdr_t *b)
{
	uint32_t cls = RB_SizeClass(RB_BlkSize(b));
	rb_free_links_t *bl = RB_BlkLinks(b);

	if (bl->prev)
		RB_BlkLinks(bl->prev)->next = bl->next;
	else
		hdr->bins[cls] = bl->next;

	if (bl->next)
		RB_BlkLinks(bl->next)->prev = bl->prev;

	if (!hdr->bins[cls])
		hdr->nonempty_bins &= ~(1u << cls);

	bl->prev = NULL;
	bl->next = NULL;
}

// =========================================================================
// OS virtual-memory commit & hardened Linux SIGSEGV dirty-page trap handler
// =========================================================================

#ifndef _WIN32
static struct sigaction g_prev_sigsegv;
static dboolean g_sigsegv_installed = false;
#ifdef SA_ONSTACK
static uint8_t g_sigaltstack_mem[65536];
static dboolean g_sigaltstack_installed = false;
#endif

static void RB_SigSegvHandler(int sig, siginfo_t *info, void *uctx)
{
	uintptr_t addr = info ? (uintptr_t)info->si_addr : 0;
	uint32_t i;

	if (info && info->si_code == SEGV_ACCERR)
	{
		for (i = 0; i < g_arena_count; i++)
		{
			rb_arena_t *a = g_arenas[i];
			uintptr_t lo, hi;
			dboolean handled = false;
			dboolean mprotect_failed = false;

			if (!a || !a->snapshot_active || a->active_mode != RB_ARENA_MODE_PAGEFAULT)
				continue;

			lo = (uintptr_t)a->base;
			hi = lo + a->snap_protected_bytes;
			if (addr < lo || addr >= hi)
				continue;

			// Atomic per-arena spinlock protects dirty_bitmap/dirty_count/undo_buf
			// if another thread faults on the same armed arena concurrently.
			while (__atomic_test_and_set(&a->fault_lock, __ATOMIC_ACQUIRE))
			{
				// spin briefly
			}

			if (a->snapshot_active && a->active_mode == RB_ARENA_MODE_PAGEFAULT)
			{
				lo = (uintptr_t)a->base;
				hi = lo + a->snap_protected_bytes;
				if (addr >= lo && addr < hi)
				{
					size_t page_idx = (size_t)((addr - lo) / a->page_size);
					uint8_t *page_ptr = a->base + page_idx * a->page_size;
					size_t byte_idx = page_idx >> 3u;
					uint8_t bit = (uint8_t)(1u << (page_idx & 7u));

					// Save original pre-snapshot contents while page is still PROT_READ
					if (!(a->dirty_bitmap[byte_idx] & bit))
					{
						uint32_t slot = a->dirty_count;
						a->dirty_bitmap[byte_idx] |= bit;
						if (slot < a->undo_cap_pages)
						{
							memcpy(a->undo_buf + (size_t)slot * a->page_size, page_ptr, a->page_size);
							a->dirty_pages[slot] = (uint32_t)page_idx;
							a->dirty_count = slot + 1u;
						}
						else
						{
							a->undo_overflow = true;
						}

						// Grant RW access so the faulting store retries and completes normally
						if (mprotect(page_ptr, a->page_size, PROT_READ | PROT_WRITE) != 0)
							mprotect_failed = true;
						else
						{
							a->page_faults_handled++;
							handled = true;
						}
					}
					else
					{
						// Another thread already backed up and unprotected this page
						handled = true;
					}
				}
			}

			__atomic_clear(&a->fault_lock, __ATOMIC_RELEASE);

			if (handled)
				return;
			if (mprotect_failed)
				break;
		}
	}

	// Not our armed arena: chain to BlanKart's previous SIGSEGV crash handler
	if (g_prev_sigsegv.sa_flags & SA_SIGINFO)
	{
		if (g_prev_sigsegv.sa_sigaction)
			g_prev_sigsegv.sa_sigaction(sig, info, uctx);
	}
	else if (g_prev_sigsegv.sa_handler != SIG_DFL && g_prev_sigsegv.sa_handler != SIG_IGN)
	{
		g_prev_sigsegv.sa_handler(sig);
	}
	else
	{
		signal(SIGSEGV, SIG_DFL);
		raise(SIGSEGV);
	}
}

static void RB_EnsureSigSegvHandler(void)
{
	struct sigaction sa;
	if (g_sigsegv_installed)
		return;
#ifdef SA_ONSTACK
	if (!g_sigaltstack_installed)
	{
		stack_t ss;
		ss.ss_sp = g_sigaltstack_mem;
		ss.ss_size = sizeof(g_sigaltstack_mem);
		ss.ss_flags = 0;
		if (sigaltstack(&ss, NULL) == 0)
			g_sigaltstack_installed = true;
	}
#endif
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = RB_SigSegvHandler;
	sigfillset(&sa.sa_mask);
	sa.sa_flags = SA_SIGINFO
#ifdef SA_ONSTACK
		| (g_sigaltstack_installed ? SA_ONSTACK : 0)
#endif
		;
	if (sigaction(SIGSEGV, &sa, &g_prev_sigsegv) == 0)
		g_sigsegv_installed = true;
}
#endif

static dboolean RB_ArenaCommitTo(rb_arena_t *a, size_t need_bytes)
{
	size_t target;

	if (need_bytes <= a->committed_bytes)
		return true;
	if (need_bytes > a->reserve_bytes)
		return false;

	target = RB_AlignUp(need_bytes, RB_COMMIT_STEP);
	if (target > a->reserve_bytes)
		target = a->reserve_bytes;
	target = RB_AlignUp(target, a->page_size);
	if (target > a->reserve_bytes)
		target = a->reserve_bytes;

#ifdef _WIN32
	if (!VirtualAlloc(a->base + a->committed_bytes, target - a->committed_bytes, MEM_COMMIT, PAGE_READWRITE))
		return false;
#else
	if (mprotect(a->base + a->committed_bytes, target - a->committed_bytes, PROT_READ | PROT_WRITE) != 0)
		return false;
#endif

	a->committed_bytes = target;
	return true;
}

// =========================================================================
// Public lifecycle & allocator API
// =========================================================================

rb_arena_t *RB_ArenaCreate(const char *name, size_t reserve_bytes, size_t initial_commit_bytes, size_t max_undo_bytes)
{
	rb_arena_t *a;
	size_t page_size;
	void *mem;

#ifdef _WIN32
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	page_size = (size_t)si.dwPageSize;
#else
	long ps = sysconf(_SC_PAGESIZE);
	page_size = (ps > 0) ? (size_t)ps : 4096u;
#endif

	if (reserve_bytes < RB_COMMIT_STEP)
		reserve_bytes = RB_COMMIT_STEP;
	reserve_bytes = RB_AlignUp(reserve_bytes, page_size);
	if (initial_commit_bytes < RB_COMMIT_STEP)
		initial_commit_bytes = RB_COMMIT_STEP;
	if (initial_commit_bytes > reserve_bytes)
		initial_commit_bytes = reserve_bytes;
	initial_commit_bytes = RB_AlignUp(initial_commit_bytes, page_size);
	if (max_undo_bytes < 4u * 1024u * 1024u)
		max_undo_bytes = 4u * 1024u * 1024u;
	if (max_undo_bytes > reserve_bytes)
		max_undo_bytes = reserve_bytes;

	a = (rb_arena_t *)calloc(1, sizeof(*a));
	if (!a)
		return NULL;

	if (name)
		strncpy(a->name, name, sizeof(a->name) - 1);
	a->page_size = page_size;
	a->reserve_bytes = reserve_bytes;
	a->total_pages = reserve_bytes / page_size;

#ifdef _WIN32
	mem = VirtualAlloc(NULL, reserve_bytes, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS);
	if (!mem)
	{
		free(a);
		return NULL;
	}
#else
	mem = mmap(NULL, reserve_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED)
	{
		free(a);
		return NULL;
	}
#endif

	a->base = (uint8_t *)mem;
	if (!RB_ArenaCommitTo(a, initial_commit_bytes))
	{
		RB_ArenaDestroy(a);
		return NULL;
	}

	a->undo_cap_pages = max_undo_bytes / page_size;
	a->undo_buf = (uint8_t *)malloc(a->undo_cap_pages * page_size);
	a->dirty_pages = (uint32_t *)malloc(a->undo_cap_pages * sizeof(uint32_t));
	a->dirty_bitmap_bytes = (a->total_pages + 7u) / 8u;
	a->dirty_bitmap = (uint8_t *)calloc(1, a->dirty_bitmap_bytes);

#ifdef _WIN32
	a->win_watch_cap = a->undo_cap_pages;
	a->win_watch_addrs = (void **)malloc(a->win_watch_cap * sizeof(void *));
#endif

	if (!a->undo_buf || !a->dirty_pages || !a->dirty_bitmap
#ifdef _WIN32
		|| !a->win_watch_addrs
#endif
	)
	{
		RB_ArenaDestroy(a);
		return NULL;
	}

	RB_ArenaReset(a);

	if (g_arena_count < RB_MAX_ARENAS)
		g_arenas[g_arena_count++] = a;

	return a;
}

void RB_ArenaDestroy(rb_arena_t *a)
{
	uint32_t i;
	if (!a)
		return;

	if (a->snapshot_active)
		RB_ArenaSnapshotDiscard(a);

	for (i = 0; i < g_arena_count; i++)
	{
		if (g_arenas[i] == a)
		{
			g_arenas[i] = g_arenas[--g_arena_count];
			g_arenas[g_arena_count] = NULL;
			break;
		}
	}

	if (a->base)
	{
#ifdef _WIN32
		VirtualFree(a->base, 0, MEM_RELEASE);
#else
		munmap(a->base, a->reserve_bytes);
#endif
	}

	free(a->undo_buf);
	free(a->dirty_pages);
	free(a->dirty_bitmap);
	free(a->full_snap_buf);
	free(a->head_full_buf);
	free(a->head_pages_buf);
	free(a->head_dirty_pages);
	free(a->head_tail_buf);
#ifdef _WIN32
	free(a->win_watch_addrs);
#endif
	free(a);
}

void RB_ArenaReset(rb_arena_t *a)
{
	rb_slab_hdr_t *hdr;
	if (!a || !a->base)
		return;

	if (a->snapshot_active)
		RB_ArenaSnapshotDiscard(a);

	a->head_valid = false;
	a->ema_pf_dirty_pages = 0;
	a->ema_pf_valid = false;
	a->total_alloc_bytes = 0;

	hdr = RB_SlabHdr(a);
	memset(hdr, 0, RB_HdrStartOffset());
	hdr->magic = RB_BLK_MAGIC;
	hdr->nonempty_bins = 0;
	hdr->brk = RB_HdrStartOffset();
	hdr->live_bytes = 0;
	hdr->live_count = 0;
#ifdef _WIN32
	a->win_baseline_bytes = 0;
#endif
}

static size_t RB_NeededBlockSize(size_t payload_size)
{
	size_t total = sizeof(rb_blk_hdr_t) + RB_AlignUp(payload_size, RB_ALIGN) + sizeof(rb_blk_ftr_t);
	total = RB_AlignUp(total, RB_ALIGN);
	if (total < RB_MIN_BLK_SIZE)
		total = RB_MIN_BLK_SIZE;
	return total;
}

void *RB_ArenaAlloc(rb_arena_t *a, size_t size)
{
	rb_slab_hdr_t *hdr;
	size_t need;
	uint32_t cls, c;
	rb_blk_hdr_t *best = NULL;

	if (!a || !a->base)
		return NULL;
	if (size == 0)
		size = 1;

	hdr = RB_SlabHdr(a);
	need = RB_NeededBlockSize(size);
	cls = RB_SizeClass(need);

	// 1. O(1) bitmask jump directly to non-empty segregated free-lists >= cls
	{
		uint32_t mask = hdr->nonempty_bins & (~0u << cls);
		while (mask)
		{
			rb_blk_hdr_t *it;
			c = RB_Ctz32(mask);
			it = hdr->bins[c];
			while (it)
			{
				if (RB_BlkSize(it) >= need)
				{
					best = it;
					break;
				}
				it = RB_BlkLinks(it)->next;
			}
			if (best)
				break;
			mask &= (mask - 1u);
		}
	}

	if (best)
	{
		size_t bsz = RB_BlkSize(best);
		size_t rem = bsz - need;
		RB_FreeListRemove(hdr, best);

		if (rem >= RB_MIN_BLK_SIZE)
		{
			rb_blk_hdr_t *tail = (rb_blk_hdr_t *)(void *)((uint8_t *)best + need);
			RB_BlkSetSizeFlags(best, need, true);
			RB_BlkSetSizeFlags(tail, rem, false);
			RB_FreeListInsert(hdr, tail);
		}
		else
		{
			RB_BlkSetSizeFlags(best, bsz, true);
		}
		hdr->live_bytes += (RB_BlkSize(best) - sizeof(rb_blk_hdr_t) - sizeof(rb_blk_ftr_t));
		hdr->live_count++;
		a->total_alloc_bytes += need;
		return (uint8_t *)best + sizeof(rb_blk_hdr_t);
	}

	// 2. Bump-allocate from top of slab, committing more virtual pages if needed
	if (hdr->brk + need > a->committed_bytes)
	{
		if (!RB_ArenaCommitTo(a, hdr->brk + need))
			return NULL;
	}

	best = (rb_blk_hdr_t *)(void *)(a->base + hdr->brk);
	hdr->brk += need;
	RB_BlkSetSizeFlags(best, need, true);
	hdr->live_bytes += (need - sizeof(rb_blk_hdr_t) - sizeof(rb_blk_ftr_t));
	hdr->live_count++;
	a->total_alloc_bytes += need;
	return (uint8_t *)best + sizeof(rb_blk_hdr_t);
}

void RB_ArenaFree(rb_arena_t *a, void *ptr)
{
	rb_slab_hdr_t *hdr;
	rb_blk_hdr_t *b;
	size_t bsz;
	uint8_t *slab_start;
	uint8_t *slab_end;

	if (!a || !a->base || !ptr)
		return;

	hdr = RB_SlabHdr(a);
	slab_start = a->base + RB_HdrStartOffset();
	slab_end = a->base + hdr->brk;
	b = (rb_blk_hdr_t *)(void *)((uint8_t *)ptr - sizeof(rb_blk_hdr_t));
	bsz = RB_BlkSize(b);

	I_Assert(b->magic == RB_BLK_MAGIC && RB_BlkInUse(b));

	{
		size_t payload_cap = bsz - sizeof(rb_blk_hdr_t) - sizeof(rb_blk_ftr_t);
		if (hdr->live_bytes >= payload_cap)
			hdr->live_bytes -= payload_cap;
		else
			hdr->live_bytes = 0;
		if (hdr->live_count > 0)
			hdr->live_count--;
	}

	// Coalesce with next adjacent block if free
	if ((uint8_t *)b + bsz < slab_end)
	{
		rb_blk_hdr_t *next = (rb_blk_hdr_t *)(void *)((uint8_t *)b + bsz);
		if (!RB_BlkInUse(next))
		{
			size_t nsz = RB_BlkSize(next);
			RB_FreeListRemove(hdr, next);
			bsz += nsz;
		}
	}

	// Coalesce with previous adjacent block if free
	if ((uint8_t *)b > slab_start)
	{
		rb_blk_ftr_t *pftr = (rb_blk_ftr_t *)(void *)((uint8_t *)b - sizeof(rb_blk_ftr_t));
		if ((pftr->size_flags & RB_BLK_INUSE) == 0)
		{
			size_t psz = pftr->size_flags & RB_BLK_SIZE_MASK;
			rb_blk_hdr_t *prev = (rb_blk_hdr_t *)(void *)((uint8_t *)b - psz);
			RB_FreeListRemove(hdr, prev);
			b = prev;
			bsz += psz;
		}
	}

	// If block sits right at the top of the slab, shrink brk directly!
	if ((uint8_t *)b + bsz == slab_end)
	{
		hdr->brk = (size_t)((uint8_t *)b - a->base);
		return;
	}

	RB_BlkSetSizeFlags(b, bsz, false);
	RB_FreeListInsert(hdr, b);
}

void *RB_ArenaRealloc(rb_arena_t *a, void *ptr, size_t old_size, size_t new_size)
{
	rb_slab_hdr_t *hdr;
	rb_blk_hdr_t *b;
	size_t cur_blk_sz, cur_cap, need;
	void *nptr;
	size_t copy_len;

	if (!ptr)
		return RB_ArenaAlloc(a, new_size);
	if (new_size == 0)
	{
		RB_ArenaFree(a, ptr);
		return NULL;
	}

	hdr = RB_SlabHdr(a);
	b = (rb_blk_hdr_t *)(void *)((uint8_t *)ptr - sizeof(rb_blk_hdr_t));
	cur_blk_sz = RB_BlkSize(b);
	cur_cap = cur_blk_sz - sizeof(rb_blk_hdr_t) - sizeof(rb_blk_ftr_t);
	need = RB_NeededBlockSize(new_size);

	// Fast path 1: already fits in current block (optionally split large shrink)
	if (need <= cur_blk_sz)
	{
		size_t rem = cur_blk_sz - need;
		if (rem >= RB_MIN_BLK_SIZE && (cur_blk_sz >= 256u || rem >= 64u))
		{
			rb_blk_hdr_t *tail = (rb_blk_hdr_t *)(void *)((uint8_t *)b + need);
			uint8_t *slab_end = a->base + hdr->brk;
			RB_BlkSetSizeFlags(b, need, true);
			if (hdr->live_bytes >= rem)
				hdr->live_bytes -= rem;
			if ((uint8_t *)tail + rem == slab_end)
			{
				hdr->brk = (size_t)((uint8_t *)tail - a->base);
			}
			else
			{
				// Merge remainder with next block if free
				size_t rsz = rem;
				if ((uint8_t *)tail + rsz < slab_end)
				{
					rb_blk_hdr_t *next = (rb_blk_hdr_t *)(void *)((uint8_t *)tail + rsz);
					if (!RB_BlkInUse(next))
					{
						rsz += RB_BlkSize(next);
						RB_FreeListRemove(hdr, next);
					}
				}
				if ((uint8_t *)tail + rsz == slab_end)
				{
					hdr->brk = (size_t)((uint8_t *)tail - a->base);
				}
				else
				{
					RB_BlkSetSizeFlags(tail, rsz, false);
					RB_FreeListInsert(hdr, tail);
				}
			}
		}
		return ptr;
	}

	// Fast path 2: grow in place into adjacent free next block or top of slab
	{
		uint8_t *slab_end = a->base + hdr->brk;
		if ((uint8_t *)b + cur_blk_sz == slab_end)
		{
			size_t extra = need - cur_blk_sz;
			if (hdr->brk + extra <= a->committed_bytes || RB_ArenaCommitTo(a, hdr->brk + extra))
			{
				hdr->brk += extra;
				RB_BlkSetSizeFlags(b, need, true);
				hdr->live_bytes += extra;
				a->total_alloc_bytes += extra;
				return ptr;
			}
		}
		else if ((uint8_t *)b + cur_blk_sz < slab_end)
		{
			rb_blk_hdr_t *next = (rb_blk_hdr_t *)(void *)((uint8_t *)b + cur_blk_sz);
			if (!RB_BlkInUse(next) && cur_blk_sz + RB_BlkSize(next) >= need)
			{
				size_t combined = cur_blk_sz + RB_BlkSize(next);
				size_t rem = combined - need;
				RB_FreeListRemove(hdr, next);
				if (rem >= RB_MIN_BLK_SIZE)
				{
					rb_blk_hdr_t *tail = (rb_blk_hdr_t *)(void *)((uint8_t *)b + need);
					RB_BlkSetSizeFlags(b, need, true);
					RB_BlkSetSizeFlags(tail, rem, false);
					RB_FreeListInsert(hdr, tail);
					hdr->live_bytes += (need - cur_blk_sz);
					a->total_alloc_bytes += (need - cur_blk_sz);
				}
				else
				{
					RB_BlkSetSizeFlags(b, combined, true);
					hdr->live_bytes += (combined - cur_blk_sz);
					a->total_alloc_bytes += (combined - cur_blk_sz);
				}
				return ptr;
			}
		}
	}

	// Fallback: allocate new block, copy, and free old block
	nptr = RB_ArenaAlloc(a, new_size);
	if (!nptr)
		return NULL;
	copy_len = (old_size > 0 && old_size < cur_cap) ? old_size : cur_cap;
	if (copy_len > new_size)
		copy_len = new_size;
	memcpy(nptr, ptr, copy_len);
	RB_ArenaFree(a, ptr);
	return nptr;
}

void *RB_ArenaLuaAlloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
	rb_arena_t *a = (rb_arena_t *)ud;
	if (nsize == 0)
	{
		RB_ArenaFree(a, ptr);
		return NULL;
	}
	if (!ptr)
		return RB_ArenaAlloc(a, nsize);
	return RB_ArenaRealloc(a, ptr, osize, nsize);
}

// =========================================================================
// Snapshot / Dirty-Page Undo / Restore
// =========================================================================

static dboolean RB_EnsureFullSnapBuf(rb_arena_t *a, size_t need_bytes)
{
	if (a->full_snap_cap >= need_bytes)
		return true;
	{
		size_t new_cap = RB_AlignUp(need_bytes, RB_COMMIT_STEP);
		uint8_t *nb = (uint8_t *)realloc(a->full_snap_buf, new_cap);
		if (!nb)
			return false;
		a->full_snap_buf = nb;
		a->full_snap_cap = new_cap;
		return true;
	}
}

dboolean RB_ArenaSnapshotBegin(rb_arena_t *a, rb_arena_mode_t mode)
{
	precise_t t0;
	rb_slab_hdr_t *hdr;
	size_t used_pages_bytes;

	if (!a || !a->base || a->snapshot_active)
		return false;

	t0 = I_GetPreciseTime();
	hdr = RB_SlabHdr(a);
	used_pages_bytes = RB_AlignUp(hdr->brk, a->page_size);
	if (used_pages_bytes > a->committed_bytes)
		used_pages_bytes = a->committed_bytes;

	// Mathematically eliminate undo_overflow: if active arena exceeds undo capacity, use FullCopy
	if (mode == RB_ARENA_MODE_PAGEFAULT && used_pages_bytes > a->undo_cap_pages * a->page_size)
		mode = RB_ARENA_MODE_FULLCOPY;

	a->active_mode = mode;
	a->snap_raw_brk = hdr->brk;
	a->snap_used_bytes = used_pages_bytes;
	a->dirty_count = 0;
	a->undo_overflow = false;

	if (mode == RB_ARENA_MODE_FULLCOPY)
	{
		if (!RB_EnsureFullSnapBuf(a, used_pages_bytes))
			return false;
		memcpy(a->full_snap_buf, a->base, used_pages_bytes);
		a->snap_protected_bytes = 0;
#ifdef _WIN32
		a->win_baseline_bytes = 0;
#endif
	}
	else
	{
#ifdef _WIN32
		// Windows persistent-baseline MEM_WRITE_WATCH:
		// First snapshot copies the active watermark once; subsequent snapshots refresh ONLY
		// pages dirtied since the previous restore/discard (plus any newly grown tail).
		if (!RB_EnsureFullSnapBuf(a, used_pages_bytes))
			return false;

		if (a->win_baseline_bytes == 0)
		{
			memcpy(a->full_snap_buf, a->base, used_pages_bytes);
			ResetWriteWatch(a->base, used_pages_bytes);
			a->win_baseline_bytes = used_pages_bytes;
		}
		else
		{
			size_t overlap = (used_pages_bytes < a->win_baseline_bytes)
				? used_pages_bytes : a->win_baseline_bytes;
			ULONG_PTR count = (ULONG_PTR)a->win_watch_cap;
			DWORD gran = 0;

			if (overlap > 0
				&& GetWriteWatch(WRITE_WATCH_FLAG_RESET, a->base, overlap,
					a->win_watch_addrs, &count, &gran) == 0
				&& count < (ULONG_PTR)a->win_watch_cap)
			{
				uint32_t wi;
				for (wi = 0; wi < (uint32_t)count; wi++)
				{
					uintptr_t paddr = (uintptr_t)a->win_watch_addrs[wi];
					size_t off = (size_t)(paddr - (uintptr_t)a->base);
					if (off + a->page_size <= overlap)
						memcpy(a->full_snap_buf + off, a->base + off, a->page_size);
				}
				if (used_pages_bytes > a->win_baseline_bytes)
				{
					size_t grow_off = a->win_baseline_bytes;
					size_t grow_len = used_pages_bytes - grow_off;
					memcpy(a->full_snap_buf + grow_off, a->base + grow_off, grow_len);
					ResetWriteWatch(a->base + grow_off, grow_len);
				}
			}
			else
			{
				memcpy(a->full_snap_buf, a->base, used_pages_bytes);
				ResetWriteWatch(a->base, used_pages_bytes);
			}
			a->win_baseline_bytes = used_pages_bytes;
		}
		a->snap_protected_bytes = used_pages_bytes;
#else
		// Linux: arm SIGSEGV handler and write-protect [base, base + used_pages_bytes)
		// Zero memcpy at snapshot time; only mutated pages copy-on-write on first touch!
		RB_EnsureSigSegvHandler();
		a->snap_protected_bytes = used_pages_bytes;
		a->snapshot_active = true;
		if (mprotect(a->base, used_pages_bytes, PROT_READ) != 0)
		{
			a->snapshot_active = false;
			a->snap_protected_bytes = 0;
			return false;
		}
#endif
	}

	a->snapshot_active = true;
	a->total_snapshots++;
	a->last_snap_us = RB_PreciseToUs(I_GetPreciseTime() - t0);
	return true;
}

dboolean RB_ArenaSnapshotRestore(rb_arena_t *a)
{
	precise_t t0;
	uint32_t i, dcount = 0;

	if (!a || !a->base || !a->snapshot_active)
		return false;

	t0 = I_GetPreciseTime();

	if (a->active_mode == RB_ARENA_MODE_FULLCOPY)
	{
		memcpy(a->base, a->full_snap_buf, a->snap_used_bytes);
		dcount = (uint32_t)(a->snap_used_bytes / a->page_size);
		a->snapshot_active = false;
	}
	else
	{
#ifdef _WIN32
		ULONG_PTR count = (ULONG_PTR)a->win_watch_cap;
		DWORD gran = 0;
		if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, a->base, a->snap_protected_bytes,
			a->win_watch_addrs, &count, &gran) == 0 && count < (ULONG_PTR)a->win_watch_cap)
		{
			for (i = 0; i < (uint32_t)count; i++)
			{
				uintptr_t paddr = (uintptr_t)a->win_watch_addrs[i];
				size_t off = (size_t)(paddr - (uintptr_t)a->base);
				if (off + a->page_size <= a->snap_used_bytes)
					memcpy(a->base + off, a->full_snap_buf + off, a->page_size);
			}
			dcount = (uint32_t)count;
		}
		else
		{
			memcpy(a->base, a->full_snap_buf, a->snap_used_bytes);
			dcount = (uint32_t)(a->snap_used_bytes / a->page_size);
		}
		// Clear write-watch bits dirtied by the restore memcpy so the next snapshot
		// sees ONLY pages mutated during the upcoming confirmed tick(s).
		ResetWriteWatch(a->base, a->snap_protected_bytes);
		a->win_baseline_bytes = a->snap_used_bytes;
		a->snapshot_active = false;
#else
		// Disarm first and restore RW access across the protected window
		dboolean overflowed = a->undo_overflow;
		size_t prot_bytes = a->snap_protected_bytes;
		a->snapshot_active = false;
		a->snap_protected_bytes = 0;
		mprotect(a->base, prot_bytes, PROT_READ | PROT_WRITE);

		if (overflowed)
		{
			memset(a->dirty_bitmap, 0, a->dirty_bitmap_bytes);
			a->dirty_count = 0;
			return false;
		}

		dcount = a->dirty_count;
		for (i = 0; i < dcount; i++)
		{
			uint32_t page_idx = a->dirty_pages[i];
			size_t off = (size_t)page_idx * a->page_size;
			memcpy(a->base + off, a->undo_buf + (size_t)i * a->page_size, a->page_size);
			a->dirty_bitmap[page_idx >> 3u] &= (uint8_t)~(1u << (page_idx & 7u));
		}
		a->dirty_count = 0;
#endif
	}

	a->last_dirty_pages = dcount;
	if (a->active_mode == RB_ARENA_MODE_PAGEFAULT)
	{
		if (!a->ema_pf_valid)
		{
			a->ema_pf_dirty_pages = dcount;
			a->ema_pf_valid = true;
		}
		else
		{
			a->ema_pf_dirty_pages = (a->ema_pf_dirty_pages * 7u + dcount) / 8u;
		}
	}
	a->total_restores++;
	a->last_restore_us = RB_PreciseToUs(I_GetPreciseTime() - t0);
	return true;
}

uint32_t RB_ArenaMeasureMemcpyUsPerMB(void)
{
	if (g_memcpy_us_per_mb != 0)
		return g_memcpy_us_per_mb;

	{
		// Probe 16 MB (32 MB working set exceeds CPU L3 cache so we measure real DRAM memcpy speed)
		const size_t probe_bytes = 16u * 1024u * 1024u;
		uint8_t *src = (uint8_t *)malloc(probe_bytes);
		uint8_t *dst = (uint8_t *)malloc(probe_bytes);
		if (src && dst)
		{
			uint32_t iter;
			precise_t t0, dt;
			uint32_t total_us;

			memset(src, 0x5A, probe_bytes);
			memset(dst, 0xA5, probe_bytes);
			memcpy(dst, src, probe_bytes); // warm pages

			t0 = I_GetPreciseTime();
			for (iter = 0; iter < 2u; iter++)
			{
				memcpy(dst, src, probe_bytes);
				src[iter * 4096u] ^= (uint8_t)iter;
			}
			dt = I_GetPreciseTime() - t0;
			total_us = RB_PreciseToUs(dt);
			// 2 iterations * 16 MB = 32 MB copied
			g_memcpy_us_per_mb = (total_us >= 32u) ? (total_us / 32u) : 40u;
		}
		else
		{
			g_memcpy_us_per_mb = 120u;
		}
		free(src);
		free(dst);
	}
	if (g_memcpy_us_per_mb < 15u)
		g_memcpy_us_per_mb = 15u;
	if (g_memcpy_us_per_mb > 1000u)
		g_memcpy_us_per_mb = 1000u;
	return g_memcpy_us_per_mb;
}

rb_arena_mode_t RB_ArenaRecommendMode(const rb_arena_t *a)
{
	size_t used_bytes;
	uint32_t us_per_mb, fc_us;

	if (!a || !a->base)
		return RB_ARENA_MODE_PAGEFAULT;

	used_bytes = RB_AlignUp(RB_SlabHdr(a)->brk, a->page_size);
	if (used_bytes > a->undo_cap_pages * a->page_size)
		return RB_ARENA_MODE_FULLCOPY;

	us_per_mb = RB_ArenaMeasureMemcpyUsPerMB();
	// Estimated FullCopy round-trip cost (snap memcpy + restore memcpy)
	fc_us = (uint32_t)(((uint64_t)used_bytes * 2ULL * (uint64_t)us_per_mb) / (1024ULL * 1024ULL));

	// Tiny arenas whose full round-trip copy is <= ~350us always prefer zero-trap FullCopy
	if (fc_us <= 350u)
		return RB_ARENA_MODE_FULLCOPY;

	// Larger arenas measure real dirty-page count in PageFault/WriteWatch first, then switch to FullCopy
	// only when FullCopy genuinely beats dirty-page tracking with clean hysteresis (15%)
	if (a->ema_pf_valid)
	{
#ifdef _WIN32
		uint32_t pf_us = 60u + a->ema_pf_dirty_pages * 2u;
#else
		// Linux mprotect overhead + per-page trap/undo/restore cost (~4us/page)
		uint32_t used_mb = (uint32_t)(used_bytes / (1024u * 1024u));
		uint32_t pf_us = 120u + used_mb * 6u + a->ema_pf_dirty_pages * 4u;
#endif
		if (fc_us * 115u < pf_us * 100u)
			return RB_ARENA_MODE_FULLCOPY;
	}

	return RB_ARENA_MODE_PAGEFAULT;
}

static dboolean RB_EnsureHeadFullBuf(rb_arena_t *a, size_t need_bytes)
{
	if (a->head_full_cap >= need_bytes)
		return true;
	{
		size_t ncap = RB_AlignUp(need_bytes, RB_COMMIT_STEP);
		uint8_t *nb = (uint8_t *)realloc(a->head_full_buf, ncap);
		if (!nb)
			return false;
		a->head_full_buf = nb;
		a->head_full_cap = ncap;
		return true;
	}
}

static dboolean RB_EnsureHeadPagesBuf(rb_arena_t *a, size_t need_pages)
{
	if (a->head_pages_cap >= need_pages)
		return true;
	{
		size_t ncap = (need_pages < 256u) ? 256u : need_pages * 2u;
		uint8_t *pb = (uint8_t *)realloc(a->head_pages_buf, ncap * a->page_size);
		uint32_t *dp = (uint32_t *)realloc(a->head_dirty_pages, ncap * sizeof(uint32_t));
		if (!pb || !dp)
		{
			if (pb) a->head_pages_buf = pb;
			if (dp) a->head_dirty_pages = dp;
			return false;
		}
		a->head_pages_buf = pb;
		a->head_dirty_pages = dp;
		a->head_pages_cap = ncap;
		return true;
	}
}

static dboolean RB_EnsureHeadTailBuf(rb_arena_t *a, size_t need_bytes)
{
	if (a->head_tail_cap >= need_bytes)
		return true;
	{
		size_t ncap = RB_AlignUp(need_bytes, 64u * 1024u);
		uint8_t *nb = (uint8_t *)realloc(a->head_tail_buf, ncap);
		if (!nb)
			return false;
		a->head_tail_buf = nb;
		a->head_tail_cap = ncap;
		return true;
	}
}

dboolean RB_ArenaSaveHead(rb_arena_t *a, dboolean force_full)
{
	size_t live_used_bytes;

	if (!a || !a->base || !a->snapshot_active)
		return false;

	a->head_valid = false;
	if (a->undo_overflow)
		return false;

	live_used_bytes = RB_AlignUp(RB_SlabHdr(a)->brk, a->page_size);
	if (live_used_bytes > a->committed_bytes)
		live_used_bytes = a->committed_bytes;

	a->head_used_bytes = live_used_bytes;
	a->head_dirty_count = 0;
	a->head_tail_off = 0;
	a->head_tail_bytes = 0;

	if (force_full || a->active_mode == RB_ARENA_MODE_FULLCOPY)
	{
		if (!RB_EnsureHeadFullBuf(a, live_used_bytes))
			return false;
		memcpy(a->head_full_buf, a->base, live_used_bytes);
		a->head_is_full = true;
		a->head_valid = true;
		return true;
	}

#ifdef _WIN32
	{
		ULONG_PTR count = (ULONG_PTR)a->win_watch_cap;
		DWORD gran = 0;
		if (GetWriteWatch(0, a->base, a->snap_protected_bytes,
			a->win_watch_addrs, &count, &gran) == 0 && count < (ULONG_PTR)a->win_watch_cap)
		{
			uint32_t i, saved = 0;
			if (count > 0 && !RB_EnsureHeadPagesBuf(a, (size_t)count))
				return false;
			for (i = 0; i < (uint32_t)count; i++)
			{
				uintptr_t paddr = (uintptr_t)a->win_watch_addrs[i];
				size_t off = (size_t)(paddr - (uintptr_t)a->base);
				if (off + a->page_size <= a->snap_protected_bytes)
				{
					a->head_dirty_pages[saved] = (uint32_t)(off / a->page_size);
					memcpy(a->head_pages_buf + (size_t)saved * a->page_size, a->base + off, a->page_size);
					saved++;
				}
			}
			a->head_dirty_count = saved;
			if (live_used_bytes > a->snap_protected_bytes)
			{
				size_t tlen = live_used_bytes - a->snap_protected_bytes;
				if (!RB_EnsureHeadTailBuf(a, tlen))
					return false;
				memcpy(a->head_tail_buf, a->base + a->snap_protected_bytes, tlen);
				a->head_tail_off = a->snap_protected_bytes;
				a->head_tail_bytes = tlen;
			}
			a->head_is_full = false;
			a->head_valid = true;
			return true;
		}
		if (!RB_EnsureHeadFullBuf(a, live_used_bytes))
			return false;
		memcpy(a->head_full_buf, a->base, live_used_bytes);
		a->head_is_full = true;
		a->head_valid = true;
		return true;
	}
#else
	{
		uint32_t dcount = a->dirty_count;
		uint32_t i;
		if (dcount > 0 && !RB_EnsureHeadPagesBuf(a, dcount))
			return false;
		for (i = 0; i < dcount; i++)
		{
			uint32_t page_idx = a->dirty_pages[i];
			size_t off = (size_t)page_idx * a->page_size;
			a->head_dirty_pages[i] = page_idx;
			memcpy(a->head_pages_buf + (size_t)i * a->page_size, a->base + off, a->page_size);
		}
		a->head_dirty_count = dcount;
		if (live_used_bytes > a->snap_protected_bytes)
		{
			size_t tlen = live_used_bytes - a->snap_protected_bytes;
			if (!RB_EnsureHeadTailBuf(a, tlen))
				return false;
			memcpy(a->head_tail_buf, a->base + a->snap_protected_bytes, tlen);
			a->head_tail_off = a->snap_protected_bytes;
			a->head_tail_bytes = tlen;
		}
		a->head_is_full = false;
		a->head_valid = true;
		return true;
	}
#endif
}

#ifndef _WIN32
static dboolean RB_ArenaRecordAndUnprotectPage(rb_arena_t *a, size_t page_idx)
{
	size_t off = page_idx * a->page_size;
	if (off >= a->snap_protected_bytes)
		return true;
	{
		uint8_t *page_ptr = a->base + off;
		size_t byte_idx = page_idx >> 3u;
		uint8_t bit = (uint8_t)(1u << (page_idx & 7u));
		if (!(a->dirty_bitmap[byte_idx] & bit))
		{
			uint32_t slot = a->dirty_count;
			if (slot >= a->undo_cap_pages)
			{
				a->undo_overflow = true;
				return false;
			}
			a->dirty_bitmap[byte_idx] |= bit;
			memcpy(a->undo_buf + (size_t)slot * a->page_size, page_ptr, a->page_size);
			a->dirty_pages[slot] = (uint32_t)page_idx;
			a->dirty_count = slot + 1u;
			if (mprotect(page_ptr, a->page_size, PROT_READ | PROT_WRITE) != 0)
				return false;
		}
	}
	return true;
}
#endif

dboolean RB_ArenaApplyHead(rb_arena_t *a)
{
	if (!a || !a->base || !a->snapshot_active || !a->head_valid)
		return false;

	if (a->head_used_bytes > a->committed_bytes)
	{
		if (!RB_ArenaCommitTo(a, a->head_used_bytes))
			return false;
	}

	if (a->active_mode == RB_ARENA_MODE_FULLCOPY)
	{
		if (a->head_is_full)
		{
			memcpy(a->base, a->head_full_buf, a->head_used_bytes);
		}
		else
		{
			uint32_t i;
			for (i = 0; i < a->head_dirty_count; i++)
			{
				size_t off = (size_t)a->head_dirty_pages[i] * a->page_size;
				memcpy(a->base + off, a->head_pages_buf + (size_t)i * a->page_size, a->page_size);
			}
			if (a->head_tail_bytes > 0)
				memcpy(a->base + a->head_tail_off, a->head_tail_buf, a->head_tail_bytes);
		}
		a->head_valid = false;
		return true;
	}

#ifdef _WIN32
	if (a->head_is_full)
	{
		size_t num_pages = a->head_used_bytes / a->page_size;
		size_t p;
		for (p = 0; p < num_pages; p++)
		{
			size_t off = p * a->page_size;
			if (memcmp(a->base + off, a->head_full_buf + off, a->page_size) != 0)
				memcpy(a->base + off, a->head_full_buf + off, a->page_size);
		}
	}
	else
	{
		uint32_t i;
		for (i = 0; i < a->head_dirty_count; i++)
		{
			size_t off = (size_t)a->head_dirty_pages[i] * a->page_size;
			memcpy(a->base + off, a->head_pages_buf + (size_t)i * a->page_size, a->page_size);
		}
		if (a->head_tail_bytes > 0)
			memcpy(a->base + a->head_tail_off, a->head_tail_buf, a->head_tail_bytes);
	}
#else
	if (a->head_is_full)
	{
		// Compare page-by-page against freshly confirmed T_conf+1 so ONLY genuinely differing pages
		// (including any pages touched by Lua GC during confirmed tick) are unprotected and copied!
		size_t num_pages = a->head_used_bytes / a->page_size;
		size_t p;
		for (p = 0; p < num_pages; p++)
		{
			size_t off = p * a->page_size;
			if (memcmp(a->base + off, a->head_full_buf + off, a->page_size) != 0)
			{
				if (!RB_ArenaRecordAndUnprotectPage(a, p))
					return false;
				memcpy(a->base + off, a->head_full_buf + off, a->page_size);
			}
		}
	}
	else
	{
		uint32_t i;
		for (i = 0; i < a->head_dirty_count; i++)
		{
			size_t page_idx = (size_t)a->head_dirty_pages[i];
			size_t off = page_idx * a->page_size;
			if (!RB_ArenaRecordAndUnprotectPage(a, page_idx))
				return false;
			memcpy(a->base + off, a->head_pages_buf + (size_t)i * a->page_size, a->page_size);
		}
		if (a->head_tail_bytes > 0)
		{
			size_t start_p = a->head_tail_off / a->page_size;
			size_t end_p = (a->head_tail_off + a->head_tail_bytes) / a->page_size;
			size_t p;
			for (p = start_p; p < end_p; p++)
			{
				if (!RB_ArenaRecordAndUnprotectPage(a, p))
					return false;
			}
			memcpy(a->base + a->head_tail_off, a->head_tail_buf, a->head_tail_bytes);
		}
	}
#endif

	a->head_valid = false;
	return true;
}

void RB_ArenaDiscardHead(rb_arena_t *a)
{
	if (a)
		a->head_valid = false;
}

void RB_ArenaSnapshotDiscard(rb_arena_t *a)
{
	uint32_t i;
	if (!a || !a->snapshot_active)
		return;

#ifndef _WIN32
	if (a->active_mode == RB_ARENA_MODE_PAGEFAULT && a->snap_protected_bytes > 0)
	{
		size_t prot_bytes = a->snap_protected_bytes;
		uint32_t dcount = a->dirty_count;
		a->snapshot_active = false;
		a->snap_protected_bytes = 0;
		mprotect(a->base, prot_bytes, PROT_READ | PROT_WRITE);
		for (i = 0; i < dcount; i++)
		{
			uint32_t page_idx = a->dirty_pages[i];
			a->dirty_bitmap[page_idx >> 3u] &= (uint8_t)~(1u << (page_idx & 7u));
		}
		a->last_dirty_pages = dcount;
		a->dirty_count = 0;
		return;
	}
#else
	(void)i;
#endif

	a->snapshot_active = false;
	a->snap_protected_bytes = 0;
	a->dirty_count = 0;
}

uint64_t RB_ArenaHashBytes(const rb_arena_t *a, size_t *out_hashed_bytes)
{
	uint64_t h = 14695981039346656037ULL;
	size_t len, i;

	if (!a || !a->base)
	{
		if (out_hashed_bytes) *out_hashed_bytes = 0;
		return 0;
	}

	len = RB_SlabHdr(a)->brk;
	if (out_hashed_bytes)
		*out_hashed_bytes = len;

	for (i = 0; i < len; i++)
	{
		h ^= (uint64_t)a->base[i];
		h *= 1099511628211ULL;
	}
	return h;
}

dboolean RB_ArenaOwnsPtr(const rb_arena_t *a, const void *ptr)
{
	uintptr_t p, lo, hi;
	if (!a || !a->base || !ptr)
		return false;
	p = (uintptr_t)ptr;
	lo = (uintptr_t)a->base;
	hi = lo + a->reserve_bytes;
	return (p >= lo && p < hi);
}

void RB_ArenaGetStats(const rb_arena_t *a, rb_arena_stats_t *out)
{
	const rb_slab_hdr_t *hdr;

	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!a || !a->base)
		return;

	hdr = RB_SlabHdr(a);
	out->reserve_bytes = a->reserve_bytes;
	out->committed_bytes = a->committed_bytes;
	out->used_bytes = hdr->brk;
	out->live_alloc_bytes = hdr->live_bytes;
	out->live_alloc_count = hdr->live_count;
	out->last_snap_us = a->last_snap_us;
	out->last_restore_us = a->last_restore_us;
	out->last_dirty_pages = a->last_dirty_pages;
	out->last_dirty_kb = (uint32_t)(((uint64_t)a->last_dirty_pages * a->page_size) / 1024u);
	out->total_snapshots = a->total_snapshots;
	out->total_restores = a->total_restores;
	out->page_faults_handled = a->page_faults_handled;
	out->snapshot_active = a->snapshot_active;
	out->active_mode = a->active_mode;
}

size_t RB_ArenaGetUsedBytesFast(const rb_arena_t *a)
{
	if (!a || !a->base)
		return 0;
	return RB_SlabHdr(a)->brk;
}

size_t RB_ArenaGetLiveBytesFast(const rb_arena_t *a)
{
	if (!a || !a->base)
		return 0;
	return RB_SlabHdr(a)->live_bytes;
}

uint64_t RB_ArenaGetTotalAllocBytesFast(const rb_arena_t *a)
{
	if (!a)
		return 0;
	return a->total_alloc_bytes;
}

uint32_t RB_ArenaGetPageFaultsFast(const rb_arena_t *a)
{
	if (!a)
		return 0;
	return a->page_faults_handled;
}

uint32_t RB_ArenaGetCachedMemcpyUsPerMB(void)
{
	return g_memcpy_us_per_mb;
}
