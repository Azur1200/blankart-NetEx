// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_rollback.h
/// \brief True-rollback verification harness, contiguous Lua + Level arenas,
///        full-world snapshot/restore, deterministic hashing, and profiling.

#ifndef __RB_ROLLBACK_H__
#define __RB_ROLLBACK_H__

#include "doomdef.h"
#include "command.h"
#include "m_fixed.h"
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
	uint32_t pu_level_hot_kb;
	uint32_t pu_level_render_kb;
	uint32_t pu_lua_kb;
	uint32_t lua_vm_kb;
	uint32_t lua_arena_used_kb;
	uint32_t lua_arena_commit_kb;
	uint32_t lua_arena_live_kb;
	uint32_t lua_arena_allocs;
	uint32_t level_arena_used_kb;
	uint32_t level_arena_commit_kb;
	uint32_t level_arena_live_kb;
	uint32_t level_arena_allocs;
	uint32_t hot_arena_used_kb;
	uint32_t hot_arena_commit_kb;
	uint32_t hot_arena_live_kb;
	uint32_t hot_arena_allocs;
	dboolean rng_mutated_by_save;
} rb_world_hash_t;

typedef struct rb_world_snap_stats_s
{
	uint32_t last_snap_us;
	uint32_t last_restore_us;
	uint32_t last_lvl_dirty_pages;
	uint32_t last_lvl_dirty_kb;
	uint32_t last_hot_dirty_pages;
	uint32_t last_hot_dirty_kb;
	uint32_t last_lua_dirty_pages;
	uint32_t last_lua_dirty_kb;
	uint32_t last_acs_bytes;
	dboolean hot_used_fullcopy;
	dboolean lua_used_fullcopy;
	dboolean lvl_used_fullcopy;
	dboolean acs_saved;
	dboolean snapshot_active;
} rb_world_snap_stats_t;

extern consvar_t cv_rb_selftest;
extern consvar_t cv_rb_arena_mode;
extern consvar_t cv_rb_online;
extern consvar_t cv_rb_tail_mode;
extern consvar_t cv_rb_budget_ms;
extern consvar_t cv_rb_max_depth;
extern consvar_t cv_rb_input_delay;
extern consvar_t cv_rb_smooth;
extern consvar_t cv_rb_debug;

void RB_RegisterVars(void);
void RB_ResetStats(void);
void RB_OnTickBegin(void);
void RB_OnTickComplete(void);
dboolean RB_ComputeWorldHash(rb_world_hash_t *out, dboolean include_savegame);
uint32_t RB_GetAvgTicTimeUs(void);

// Step 4 + Step 5: Online single-restore-point rollback loop, Pure BLua mode,
// speculative local audio deduplication, and render-only rival/item smoothing
void RB_OnlineRegisterVars(void);
dboolean RB_OnlineIsEnabled(void);
dboolean RB_OnlineIsSpeculating(void);
dboolean RB_OnlineIsDrivingCamera0(void);
dboolean RB_OnlineIsWorldStalled(void);
dboolean RB_OnlineGetActiveInputDelay(uint32_t *out_delay);
dboolean RB_OnlineFilterSound(const void *origin_p, int32_t sfx_id);
dboolean RB_OnlineFilterStopSound(const void *origin_p, int32_t sfx_id);
dboolean RB_OnlineIsChannelProtected(tic_t started_lt, dboolean started_spec);
struct ticcmd_s;
void RB_OnlinePrepareConfirmedBatch(const void *first_netcmds_p, dboolean first_has_textcmd);
void RB_OnlineRestoreToConfirmed(void);
void RB_OnlineReset(void);
void RB_OnlineOnConfirmedTic(tic_t executed_tic, dboolean had_extradata);
void RB_OnlineAfterLocalTic(tic_t realtics);
void RB_OnlineUpdateVisualSmoothing(fixed_t deltatics_fixed);
void RB_OnlineGetSmoothViewOffset(uint8_t viewnum, fixed_t *ox, fixed_t *oy, fixed_t *oz, int32_t *oang);
dboolean RB_OnlineGetSmoothMobjOffset(const void *mo_p, fixed_t *ox, fixed_t *oy, fixed_t *oz, int32_t *oang);

// Speculative replay & restore state flags (gates non-gameplay side effects)
dboolean RB_IsSpeculative(void);
void RB_SetSpeculative(dboolean active);
dboolean RB_IsRestoring(void);
void RB_SetRestoring(dboolean active);
dboolean RB_IsACSRollbackIO(void);
void RB_SetACSRollbackIO(dboolean active);

