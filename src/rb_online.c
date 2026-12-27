// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_online.c
/// \brief Step 4 + Dynamic CPU Governor: Single-restore-point online client
///        true-rollback loop with packet-burst coalescing, incremental +1 tic
///        advancement, hysteresis CPU budget governor, LUA_HookHUD stall guard,
///        visual reconciliation smoothing, and seamless cl_predict.c tail handoff.

#include "rb_rollback.h"
#include "rb_arena.h"

#include "cl_predict.h"
#include "command.h"
#include "d_clisrv.h"
#include "d_player.h"
#include "doomstat.h"
#include "g_game.h"
#include "i_system.h"
#include "i_video.h"
#include "k_kart.h"
#include "m_fixed.h"
#include "p_local.h"
#include "p_mobj.h"
#include "p_spec.h"
#include "p_tick.h"
#include "r_fps.h"
#include "r_main.h"
#include "r_sky.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static CV_PossibleValue_t rb_budget_cons_t[] = {{2, "MIN"}, {20, "MAX"}, {0, NULL}};
static CV_PossibleValue_t rb_maxdepth_cons_t[] = {{0, "MIN"}, {20, "MAX"}, {0, NULL}};
static CV_PossibleValue_t rb_debug_cons_t[] = {{0, "Off"}, {1, "On"}, {2, "Verbose"}, {0, NULL}};

consvar_t cv_rb_online = CVAR_INIT("rb_online", "On", 0, CV_OnOff, NULL);
consvar_t cv_rb_budget_ms = CVAR_INIT("rb_budget_ms", "8", 0, rb_budget_cons_t, NULL);
consvar_t cv_rb_max_depth = CVAR_INIT("rb_max_depth", "12", 0, rb_maxdepth_cons_t, NULL);
consvar_t cv_rb_smooth = CVAR_INIT("rb_smooth", "On", 0, CV_OnOff, NULL);
consvar_t cv_rb_debug = CVAR_INIT("rb_debug", "Off", 0, rb_debug_cons_t, NULL);

#define RB_ONLINE_STALL_TICS       20u               // Pause speculation after ~570ms of 0 server packets
#define RB_ONLINE_LUA_GROWTH_LIMIT (8u * 1024u * 1024u) // Protect against LUA_HookHUD GC buildup on long stalls
#define RB_ONLINE_MAX_SMOOTH_DIST  (256 * FRACUNIT)

typedef struct rb_online_state_s
{
	dboolean speculating;
	uint32_t spec_depth;            // Number of full-world speculative ticks currently ahead of T_conf
	uint32_t tail_depth;            // Remaining high-ping tail ticks handed to cl_predict.c
	uint32_t pending_q_depth;       // Latest total pending local queue depth Q
	tic_t confirmed_lt;             // leveltime of current confirmed restore point
	tic_t spec_lt;                  // leveltime of current speculative head
	angle_t saved_localangle0;
	size_t snap_lua_used_bytes;

	// Last confirmed remote inputs (held during speculative ticks for non-local players)
	ticcmd_t last_remote_cmds[MAXPLAYERS];
	dboolean remote_cmd_valid[MAXPLAYERS];
	uint32_t confirmed_this_frame;
	uint32_t ticks_without_confirm;

	// Dynamic CPU budget governor with affine cost model (1st tick fault burst vs steady next ticks)
	uint32_t governed_cap;
	dboolean governor_init;
	uint32_t avg_first_tic_us;      // EMA of tick 0 (includes one-time dirty-page fault burst)
	uint32_t avg_next_tic_us;       // EMA of tick 1..N (true marginal cost per additional tick)
	uint32_t avg_overhead_us;       // EMA of snap_us + restore_us
	uint32_t last_frame_rb_us;
	uint32_t over_budget_streak;
	uint32_t under_budget_streak;

	// Visual reconciliation smoothing (decays small camera delta after a remote-bump misprediction)
	dboolean prev_disp_valid;
	tic_t prev_disp_lt;
	fixed_t prev_disp_x;
	fixed_t prev_disp_y;
	fixed_t prev_disp_z;
	angle_t prev_disp_angle;

	fixed_t smooth_err_x;
	fixed_t smooth_err_y;
	fixed_t smooth_err_z;
	int32_t smooth_err_angle;

	// Telemetry
	uint32_t total_rollbacks;
	uint32_t total_inc_ticks;
	uint32_t total_spec_ticks;
	uint32_t total_budget_clamps;
	uint32_t total_deadline_breaks;
	uint32_t total_stall_pauses;
	uint32_t total_reconciles;
	fixed_t max_reconcile_xy;
	tic_t last_debug_log_lt;
} rb_online_state_t;

