// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_rollback.c
/// \brief True-rollback verification harness, contiguous Lua VM arena hooks,
///        deterministic world hashing, full-world selftest, and burst bench.

#include "rb_rollback.h"

#include "d_clisrv.h"
#include "d_player.h"
#include "g_game.h"
#include "i_system.h"
#include "k_bot.h"
#include "k_kart.h"
#include "blua/lua.h"
#include "blua/lauxlib.h"
#include "lua_script.h"
#include "lua_libs.h"
#include "m_perfstats.h"
#include "m_random.h"
#include "p_local.h"
#include "p_mobj.h"
#include "p_saveg.h"
#include "p_tick.h"
#include "z_zone.h"

#include <string.h>
#include <stdlib.h>

static CV_PossibleValue_t rb_selftest_cons_t[] = {{0, "MIN"}, {20, "MAX"}, {0, NULL}};
consvar_t cv_rb_selftest = CVAR_INIT("rb_selftest", "0", 0, rb_selftest_cons_t, NULL);

static CV_PossibleValue_t rb_arena_mode_cons_t[] = {
	{RB_ARENA_MODE_PAGEFAULT, "PageFault"},
	{RB_ARENA_MODE_FULLCOPY,  "FullCopy"},
	{0, NULL}
};
consvar_t cv_rb_arena_mode = CVAR_INIT("rb_arena_mode", "PageFault", 0, rb_arena_mode_cons_t, NULL);

#define RB_PERF_RING 256
#define RB_LUA_ARENA_RESERVE_BYTES   (64u * 1024u * 1024u)
#define RB_LUA_ARENA_INIT_BYTES      (4u * 1024u * 1024u)
#define RB_LUA_ARENA_MAX_UNDO_BYTES  (32u * 1024u * 1024u)
#define RB_MAX_TEST_DEPTH            25u

typedef struct rb_perf_sample_s
{
	uint32_t total_us;
	uint32_t player_us;
	uint32_t bot_us;
	uint32_t thinker_us;
	uint32_t acs_us;
	uint32_t lua_pre_us;
	uint32_t lua_think_us;
	uint32_t lua_post_us;
	uint32_t lua_mobj_us;
} rb_perf_sample_t;

typedef struct rb_lua_prof_s
{
	uint32_t window_tics;
	uint32_t windows_total;
	uint32_t windows_done;
	uint32_t ticks_in_window;
	dboolean snapshot_armed;
	uint64_t sum_snap_us;
	uint32_t max_snap_us;
	uint64_t sum_dirty_pages;
	uint32_t max_dirty_pages;
	uint32_t min_dirty_pages;
	uint32_t faults_before;
	uint64_t sum_faults;
} rb_lua_prof_t;

typedef struct rb_state_s
{
	rb_perf_sample_t ring[RB_PERF_RING];
	uint32_t ring_count;
	uint32_t ring_pos;
	tic_t last_leveltime;
	uint32_t hashes_computed;
	uint32_t save_rng_mutations;
	rb_lua_prof_t lua_prof;
} rb_state_t;

static rb_state_t rb_state;

// Speculative replay & restore state flags
static dboolean g_rb_speculative = false;
static dboolean g_rb_restoring = false;
static dboolean g_rb_acs_io = false;

// Step 2: Dedicated fixed-address contiguous arena backing BlanKart's gameplay Lua VM (gL)
static rb_arena_t *g_lua_arena = NULL;
static dboolean g_lua_gc_paused = false;

dboolean RB_IsSpeculative(void)
{
	return g_rb_speculative;
}

void RB_SetSpeculative(dboolean active)
{
	g_rb_speculative = active;
}

dboolean RB_IsRestoring(void)
{
	return g_rb_restoring;
}

void RB_SetRestoring(dboolean active)
{
	g_rb_restoring = active;
}

dboolean RB_IsACSRollbackIO(void)
{
	return g_rb_acs_io;
}

void RB_SetACSRollbackIO(dboolean active)
{
	g_rb_acs_io = active;
}

static inline uint64_t RB_Fnv1aInit(void)
{
	return 14695981039346656037ULL;
}

