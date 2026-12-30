// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_arena.h
/// \brief Fixed-address contiguous memory arena with dirty-page snapshot/undo
///        for deterministic Lua VM (Step 2) and level heap (Step 3) rollback.

#ifndef __RB_ARENA_H__
#define __RB_ARENA_H__

#include "doomtype.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum rb_arena_mode_e
{
	RB_ARENA_MODE_PAGEFAULT = 0, // Linux: mprotect+SIGSEGV; Windows: MEM_WRITE_WATCH
	RB_ARENA_MODE_FULLCOPY  = 1, // Direct memcpy of committed range (gdb-friendly fallback)
} rb_arena_mode_t;

typedef struct rb_arena_stats_s
{
	size_t reserve_bytes;
	size_t committed_bytes;
	size_t used_bytes;
	size_t live_alloc_bytes;
	uint32_t live_alloc_count;
	uint32_t last_snap_us;
	uint32_t last_restore_us;
	uint32_t last_dirty_pages;
	uint32_t last_dirty_kb;
	uint32_t total_snapshots;
	uint32_t total_restores;
	uint32_t page_faults_handled;
	dboolean snapshot_active;
	rb_arena_mode_t active_mode;
} rb_arena_stats_t;

typedef struct rb_arena_s rb_arena_t;

// Create/destroy a fixed-address contiguous rollback arena.
// All allocator metadata lives inside page 0 of the arena itself so restoring dirty pages
// atomically restores both user memory and allocator free-lists/watermarks bit-for-bit.
rb_arena_t *RB_ArenaCreate(const char *name, size_t reserve_bytes, size_t initial_commit_bytes, size_t max_undo_bytes);
void RB_ArenaDestroy(rb_arena_t *arena);

// Reset all allocations back to an empty arena (keeps the reserved slab alive).
void RB_ArenaReset(rb_arena_t *arena);

// General-purpose 16-byte-aligned allocator operating strictly inside the contiguous slab.
void *RB_ArenaAlloc(rb_arena_t *arena, size_t size);
void *RB_ArenaRealloc(rb_arena_t *arena, void *ptr, size_t old_size, size_t new_size);
void RB_ArenaFree(rb_arena_t *arena, void *ptr);

// Lua 5.1 lua_Alloc-compatible callback (ud = rb_arena_t *).
void *RB_ArenaLuaAlloc(void *ud, void *ptr, size_t osize, size_t nsize);

// Snapshot / restore / commit API (single-restore-point model).
dboolean RB_ArenaSnapshotBegin(rb_arena_t *arena, rb_arena_mode_t mode);
dboolean RB_ArenaSnapshotRestore(rb_arena_t *arena);
void RB_ArenaSnapshotDiscard(rb_arena_t *arena);

// Adaptive per-arena cost model (measures actual machine RAM memcpy speed once at startup).
uint32_t RB_ArenaMeasureMemcpyUsPerMB(void);
rb_arena_mode_t RB_ArenaRecommendMode(const rb_arena_t *arena);

// Speculative-head swap helpers (save live head before restoring T_conf, apply onto freshly armed T_conf+1).
dboolean RB_ArenaSaveHead(rb_arena_t *arena, dboolean force_full);
dboolean RB_ArenaApplyHead(rb_arena_t *arena);
void RB_ArenaDiscardHead(rb_arena_t *arena);

// Deterministic 64-bit hash of the active arena watermark [0, used_bytes) for bit-exact verification.
uint64_t RB_ArenaHashBytes(const rb_arena_t *arena, size_t *out_hashed_bytes);

// Fast O(1) range check: true if ptr lies inside this arena's reserved virtual slab.
dboolean RB_ArenaOwnsPtr(const rb_arena_t *arena, const void *ptr);

void RB_ArenaGetStats(const rb_arena_t *arena, rb_arena_stats_t *out);

// O(1) fast counters for live BLua/rollback profiling (zero syscalls, safe on hot paths).
size_t RB_ArenaGetUsedBytesFast(const rb_arena_t *arena);
size_t RB_ArenaGetLiveBytesFast(const rb_arena_t *arena);
uint64_t RB_ArenaGetTotalAllocBytesFast(const rb_arena_t *arena);
uint32_t RB_ArenaGetPageFaultsFast(const rb_arena_t *arena);
uint32_t RB_ArenaGetCachedMemcpyUsPerMB(void);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // __RB_ARENA_H__