// Step 2: Contiguous Lua VM arena lifecycle and deterministic snapshot/undo
struct lua_State *RB_LuaNewState(void);
void RB_LuaBeforeCloseState(void);
void RB_LuaAfterCloseState(void);
dboolean RB_LuaArenaActive(void);
dboolean RB_LuaSnapshotBegin(void);
dboolean RB_LuaSnapshotBeginMode(rb_arena_mode_t mode);
dboolean RB_LuaSnapshotRestore(void);
void RB_LuaSnapshotDiscard(void);
rb_arena_mode_t RB_LuaRecommendMode(void);
dboolean RB_LuaSaveHead(void);
dboolean RB_LuaApplyHead(void);
void RB_LuaDiscardHead(void);
uint64_t RB_LuaArenaHashBytes(size_t *out_hashed_bytes);
void RB_LuaGetArenaStats(rb_arena_stats_t *out);

// Step 3 + Step 5: Split PU_LEVEL (map geometry) and PU_LEVEL_HOT/PU_LEVSPEC (dynamic heap) arenas
dboolean RB_LevelArenaEnabled(void);
void *RB_LevelArenaAlloc(size_t size);
void RB_LevelArenaFree(void *ptr);
dboolean RB_LevelArenaOwnsPtr(const void *ptr);
dboolean RB_HotArenaEnabled(void);
void *RB_HotArenaAlloc(size_t size);
void RB_HotArenaFree(void *ptr);
dboolean RB_HotArenaOwnsPtr(const void *ptr);
void RB_LevelArenaReset(void);
uint64_t RB_LevelArenaHashBytes(size_t *out_hashed_bytes);
void RB_LevelGetArenaStats(rb_arena_stats_t *out);
void RB_HotGetArenaStats(rb_arena_stats_t *out);

dboolean RB_WorldSnapshotBeginMode(rb_arena_mode_t mode);
dboolean RB_WorldSnapshotBegin(void);
dboolean RB_WorldSnapshotRestore(void);
void RB_WorldSnapshotDiscard(void);
dboolean RB_WorldSnapshotActive(void);
void RB_WorldGetSnapStats(rb_world_snap_stats_t *out);
dboolean RB_WorldSaveHeadSnapshot(void);
dboolean RB_WorldApplyHeadSnapshot(void);
void RB_WorldDiscardHeadSnapshot(void);

// Live Rollback + BLua Profiler (rb_profile.c)
typedef struct rb_online_prof_snap_s
{
	dboolean enabled;
	dboolean mode_pure;
	dboolean active;
	dboolean delay_auto;
	tic_t conf_lt;
	tic_t spec_lt;
	uint32_t q_depth;
	uint32_t input_delay;
	uint32_t full_rb;
	uint32_t tail_depth;
	uint32_t eff_lag_tics;
	uint32_t cap;
	uint32_t max_depth;
	uint32_t t0_us;
	uint32_t tn_us;
	uint32_t oh_us;
	uint32_t sw_us;
	uint32_t last_us;
	uint32_t total_rb;
	uint32_t total_sw;
	uint32_t total_inc;
	uint32_t total_spec_tics;
	uint32_t total_clamps;
	uint32_t total_breaks;
	uint32_t total_stalls;
	uint32_t total_rfail;
	size_t snap_lua_used_bytes;
} rb_online_prof_snap_t;

extern dboolean g_rb_prof_active;

void RB_OnlineGetProfSnapshot(rb_online_prof_snap_t *out);
void RB_LuaGetProfCounters(uint64_t *alloc_bytes, size_t *live_bytes, size_t *used_bytes, uint32_t *faults);
void RB_WorldGetProfFaults(uint32_t *map_faults, uint32_t *hot_faults, uint32_t *lua_faults);

void RB_ProfRegisterVars(void);
void RB_ProfOnDebugChange(void);
void RB_ProfOnLuaStateReset(void);
void RB_ProfOnMapReset(const char *reason);

void RB_ProfHookBegin(struct lua_State *L, int fn_idx, int hook_id, const char *hook_name, dboolean is_hud);
void RB_ProfHookEnd(void);

void RB_ProfRecordConfirmedTic(uint32_t total_us, uint32_t plr_us, uint32_t bot_us, uint32_t thk_us, uint32_t acs_us);
void RB_ProfRecordSnapRestore(uint32_t snap_us, uint32_t restore_us);
void RB_ProfRecordHeadSwap(uint32_t save_us, uint32_t apply_us);
void RB_ProfRecordSpecTic(uint32_t sim_us);
void RB_ProfRecordLoopPhases(uint32_t tryrun_us, uint32_t rb_us, uint32_t clpred_us);
void RB_ProfRecordDisplayFrame(uint32_t display_us, uint32_t swap_us);

void RB_ProfDrawHUD(void);
uint32_t RB_ProfGetLastFpsX10(void);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // __RB_ROLLBACK_H__