static inline uint64_t RB_Fnv1aBytes(uint64_t h, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	size_t i;
	for (i = 0; i < len; i++)
	{
		h ^= (uint64_t)p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static inline uint64_t RB_Fnv1aU32(uint64_t h, uint32_t v)
{
	return RB_Fnv1aBytes(h, &v, sizeof(v));
}

static inline uint64_t RB_Fnv1aU64(uint64_t h, uint64_t v)
{
	return RB_Fnv1aBytes(h, &v, sizeof(v));
}

static uint32_t RB_PreciseToUs(precise_t ticks)
{
	uint64_t freq = I_GetPrecisePrecision();
	if (freq == 0)
		return 0;
	return (uint32_t)(((uint64_t)ticks * 1000000ULL) / freq);
}

static int RB_CmpU32(const void *a, const void *b)
{
	uint32_t va = *(const uint32_t *)a;
	uint32_t vb = *(const uint32_t *)b;
	return (va > vb) - (va < vb);
}

// =========================================================================
// Step 2: Contiguous Lua VM Arena Lifecycle & Snapshot/Restore
// =========================================================================

struct lua_State *RB_LuaNewState(void)
{
	struct lua_State *L;

	if (!g_lua_arena)
	{
		g_lua_arena = RB_ArenaCreate("lua_vm",
			RB_LUA_ARENA_RESERVE_BYTES,
			RB_LUA_ARENA_INIT_BYTES,
			RB_LUA_ARENA_MAX_UNDO_BYTES);
	}
	else
	{
		RB_ArenaReset(g_lua_arena);
	}

	g_lua_gc_paused = false;

	if (!g_lua_arena)
	{
		CONS_Alert(CONS_WARNING, "RB_LuaNewState: arena creation failed; falling back to default allocator.\n");
		return luaL_newstate();
	}

	L = lua_newstate(RB_ArenaLuaAlloc, g_lua_arena);
	if (!L)
	{
		CONS_Alert(CONS_WARNING, "RB_LuaNewState: lua_newstate in arena failed; falling back to default allocator.\n");
		return luaL_newstate();
	}

	return L;
}

void RB_LuaBeforeCloseState(void)
{
	if (RB_WorldSnapshotActive())
		RB_WorldSnapshotDiscard();
	if (g_lua_arena)
		RB_ArenaSnapshotDiscard(g_lua_arena);
	g_lua_gc_paused = false;
	rb_state.lua_prof.snapshot_armed = false;
}

void RB_LuaAfterCloseState(void)
{
	RB_ProfOnLuaStateReset();
	if (g_lua_arena)
		RB_ArenaReset(g_lua_arena);
	g_lua_gc_paused = false;
}

dboolean RB_LuaArenaActive(void)
{
	return (g_lua_arena != NULL && gL != NULL);
}

dboolean RB_LuaSnapshotBeginMode(rb_arena_mode_t mode)
{
	if (!g_lua_arena || !gL)
		return false;

	// Capture the arena BEFORE calling LUA_GCSTOP so global_State preserves its exact
	// pre-snapshot running GC threshold/state. Restoring dirty pages then restores GC
	// automatically without any extra GC calls or threshold drift.
	if (!RB_ArenaSnapshotBegin(g_lua_arena, mode))
		return false;

	lua_gc(gL, LUA_GCSTOP, 0);
	g_lua_gc_paused = true;
	return true;
}

dboolean RB_LuaSnapshotBegin(void)
{
	return RB_LuaSnapshotBeginMode((rb_arena_mode_t)cv_rb_arena_mode.value);
}

dboolean RB_LuaSnapshotRestore(void)
{
	dboolean restored;
	if (!g_lua_arena || !gL)
		return false;

	restored = RB_ArenaSnapshotRestore(g_lua_arena);
	// Dirty-page restore reverted global_State back to its pre-LUA_GCSTOP state
	if (restored)
		g_lua_gc_paused = false;
	else if (g_lua_gc_paused)
	{
		lua_gc(gL, LUA_GCRESTART, 0);
		g_lua_gc_paused = false;
	}
	return restored;
}

void RB_LuaSnapshotDiscard(void)
{
	if (g_lua_arena)
		RB_ArenaSnapshotDiscard(g_lua_arena);
	if (g_lua_gc_paused && gL)
		lua_gc(gL, LUA_GCRESTART, 0);
	g_lua_gc_paused = false;
}

rb_arena_mode_t RB_LuaRecommendMode(void)
{
	return RB_ArenaRecommendMode(g_lua_arena);
}

dboolean RB_LuaSaveHead(void)
{
	if (!g_lua_arena || !gL)
		return false;
	// Always full-copy Lua arena for head-swap so confirmed-tic Lua GC cannot corrupt restored head pages
	return RB_ArenaSaveHead(g_lua_arena, true);
}

dboolean RB_LuaApplyHead(void)
{
	if (!g_lua_arena || !gL)
		return false;
	return RB_ArenaApplyHead(g_lua_arena);
}

void RB_LuaDiscardHead(void)
{
	if (g_lua_arena)
		RB_ArenaDiscardHead(g_lua_arena);
}

uint64_t RB_LuaArenaHashBytes(size_t *out_hashed_bytes)
{
	return RB_ArenaHashBytes(g_lua_arena, out_hashed_bytes);
}

void RB_LuaGetArenaStats(rb_arena_stats_t *out)
{
	RB_ArenaGetStats(g_lua_arena, out);
}

void RB_LuaGetProfCounters(uint64_t *alloc_bytes, size_t *live_bytes, size_t *used_bytes, uint32_t *faults)
{
	if (alloc_bytes) *alloc_bytes = RB_ArenaGetTotalAllocBytesFast(g_lua_arena);
	if (live_bytes) *live_bytes = RB_ArenaGetLiveBytesFast(g_lua_arena);
	if (used_bytes) *used_bytes = RB_ArenaGetUsedBytesFast(g_lua_arena);
	if (faults) *faults = RB_ArenaGetPageFaultsFast(g_lua_arena);
}

// =========================================================================
// Perf Ring & World Hashing
// =========================================================================

static void RB_CalcSummary(uint32_t *out_avg, uint32_t *out_p95, uint32_t *out_max,
	uint32_t *out_plr, uint32_t *out_bot, uint32_t *out_thk, uint32_t *out_acs,
	uint32_t *out_lpre, uint32_t *out_lthk, uint32_t *out_lpst, uint32_t *out_lmob)
{
	uint32_t n = rb_state.ring_count;
	uint32_t sorted[RB_PERF_RING];
	uint64_t s_tot = 0, s_plr = 0, s_bot = 0, s_thk = 0, s_acs = 0;
	uint64_t s_lpre = 0, s_lthk = 0, s_lpst = 0, s_lmob = 0;
	uint32_t i;

	if (n == 0)
	{
		if (out_avg) *out_avg = 0;
		if (out_p95) *out_p95 = 0;
		if (out_max) *out_max = 0;
		if (out_plr) *out_plr = 0;
		if (out_bot) *out_bot = 0;
		if (out_thk) *out_thk = 0;
		if (out_acs) *out_acs = 0;
		if (out_lpre) *out_lpre = 0;
		if (out_lthk) *out_lthk = 0;
		if (out_lpst) *out_lpst = 0;
		if (out_lmob) *out_lmob = 0;
		return;
	}

	for (i = 0; i < n; i++)
	{
		const rb_perf_sample_t *s = &rb_state.ring[i];
		sorted[i] = s->total_us;
		s_tot += s->total_us;
		s_plr += s->player_us;
		s_bot += s->bot_us;
		s_thk += s->thinker_us;
		s_acs += s->acs_us;
		s_lpre += s->lua_pre_us;
		s_lthk += s->lua_think_us;
		s_lpst += s->lua_post_us;
		s_lmob += s->lua_mobj_us;
	}

	qsort(sorted, n, sizeof(sorted[0]), RB_CmpU32);
	if (out_avg) *out_avg = (uint32_t)(s_tot / n);
	if (out_p95) *out_p95 = sorted[(n * 95) / 100 >= n ? (n - 1) : ((n * 95) / 100)];
	if (out_max) *out_max = sorted[n - 1];
	if (out_plr) *out_plr = (uint32_t)(s_plr / n);
	if (out_bot) *out_bot = (uint32_t)(s_bot / n);
	if (out_thk) *out_thk = (uint32_t)(s_thk / n);
	if (out_acs) *out_acs = (uint32_t)(s_acs / n);
	if (out_lpre) *out_lpre = (uint32_t)(s_lpre / n);
	if (out_lthk) *out_lthk = (uint32_t)(s_lthk / n);
	if (out_lpst) *out_lpst = (uint32_t)(s_lpst / n);
	if (out_lmob) *out_lmob = (uint32_t)(s_lmob / n);
}

uint32_t RB_GetAvgTicTimeUs(void)
{
	uint32_t avg = 0;
	RB_CalcSummary(&avg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
	return avg;
}

static uint64_t RB_ComputeLuaSyncHash(uint32_t *out_bytes)
{
	savebuffer_t save;
	uint64_t h = 0;
	thinker_t *th;
	uint32_t mobj_idx = 1;

	if (out_bytes)
		*out_bytes = 0;
	if (!gL)
		return 0;

	if (gamestate == GS_LEVEL)
	{
		for (th = thlist[THINK_MOBJ].next; th != &thlist[THINK_MOBJ]; th = th->next)
		{
			mobj_t *mo;
			if (th->function == (actionf_p1)P_RemoveThinkerDelayed)
				continue;
			mo = (mobj_t *)th;
			if (!MobjIsNetSynced(mo))
				continue;
			mo->mobjnum = mobj_idx++;
		}
	}

	memset(&save, 0, sizeof(save));
	if (P_SaveBufferAlloc(&save, NETSAVEGAMESIZE * 4))
	{
		uint32_t sz;
		save.write = true;
		LUA_Sync(&save, true, false);
		sz = (uint32_t)(save.p - save.buffer);
		if (out_bytes)
			*out_bytes = sz;
		h = RB_Fnv1aBytes(RB_Fnv1aInit(), save.buffer, sz);
		P_SaveBufferFree(&save);
	}
	return h;
}

dboolean RB_ComputeWorldHash(rb_world_hash_t *out, dboolean include_savegame)
{
	uint32_t rng_before[PRNUMCLASS];
	uint64_t h_rng = RB_Fnv1aInit();
	uint64_t h_plr = RB_Fnv1aInit();
	uint64_t h_mob = RB_Fnv1aInit();
	uint64_t h_save = 0;
	uint64_t h_all = RB_Fnv1aInit();
	rb_arena_stats_t lua_st, lvl_st, hot_st;
	int32_t i;
	thinker_t *th;

	if (!out || gamestate != GS_LEVEL)
		return false;

	memset(out, 0, sizeof(*out));
	out->leveltime = leveltime;

	// 1. All gameplay PRNG seeds
	for (i = 0; i < PRNUMCLASS; i++)
	{
		rng_before[i] = P_GetRandSeed((pr_class_t)i);
		h_rng = RB_Fnv1aU32(h_rng, rng_before[i]);
	}

	// 2. All active players and their kart mobjs
	h_plr = RB_Fnv1aU32(h_plr, (uint32_t)leveltime);
	for (i = 0; i < MAXPLAYERS; i++)
	{
		const player_t *p = &players[i];
		if (!playeringame[i])
			continue;
		out->active_players++;
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)i);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->playerstate);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->speed);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->rmomx);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->rmomy);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->angleturn);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->drawangle);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->drift);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->driftcharge);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->driftboost);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->sneakertimer);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->spinouttimer);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->flashing);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->invincibilitytimer);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->growshrinktimer);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->boostpower);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->speedboost);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->accelboost);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->itemtype);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->itemamount);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->laps);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->rings);
		h_plr = RB_Fnv1aU32(h_plr, (uint32_t)p->pflags);
		if (p->mo && !P_MobjWasRemoved(p->mo))
		{
			const mobj_t *mo = p->mo;
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->x);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->y);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->z);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->momx);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->momy);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->momz);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->angle);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->flags);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->flags2);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->eflags);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->scale);
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)(mo->state ? (mo->state - states) : 0));
			h_plr = RB_Fnv1aU32(h_plr, (uint32_t)mo->tics);
		}
	}

	// 3. All THINK_MOBJ thinkers (count total + hash net-synced gameplay objects)
	for (th = thlist[THINK_MOBJ].next; th != &thlist[THINK_MOBJ]; th = th->next)
	{
		mobj_t *mo;
		if (th->function == (actionf_p1)P_RemoveThinkerDelayed)
			continue;
		mo = (mobj_t *)th;
		if (P_MobjWasRemoved(mo))
			continue;
		out->mobjs_total++;
		if (!MobjIsNetSynced(mo))
			continue;
		out->mobjs_synced++;
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->type);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->x);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->y);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->z);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->momx);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->momy);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->momz);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->angle);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->flags);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->flags2);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->eflags);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->health);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->fuse);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->threshold);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->extravalue1);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->extravalue2);
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)(mo->state ? (mo->state - states) : 0));
		h_mob = RB_Fnv1aU32(h_mob, (uint32_t)mo->tics);
	}
	h_mob = RB_Fnv1aU32(h_mob, out->mobjs_synced);

	// 4. Optional full P_SaveNetGame serialization hash (covers World, PolyObjects, ACS, LUA_Sync, itemlist, rankscore)
	if (include_savegame)
	{
		savebuffer_t save;
		precise_t t0 = I_GetPreciseTime();
		memset(&save, 0, sizeof(save));
		if (P_SaveBufferAlloc(&save, NETSAVEGAMESIZE * 4))
		{
			P_SaveNetGame(&save, false);
			out->save_bytes = (uint32_t)(save.p - save.buffer);
			h_save = RB_Fnv1aBytes(RB_Fnv1aInit(), save.buffer, out->save_bytes);
			P_SaveBufferFree(&save);
		}
		out->save_us = RB_PreciseToUs(I_GetPreciseTime() - t0);

		for (i = 0; i < PRNUMCLASS; i++)
		{
			if (P_GetRandSeed((pr_class_t)i) != rng_before[i])
			{
				out->rng_mutated_by_save = true;
				rb_state.save_rng_mutations++;
				break;
			}
		}
	}

	// 5. Live memory footprint (including ALL THREE contiguous rollback arenas)
	out->pu_level_kb = (uint32_t)(Z_TagUsage(PU_LEVEL) / 1024);
	out->pu_level_hot_kb = (uint32_t)(Z_TagUsage(PU_LEVEL_HOT) / 1024);
	out->pu_level_render_kb = (uint32_t)(Z_TagUsage(PU_LEVEL_RENDER) / 1024);
	out->pu_lua_kb = (uint32_t)(Z_TagUsage(PU_LUA) / 1024);
	out->lua_vm_kb = gL ? (uint32_t)lua_gc(gL, LUA_GCCOUNT, 0) : 0;

	RB_LuaGetArenaStats(&lua_st);
	out->lua_arena_used_kb = (uint32_t)(lua_st.used_bytes / 1024u);
	out->lua_arena_commit_kb = (uint32_t)(lua_st.committed_bytes / 1024u);
	out->lua_arena_live_kb = (uint32_t)(lua_st.live_alloc_bytes / 1024u);
	out->lua_arena_allocs = lua_st.live_alloc_count;

	RB_LevelGetArenaStats(&lvl_st);
	out->level_arena_used_kb = (uint32_t)(lvl_st.used_bytes / 1024u);
	out->level_arena_commit_kb = (uint32_t)(lvl_st.committed_bytes / 1024u);
	out->level_arena_live_kb = (uint32_t)(lvl_st.live_alloc_bytes / 1024u);
	out->level_arena_allocs = lvl_st.live_alloc_count;

	RB_HotGetArenaStats(&hot_st);
	out->hot_arena_used_kb = (uint32_t)(hot_st.used_bytes / 1024u);
	out->hot_arena_commit_kb = (uint32_t)(hot_st.committed_bytes / 1024u);
	out->hot_arena_live_kb = (uint32_t)(hot_st.live_alloc_bytes / 1024u);
	out->hot_arena_allocs = hot_st.live_alloc_count;

	out->rng_hash = h_rng;
	out->players_hash = h_plr;
	out->mobjs_hash = h_mob;
	out->save_hash = h_save;

	h_all = RB_Fnv1aU64(h_all, h_rng);
	h_all = RB_Fnv1aU64(h_all, h_plr);
	h_all = RB_Fnv1aU64(h_all, h_mob);
	if (include_savegame)
		h_all = RB_Fnv1aU64(h_all, h_save);
	out->combined_hash = h_all;
	rb_state.hashes_computed++;
	return true;
}