static rb_online_state_t rb_on;

static uint32_t RB_OnlinePreciseToUs(precise_t ticks)
{
	uint64_t freq = I_GetPrecisePrecision();
	if (freq == 0)
		return 0;
	return (uint32_t)(((uint64_t)ticks * 1000000ULL) / freq);
}

static dboolean RB_OnlineCanRun(void)
{
	if (!cv_rb_online.value || !cv_cl_movement.value)
		return false;
	if (!netgame || !client || server || demo.playback || dedicated)
		return false;
	if (gamestate != GS_LEVEL || levelloading || leveltime < 2)
		return false;
	if (r_splitscreen != 0)
		return false;
	if (!addedtogame || !playeringame[consoleplayer])
		return false;
	if (!players[consoleplayer].mo || P_MobjWasRemoved(players[consoleplayer].mo)
		|| players[consoleplayer].spectator || players[consoleplayer].playerstate != PST_LIVE)
		return false;
	if (paused || P_AutoPause() || objectplacing)
		return false;
	return true;
}

dboolean RB_OnlineIsSpeculating(void)
{
	return rb_on.speculating;
}

dboolean RB_OnlineIsEnabled(void)
{
	return (cv_rb_online.value != 0);
}

void RB_OnlineRestoreToConfirmed(void)
{
	if (!rb_on.speculating)
		return;

	// Remember pre-rollback rendered kart position so a small misprediction can smooth cleanly
	if (playeringame[consoleplayer] && players[consoleplayer].mo
		&& !P_MobjWasRemoved(players[consoleplayer].mo))
	{
		const mobj_t *mo = players[consoleplayer].mo;
		rb_on.prev_disp_valid = true;
		rb_on.prev_disp_lt = leveltime;
		rb_on.prev_disp_x = mo->x;
		rb_on.prev_disp_y = mo->y;
		rb_on.prev_disp_z = mo->z;
		rb_on.prev_disp_angle = mo->angle;
	}
	else
	{
		rb_on.prev_disp_valid = false;
	}

	if (RB_WorldSnapshotActive())
	{
		rb_world_snap_stats_t sst;
		RB_WorldSnapshotRestore();
		RB_WorldGetSnapStats(&sst);
		{
			uint32_t oh = sst.last_snap_us + sst.last_restore_us;
			if (rb_on.avg_overhead_us == 0)
				rb_on.avg_overhead_us = oh;
			else
				rb_on.avg_overhead_us = (rb_on.avg_overhead_us * 7u + oh) / 8u;
		}
	}

	localangle[0] = rb_on.saved_localangle0;
	rb_on.speculating = false;
	rb_on.spec_depth = 0;
	rb_on.spec_lt = leveltime;
}

void RB_OnlineReset(void)
{
	if (rb_on.speculating)
		RB_OnlineRestoreToConfirmed();
	else if (RB_WorldSnapshotActive())
		RB_WorldSnapshotDiscard();

	memset(&rb_on, 0, sizeof(rb_on));
	CL_PredSetRollbackTail(0, false);
}

