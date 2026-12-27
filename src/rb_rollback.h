// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_rollback.h
/// \brief True-rollback verification harness, contiguous Lua VM arena hooks,
///        deterministic world hashing, and per-tick CPU/memory profiling.

#ifndef __RB_ROLLBACK_H__
#define __RB_ROLLBACK_H__

#include "doomdef.h"
#include "command.h"
#include "rb_arena.h"

#ifdef __cplusplus
extern "C" {
#endif

struct lua_State;

typedef struct rb_world_hash_s
{
	tic_t leveltime;
	uint64_t rng_hash;
	uint64_t players_hash;
	uint64_t mobjs_hash;
	uint64_t save_hash;
	uint64_t combined_hash;
	uint32_t save_bytes;
	uint32_t save_us;
	uint32_t active_players;
	uint32_t mobjs_total;
	uint32_t mobjs_synced;
	uint32_t pu_level_kb;
	uint32_t pu_lua_kb;
	uint32_t lua_vm_kb;
	uint32_t lua_arena_used_kb;
	uint32_t lua_arena_commit_kb;
	uint32_t lua_arena_live_kb;
	uint32_t lua_arena_allocs;
	dboolean rng_mutated_by_save;
} rb_world_hash_t;

extern consvar_t cv_rb_selftest;
extern consvar_t cv_rb_arena_mode;

void RB_RegisterVars(void);
void RB_ResetStats(void);
void RB_OnTickBegin(void);
void RB_OnTickComplete(void);
dboolean RB_ComputeWorldHash(rb_world_hash_t *out, dboolean include_savegame);
uint32_t RB_GetAvgTicTimeUs(void);

// Step 2: Contiguous Lua VM arena lifecycle and deterministic snapshot/undo
struct lua_State *RB_LuaNewState(void);
void RB_LuaBeforeCloseState(void);
void RB_LuaAfterCloseState(void);
dboolean RB_LuaArenaActive(void);
dboolean RB_LuaSnapshotBegin(void);
dboolean RB_LuaSnapshotBeginMode(rb_arena_mode_t mode);
dboolean RB_LuaSnapshotRestore(void);
void RB_LuaSnapshotDiscard(void);
void RB_LuaGetArenaStats(rb_arena_stats_t *out);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // __RB_ROLLBACK_H__