static void RB_PrintSnapshotReport(const char *tag, const rb_world_hash_t *wh)
{
	uint32_t avg = 0, p95 = 0, max_us = 0;
	uint32_t plr = 0, bot = 0, thk = 0, acs = 0;
	uint32_t lpre = 0, lthk = 0, lpst = 0, lmob = 0;

	RB_CalcSummary(&avg, &p95, &max_us, &plr, &bot, &thk, &acs, &lpre, &lthk, &lpst, &lmob);

	CONS_Printf("[%s] lt=%u all=%016llx rng=%016llx plr=%016llx mob=%016llx save=%016llx (%uB %uus rngmut=%u)\n",
		tag, wh->leveltime,
		(unsigned long long)wh->combined_hash,
		(unsigned long long)wh->rng_hash,
		(unsigned long long)wh->players_hash,
		(unsigned long long)wh->mobjs_hash,
		(unsigned long long)wh->save_hash,
		wh->save_bytes, wh->save_us, wh->rng_mutated_by_save ? 1u : 0u);

	CONS_Printf("[%s_MEM] players=%u mobjs=%u/%u pu_map=%uKB pu_hot=%uKB pu_render=%uKB lua_vm=%uKB map_arena(used=%uKB live=%uKB allocs=%u) hot_arena(used=%uKB live=%uKB allocs=%u) lua_arena(used=%uKB live=%uKB allocs=%u)\n",
		tag, wh->active_players, wh->mobjs_synced, wh->mobjs_total,
		wh->pu_level_kb, wh->pu_level_hot_kb, wh->pu_level_render_kb, wh->lua_vm_kb,
		wh->level_arena_used_kb, wh->level_arena_live_kb, wh->level_arena_allocs,
		wh->hot_arena_used_kb, wh->hot_arena_live_kb, wh->hot_arena_allocs,
		wh->lua_arena_used_kb, wh->lua_arena_live_kb, wh->lua_arena_allocs);

	CONS_Printf("[%s_PERF] tic_us(avg=%u p95=%u max=%u) plr=%u bot=%u thk=%u acs=%u lua(pre=%u thk=%u pst=%u mob=%u) budget8ms_tics=%u\n",
		tag, avg, p95, max_us, plr, bot, thk, acs, lpre, lthk, lpst, lmob,
		(avg > 0) ? (8000u / avg) : 20u);
}

static void RB_CancelLuaProfile(void)
{
	if (rb_state.lua_prof.snapshot_armed)
		RB_LuaSnapshotDiscard();
	memset(&rb_state.lua_prof, 0, sizeof(rb_state.lua_prof));
}

void RB_ResetStats(void)
{
	RB_CancelLuaProfile();
	memset(&rb_state, 0, sizeof(rb_state));
}

// Forward declaration for offline periodic selftest
static dboolean RB_RunWorldTestMode(rb_arena_mode_t mode, uint32_t depth, uint32_t iters, const char *log_tag);

void RB_OnTickBegin(void)
{
	rb_lua_prof_t *prof = &rb_state.lua_prof;

	if (prof->windows_total == 0 || prof->windows_done >= prof->windows_total)
		return;
	if (gamestate != GS_LEVEL || leveltime == 0 || !RB_LuaArenaActive() || RB_WorldSnapshotActive())
	{
		if (prof->snapshot_armed)
			RB_CancelLuaProfile();
		return;
	}

	if (!prof->snapshot_armed && prof->ticks_in_window == 0)
	{
		rb_arena_stats_t before;
		RB_LuaGetArenaStats(&before);
		prof->faults_before = before.page_faults_handled;
		if (RB_LuaSnapshotBegin())
		{
			rb_arena_stats_t after;
			RB_LuaGetArenaStats(&after);
			prof->snapshot_armed = true;
			prof->sum_snap_us += after.last_snap_us;
			if (after.last_snap_us > prof->max_snap_us)
				prof->max_snap_us = after.last_snap_us;
		}
	}
}