void RB_OnlineOnConfirmedTic(tic_t executed_tic)
{
	int32_t i;
	(void)executed_tic;

	if (!client || server || !netgame)
		return;

	rb_on.confirmed_this_frame++;
	rb_on.ticks_without_confirm = 0;

	// Record each remote player's latest confirmed input so speculative ticks hold their driving state
	for (i = 0; i < MAXPLAYERS; i++)
	{
		if (playeringame[i] && i != consoleplayer)
		{
			rb_on.last_remote_cmds[i] = players[i].cmd;
			rb_on.remote_cmd_valid[i] = true;
		}
		else
		{
			rb_on.remote_cmd_valid[i] = false;
		}
	}
}

static void RB_OnlineUpdateGovernor(void)
{
	uint32_t budget_us = (uint32_t)cv_rb_budget_ms.value * 1000u;
	uint32_t max_d = (uint32_t)cv_rb_max_depth.value;
	uint32_t first_us, next_us, oh_us, first_cost, raw_cap;

	if (!rb_on.governor_init)
	{
		uint32_t base_tic = RB_GetAvgTicTimeUs();
		if (base_tic < 250u) base_tic = 600u;
		rb_on.avg_first_tic_us = base_tic + 800u;
		rb_on.avg_next_tic_us = base_tic;
		rb_on.avg_overhead_us = 800u;
		rb_on.governed_cap = max_d;
		rb_on.governor_init = true;
	}

	first_us = (rb_on.avg_first_tic_us > 200u) ? rb_on.avg_first_tic_us : 200u;
	next_us = (rb_on.avg_next_tic_us > 150u) ? rb_on.avg_next_tic_us : 150u;
	oh_us = rb_on.avg_overhead_us;
	first_cost = oh_us + first_us;

	if (budget_us < first_cost)
	{
		raw_cap = 0;
	}
	else
	{
		raw_cap = 1u + (budget_us - first_cost) / next_us;
		if (raw_cap > max_d)
			raw_cap = max_d;
	}

	if (rb_on.governed_cap > max_d)
		rb_on.governed_cap = max_d;

	// Asymmetric hysteresis: step DOWN quickly to protect 60+ FPS, step UP smoothly once headroom is stable
	if (raw_cap < rb_on.governed_cap)
	{
		rb_on.under_budget_streak = 0;
		rb_on.over_budget_streak++;
		if (rb_on.over_budget_streak >= 2u || rb_on.last_frame_rb_us > (budget_us * 5u) / 4u)
		{
			rb_on.governed_cap = raw_cap;
			rb_on.over_budget_streak = 0;
			rb_on.total_budget_clamps++;
		}
	}
	else if (raw_cap > rb_on.governed_cap)
	{
		uint32_t next_depth = rb_on.governed_cap + 1u;
		uint32_t est_next_us = first_cost + (next_depth > 1u ? (next_depth - 1u) * next_us : 0u);
		rb_on.over_budget_streak = 0;
		// Require ~15% safety margin before stepping depth back up
		if (budget_us >= (est_next_us * 115u) / 100u)
		{
			rb_on.under_budget_streak++;
			if (rb_on.under_budget_streak >= 15u)
			{
				rb_on.governed_cap++;
				rb_on.under_budget_streak = 0;
			}
		}
		else
		{
			rb_on.under_budget_streak = 0;
		}
	}
	else
	{
		rb_on.over_budget_streak = 0;
		rb_on.under_budget_streak = 0;
	}
}

