// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_rollback.c
/// \brief True-rollback verification harness, deterministic world hashing,
///        and per-tick CPU/memory profiling foundation.

#include "rb_rollback.h"

#include "d_clisrv.h"
#include "d_player.h"
#include "g_game.h"
#include "i_system.h"
#include "blua/lua.h"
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

#define RB_PERF_RING 256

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

typedef struct rb_state_s
{
	rb_perf_sample_t ring[RB_PERF_RING];
	uint32_t ring_count;
	uint32_t ring_pos;
	tic_t last_leveltime;
	uint32_t hashes_computed;
	uint32_t save_rng_mutations;
} rb_state_t;

static rb_state_t rb_state;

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

dboolean RB_ComputeWorldHash(rb_world_hash_t *out, dboolean include_savegame)
{
	uint32_t rng_before[PRNUMCLASS];
	uint64_t h_rng = RB_Fnv1aInit();
	uint64_t h_plr = RB_Fnv1aInit();
	uint64_t h_mob = RB_Fnv1aInit();
	uint64_t h_save = 0;
	uint64_t h_all = RB_Fnv1aInit();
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

	// 4. Optional full P_SaveNetGame serialization hash (covers World, PolyObjects, ACS, LUA_Sync)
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

		// Verify P_SaveNetGame did not perturb any gameplay RNG seed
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

	// 5. Live memory footprint (informs arena sizing in Steps 2-3)
	out->pu_level_kb = (uint32_t)(Z_TagUsage(PU_LEVEL) / 1024);
	out->pu_lua_kb = (uint32_t)(Z_TagUsage(PU_LUA) / 1024);
	out->lua_vm_kb = gL ? (uint32_t)lua_gc(gL, LUA_GCCOUNT, 0) : 0;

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

	CONS_Printf("[%s_MEM] players=%u mobjs=%u/%u pu_level=%uKB pu_lua=%uKB lua_vm=%uKB\n",
		tag, wh->active_players, wh->mobjs_synced, wh->mobjs_total,
		wh->pu_level_kb, wh->pu_lua_kb, wh->lua_vm_kb);

	CONS_Printf("[%s_PERF] tic_us(avg=%u p95=%u max=%u) plr=%u bot=%u thk=%u acs=%u lua(pre=%u thk=%u pst=%u mob=%u) budget8ms_tics=%u\n",
		tag, avg, p95, max_us, plr, bot, thk, acs, lpre, lthk, lpst, lmob,
		(avg > 0) ? (8000u / avg) : 20u);
}

void RB_ResetStats(void)
{
	memset(&rb_state, 0, sizeof(rb_state));
}

void RB_OnTickComplete(void)
{
	rb_perf_sample_t *s;

	if (gamestate != GS_LEVEL || leveltime == 0)
	{
		if (rb_state.last_leveltime != 0)
			RB_ResetStats();
		return;
	}

	if (leveltime < rb_state.last_leveltime)
		RB_ResetStats();
	rb_state.last_leveltime = leveltime;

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

	rb_state.ring_pos = (rb_state.ring_pos + 1) % RB_PERF_RING;
	if (rb_state.ring_count < RB_PERF_RING)
		rb_state.ring_count++;

	// Periodic offline world-state hash + profiling report when rb_selftest > 0
	if (cv_rb_selftest.value > 0 && !netgame && (leveltime % TICRATE) == 0)
	{
		rb_world_hash_t wh;
		if (RB_ComputeWorldHash(&wh, true))
			RB_PrintSnapshotReport("RB_SELFTEST", &wh);
	}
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

void RB_RegisterVars(void)
{
	CV_RegisterVar(&cv_rb_selftest);
	COM_AddCommand("rb_hash", Command_RBHash_f);
}