void RB_OnTickComplete(void)
{
	rb_perf_sample_t *s;
	rb_lua_prof_t *prof = &rb_state.lua_prof;

	if (RB_IsSpeculative())
		return;

	if (gamestate != GS_LEVEL || leveltime == 0)
	{
		if (rb_state.last_leveltime != 0 || prof->snapshot_armed)
			RB_ResetStats();
		return;
	}

	if (leveltime < rb_state.last_leveltime)
		RB_ResetStats();
	rb_state.last_leveltime = leveltime;

	// Complete real-tick dirty-page profiling window (non-destructive commit/discard)
	if (prof->snapshot_armed)
	{
		prof->ticks_in_window++;
		if (prof->ticks_in_window >= prof->window_tics)
		{
			rb_arena_stats_t astats;
			uint32_t dpages, dfaults;

			RB_LuaSnapshotDiscard();
			prof->snapshot_armed = false;
			prof->ticks_in_window = 0;

			RB_LuaGetArenaStats(&astats);
			dpages = astats.last_dirty_pages;
			dfaults = astats.page_faults_handled - prof->faults_before;

			prof->sum_dirty_pages += dpages;
			prof->sum_faults += dfaults;
			if (prof->windows_done == 0 || dpages < prof->min_dirty_pages)
				prof->min_dirty_pages = dpages;
			if (dpages > prof->max_dirty_pages)
				prof->max_dirty_pages = dpages;
			prof->windows_done++;

			if (prof->windows_done >= prof->windows_total)
			{
				uint32_t avg_pages = (uint32_t)(prof->sum_dirty_pages / prof->windows_done);
				uint32_t avg_kb = avg_pages * 4u;
				uint32_t max_kb = prof->max_dirty_pages * 4u;
				uint32_t avg_snap = (uint32_t)(prof->sum_snap_us / prof->windows_done);
				uint32_t avg_faults = (uint32_t)(prof->sum_faults / prof->windows_done);

				CONS_Printf("[RB_LUA_PROFILE] window_tics=%u samples=%u mode=%s snap_us(avg=%u max=%u) dirty_pages(min=%u avg=%u max=%u) dirty_kb(avg=%u max=%u) faults_avg=%u arena(used=%uKB live=%uKB allocs=%u)\n",
					prof->window_tics, prof->windows_done,
					(cv_rb_arena_mode.value == RB_ARENA_MODE_FULLCOPY) ? "FullCopy" : "PageFault",
					avg_snap, prof->max_snap_us,
					prof->min_dirty_pages, avg_pages, prof->max_dirty_pages,
					avg_kb, max_kb, avg_faults,
					(uint32_t)(astats.used_bytes / 1024u),
					(uint32_t)(astats.live_alloc_bytes / 1024u),
					astats.live_alloc_count);

				memset(prof, 0, sizeof(*prof));
			}
		}
	}

	// Always keep a lightweight rolling window of per-tick CPU timings (zero allocations)
	s = &rb_state.ring[rb_state.ring_pos];
	s->total_us = RB_PreciseToUs(ps_tictime.value.p);
	s->player_us = RB_PreciseToUs(ps_playerthink_time.value.p);
	s->bot_us = RB_PreciseToUs(ps_botticcmd_time.value.p);
	s->thinker_us = RB_PreciseToUs(ps_thinkertime.value.p);
	s->acs_us = RB_PreciseToUs(ps_acs_time.value.p);
	s->lua_pre_us = RB_PreciseToUs(ps_lua_prethinkframe_time.value.p);
	s->lua_think_us = RB_PreciseToUs(ps_lua_thinkframe_time.value.p);
	s->lua_post_us = RB_PreciseToUs(ps_lua_postthinkframe_time.value.p);
	s->lua_mobj_us = RB_PreciseToUs(ps_lua_mobjhooks.value.p);

	RB_ProfRecordConfirmedTic(s->total_us, s->player_us, s->bot_us, s->thinker_us, s->acs_us);

	rb_state.ring_pos = (rb_state.ring_pos + 1) % RB_PERF_RING;
	if (rb_state.ring_count < RB_PERF_RING)
		rb_state.ring_count++;

	// Periodic offline full-world rollback-and-replay bit-exactness check when rb_selftest > 0
	if (cv_rb_selftest.value > 0 && !netgame && leveltime >= TICRATE && (leveltime % TICRATE) == 0 && !prof->snapshot_armed)
	{
		RB_RunWorldTestMode((rb_arena_mode_t)cv_rb_arena_mode.value, (uint32_t)cv_rb_selftest.value, 1, "RB_SELFTEST");
	}
}

// =========================================================================
// Step 2 Verification Commands: rb_lua_test and rb_lua_profile
// =========================================================================

static const char RB_LUA_STRESS_CHUNK[] =
	"local iter = ...\n"
	"local root = rawget(_G, '__rb_stress_state')\n"
	"if not root then\n"
	"  root = { count = 0, ring = {}, weak = setmetatable({}, { __mode = 'v' }) }\n"
	"  rawset(_G, '__rb_stress_state', root)\n"
	"end\n"
	"root.count = root.count + 1 + iter\n"
	"local acc = iter * 17\n"
	"local closure = function(delta) acc = acc + delta; return acc end\n"
	"local cyc_a, cyc_b = { tag = 'A_' .. iter }, { tag = 'B_' .. iter }\n"
	"cyc_a.peer = cyc_b; cyc_b.peer = cyc_a\n"
	"local mt = { __index = function(_, k) return 'mt_' .. tostring(k) .. '_' .. iter end }\n"
	"setmetatable(cyc_a, mt)\n"
	"local big = {}\n"
	"for i = 1, 512 do\n"
	"  big[i] = { idx = i, v = closure(i), s = 'rb_str_' .. iter .. '_' .. i }\n"
	"end\n"
	"for i = 257, 512 do big[i] = nil end\n"
	"root.ring[(iter % 16) + 1] = { cyc = cyc_a, fn = closure, big = big }\n"
	"root.weak[iter] = { ephemeral = iter * 31 }\n"
	"local hook = rawget(_G, '__rb_lua_mutate_hook')\n"
	"if type(hook) == 'function' then\n"
	"  hook(iter)\n"
	"end\n";