static void RB_OnlineStepOneSpecTic(const ticcmd_t *local_cmd, uint32_t step_idx, dboolean is_final_render_tic)
{
	int32_t i;
	dboolean reborn_any = false;
	precise_t t0;
	uint32_t dt_us;

	// Mirror G_Ticker's PST_REBORN pass so respawns during multi-tic replays behave identically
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
		if (i == consoleplayer)
		{
			players[i].cmd = *local_cmd;
			players[i].cmd.latency = 0;
		}
		else if (rb_on.remote_cmd_valid[i])
		{
			players[i].cmd = rb_on.last_remote_cmds[i];
			// Do not repeat one-shot item-fire presses on speculative ticks beyond the first
			if (step_idx > 0)
				players[i].cmd.buttons &= ~BT_ATTACK;
		}
		else
		{
			memset(&players[i].cmd, 0, sizeof(players[i].cmd));
		}
	}

	// On the final tick before rendering, capture old_x/oldview interpolation baselines
	if (is_final_render_tic)
	{
		RB_SetSpeculative(false);
		R_UpdateViewInterpolation();
		R_UpdateMobjInterpolators();
		R_UpdateLevelInterpolators();
	}

	t0 = I_GetPreciseTime();
	RB_SetSpeculative(true);
	P_Ticker(true);
	RB_SetSpeculative(false);
	dt_us = RB_OnlinePreciseToUs(I_GetPreciseTime() - t0);

	rb_on.total_spec_ticks++;
	if (step_idx == 0)
	{
		if (rb_on.avg_first_tic_us == 0)
			rb_on.avg_first_tic_us = dt_us;
		else
			rb_on.avg_first_tic_us = (rb_on.avg_first_tic_us * 7u + dt_us) / 8u;
	}
	else
	{
		if (rb_on.avg_next_tic_us == 0)
			rb_on.avg_next_tic_us = dt_us;
		else
			rb_on.avg_next_tic_us = (rb_on.avg_next_tic_us * 7u + dt_us) / 8u;
	}
}

static void RB_OnlineFinalizeRenderView(void)
{
	if (!playeringame[consoleplayer] || !players[consoleplayer].mo
		|| P_MobjWasRemoved(players[consoleplayer].mo))
		return;

	localangle[0] = players[consoleplayer].mo->angle;

	if (camera[0].chase)
		P_MoveChaseCamera(&players[consoleplayer], &camera[0], false);

	if (rendermode != render_none)
	{
		const dboolean skybox = (skyboxmo[0] && cv_skybox.value);
		if (skyVisiblePerPlayer[0] && skybox)
			R_SkyboxFrame(0);
		R_SetupFrame(0, skybox);
	}
}

static void RB_OnlineReconcileVisualOffset(void)
{
	const mobj_t *mo;
	fixed_t dx, dy, dz, dist;
	int32_t dang;

	if (!cv_rb_smooth.value || !rb_on.prev_disp_valid || rb_on.tail_depth > 0)
	{
		rb_on.smooth_err_x = 0;
		rb_on.smooth_err_y = 0;
		rb_on.smooth_err_z = 0;
		rb_on.smooth_err_angle = 0;
		return;
	}

	if (!playeringame[consoleplayer] || !players[consoleplayer].mo
		|| P_MobjWasRemoved(players[consoleplayer].mo))
		return;

	// Only reconcile when comparing the same (or adjacent) simulated leveltime
	if (leveltime != rb_on.prev_disp_lt)
		return;

	mo = players[consoleplayer].mo;
	dx = (rb_on.prev_disp_x + rb_on.smooth_err_x) - mo->x;
	dy = (rb_on.prev_disp_y + rb_on.smooth_err_y) - mo->y;
	dz = (rb_on.prev_disp_z + rb_on.smooth_err_z) - mo->z;
	dang = (int32_t)((rb_on.prev_disp_angle + (angle_t)rb_on.smooth_err_angle) - mo->angle);
	dist = R_PointToDist2(dx, dy, 0, 0);

	if (dist > RB_ONLINE_MAX_SMOOTH_DIST || abs(dz) > RB_ONLINE_MAX_SMOOTH_DIST)
	{
		rb_on.smooth_err_x = 0;
		rb_on.smooth_err_y = 0;
		rb_on.smooth_err_z = 0;
		rb_on.smooth_err_angle = 0;
		return;
	}

	if (dist > FRACUNIT / 2 || abs(dz) > FRACUNIT / 2 || abs(dang) > (int32_t)(ANG1 / 2))
	{
		rb_on.smooth_err_x = dx;
		rb_on.smooth_err_y = dy;
		rb_on.smooth_err_z = dz;
		rb_on.smooth_err_angle = dang;
		rb_on.total_reconciles++;
		if (dist > rb_on.max_reconcile_xy)
			rb_on.max_reconcile_xy = dist;
	}
}

