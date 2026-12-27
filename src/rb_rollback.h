// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_rollback.h
/// \brief True-rollback verification harness, deterministic world hashing,
///        and per-tick CPU/memory profiling foundation.

#ifndef __RB_ROLLBACK_H__
#define __RB_ROLLBACK_H__

#include "doomdef.h"
#include "command.h"

#ifdef __cplusplus
extern "C" {
#endif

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
	dboolean rng_mutated_by_save;
} rb_world_hash_t;

extern consvar_t cv_rb_selftest;

void RB_RegisterVars(void);
void RB_ResetStats(void);
void RB_OnTickComplete(void);
dboolean RB_ComputeWorldHash(rb_world_hash_t *out, dboolean include_savegame);
uint32_t RB_GetAvgTicTimeUs(void);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // __RB_ROLLBACK_H__