static dboolean RB_RunLuaTestMode(rb_arena_mode_t mode, uint32_t iters)
{
	const char *mode_name = (mode == RB_ARENA_MODE_FULLCOPY) ? "FullCopy" : "PageFault";
	uint32_t i, passed = 0, failed = 0;
	uint64_t sum_snap = 0, sum_rest = 0, sum_dirty = 0;
	uint32_t max_snap = 0, max_rest = 0, max_dirty = 0;
	uint32_t faults_start = 0, faults_end = 0;
	uint32_t last_sync_bytes = 0;
	rb_arena_stats_t astats;

	RB_LuaGetArenaStats(&astats);
	faults_start = astats.page_faults_handled;

	for (i = 0; i < iters; i++)
	{
		uint32_t pre_sync_bytes = 0, post_sync_bytes = 0;
		uint64_t pre_sync_hash, post_sync_hash;
		size_t pre_bytes = 0, mid_bytes = 0, post_bytes = 0;
		uint64_t pre_hash, mid_hash, post_hash;
		rb_arena_stats_t pre_st, post_st;
		int pre_top, post_top, pre_gckb, pre_gcb, post_gckb, post_gcb;
		dboolean iter_ok = true;

		pre_sync_hash = RB_ComputeLuaSyncHash(&pre_sync_bytes);
		last_sync_bytes = pre_sync_bytes;

		pre_top = lua_gettop(gL);
		pre_gckb = lua_gc(gL, LUA_GCCOUNT, 0);
		pre_gcb = lua_gc(gL, LUA_GCCOUNTB, 0);
		RB_LuaGetArenaStats(&pre_st);
		pre_hash = RB_ArenaHashBytes(g_lua_arena, &pre_bytes);

		if (!RB_LuaSnapshotBeginMode(mode))
		{
			CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u: RB_LuaSnapshotBeginMode failed!\n", mode_name, i);
			failed++;
			continue;
		}

		if (luaL_loadbuffer(gL, RB_LUA_STRESS_CHUNK, sizeof(RB_LUA_STRESS_CHUNK) - 1, "@rb_lua_stress") != 0)
		{
			CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u load error: %s\n", mode_name, i, lua_tostring(gL, -1));
			lua_pop(gL, 1);
			RB_LuaSnapshotRestore();
			failed++;
			continue;
		}
		lua_pushinteger(gL, (lua_Integer)(i + 1));
		if (lua_pcall(gL, 1, 0, 0) != 0)
		{
			CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u pcall error: %s\n", mode_name, i, lua_tostring(gL, -1));
			lua_pop(gL, 1);
			RB_LuaSnapshotRestore();
			failed++;
			continue;
		}

		mid_hash = RB_ArenaHashBytes(g_lua_arena, &mid_bytes);
		if (mid_hash == pre_hash && mid_bytes == pre_bytes)
		{
			CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u: arena did not mutate!\n", mode_name, i);
			iter_ok = false;
		}

		if (!RB_LuaSnapshotRestore())
		{
			CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u: RB_LuaSnapshotRestore failed!\n", mode_name, i);
			failed++;
			continue;
		}

		post_hash = RB_ArenaHashBytes(g_lua_arena, &post_bytes);
		RB_LuaGetArenaStats(&post_st);
		post_top = lua_gettop(gL);
		post_gckb = lua_gc(gL, LUA_GCCOUNT, 0);
		post_gcb = lua_gc(gL, LUA_GCCOUNTB, 0);

		if (post_hash != pre_hash || post_bytes != pre_bytes)
		{
			CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u ARENA MISMATCH: pre=%016llx(%lluB) post=%016llx(%lluB)\n",
				mode_name, i, (unsigned long long)pre_hash, (unsigned long long)pre_bytes,
				(unsigned long long)post_hash, (unsigned long long)post_bytes);
			iter_ok = false;
		}
		if (post_st.live_alloc_bytes != pre_st.live_alloc_bytes || post_st.live_alloc_count != pre_st.live_alloc_count)
		{
			CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u ALLOC MISMATCH: pre=%lluB/%u post=%lluB/%u\n",
				mode_name, i, (unsigned long long)pre_st.live_alloc_bytes, pre_st.live_alloc_count,
				(unsigned long long)post_st.live_alloc_bytes, post_st.live_alloc_count);
			iter_ok = false;
		}
		if (post_top != pre_top || post_gckb != pre_gckb || post_gcb != pre_gcb)
		{
			CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u VM MISMATCH: top=%d/%d gc=%d.%d/%d.%d\n",
				mode_name, i, pre_top, post_top, pre_gckb, pre_gcb, post_gckb, post_gcb);
			iter_ok = false;
		}

		post_sync_hash = RB_ComputeLuaSyncHash(&post_sync_bytes);
		if (post_sync_hash != pre_sync_hash || post_sync_bytes != pre_sync_bytes)
		{
			CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u LUASYNC MISMATCH: pre=%016llx(%uB) post=%016llx(%uB)\n",
				mode_name, i, (unsigned long long)pre_sync_hash, pre_sync_bytes,
				(unsigned long long)post_sync_hash, post_sync_bytes);
			iter_ok = false;
		}

		lua_pushliteral(gL, "__rb_lua_verify_hook");
		lua_rawget(gL, LUA_GLOBALSINDEX);
		if (lua_isfunction(gL, -1))
		{
			lua_pushinteger(gL, (lua_Integer)(i + 1));
			if (lua_pcall(gL, 1, 1, 0) != 0)
			{
				CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u verify hook error: %s\n",
					mode_name, i, lua_tostring(gL, -1));
				lua_pop(gL, 1);
				iter_ok = false;
			}
			else
			{
				if (!lua_todboolean(gL, -1))
				{
					CONS_Alert(CONS_ERROR, "[RB_LUA_TEST] mode=%s iter=%u verify hook returned false!\n", mode_name, i);
					iter_ok = false;
				}
				lua_pop(gL, 1);
			}
		}
		else
		{
			lua_pop(gL, 1);
		}

		sum_snap += post_st.last_snap_us;
		sum_rest += post_st.last_restore_us;
		sum_dirty += post_st.last_dirty_pages;
		if (post_st.last_snap_us > max_snap) max_snap = post_st.last_snap_us;
		if (post_st.last_restore_us > max_rest) max_rest = post_st.last_restore_us;
		if (post_st.last_dirty_pages > max_dirty) max_dirty = post_st.last_dirty_pages;

		if (iter_ok) passed++;
		else failed++;
	}

	lua_gc(gL, LUA_GCCOLLECT, 0);
	RB_LuaGetArenaStats(&astats);
	faults_end = astats.page_faults_handled;

	CONS_Printf("[RB_LUA_TEST] mode=%s pass=%u/%u fail=%u snap_us(avg=%u max=%u) restore_us(avg=%u max=%u) dirty_pages(avg=%u max=%u) dirty_kb(avg=%u max=%u) faults=%u arena(used=%uKB live=%uKB allocs=%u) sync=%uB\n",
		mode_name, passed, iters, failed,
		iters ? (uint32_t)(sum_snap / iters) : 0u, max_snap,
		iters ? (uint32_t)(sum_rest / iters) : 0u, max_rest,
		iters ? (uint32_t)(sum_dirty / iters) : 0u, max_dirty,
		iters ? (uint32_t)((sum_dirty / iters) * 4u) : 0u, max_dirty * 4u,
		faults_end - faults_start,
		(uint32_t)(astats.used_bytes / 1024u),
		(uint32_t)(astats.live_alloc_bytes / 1024u),
		astats.live_alloc_count,
		last_sync_bytes);

	return (failed == 0);
}

// =========================================================================
// Step 3 Verification: Full-World Bit-Exact Rollback + Wild-Burst Benchmark
// =========================================================================

static void RB_ApplySyntheticPlayerCmd(player_t *p, uint32_t step, uint32_t salt)
{
	ticcmd_t *cmd = &p->cmd;
	memset(cmd, 0, sizeof(*cmd));
	cmd->forwardmove = 50;
	cmd->buttons = BT_ACCELERATE;
	// Exercise steering, drifting, and item firing deterministically
	if (((step + salt) % 8u) < 4u)
	{
		cmd->turning = (int16_t)(KART_FULLTURN / 2);
		cmd->buttons |= BT_DRIFT;
	}
	else
	{
		cmd->turning = (int16_t)-(KART_FULLTURN / 2);
	}
	if (((step + salt) % 7u) == 0u)
		cmd->buttons |= BT_ATTACK;
}

static void RB_StepOneSpeculativeTic(uint32_t step, uint32_t salt, dboolean client_sim,
	ticcmd_t *record_cmds, const ticcmd_t *verify_cmds, dboolean *out_bot_cmd_mismatch)
{
	int32_t i;
	dboolean reborn_any = false;
	dboolean saved_server = server;

	// Mirror G_Ticker's PST_REBORN pass so players/bots respawning during multi-tic replays work cleanly
	P_MapStart();
	for (i = 0; i < MAXPLAYERS; i++)
	{
		if (playeringame[i] && players[i].playerstate == PST_REBORN)
		{
			G_DoReborn(i);
			reborn_any = true;
		}
	}
	if (reborn_any)
	{
		K_GetPlayerNumber();
		K_UpdateAllPlayerPositions();
		K_UpdatePositionFactorAndPlayerRanks();
	}
	P_MapEnd();

	for (i = 0; i < MAXPLAYERS; i++)
	{
		if (!playeringame[i])
			continue;
		if (!client_sim && players[i].mo && !P_MobjWasRemoved(players[i].mo) && K_PlayerUsesBotMovement(&players[i]))
		{
			K_BuildBotTiccmd(&players[i], &players[i].cmd);
			players[i].cmd.latency = 0;
			if (verify_cmds && memcmp(&players[i].cmd, &verify_cmds[i], sizeof(ticcmd_t)) != 0)
			{
				if (out_bot_cmd_mismatch)
					*out_bot_cmd_mismatch = true;
			}
		}
		else if (!client_sim || i == consoleplayer)
		{
			RB_ApplySyntheticPlayerCmd(&players[i], step, salt);
		}
		// In client_sim mode, remote players/bots reuse their held ticcmd_t (no server bot AI),
		// matching how an online client replays remote inputs during speculative rollback.
		if (record_cmds)
			record_cmds[i] = players[i].cmd;
	}

	if (client_sim)
		server = false;
	P_Ticker(true);
	server = saved_server;
}