void RB_OnlineUpdateVisualSmoothing(fixed_t deltatics_fixed)
{
	double dt, decay;

	if (!rb_on.speculating || rb_on.tail_depth > 0)
	{
		rb_on.smooth_err_x = 0;
		rb_on.smooth_err_y = 0;
		rb_on.smooth_err_z = 0;
		rb_on.smooth_err_angle = 0;
		return;
	}

	if (rb_on.smooth_err_x == 0 && rb_on.smooth_err_y == 0
		&& rb_on.smooth_err_z == 0 && rb_on.smooth_err_angle == 0)
		return;

	dt = (double)deltatics_fixed / (double)FRACUNIT;
	if (dt <= 0.0)
		return;
	if (dt > 4.0)
		dt = 4.0;

	// Smooth exponential blend (~75ms half-life) so small remote-bump corrections glide without snapping
	decay = pow(0.60, dt);
	rb_on.smooth_err_x = (fixed_t)((double)rb_on.smooth_err_x * decay);
	rb_on.smooth_err_y = (fixed_t)((double)rb_on.smooth_err_y * decay);
	rb_on.smooth_err_z = (fixed_t)((double)rb_on.smooth_err_z * decay);
	rb_on.smooth_err_angle = (int32_t)((double)rb_on.smooth_err_angle * decay);

	if (abs(rb_on.smooth_err_x) < FRACUNIT / 4) rb_on.smooth_err_x = 0;
	if (abs(rb_on.smooth_err_y) < FRACUNIT / 4) rb_on.smooth_err_y = 0;
	if (abs(rb_on.smooth_err_z) < FRACUNIT / 4) rb_on.smooth_err_z = 0;
	if (abs(rb_on.smooth_err_angle) < (int32_t)(ANG1 / 4)) rb_on.smooth_err_angle = 0;
}

void RB_OnlineGetSmoothViewOffset(uint8_t viewnum, fixed_t *ox, fixed_t *oy, fixed_t *oz, int32_t *oang)
{
	if (ox) *ox = 0;
	if (oy) *oy = 0;
	if (oz) *oz = 0;
	if (oang) *oang = 0;

	if (viewnum != 0 || !rb_on.speculating || rb_on.tail_depth > 0 || !cv_rb_smooth.value)
		return;

	if (ox) *ox = rb_on.smooth_err_x;
	if (oy) *oy = rb_on.smooth_err_y;
	if (oz) *oz = rb_on.smooth_err_z;
	if (oang) *oang = rb_on.smooth_err_angle;
}

static void RB_OnlinePrintStatus(const char *tag)
{
	rb_world_snap_stats_t sst;
	RB_WorldGetSnapStats(&sst);

	CONS_Printf("[%s] active=%u conf_lt=%u spec_lt=%u q=%u full_rb=%u tail=%u cap=%u/%d t0_us=%u tn_us=%u oh_us=%u last_us=%u rb=%u inc=%u spec_tics=%u clamps=%u breaks=%u stalls=%u rec=%u maxrec=%d lvl_kb=%u lua_kb=%u\n",
		tag,
		rb_on.speculating ? 1u : 0u,
		rb_on.confirmed_lt,
		rb_on.spec_lt,
		rb_on.pending_q_depth,
		rb_on.spec_depth,
		rb_on.tail_depth,
		rb_on.governed_cap,
		cv_rb_max_depth.value,
		rb_on.avg_first_tic_us,
		rb_on.avg_next_tic_us,
		rb_on.avg_overhead_us,
		rb_on.last_frame_rb_us,
		rb_on.total_rollbacks,
		rb_on.total_inc_ticks,
		rb_on.total_spec_ticks,
		rb_on.total_budget_clamps,
		rb_on.total_deadline_breaks,
		rb_on.total_stall_pauses,
		rb_on.total_reconciles,
		rb_on.max_reconcile_xy >> FRACBITS,
		sst.last_lvl_dirty_kb,
		sst.last_lua_dirty_kb);
}