static dboolean RB_RunWorldTestMode(rb_arena_mode_t mode, uint32_t depth, uint32_t iters, const char *log_tag)
{
	const char *mode_name = (mode == RB_ARENA_MODE_FULLCOPY) ? "FullCopy" : "PageFault";
	static ticcmd_t saved_cmds[RB_MAX_TEST_DEPTH][MAXPLAYERS];
	uint32_t iter, step;
	uint32_t passed = 0, failed = 0;
	uint64_t sum_snap = 0, sum_rest = 0, sum_sim = 0;
	uint32_t max_snap = 0, max_rest = 0, max_sim = 0;
	uint64_t sum_lvl_dirty = 0, sum_hot_dirty = 0, sum_lua_dirty = 0;
	uint32_t max_lvl_dirty = 0, max_hot_dirty = 0, max_lua_dirty = 0;
	uint32_t last_acs_bytes = 0;
	dboolean last_hot_fc = false, last_lua_fc = false;
	rb_arena_stats_t lvl_st, hot_st, lua_st;

	if (depth < 1) depth = 1;
	if (depth > RB_MAX_TEST_DEPTH) depth = RB_MAX_TEST_DEPTH;

	for (iter = 0; iter < iters; iter++)
	{
		rb_world_hash_t pre_wh, run1_wh, run2_wh, post2_wh;
		rb_world_snap_stats_t sst;
		size_t pre_lvl_b = 0, pre_lua_b = 0;
		size_t p1_lvl_b = 0, p1_lua_b = 0;
		size_t p2_lvl_b = 0, p2_lua_b = 0;
		uint64_t pre_lvl_h, pre_lua_h, p1_lvl_h, p1_lua_h, p2_lvl_h, p2_lua_h;
		dboolean iter_ok = true;
		dboolean bot_cmd_mismatch = false;
		precise_t t_sim0;
		uint32_t sim1_us;

		// 1. Capture pre-snapshot world hash FIRST (P_SaveNetGame sets mobjnum + warms LUA_Sync)
		if (!RB_ComputeWorldHash(&pre_wh, true))
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u: must be in an active level.\n", log_tag, mode_name, iter);
			return false;
		}
		pre_lvl_h = RB_LevelArenaHashBytes(&pre_lvl_b);
		pre_lua_h = RB_LuaArenaHashBytes(&pre_lua_b);

		// 2. Snapshot #1 at tick T
		if (!RB_WorldSnapshotBeginMode(mode))
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u: RB_WorldSnapshotBeginMode failed!\n", log_tag, mode_name, iter);
			failed++;
			continue;
		}
		RB_WorldGetSnapStats(&sst);
		last_acs_bytes = sst.last_acs_bytes;
		sum_snap += sst.last_snap_us;
		if (sst.last_snap_us > max_snap) max_snap = sst.last_snap_us;

		// 3. Run 1: execute depth full gameplay ticks (C + C++ + bots + ACS + BLua)
		RB_SetSpeculative(true);
		t_sim0 = I_GetPreciseTime();
		for (step = 0; step < depth; step++)
			RB_StepOneSpeculativeTic(step, iter, false, saved_cmds[step], NULL, NULL);
		sim1_us = RB_PreciseToUs(I_GetPreciseTime() - t_sim0);
		RB_SetSpeculative(false);

		sum_sim += sim1_us;
		if (sim1_us > max_sim) max_sim = sim1_us;

		RB_ComputeWorldHash(&run1_wh, true);

		// 4. Restore #1 to tick T and verify raw arena bytes revert bit-for-bit BEFORE Run 2
		if (!RB_WorldSnapshotRestore())
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u: Restore #1 failed!\n", log_tag, mode_name, iter);
			failed++;
			continue;
		}
		RB_WorldGetSnapStats(&sst);
		sum_rest += sst.last_restore_us;
		sum_lvl_dirty += sst.last_lvl_dirty_pages;
		sum_hot_dirty += sst.last_hot_dirty_pages;
		sum_lua_dirty += sst.last_lua_dirty_pages;
		last_hot_fc = sst.hot_used_fullcopy;
		last_lua_fc = sst.lua_used_fullcopy;
		if (sst.last_restore_us > max_rest) max_rest = sst.last_restore_us;
		if (sst.last_lvl_dirty_pages > max_lvl_dirty) max_lvl_dirty = sst.last_lvl_dirty_pages;
		if (sst.last_hot_dirty_pages > max_hot_dirty) max_hot_dirty = sst.last_hot_dirty_pages;
		if (sst.last_lua_dirty_pages > max_lua_dirty) max_lua_dirty = sst.last_lua_dirty_pages;

		p1_lvl_h = RB_LevelArenaHashBytes(&p1_lvl_b);
		p1_lua_h = RB_LuaArenaHashBytes(&p1_lua_b);
		if (p1_lvl_h != pre_lvl_h || p1_lvl_b != pre_lvl_b)
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u LEVEL ARENA RESTORE MISMATCH: pre=%016llx(%lluB) post=%016llx(%lluB)\n",
				log_tag, mode_name, iter, (unsigned long long)pre_lvl_h, (unsigned long long)pre_lvl_b,
				(unsigned long long)p1_lvl_h, (unsigned long long)p1_lvl_b);
			iter_ok = false;
		}
		if (p1_lua_h != pre_lua_h || p1_lua_b != pre_lua_b)
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u LUA ARENA RESTORE MISMATCH: pre=%016llx(%lluB) post=%016llx(%lluB)\n",
				log_tag, mode_name, iter, (unsigned long long)pre_lua_h, (unsigned long long)pre_lua_b,
				(unsigned long long)p1_lua_h, (unsigned long long)p1_lua_b);
			iter_ok = false;
		}

		// 5. Snapshot #2 at bit-exact tick T, then Run 2: replay exact same depth ticks!
		if (!RB_WorldSnapshotBeginMode(mode))
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u: Snapshot #2 failed!\n", log_tag, mode_name, iter);
			failed++;
			continue;
		}
		RB_SetSpeculative(true);
		for (step = 0; step < depth; step++)
			RB_StepOneSpeculativeTic(step, iter, false, NULL, saved_cmds[step], &bot_cmd_mismatch);
		RB_SetSpeculative(false);

		RB_ComputeWorldHash(&run2_wh, true);

		// 6. Verify Run 2 matches Run 1 BIT-FOR-BIT across EVERY component!
		if (bot_cmd_mismatch)
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u BOT TICCMD MISMATCH between Run 1 and Run 2!\n", log_tag, mode_name, iter);
			iter_ok = false;
		}
		if (run2_wh.rng_hash != run1_wh.rng_hash
			|| run2_wh.players_hash != run1_wh.players_hash
			|| run2_wh.mobjs_hash != run1_wh.mobjs_hash
			|| run2_wh.save_hash != run1_wh.save_hash
			|| run2_wh.save_bytes != run1_wh.save_bytes
			|| run2_wh.combined_hash != run1_wh.combined_hash)
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u REPLAY DIVERGENCE at lt=%u/%u: rng=%d plr=%d mob=%d save=%d(%uB/%uB)\n",
				log_tag, mode_name, iter, run1_wh.leveltime, run2_wh.leveltime,
				run1_wh.rng_hash == run2_wh.rng_hash,
				run1_wh.players_hash == run2_wh.players_hash,
				run1_wh.mobjs_hash == run2_wh.mobjs_hash,
				run1_wh.save_hash == run2_wh.save_hash,
				run1_wh.save_bytes, run2_wh.save_bytes);
			iter_ok = false;
		}

		// 7. Restore #2 back to tick T and verify zone heap + arena bytes + full world hash
		if (!RB_WorldSnapshotRestore())
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u: Restore #2 failed!\n", log_tag, mode_name, iter);
			failed++;
			continue;
		}
		Z_CheckHeap(999);
		p2_lvl_h = RB_LevelArenaHashBytes(&p2_lvl_b);
		p2_lua_h = RB_LuaArenaHashBytes(&p2_lua_b);
		RB_ComputeWorldHash(&post2_wh, true);

		if (p2_lvl_h != pre_lvl_h || p2_lvl_b != pre_lvl_b || p2_lua_h != pre_lua_h || p2_lua_b != pre_lua_b)
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u FINAL ARENA RESTORE MISMATCH!\n", log_tag, mode_name, iter);
			iter_ok = false;
		}
		if (post2_wh.combined_hash != pre_wh.combined_hash || post2_wh.save_hash != pre_wh.save_hash)
		{
			CONS_Alert(CONS_ERROR, "[%s] mode=%s iter=%u FINAL WORLD HASH MISMATCH: rng=%d plr=%d mob=%d save=%d\n",
				log_tag, mode_name, iter,
				post2_wh.rng_hash == pre_wh.rng_hash,
				post2_wh.players_hash == pre_wh.players_hash,
				post2_wh.mobjs_hash == pre_wh.mobjs_hash,
				post2_wh.save_hash == pre_wh.save_hash);
			iter_ok = false;
		}

		if (iter_ok) passed++;
		else failed++;
	}

	RB_LevelGetArenaStats(&lvl_st);
	RB_HotGetArenaStats(&hot_st);
	RB_LuaGetArenaStats(&lua_st);

	CONS_Printf("[%s] mode=%s depth=%u pass=%u/%u fail=%u snap_us(avg=%u max=%u) restore_us(avg=%u max=%u) sim_us(avg=%u max=%u per_tic=%u) map_dirty(avg=%up/%uKB max=%up/%uKB) hot_dirty(avg=%up/%uKB %s) lua_dirty(avg=%up/%uKB %s) arenas(map=%uKB hot=%uKB lua=%uKB) acs=%uB\n",
		log_tag, mode_name, depth, passed, iters, failed,
		iters ? (uint32_t)(sum_snap / iters) : 0u, max_snap,
		iters ? (uint32_t)(sum_rest / iters) : 0u, max_rest,
		iters ? (uint32_t)(sum_sim / iters) : 0u, max_sim,
		(iters && depth) ? (uint32_t)(sum_sim / (iters * depth)) : 0u,
		iters ? (uint32_t)(sum_lvl_dirty / iters) : 0u,
		iters ? (uint32_t)((sum_lvl_dirty / iters) * 4u) : 0u,
		max_lvl_dirty, max_lvl_dirty * 4u,
		iters ? (uint32_t)(sum_hot_dirty / iters) : 0u,
		iters ? (uint32_t)((sum_hot_dirty / iters) * 4u) : 0u,
		last_hot_fc ? "FC" : "PF",
		iters ? (uint32_t)(sum_lua_dirty / iters) : 0u,
		iters ? (uint32_t)((sum_lua_dirty / iters) * 4u) : 0u,
		last_lua_fc ? "FC" : "PF",
		(uint32_t)(lvl_st.used_bytes / 1024u),
		(uint32_t)(hot_st.used_bytes / 1024u),
		(uint32_t)(lua_st.used_bytes / 1024u),
		last_acs_bytes);

	return (failed == 0);
}

static void Command_RBWorldTest_f(void)
{
	uint32_t depth = 8;
	uint32_t iters = 5;
	dboolean ok_pf, ok_fc;

	if (gamestate != GS_LEVEL)
	{
		CONS_Printf("rb_world_test: must be in an active level.\n");
		return;
	}
	RB_OnlineRestoreToConfirmed();
	if (rb_state.lua_prof.snapshot_armed)
		RB_CancelLuaProfile();

	if (COM_Argc() >= 2)
	{
		int d = atoi(COM_Argv(1));
		if (d >= 1 && d <= (int)RB_MAX_TEST_DEPTH)
			depth = (uint32_t)d;
	}
	if (COM_Argc() >= 3)
	{
		int n = atoi(COM_Argv(2));
		if (n >= 1 && n <= 50)
			iters = (uint32_t)n;
	}

	ok_pf = RB_RunWorldTestMode(RB_ARENA_MODE_PAGEFAULT, depth, iters, "RB_WORLD_TEST");
	ok_fc = RB_RunWorldTestMode(RB_ARENA_MODE_FULLCOPY, depth, iters, "RB_WORLD_TEST");

	CONS_Printf("[RB_WORLD_TEST_SUMMARY] result=%s pagefault=%s fullcopy=%s depth=%u iters=%u\n",
		(ok_pf && ok_fc) ? "PASS" : "FAIL",
		ok_pf ? "PASS" : "FAIL",
		ok_fc ? "PASS" : "FAIL",
		depth, iters);
}

// High-ping wild-packet rollback burst benchmark:
// Simulates erratic packet arrivals causing repeated rollbacks of depth [min_d..max_d]
// across N consecutive frames while the race genuinely advances forward.
static void Command_RBBurstBench_f(void)
{
	uint32_t frames = 50;
	uint32_t min_d = 6;
	uint32_t max_d = 14;
	dboolean client_sim = false;
	uint32_t f, step;
	uint32_t *frame_us;
	uint64_t sum_snap = 0, sum_rest = 0, sum_sim = 0, sum_total = 0;
	uint64_t sum_tics = 0, sum_lvl_kb = 0, sum_lua_kb = 0;
	uint32_t max_total = 0, max_lvl_kb = 0, max_lua_kb = 0;
	uint32_t prng = 0x51A7BEEFu;
	rb_arena_mode_t mode = (rb_arena_mode_t)cv_rb_arena_mode.value;
	uint32_t p50, p95, p99, avg_total, avg_per_tic, active_p = 0;
	int32_t pi;

	if (gamestate != GS_LEVEL)
	{
		CONS_Printf("rb_burst_bench: must be in an active level.\n");
		return;
	}
	RB_OnlineRestoreToConfirmed();
	if (rb_state.lua_prof.snapshot_armed)
		RB_CancelLuaProfile();

	if (COM_Argc() >= 2)
	{
		int v = atoi(COM_Argv(1));
		if (v >= 5 && v <= 200) frames = (uint32_t)v;
	}
	if (COM_Argc() >= 3)
	{
		int v = atoi(COM_Argv(2));
		if (v >= 1 && v <= (int)RB_MAX_TEST_DEPTH) min_d = (uint32_t)v;
	}
	if (COM_Argc() >= 4)
	{
		int v = atoi(COM_Argv(3));
		if (v >= (int)min_d && v <= (int)RB_MAX_TEST_DEPTH) max_d = (uint32_t)v;
	}
	if (COM_Argc() >= 5)
	{
		client_sim = (atoi(COM_Argv(4)) != 0);
	}

	for (pi = 0; pi < MAXPLAYERS; pi++)
		if (playeringame[pi]) active_p++;

	frame_us = (uint32_t *)calloc(frames, sizeof(uint32_t));
	if (!frame_us)
		return;

	for (f = 0; f < frames; f++)
	{
		rb_world_snap_stats_t sst;
		uint32_t d, sim_us, tot_us;
		precise_t t0, ts0;

		prng ^= prng << 13;
		prng ^= prng >> 17;
		prng ^= prng << 5;
		d = min_d + (prng % (max_d - min_d + 1u));

		t0 = I_GetPreciseTime();
		if (!RB_WorldSnapshotBeginMode(mode))
			break;

		// Run d speculative ticks (simulating arriving late packet burst + full replay)
		RB_SetSpeculative(true);
		ts0 = I_GetPreciseTime();
		for (step = 0; step < d; step++)
			RB_StepOneSpeculativeTic(step, f, client_sim, NULL, NULL, NULL);
		sim_us = RB_PreciseToUs(I_GetPreciseTime() - ts0);
		RB_SetSpeculative(false);

		RB_WorldSnapshotRestore();
		tot_us = RB_PreciseToUs(I_GetPreciseTime() - t0);

		RB_WorldGetSnapStats(&sst);
		frame_us[f] = tot_us;
		sum_snap += sst.last_snap_us;
		sum_rest += sst.last_restore_us;
		sum_sim += sim_us;
		sum_total += tot_us;
		sum_tics += d;
		sum_lvl_kb += sst.last_lvl_dirty_kb;
		sum_lua_kb += sst.last_lua_dirty_kb;
		if (tot_us > max_total) max_total = tot_us;
		if (sst.last_lvl_dirty_kb > max_lvl_kb) max_lvl_kb = sst.last_lvl_dirty_kb;
		if (sst.last_lua_dirty_kb > max_lua_kb) max_lua_kb = sst.last_lua_dirty_kb;

		// Advance confirmed base state by 1 real tick (with bot AI) so race traffic progresses genuinely
		RB_SetSpeculative(true);
		RB_StepOneSpeculativeTic(0, f + 999u, false, NULL, NULL, NULL);
		RB_SetSpeculative(false);
	}

	Z_CheckHeap(998);
	qsort(frame_us, frames, sizeof(uint32_t), RB_CmpU32);
	p50 = frame_us[frames / 2];
	p95 = frame_us[(frames * 95) / 100 >= frames ? (frames - 1) : ((frames * 95) / 100)];
	p99 = frame_us[(frames * 99) / 100 >= frames ? (frames - 1) : ((frames * 99) / 100)];
	avg_total = (uint32_t)(sum_total / frames);
	avg_per_tic = sum_tics ? (uint32_t)(sum_sim / sum_tics) : 0u;

	CONS_Printf("[RB_BURST_BENCH] role=%s players=%u mode=%s frames=%u depth=%u..%u(%u..%ums_rtt) snap_avg=%uus rest_avg=%uus replay_per_tic=%uus frame_us(avg=%u p50=%u p95=%u p99=%u max=%u) dirty_kb(lvl=%u/%u lua=%u/%u) budget8ms_max_tics=%u budget12ms_max_tics=%u\n",
		client_sim ? "client" : "host_with_bots",
		active_p,
		(mode == RB_ARENA_MODE_FULLCOPY) ? "FullCopy" : "PageFault",
		frames, min_d, max_d, (min_d * 1000u) / TICRATE, (max_d * 1000u) / TICRATE,
		(uint32_t)(sum_snap / frames),
		(uint32_t)(sum_rest / frames),
		avg_per_tic,
		avg_total, p50, p95, p99, max_total,
		(uint32_t)(sum_lvl_kb / frames), max_lvl_kb,
		(uint32_t)(sum_lua_kb / frames), max_lua_kb,
		avg_per_tic ? (8000u / avg_per_tic) : 20u,
		avg_per_tic ? (12000u / avg_per_tic) : 20u);

	free(frame_us);
}