void RB_OnlineAfterLocalTic(tic_t realtics)
{
	cl_pred_cmd_t pending[CLPRED_QUEUE_CAP];
	uint32_t q_len, max_horizon, target_horizon, desired_full, k;
	uint32_t confirmed_now = rb_on.confirmed_this_frame;
	precise_t t_frame0;

	rb_on.confirmed_this_frame = 0;

	if (!RB_OnlineCanRun())
	{
		if (rb_on.speculating)
			RB_OnlineRestoreToConfirmed();
		rb_on.tail_depth = 0;
		rb_on.pending_q_depth = 0;
		CL_PredSetRollbackTail(0, false);
		return;
	}

	// Track connection stalls & guard against LUA_HookHUD GC buildup while LUA_GCSTOP is active
	if (confirmed_now == 0)
	{
		rb_on.ticks_without_confirm += (uint32_t)realtics;
		if (rb_on.speculating && RB_LuaArenaActive())
		{
			rb_arena_stats_t lst;
			RB_LuaGetArenaStats(&lst);
			if (rb_on.ticks_without_confirm > RB_ONLINE_STALL_TICS
				|| (lst.used_bytes > rb_on.snap_lua_used_bytes + RB_ONLINE_LUA_GROWTH_LIMIT))
			{
				RB_OnlineRestoreToConfirmed();
				rb_on.total_stall_pauses++;
				rb_on.tail_depth = 0;
				CL_PredSetRollbackTail(0, false);
				return;
			}
		}
		else if (rb_on.ticks_without_confirm > RB_ONLINE_STALL_TICS)
		{
			CL_PredSetRollbackTail(0, false);
			return;
		}
	}

	q_len = CL_PredCopyPendingCmds(pending, CLPRED_QUEUE_CAP);
	max_horizon = (uint32_t)cv_cl_movement_maxtics.value;
	if (max_horizon > CLPRED_QUEUE_CAP)
		max_horizon = CLPRED_QUEUE_CAP;
	target_horizon = (q_len < max_horizon) ? q_len : max_horizon;
	rb_on.pending_q_depth = target_horizon;

	RB_OnlineUpdateGovernor();

	if (rb_on.governed_cap == 0 || target_horizon == 0)
	{
		if (rb_on.speculating)
			RB_OnlineRestoreToConfirmed();
		rb_on.tail_depth = target_horizon;
		rb_on.last_frame_rb_us = 0;
		CL_PredSetRollbackTail(0, false);
		return;
	}

	desired_full = (target_horizon < rb_on.governed_cap) ? target_horizon : rb_on.governed_cap;
	t_frame0 = I_GetPreciseTime();

	// PATH A: Zero-restore incremental +1 tick advance when no confirmed packets arrived this frame!
	if (rb_on.speculating && confirmed_now == 0)
	{
		if (desired_full > rb_on.spec_depth)
		{
			uint32_t budget_us = (uint32_t)cv_rb_budget_ms.value * 1000u;
			uint32_t deadline_us = (budget_us * 3u) / 2u;

			for (k = rb_on.spec_depth; k < desired_full; k++)
			{
				if (k > rb_on.spec_depth && RB_OnlinePreciseToUs(I_GetPreciseTime() - t_frame0) >= deadline_us)
				{
					rb_on.total_deadline_breaks++;
					break;
				}
				RB_OnlineStepOneSpecTic(&pending[k].cmd, k, (k + 1u == desired_full));
				rb_on.spec_depth = k + 1u;
				rb_on.total_inc_ticks++;
			}
			rb_on.spec_lt = leveltime;
			rb_on.tail_depth = (target_horizon > rb_on.spec_depth) ? (target_horizon - rb_on.spec_depth) : 0;
			if (rb_on.tail_depth == 0)
				RB_OnlineFinalizeRenderView();
			rb_on.last_frame_rb_us = RB_OnlinePreciseToUs(I_GetPreciseTime() - t_frame0);
		}
		else
		{
			rb_on.tail_depth = (target_horizon > rb_on.spec_depth) ? (target_horizon - rb_on.spec_depth) : 0;
			rb_on.last_frame_rb_us = 0;
		}
		CL_PredSetRollbackTail(rb_on.spec_depth, rb_on.spec_depth > 0);
	}
	else
	{
		// PATH B: Confirmed ticks ran (or first speculative frame) — take 1 fresh restore point at T_conf
		// and replay forward up to desired_full ticks (coalesced across any burst of confirmed packets!).
		uint32_t budget_us = (uint32_t)cv_rb_budget_ms.value * 1000u;
		uint32_t deadline_us = (budget_us * 3u) / 2u;
		uint32_t simulated = 0;

		if (rb_on.speculating)
			RB_OnlineRestoreToConfirmed();

		rb_on.saved_localangle0 = localangle[0];
		rb_on.confirmed_lt = leveltime;
		if (RB_LuaArenaActive())
		{
			rb_arena_stats_t lst;
			RB_LuaGetArenaStats(&lst);
			rb_on.snap_lua_used_bytes = lst.used_bytes;
		}

		if (!RB_WorldSnapshotBegin())
		{
			rb_on.tail_depth = target_horizon;
			CL_PredSetRollbackTail(0, false);
			return;
		}

		for (k = 0; k < desired_full; k++)
		{
			dboolean is_last = (k + 1u == desired_full);
			if (k > 0 && RB_OnlinePreciseToUs(I_GetPreciseTime() - t_frame0) >= deadline_us)
			{
				rb_on.total_deadline_breaks++;
				break;
			}
			RB_OnlineStepOneSpecTic(&pending[k].cmd, k, is_last);
			simulated = k + 1u;
		}

		rb_on.speculating = (simulated > 0);
		rb_on.spec_depth = simulated;
		rb_on.spec_lt = leveltime;
		rb_on.tail_depth = (target_horizon > simulated) ? (target_horizon - simulated) : 0;
		rb_on.total_rollbacks++;
		rb_on.last_frame_rb_us = RB_OnlinePreciseToUs(I_GetPreciseTime() - t_frame0);

		if (rb_on.speculating)
		{
			if (rb_on.tail_depth == 0)
			{
				RB_OnlineReconcileVisualOffset();
				RB_OnlineFinalizeRenderView();
			}
			CL_PredSetRollbackTail(simulated, true);
		}
		else
		{
			RB_WorldSnapshotDiscard();
			CL_PredSetRollbackTail(0, false);
		}
	}

	if (cv_rb_debug.value > 0 && (rb_on.confirmed_lt >= rb_on.last_debug_log_lt + TICRATE
		|| rb_on.last_debug_log_lt == 0 || rb_on.confirmed_lt < rb_on.last_debug_log_lt))
	{
		rb_on.last_debug_log_lt = rb_on.confirmed_lt;
		RB_OnlinePrintStatus("RB_ONLINE");
	}
}

static void Command_RBStatus_f(void)
{
	RB_OnlinePrintStatus("RB_STATUS");
}

void RB_OnlineRegisterVars(void)
{
	CV_RegisterVar(&cv_rb_online);
	CV_RegisterVar(&cv_rb_budget_ms);
	CV_RegisterVar(&cv_rb_max_depth);
	CV_RegisterVar(&cv_rb_smooth);
	CV_RegisterVar(&cv_rb_debug);
	COM_AddCommand("rb_status", Command_RBStatus_f);
}