static void Command_RBLuaTest_f(void)
{
	uint32_t iters = 10;
	dboolean ok_pf, ok_fc;

	if (!RB_LuaArenaActive())
	{
		CONS_Printf("rb_lua_test: Lua arena is not active.\n");
		return;
	}
	if (rb_state.lua_prof.snapshot_armed)
		RB_CancelLuaProfile();

	if (COM_Argc() >= 2)
	{
		int v = atoi(COM_Argv(1));
		if (v >= 1 && v <= 200)
			iters = (uint32_t)v;
	}

	ok_pf = RB_RunLuaTestMode(RB_ARENA_MODE_PAGEFAULT, iters);
	ok_fc = RB_RunLuaTestMode(RB_ARENA_MODE_FULLCOPY, iters);

	CONS_Printf("[RB_LUA_TEST_SUMMARY] result=%s pagefault=%s fullcopy=%s iters=%u\n",
		(ok_pf && ok_fc) ? "PASS" : "FAIL",
		ok_pf ? "PASS" : "FAIL",
		ok_fc ? "PASS" : "FAIL",
		iters);
}

static void Command_RBLuaProfile_f(void)
{
	uint32_t window_tics = 6;
	uint32_t samples = 10;

	if (!RB_LuaArenaActive() || gamestate != GS_LEVEL)
	{
		CONS_Printf("rb_lua_profile: must be in an active level with Lua arena enabled.\n");
		return;
	}

	if (COM_Argc() >= 2)
	{
		int v = atoi(COM_Argv(1));
		if (v >= 1 && v <= 35)
			window_tics = (uint32_t)v;
	}
	if (COM_Argc() >= 3)
	{
		int v = atoi(COM_Argv(2));
		if (v >= 1 && v <= 100)
			samples = (uint32_t)v;
	}

	RB_CancelLuaProfile();
	rb_state.lua_prof.window_tics = window_tics;
	rb_state.lua_prof.windows_total = samples;
	CONS_Printf("[RB_LUA_PROFILE] Started: measuring %u windows of %u live gameplay tics each...\n",
		samples, window_tics);
}

static void Command_RBHash_f(void)
{
	rb_world_hash_t wh;
	if (!RB_ComputeWorldHash(&wh, true))
	{
		CONS_Printf("rb_hash: must be in an active level.\n");
		return;
	}
	RB_PrintSnapshotReport("RB_HASH", &wh);
}

// Verify 0-bit determinism of Speculative-Head Swap (including active Lua GC on confirmed ticks!):
// Compares: (A) full replay T -> T+1 -> ... -> T+D -> T+D+1 against
//           (B) T -> T+D, SaveHead(T+D), Restore(T), confirmed T->T+1 (+ forced Lua GC!),
//               Snapshot(T+1), ApplyHead(T+D), step T+D -> T+D+1, then Restore(T+1) == confirmed T+1!
static void Command_RBHeadSwapTest_f(void)
{
	uint32_t depth = 6;
	uint32_t k;
	rb_world_hash_t ref_t1, ref_end, sw_t1, sw_end;
	dboolean ok_end, ok_t1;
	precise_t t0;
	uint32_t save_us = 0, apply_us = 0;

	if (gamestate != GS_LEVEL)
	{
		CONS_Printf("rb_headswap_test: must be in an active level.\n");
		return;
	}
	if (COM_Argc() >= 2)
	{
		int v = atoi(COM_Argv(1));
		if (v >= 2 && v <= 16)
			depth = (uint32_t)v;
	}

	// Snapshot baseline T so both Reference and HeadSwap start from identical state
	if (!RB_WorldSnapshotBeginMode(RB_ARENA_MODE_PAGEFAULT))
	{
		CONS_Alert(CONS_ERROR, "[RB_HEADSWAP_TEST] Baseline snapshot failed.\n");
		return;
	}

	// 1. Reference path: step T -> T+1 (record ref_t1), continue to T+D+1 (record ref_end), restore T
	RB_SetSpeculative(true);
	RB_StepOneSpeculativeTic(0, 777u, true, NULL, NULL, NULL);
	RB_SetSpeculative(false);
	RB_ComputeWorldHash(&ref_t1, false);
	for (k = 1; k <= depth; k++)
	{
		RB_SetSpeculative(true);
		RB_StepOneSpeculativeTic(k, 777u, true, NULL, NULL, NULL);
		RB_SetSpeculative(false);
	}
	RB_ComputeWorldHash(&ref_end, false);
	RB_WorldSnapshotRestore();

	// 2. Head-Swap path: snapshot T, run T -> T+D, SaveHead(T+D), Restore(T),
	//    run confirmed T -> T+1 WITH forced Lua GC, Snapshot(T+1), ApplyHead(T+D), step T+D -> T+D+1!
	if (!RB_WorldSnapshotBeginMode(RB_ARENA_MODE_PAGEFAULT))
	{
		CONS_Alert(CONS_ERROR, "[RB_HEADSWAP_TEST] Swap-phase snapshot T failed.\n");
		return;
	}
	for (k = 0; k < depth; k++)
	{
		RB_SetSpeculative(true);
		RB_StepOneSpeculativeTic(k, 777u, true, NULL, NULL, NULL);
		RB_SetSpeculative(false);
	}
	t0 = I_GetPreciseTime();
	if (!RB_WorldSaveHeadSnapshot())
	{
		RB_WorldSnapshotRestore();
		CONS_Alert(CONS_ERROR, "[RB_HEADSWAP_TEST] SaveHead failed.\n");
		return;
	}
	save_us = RB_PreciseToUs(I_GetPreciseTime() - t0);
	RB_WorldSnapshotRestore();

	// Simulate real confirmed tick T -> T+1 WITH active Lua GC!
	RB_SetSpeculative(false);
	RB_StepOneSpeculativeTic(0, 777u, true, NULL, NULL, NULL);
	if (gL)
		lua_gc(gL, LUA_GCCOLLECT, 0);

	if (!RB_WorldSnapshotBeginMode(RB_ARENA_MODE_PAGEFAULT))
	{
		RB_WorldDiscardHeadSnapshot();
		CONS_Alert(CONS_ERROR, "[RB_HEADSWAP_TEST] Snapshot T+1 failed.\n");
		return;
	}
	t0 = I_GetPreciseTime();
	if (!RB_WorldApplyHeadSnapshot())
	{
		RB_WorldSnapshotRestore();
		CONS_Alert(CONS_ERROR, "[RB_HEADSWAP_TEST] ApplyHead failed.\n");
		return;
	}
	apply_us = RB_PreciseToUs(I_GetPreciseTime() - t0);

	// Step ONLY the single new frontier tick T+D -> T+D+1
	RB_SetSpeculative(true);
	RB_StepOneSpeculativeTic(depth, 777u, true, NULL, NULL, NULL);
	RB_SetSpeculative(false);
	RB_ComputeWorldHash(&sw_end, false);

	// Verify restoring T+1 snapshot also reverts cleanly bit-for-bit to ref_t1!
	RB_WorldSnapshotRestore();
	RB_ComputeWorldHash(&sw_t1, false);

	ok_end = (sw_end.rng_hash == ref_end.rng_hash
		&& sw_end.players_hash == ref_end.players_hash
		&& sw_end.mobjs_hash == ref_end.mobjs_hash);
	ok_t1 = (sw_t1.rng_hash == ref_t1.rng_hash
		&& sw_t1.players_hash == ref_t1.players_hash
		&& sw_t1.mobjs_hash == ref_t1.mobjs_hash);

	CONS_Printf("[RB_HEADSWAP_TEST] result=%s depth=%u end_match=%u(rng=%u plr=%u mob=%u) t1_restore=%u save_us=%u apply_us=%u total_swap_us=%u memcpy_us_mb=%u\n",
		(ok_end && ok_t1) ? "PASS" : "FAIL",
		depth,
		ok_end ? 1u : 0u,
		(sw_end.rng_hash == ref_end.rng_hash) ? 1u : 0u,
		(sw_end.players_hash == ref_end.players_hash) ? 1u : 0u,
		(sw_end.mobjs_hash == ref_end.mobjs_hash) ? 1u : 0u,
		ok_t1 ? 1u : 0u,
		save_us, apply_us, save_us + apply_us,
		RB_ArenaMeasureMemcpyUsPerMB());
}

void RB_RegisterVars(void)
{
	CV_RegisterVar(&cv_rb_selftest);
	CV_RegisterVar(&cv_rb_arena_mode);
	COM_AddCommand("rb_hash", Command_RBHash_f);
	COM_AddCommand("rb_lua_test", Command_RBLuaTest_f);
	COM_AddCommand("rb_lua_profile", Command_RBLuaProfile_f);
	COM_AddCommand("rb_world_test", Command_RBWorldTest_f);
	COM_AddCommand("rb_burst_bench", Command_RBBurstBench_f);
	COM_AddCommand("rb_headswap_test", Command_RBHeadSwapTest_f);
	RB_OnlineRegisterVars();
}
