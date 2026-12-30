// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_online.c
/// \brief Step 4 + Step 5: Single-restore-point online client true-rollback loop
///        with Pure BLua default, strictly monotonic 35 Hz display clock, 1:1
///        chase-camera lockstep, stabilized affine CPU governor, zero-delay
///        local audio deduplication, and render-only rival/item smoothing.

#include "rb_rollback.h"
#include "rb_arena.h"

#include "cl_predict.h"
#include "command.h"
#include "console.h"
#include "d_clisrv.h"
#include "d_player.h"
#include "doomstat.h"
#include "g_game.h"
#include "i_system.h"
#include "i_video.h"
#include "k_bot.h"
#include "k_kart.h"
#include "m_fixed.h"
#include "p_local.h"
#include "p_mobj.h"
#include "p_saveg.h"
#include "p_spec.h"
#include "p_tick.h"
#include "r_fps.h"
#include "r_main.h"
#include "r_sky.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static CV_PossibleValue_t rb_tail_mode_cons_t[] = {
	{0, "Pure"},
	{1, "Hybrid"},
	{0, NULL}
};
static CV_PossibleValue_t rb_budget_cons_t[] = {{2, "MIN"}, {20, "MAX"}, {0, NULL}};
static CV_PossibleValue_t rb_maxdepth_cons_t[] = {{0, "MIN"}, {20, "MAX"}, {0, NULL}};
static CV_PossibleValue_t rb_input_delay_cons_t[] = {
	{-1, "Auto"},
	{0,  "0"},
	{1,  "1"},
	{2,  "2"},
	{0,  NULL}
};
static CV_PossibleValue_t rb_debug_cons_t[] = {{0, "Off"}, {1, "On"}, {2, "Verbose"}, {0, NULL}};

consvar_t cv_rb_online = CVAR_INIT("rb_online", "On", 0, CV_OnOff, NULL);
consvar_t cv_rb_tail_mode = CVAR_INIT("rb_tail_mode", "Pure", 0, rb_tail_mode_cons_t, NULL);
consvar_t cv_rb_budget_ms = CVAR_INIT("rb_budget_ms", "8", 0, rb_budget_cons_t, NULL);
consvar_t cv_rb_max_depth = CVAR_INIT("rb_max_depth", "12", 0, rb_maxdepth_cons_t, NULL);
consvar_t cv_rb_input_delay = CVAR_INIT("rb_input_delay", "Auto", CV_SAVE, rb_input_delay_cons_t, NULL);
consvar_t cv_rb_smooth = CVAR_INIT("rb_smooth", "On", 0, CV_OnOff, NULL);
consvar_t cv_rb_debug = CVAR_INIT("rb_debug", "Off", CV_CALL, rb_debug_cons_t, RB_ProfOnDebugChange);

#define RB_ONLINE_STALL_TICS       20u                  // Pause speculation after ~570ms of 0 server packets
#define RB_ONLINE_LUA_GROWTH_LIMIT (8u * 1024u * 1024u) // Protect against LUA_HookHUD GC buildup on long stalls
#define RB_ONLINE_MAX_SMOOTH_DIST  (256 * FRACUNIT)
#define RB_ONLINE_SOUND_RADIUS     (1024 * FRACUNIT)
#define RB_ONLINE_MOBJ_RADIUS      (4096 * FRACUNIT)
#define RB_ONLINE_BURST_CUSHION    3u                   // Absorb jitter bursts above governed_cap without slipping disp_lt
#define RB_SND_DEDUP_SLOTS         128u
#define RB_MOBJ_SMOOTH_SLOTS       128u
#define RB_MOBJ_SMOOTH_HT_SIZE     256u
#define RB_MOBJ_SMOOTH_HT_MASK     (RB_MOBJ_SMOOTH_HT_SIZE - 1u)
#define RB_PRED_CMD_HIST_CAP       24u

typedef struct rb_snd_dedup_s
{
	uintptr_t origin_key;
	int32_t sfx_id;
	tic_t lt;
	dboolean active;
	dboolean confirmed_consumed;
} rb_snd_dedup_t;

typedef struct rb_mobj_smooth_s
{
	const mobj_t *mo;
	dboolean pre_valid;
	tic_t pre_lt;
	fixed_t pre_x;
	fixed_t pre_y;
	fixed_t pre_z;
	angle_t pre_angle;
	fixed_t err_x;
	fixed_t err_y;
	fixed_t err_z;
	int32_t err_angle;
} rb_mobj_smooth_t;

typedef struct rb_online_state_s
{
	dboolean speculating;
	dboolean driving_camera0;
	dboolean world_stalled;
	dboolean in_online_step;
	dboolean disp_lt_init;
	uint32_t spec_depth;            // Number of full-world speculative ticks currently ahead of T_conf
	uint32_t tail_depth;            // Remaining high-ping tail ticks handed to cl_predict.c (0 in Pure mode)
	uint32_t pending_q_depth;       // Latest total pending local queue depth Q
	tic_t confirmed_lt;             // leveltime of current confirmed restore point
	tic_t spec_lt;                  // leveltime of current speculative head
	tic_t disp_lt;                  // Strictly monotonic steady 35 Hz display target tick
	tic_t last_finalized_lt;        // leveltime of last rendered camera/world tick
	uint32_t slip_cooldown;         // Tics remaining before a 1-tick overload slip is allowed
	uint32_t catchup_streak;        // Consecutive ticks with headroom to step disp_lt +1 closer to live

	// Exact confirmed chase camera & local angle saved at T_conf so Path B steps camera[0] 1:1 with gameplay
	angle_t saved_localangle0;
	camera_t confirmed_cam0;
	dboolean confirmed_cam0_valid;
	size_t snap_lua_used_bytes;

	// Last confirmed remote inputs (held during speculative ticks for non-local players)
	ticcmd_t last_remote_cmds[MAXPLAYERS];
	dboolean remote_cmd_valid[MAXPLAYERS];
	uint32_t confirmed_this_frame;
	uint32_t ticks_without_confirm;

	// Dynamic CPU budget governor with affine cost model and smooth 1-step hysteresis
	uint32_t governed_cap;
	dboolean governor_init;
	uint32_t avg_first_tic_us;      // EMA of tick 0 (includes any dirty-page fault burst)
	uint32_t avg_next_tic_us;       // EMA of tick 1..N (true marginal cost per additional tick)
	uint32_t avg_overhead_us;       // EMA of snap_us + restore_us
	uint32_t last_frame_rb_us;
	uint32_t over_budget_streak;
	uint32_t under_budget_streak;

	// Visual reconciliation smoothing (local kart + camera rigid lockstep across remote-bump corrections)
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

	// Dynamic input-delay buffer (Auto default: 0 on clean low ping, 1 typical/jitter, 2 heavy ping/jitter)
	uint32_t active_input_delay;
	uint32_t ema_q_x16;
	uint32_t ema_jitter_x16;
	uint32_t prev_raw_q;
	uint32_t delay_samples;
	uint32_t delay_up_streak;
	uint32_t delay_down_streak;
	dboolean delay_init;

	// Speculative-Head Swap: exact predicted inputs per step so exact matches reuse live speculative head
	ticcmd_t pred_cmds[RB_PRED_CMD_HIST_CAP][MAXPLAYERS];
	uint32_t pred_ingame_mask[RB_PRED_CMD_HIST_CAP];
	uint32_t pred_cmd_count;
	dboolean head_swap_pending;
	uint32_t head_swap_matched_tics;
	uint32_t head_spec_depth;
	tic_t head_spec_lt;
	angle_t head_localangle0;
	camera_t head_cam0;
	uint32_t head_swap_save_us;
	uint32_t avg_head_swap_us;

	// Render-only visual smoothing for nearby rival karts and moving/synced items (O(1) pointer hash lookup)
	rb_mobj_smooth_t mobj_smooth[RB_MOBJ_SMOOTH_SLOTS];
	uint8_t mobj_smooth_ht[RB_MOBJ_SMOOTH_HT_SIZE]; // 1-based slot index into mobj_smooth[], 0 = empty
	uint32_t active_mobj_smooth_count;

	// Zero-delay speculative local audio deduplication rings (symmetrical starts + stops)
	rb_snd_dedup_t snd_dedup[RB_SND_DEDUP_SLOTS];
	uint32_t snd_dedup_pos;
	rb_snd_dedup_t snd_stop_dedup[RB_SND_DEDUP_SLOTS];
	uint32_t snd_stop_dedup_pos;
	tic_t max_spec_lt_seen;

	// Telemetry (including timeline monotonicity & camera-to-kart lockstep health)
	uint32_t total_rollbacks;
	uint32_t total_head_swaps;
	uint32_t total_inc_ticks;
	uint32_t total_spec_ticks;
	uint32_t total_budget_clamps;
	uint32_t total_deadline_breaks;
	uint32_t total_stall_pauses;
	uint32_t total_restore_fails;
	uint32_t total_reconciles;
	uint32_t total_mobj_reconciles;
	uint32_t total_snd_spec_played;
	uint32_t total_snd_deduped;
	uint32_t total_snd_stop_spec;
	uint32_t total_snd_stop_deduped;
	uint32_t total_snd_protected;
	uint32_t total_lt_back;         // Must stay 0: frames where displayed leveltime moved backward
	uint32_t total_lt_jump;         // Frames where displayed leveltime jumped > +1 tick in 1 frame
	uint32_t total_lt_hold;         // Frames where displayed leveltime held (0-tick slip)
	fixed_t min_cam_dist;
	fixed_t max_cam_dist;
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

dboolean RB_OnlineIsDrivingCamera0(void)
{
	return rb_on.driving_camera0;
}

dboolean RB_OnlineIsWorldStalled(void)
{
	return (rb_on.speculating && rb_on.world_stalled);
}

dboolean RB_OnlineGetActiveInputDelay(uint32_t *out_delay)
{
	if (out_delay)
		*out_delay = 0;

	if (!cv_rb_online.value || !cv_cl_movement.value)
		return false;
	if (!netgame || !client || server || demo.playback || dedicated)
		return false;
	if (gamestate != GS_LEVEL || r_splitscreen != 0)
		return false;
	if (!addedtogame || !playeringame[consoleplayer] || players[consoleplayer].spectator)
		return false;

	if (out_delay)
	{
		if (cv_rb_input_delay.value >= 0)
			*out_delay = (uint32_t)cv_rb_input_delay.value;
		else
			*out_delay = rb_on.active_input_delay;
	}
	return true;
}

// =========================================================================
// Zero-Delay Speculative Local Sound Deduplication
// =========================================================================

static dboolean RB_OnlineIsLocalOrNearbySoundOrigin(const void *origin_p)
{
	const mobj_t *local_mo;
	const mobj_t *mo;

	if (!playeringame[consoleplayer])
		return false;
	local_mo = players[consoleplayer].mo;
	if (!local_mo || P_MobjWasRemoved(local_mo))
		return false;

	if (origin_p == (const void *)local_mo)
		return true;

	// Global/HUD cues (e.g. item roulette, countdown, lap cue)
	if (origin_p == NULL)
		return true;

	// Only dereference origin_p as a mobj_t when it lives inside the hot arena
	// (sector->soundorg lives in g_level_arena and is a degenmobj_t, not a full mobj_t).
	if (!RB_HotArenaOwnsPtr(origin_p))
		return false;

	mo = (const mobj_t *)origin_p;
	if (mo->target == local_mo)
		return true;

	if (abs(mo->x - local_mo->x) <= RB_ONLINE_SOUND_RADIUS
		&& abs(mo->y - local_mo->y) <= RB_ONLINE_SOUND_RADIUS)
		return true;

	return false;
}

dboolean RB_OnlineFilterSound(const void *origin_p, int32_t sfx_id)
{
	uintptr_t key = (uintptr_t)origin_p;
	uint32_t i;

	if (RB_IsSpeculative())
	{
		dboolean is_new_frontier;

		// Offline rollback tests (rb_world_test / rb_burst_bench / rb_selftest) stay 100% silent
		if (!rb_on.in_online_step)
			return true;

		if (!RB_OnlineIsLocalOrNearbySoundOrigin(origin_p))
			return true;

		if (rb_on.max_spec_lt_seen > leveltime + 40u)
			rb_on.max_spec_lt_seen = 0;
		is_new_frontier = (leveltime > rb_on.max_spec_lt_seen);

		// Suppress replay echoes when re-simulating an already-visited tick (leveltime <= max_spec_lt_seen).
		// On a brand-new frontier tick (leveltime > max_spec_lt_seen), always allow new sound events
		// so back-to-back boosts/horns on consecutive ticks are never swallowed by the previous tick.
		if (!is_new_frontier)
		{
			for (i = 0; i < RB_SND_DEDUP_SLOTS; i++)
			{
				rb_snd_dedup_t *e = &rb_on.snd_dedup[i];
				if (!e->active)
					continue;
				if (e->lt + 40u < leveltime || leveltime + 40u < e->lt)
				{
					e->active = false;
					continue;
				}
				if (e->origin_key == key && e->sfx_id == sfx_id
					&& abs((int32_t)e->lt - (int32_t)leveltime) <= 1)
				{
					return true;
				}
			}
		}

		// Record first speculative play so subsequent replays and confirmed ticks don't double-fire it
		{
			rb_snd_dedup_t *slot = &rb_on.snd_dedup[rb_on.snd_dedup_pos];
			rb_on.snd_dedup_pos = (rb_on.snd_dedup_pos + 1u) % RB_SND_DEDUP_SLOTS;
			slot->origin_key = key;
			slot->sfx_id = sfx_id;
			slot->lt = leveltime;
			slot->active = true;
			slot->confirmed_consumed = false;
			rb_on.total_snd_spec_played++;
		}
		return false;
	}

	// Confirmed tick: mute any sound we already played zero-delay during speculation
	if (!dedicated && netgame && client && !server && rb_on.total_snd_spec_played > 0)
	{
		for (i = 0; i < RB_SND_DEDUP_SLOTS; i++)
		{
			rb_snd_dedup_t *e = &rb_on.snd_dedup[i];
			if (!e->active)
				continue;
			if (e->lt + 40u < leveltime || leveltime + 40u < e->lt)
			{
				e->active = false;
				continue;
			}
			if (!e->confirmed_consumed && e->origin_key == key && e->sfx_id == sfx_id
				&& abs((int32_t)e->lt - (int32_t)leveltime) <= 2)
			{
				e->confirmed_consumed = true;
				rb_on.total_snd_deduped++;
				return true;
			}
		}
	}

	return false;
}

dboolean RB_OnlineFilterStopSound(const void *origin_p, int32_t sfx_id)
{
	uintptr_t key = (uintptr_t)origin_p;
	uint32_t i;

	if (RB_IsSpeculative())
	{
		dboolean is_new_frontier;

		// Offline rollback tests stay completely silent / never touch live audio channels
		if (!rb_on.in_online_step)
			return true;

		if (origin_p != NULL && !RB_OnlineIsLocalOrNearbySoundOrigin(origin_p))
			return true;

		if (rb_on.max_spec_lt_seen > leveltime + 40u)
			rb_on.max_spec_lt_seen = 0;
		is_new_frontier = (leveltime > rb_on.max_spec_lt_seen);

		if (!is_new_frontier)
		{
			for (i = 0; i < RB_SND_DEDUP_SLOTS; i++)
			{
				rb_snd_dedup_t *e = &rb_on.snd_stop_dedup[i];
				if (!e->active)
					continue;
				if (e->lt + 40u < leveltime || leveltime + 40u < e->lt)
				{
					e->active = false;
					continue;
				}
				if (e->origin_key == key && e->sfx_id == sfx_id
					&& abs((int32_t)e->lt - (int32_t)leveltime) <= 1)
				{
					return true;
				}
			}
		}

		// Allow local/nearby stop to execute immediately (zero-delay drift/horn release & boost stacking)
		{
			rb_snd_dedup_t *slot = &rb_on.snd_stop_dedup[rb_on.snd_stop_dedup_pos];
			rb_on.snd_stop_dedup_pos = (rb_on.snd_stop_dedup_pos + 1u) % RB_SND_DEDUP_SLOTS;
			slot->origin_key = key;
			slot->sfx_id = sfx_id;
			slot->lt = leveltime;
			slot->active = true;
			slot->confirmed_consumed = false;
			rb_on.total_snd_stop_spec++;
		}
		return false;
	}

	// Confirmed tick: suppress duplicate stop that already executed speculatively (prevents 1-RTT
	// "stop-then-start" cutoffs on speed panels, sneakers, horn mods, and custom Lua abilities).
	if (!dedicated && netgame && client && !server && rb_on.total_snd_stop_spec > 0)
	{
		for (i = 0; i < RB_SND_DEDUP_SLOTS; i++)
		{
			rb_snd_dedup_t *e = &rb_on.snd_stop_dedup[i];
			if (!e->active)
				continue;
			if (e->lt + 40u < leveltime || leveltime + 40u < e->lt)
			{
				e->active = false;
				continue;
			}
			if (!e->confirmed_consumed && e->origin_key == key && e->sfx_id == sfx_id
				&& abs((int32_t)e->lt - (int32_t)leveltime) <= 2)
			{
				e->confirmed_consumed = true;
				rb_on.total_snd_stop_deduped++;
				return true;
			}
		}
	}

	return false;
}

dboolean RB_OnlineIsChannelProtected(tic_t started_lt, dboolean started_spec)
{
	if (!started_spec || dedicated || !netgame || !client || server || !cv_rb_online.value)
		return false;
	if (gamestate != GS_LEVEL)
		return false;
	// Guard against stale channels surviving a leveltime wrap/reset
	if (started_lt > leveltime + 60u)
		return false;

	if (RB_IsSpeculative())
	{
		// Past replay ticks must never kill or evict a channel started at a later tick
		if (started_lt > leveltime)
		{
			rb_on.total_snd_protected++;
			return true;
		}
		return false;
	}

	// Confirmed ticks run 1 RTT in the past: protect channels started at the same event (+-2 tics)
	// or at any later speculative tick (works identically at 120ms, 200ms, 300ms, and 400ms ping).
	if (started_lt + 2u >= leveltime)
	{
		rb_on.total_snd_protected++;
		return true;
	}
	return false;
}

// =========================================================================
// Render-Only Rival Kart & Nearby Item Visual Error Smoothing
// =========================================================================

static rb_mobj_smooth_t *RB_OnlineFindOrAllocMobjSlot(const mobj_t *mo)
{
	uint32_t i;
	rb_mobj_smooth_t *free_slot = NULL;

	for (i = 0; i < RB_MOBJ_SMOOTH_SLOTS; i++)
	{
		rb_mobj_smooth_t *s = &rb_on.mobj_smooth[i];
		if (s->mo == mo)
			return s;
		if (!free_slot && s->mo == NULL)
			free_slot = s;
	}
	if (!free_slot)
	{
		for (i = 0; i < RB_MOBJ_SMOOTH_SLOTS; i++)
		{
			rb_mobj_smooth_t *s = &rb_on.mobj_smooth[i];
			if (!s->pre_valid && s->err_x == 0 && s->err_y == 0
				&& s->err_z == 0 && s->err_angle == 0)
			{
				free_slot = s;
				break;
			}
		}
	}
	if (free_slot)
	{
		memset(free_slot, 0, sizeof(*free_slot));
		free_slot->mo = mo;
	}
	return free_slot;
}

static void RB_OnlineCaptureMobjSnapshot(void)
{
	const mobj_t *local_mo;
	thinker_t *th;
	uint32_t i;

	for (i = 0; i < RB_MOBJ_SMOOTH_SLOTS; i++)
		rb_on.mobj_smooth[i].pre_valid = false;

	if (!cv_rb_smooth.value || !playeringame[consoleplayer])
		return;
	local_mo = players[consoleplayer].mo;
	if (!local_mo || P_MobjWasRemoved(local_mo))
		return;

	// 1. Always track all active rival player karts first
	for (i = 0; i < MAXPLAYERS; i++)
	{
		const mobj_t *mo;
		rb_mobj_smooth_t *s;

		if ((int32_t)i == consoleplayer || !playeringame[i] || players[i].spectator)
			continue;
		mo = players[i].mo;
		if (!mo || P_MobjWasRemoved(mo))
			continue;

		s = RB_OnlineFindOrAllocMobjSlot(mo);
		if (s)
		{
			s->pre_valid = true;
			s->pre_lt = leveltime;
			s->pre_x = mo->x;
			s->pre_y = mo->y;
			s->pre_z = mo->z;
			s->pre_angle = mo->player ? mo->player->drawangle : mo->angle;
		}
	}

	// 2. Track nearby moving/owned synced objects (covers vanilla & custom BLua items/projectiles generally)
	for (th = thlist[THINK_MOBJ].next; th != &thlist[THINK_MOBJ]; th = th->next)
	{
		const mobj_t *mo;
		rb_mobj_smooth_t *s;

		if (th->function == (actionf_p1)P_RemoveThinkerDelayed)
			continue;
		mo = (const mobj_t *)th;
		if (mo == local_mo || mo->player != NULL || P_MobjWasRemoved(mo))
			continue;
		if (!MobjIsNetSynced((mobj_t *)th))
			continue;
		if (!(mo->flags & MF_MISSILE) && mo->momx == 0 && mo->momy == 0 && mo->momz == 0 && mo->target == NULL)
			continue;
		if (abs(mo->x - local_mo->x) > RB_ONLINE_MOBJ_RADIUS
			|| abs(mo->y - local_mo->y) > RB_ONLINE_MOBJ_RADIUS)
			continue;

		s = RB_OnlineFindOrAllocMobjSlot(mo);
		if (!s)
			break;
		s->pre_valid = true;
		s->pre_lt = leveltime;
		s->pre_x = mo->x;
		s->pre_y = mo->y;
		s->pre_z = mo->z;
		s->pre_angle = mo->angle;
	}
}

static inline uint32_t RB_OnlineHashMobjPtr(const mobj_t *mo)
{
	uintptr_t v = (uintptr_t)mo;
	return (uint32_t)((v >> 6u) ^ (v >> 14u)) & RB_MOBJ_SMOOTH_HT_MASK;
}

static void RB_OnlineRebuildMobjSmoothHash(void)
{
	uint32_t i;

	memset(rb_on.mobj_smooth_ht, 0, sizeof(rb_on.mobj_smooth_ht));
	if (rb_on.active_mobj_smooth_count == 0)
		return;

	for (i = 0; i < RB_MOBJ_SMOOTH_SLOTS; i++)
	{
		const rb_mobj_smooth_t *s = &rb_on.mobj_smooth[i];
		uint32_t h;
		if (!s->mo)
			continue;
		if (s->err_x == 0 && s->err_y == 0 && s->err_z == 0 && s->err_angle == 0)
			continue;
		h = RB_OnlineHashMobjPtr(s->mo);
		while (rb_on.mobj_smooth_ht[h] != 0)
			h = (h + 1u) & RB_MOBJ_SMOOTH_HT_MASK;
		rb_on.mobj_smooth_ht[h] = (uint8_t)(i + 1u);
	}
}

static void RB_OnlineReconcileMobjs(void)
{
	uint32_t i, active_cnt = 0;

	if (!cv_rb_smooth.value || rb_on.tail_depth > 0)
		return;

	for (i = 0; i < RB_MOBJ_SMOOTH_SLOTS; i++)
	{
		rb_mobj_smooth_t *s = &rb_on.mobj_smooth[i];
		const mobj_t *mo = s->mo;

		if (!mo)
			continue;

		if (!RB_HotArenaOwnsPtr(mo)
			|| mo->thinker.function == (actionf_p1)P_RemoveThinkerDelayed
			|| P_MobjWasRemoved(mo))
		{
			memset(s, 0, sizeof(*s));
			continue;
		}

		if (s->pre_valid && s->pre_lt == leveltime)
		{
			angle_t cur_ang = mo->player ? mo->player->drawangle : mo->angle;
			fixed_t dx = (s->pre_x + s->err_x) - mo->x;
			fixed_t dy = (s->pre_y + s->err_y) - mo->y;
			fixed_t dz = (s->pre_z + s->err_z) - mo->z;
			int32_t dang = (int32_t)((s->pre_angle + (angle_t)s->err_angle) - cur_ang);
			fixed_t dist = R_PointToDist2(dx, dy, 0, 0);

			s->pre_valid = false;
			if (dist > RB_ONLINE_MAX_SMOOTH_DIST || abs(dz) > RB_ONLINE_MAX_SMOOTH_DIST)
			{
				s->err_x = 0;
				s->err_y = 0;
				s->err_z = 0;
				s->err_angle = 0;
			}
			else if (dist > FRACUNIT / 2 || abs(dz) > FRACUNIT / 2 || abs(dang) > (int32_t)(ANG1 / 2))
			{
				s->err_x = dx;
				s->err_y = dy;
				s->err_z = dz;
				s->err_angle = dang;
				rb_on.total_mobj_reconciles++;
			}
		}

		if (s->err_x != 0 || s->err_y != 0 || s->err_z != 0 || s->err_angle != 0)
			active_cnt++;
		else if (!s->pre_valid)
			s->mo = NULL;
	}

	rb_on.active_mobj_smooth_count = active_cnt;
	RB_OnlineRebuildMobjSmoothHash();
}

// =========================================================================
// Exact Input Matching, Speculative-Head Swap, Restore & Reset
// =========================================================================

static uint8_t RB_OnlineComputeCmdLatency(const player_t *p, uint8_t raw_latency, tic_t lt)
{
	if (K_PlayerUsesBotMovement(p))
		return 0;
	return (uint8_t)min(((lt & TICCMD_LATENCYMASK) - raw_latency) & TICCMD_LATENCYMASK, MAXPREDICTTICS - 1);
}

static dboolean RB_OnlineCmdsEqual(const ticcmd_t *a, const ticcmd_t *b)
{
	return (a->forwardmove == b->forwardmove
		&& a->sidemove == b->sidemove
		&& a->turning == b->turning
		&& a->angle == b->angle
		&& a->throwdir == b->throwdir
		&& a->aiming == b->aiming
		&& a->buttons == b->buttons
		&& a->latency == b->latency
		&& a->flags == b->flags);
}

static uint32_t RB_OnlineBuildIngameMask(void)
{
	uint32_t mask = 0;
	int32_t i;
	for (i = 0; i < MAXPLAYERS && i < 32; i++)
	{
		if (playeringame[i])
			mask |= (1u << (uint32_t)i);
	}
	return mask;
}

static dboolean RB_OnlineFirstTicMatchesPred(const ticcmd_t *first_netcmds)
{
	int32_t i;
	uint32_t mask;

	if (!first_netcmds || rb_on.pred_cmd_count == 0)
		return false;

	mask = RB_OnlineBuildIngameMask();
	if (mask != rb_on.pred_ingame_mask[0])
		return false;

	for (i = 0; i < MAXPLAYERS; i++)
	{
		ticcmd_t c;
		if (!playeringame[i])
			continue;
		c = first_netcmds[i];
		c.latency = RB_OnlineComputeCmdLatency(&players[i], c.latency, rb_on.confirmed_lt);
		if (!RB_OnlineCmdsEqual(&c, &rb_on.pred_cmds[0][i]))
			return false;
	}
	return true;
}

void RB_OnlinePrepareConfirmedBatch(const void *first_netcmds_p, dboolean first_has_textcmd)
{
	const ticcmd_t *first_netcmds = (const ticcmd_t *)first_netcmds_p;

	rb_on.head_swap_pending = false;
	rb_on.head_swap_matched_tics = 0;
	rb_on.head_swap_save_us = 0;

	if (!rb_on.speculating)
		return;

	// Pre-check whether tick 0 matches our predicted inputs BEFORE paying any head-save cost.
	// When inputs mismatch (e.g. chaotic 31-player lobbies), zero time is spent saving the head!
	if (!first_has_textcmd && first_netcmds != NULL
		&& rb_on.spec_depth >= 2u
		&& rb_on.pred_cmd_count >= rb_on.spec_depth
		&& !rb_on.world_stalled
		&& RB_OnlineFirstTicMatchesPred(first_netcmds))
	{
		uint32_t est_save_us = (rb_on.spec_depth - 1u) * ((rb_on.avg_next_tic_us > 150u) ? rb_on.avg_next_tic_us : 400u);
		uint32_t est_swap_us = (rb_on.avg_head_swap_us > 0) ? rb_on.avg_head_swap_us : 1600u;

		if (est_save_us > est_swap_us)
		{
			precise_t t0 = I_GetPreciseTime();
			if (RB_WorldSaveHeadSnapshot())
			{
				rb_on.head_cam0 = camera[0];
				rb_on.head_localangle0 = localangle[0];
				rb_on.head_spec_lt = leveltime;
				rb_on.head_spec_depth = rb_on.spec_depth;
				rb_on.head_swap_pending = true;
				rb_on.head_swap_matched_tics = 0;
				rb_on.head_swap_save_us = RB_OnlinePreciseToUs(I_GetPreciseTime() - t0);
			}
		}
	}

	RB_OnlineRestoreToConfirmed();
}

void RB_OnlineRestoreToConfirmed(void)
{
	if (!rb_on.speculating)
		return;

	// Remember pre-rollback rendered local kart + rival/item positions at leveltime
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
		RB_OnlineCaptureMobjSnapshot();
	}
	else
	{
		rb_on.prev_disp_valid = false;
	}

	if (RB_WorldSnapshotActive())
	{
		rb_world_snap_stats_t sst;
		if (!RB_WorldSnapshotRestore())
		{
			// Explicit failure handling: never continue silently on partially restored state
			rb_on.total_restore_fails++;
			CONS_Alert(CONS_ERROR, "[RB_ONLINE] World snapshot restore failed at lt=%u; discarding speculative state.\n",
				leveltime);
			RB_WorldDiscardHeadSnapshot();
			rb_on.head_swap_pending = false;
			rb_on.head_swap_matched_tics = 0;
			rb_on.disp_lt_init = false;
			rb_on.world_stalled = false;
		}
		RB_WorldGetSnapStats(&sst);
		RB_ProfRecordSnapRestore(sst.last_snap_us, sst.last_restore_us);
		{
			uint32_t oh = sst.last_snap_us + sst.last_restore_us;
			if (rb_on.avg_overhead_us == 0)
				rb_on.avg_overhead_us = oh;
			else
				rb_on.avg_overhead_us = (rb_on.avg_overhead_us * 7u + oh) / 8u;
		}
	}

	// Restore exact confirmed camera[0] and localangle[0] so upcoming confirmed ticks step them natively
	localangle[0] = rb_on.saved_localangle0;
	if (rb_on.confirmed_cam0_valid)
		camera[0] = rb_on.confirmed_cam0;

	rb_on.speculating = false;
	rb_on.spec_depth = 0;
	rb_on.spec_lt = leveltime;
}

void RB_OnlineReset(void)
{
	RB_ProfOnMapReset("rb_reset");
	RB_WorldDiscardHeadSnapshot();
	if (rb_on.speculating)
		RB_OnlineRestoreToConfirmed();
	else if (RB_WorldSnapshotActive())
		RB_WorldSnapshotDiscard();

	memset(&rb_on, 0, sizeof(rb_on));
	CL_PredSetRollbackTail(0, false);
}

void RB_OnlineOnConfirmedTic(tic_t executed_tic, dboolean had_extradata)
{
	int32_t i;
	(void)executed_tic;

	if (!client || server || !netgame)
		return;

	rb_on.confirmed_this_frame++;
	rb_on.ticks_without_confirm = 0;

	if (rb_on.head_swap_pending)
	{
		uint32_t idx = rb_on.head_swap_matched_tics;
		dboolean matched = (!had_extradata && gamestate == GS_LEVEL && !levelloading && !paused
			&& idx < rb_on.pred_cmd_count
			&& RB_OnlineBuildIngameMask() == rb_on.pred_ingame_mask[idx]);

		if (matched)
		{
			for (i = 0; i < MAXPLAYERS; i++)
			{
				if (!playeringame[i])
					continue;
				if (!RB_OnlineCmdsEqual(&players[i].cmd, &rb_on.pred_cmds[idx][i]))
				{
					matched = false;
					break;
				}
			}
		}

		if (matched)
		{
			rb_on.head_swap_matched_tics++;
		}
		else
		{
			rb_on.head_swap_pending = false;
			rb_on.head_swap_matched_tics = 0;
			RB_WorldDiscardHeadSnapshot();
		}
	}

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

// =========================================================================
// Stabilized Affine CPU Budget Governor (1-Step Hysteresis, Zero Thrashing)
// =========================================================================

static void RB_OnlineUpdateGovernor(void)
{
	uint32_t budget_us = (uint32_t)cv_rb_budget_ms.value * 1000u;
	uint32_t max_d = (uint32_t)cv_rb_max_depth.value;
	uint32_t first_us, next_us, oh_us, first_cost, raw_cap;

	if (!rb_on.governor_init)
	{
		uint32_t base_tic = RB_GetAvgTicTimeUs();
		if (base_tic < 250u) base_tic = 600u;
		rb_on.avg_first_tic_us = base_tic + 300u;
		rb_on.avg_next_tic_us = base_tic;
		rb_on.avg_overhead_us = 400u;
		rb_on.governed_cap = max_d;
		rb_on.governor_init = true;
	}

	first_us = (rb_on.avg_first_tic_us > 150u) ? rb_on.avg_first_tic_us : 150u;
	next_us = (rb_on.avg_next_tic_us > 120u) ? rb_on.avg_next_tic_us : 120u;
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

	// Smooth 1-tick-at-a-time hysteresis so transient OS/encoder spikes never slam cap down 8->3
	if (raw_cap < rb_on.governed_cap)
	{
		rb_on.under_budget_streak = 0;
		rb_on.over_budget_streak++;
		if (rb_on.over_budget_streak >= 6u
			|| (rb_on.over_budget_streak >= 3u && rb_on.last_frame_rb_us > (budget_us * 7u) / 4u))
		{
			if (rb_on.governed_cap > raw_cap)
				rb_on.governed_cap--;
			rb_on.over_budget_streak = 0;
			rb_on.total_budget_clamps++;
		}
	}
	else if (raw_cap > rb_on.governed_cap)
	{
		uint32_t next_depth = rb_on.governed_cap + 1u;
		uint32_t est_next_us = first_cost + (next_depth > 1u ? (next_depth - 1u) * next_us : 0u);
		rb_on.over_budget_streak = 0;
		if (budget_us >= (est_next_us * 115u) / 100u)
		{
			rb_on.under_budget_streak++;
			if (rb_on.under_budget_streak >= 25u)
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

// =========================================================================
// Matched (T-1, T) View & Chase-Camera Lockstep Helpers
// =========================================================================

static void RB_OnlineSetupViewFrame(void)
{
	if (rendermode == render_none)
		return;
	if (!playeringame[consoleplayer] || !players[consoleplayer].mo
		|| P_MobjWasRemoved(players[consoleplayer].mo))
		return;

	{
		const dboolean skybox = (skyboxmo[0] && cv_skybox.value);
		if (skyVisiblePerPlayer[0] && skybox)
			R_SkyboxFrame(0);
		R_SetupFrame(0, skybox);
	}
}

static void RB_OnlineCaptureOldViewAndMobjs(void)
{
	// Capture the EXACT pre-final-tic state (desired_lt - 1) into BOTH pview_old[0] and mobj->old_x/y/z
	// so R_InterpolateView and R_InterpolateMobjState stay in 100% rigid offline-identical lockstep!
	RB_SetSpeculative(false);
	RB_OnlineSetupViewFrame();
	R_UpdateViewInterpolationSingle(0);
	R_UpdateMobjInterpolators();
	R_UpdateLevelInterpolators();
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

	{
		uint32_t ingame_mask = 0;
		for (i = 0; i < MAXPLAYERS; i++)
		{
			if (!playeringame[i])
				continue;
			if (i < 32)
				ingame_mask |= (1u << (uint32_t)i);
			if (i == consoleplayer)
			{
				players[i].cmd = *local_cmd;
				players[i].cmd.latency = RB_OnlineComputeCmdLatency(&players[i], local_cmd->latency, leveltime);
			}
			else if (rb_on.remote_cmd_valid[i])
			{
				players[i].cmd = rb_on.last_remote_cmds[i];
				if (step_idx > 0)
					players[i].cmd.buttons &= ~BT_ATTACK;
			}
			else
			{
				memset(&players[i].cmd, 0, sizeof(players[i].cmd));
			}
			if (step_idx < RB_PRED_CMD_HIST_CAP)
				rb_on.pred_cmds[step_idx][i] = players[i].cmd;
		}
		if (step_idx < RB_PRED_CMD_HIST_CAP)
		{
			rb_on.pred_ingame_mask[step_idx] = ingame_mask;
			rb_on.pred_cmd_count = step_idx + 1u;
		}
	}

	// Capture matched (T-1) baselines for camera + all mobjs + level interpolators right before the final tick
	if (is_final_render_tic)
		RB_OnlineCaptureOldViewAndMobjs();

	t0 = I_GetPreciseTime();
	rb_on.in_online_step = true;
	RB_SetSpeculative(true);
	P_Ticker(true);

	// Step Player 1's chase camera 1:1 with EVERY simulated tick so camera[0] NEVER lags or overshoots the kart!
	if (playeringame[consoleplayer] && players[consoleplayer].mo
		&& !P_MobjWasRemoved(players[consoleplayer].mo))
	{
		localangle[0] = players[consoleplayer].mo->angle;
		if (camera[0].chase)
			P_MoveChaseCamera(&players[consoleplayer], &camera[0], false);
	}

	RB_SetSpeculative(false);
	rb_on.in_online_step = false;
	if (leveltime > rb_on.max_spec_lt_seen)
		rb_on.max_spec_lt_seen = leveltime;
	dt_us = RB_OnlinePreciseToUs(I_GetPreciseTime() - t0);
	RB_ProfRecordSpecTic(dt_us);

	rb_on.total_spec_ticks++;
	if (step_idx == 0)
	{
		if (rb_on.avg_first_tic_us == 0)
			rb_on.avg_first_tic_us = dt_us;
		else
			rb_on.avg_first_tic_us = (rb_on.avg_first_tic_us * 7u + dt_us) / 8u;
		if (rb_on.governed_cap <= 1u && rb_on.avg_next_tic_us > rb_on.avg_first_tic_us)
			rb_on.avg_next_tic_us = (rb_on.avg_next_tic_us * 7u + dt_us) / 8u;
	}
	else
	{
		if (rb_on.avg_next_tic_us == 0)
			rb_on.avg_next_tic_us = dt_us;
		else
			rb_on.avg_next_tic_us = (rb_on.avg_next_tic_us * 7u + dt_us) / 8u;
	}
}

static void RB_OnlineReconcileAtCurrentTic(void)
{
	const mobj_t *mo;
	fixed_t dx, dy, dz, dist;
	int32_t dang;

	if (!rb_on.prev_disp_valid || leveltime != rb_on.prev_disp_lt)
		return;

	rb_on.prev_disp_valid = false;

	if (!cv_rb_smooth.value || rb_on.tail_depth > 0)
	{
		rb_on.smooth_err_x = 0;
		rb_on.smooth_err_y = 0;
		rb_on.smooth_err_z = 0;
		rb_on.smooth_err_angle = 0;
		return;
	}

	if (playeringame[consoleplayer] && players[consoleplayer].mo
		&& !P_MobjWasRemoved(players[consoleplayer].mo))
	{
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
		}
		else if (dist > FRACUNIT / 2 || abs(dz) > FRACUNIT / 2 || abs(dang) > (int32_t)(ANG1 / 2))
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

	RB_OnlineReconcileMobjs();
}

static void RB_OnlineFinalizeRenderView(void)
{
	const mobj_t *mo;

	if (!playeringame[consoleplayer] || !players[consoleplayer].mo
		|| P_MobjWasRemoved(players[consoleplayer].mo))
		return;

	mo = players[consoleplayer].mo;
	localangle[0] = mo->angle;
	RB_OnlineSetupViewFrame();

	// Track timeline continuity & camera-to-kart lockstep health
	if (rb_on.last_finalized_lt > 0)
	{
		if (leveltime < rb_on.last_finalized_lt)
			rb_on.total_lt_back++;
		else if (leveltime == rb_on.last_finalized_lt)
			rb_on.total_lt_hold++;
		else if (leveltime > rb_on.last_finalized_lt + 1u)
			rb_on.total_lt_jump++;
	}

	if (camera[0].chase)
	{
		fixed_t cd = R_PointToDist2(camera[0].x, camera[0].y, mo->x, mo->y);
		if (rb_on.min_cam_dist == 0 || cd < rb_on.min_cam_dist)
			rb_on.min_cam_dist = cd;
		if (cd > rb_on.max_cam_dist)
			rb_on.max_cam_dist = cd;
	}

	rb_on.last_finalized_lt = leveltime;
	rb_on.disp_lt = leveltime;
}

void RB_OnlineUpdateVisualSmoothing(fixed_t deltatics_fixed)
{
	double dt, decay, mobj_decay;
	uint32_t i, active_cnt = 0;

	if (!rb_on.speculating || rb_on.tail_depth > 0)
	{
		rb_on.smooth_err_x = 0;
		rb_on.smooth_err_y = 0;
		rb_on.smooth_err_z = 0;
		rb_on.smooth_err_angle = 0;
		if (rb_on.active_mobj_smooth_count > 0)
		{
			memset(rb_on.mobj_smooth, 0, sizeof(rb_on.mobj_smooth));
			memset(rb_on.mobj_smooth_ht, 0, sizeof(rb_on.mobj_smooth_ht));
			rb_on.active_mobj_smooth_count = 0;
		}
		return;
	}

	dt = (double)deltatics_fixed / (double)FRACUNIT;
	if (dt <= 0.0)
		return;
	if (dt > 4.0)
		dt = 4.0;

	if (rb_on.smooth_err_x != 0 || rb_on.smooth_err_y != 0
		|| rb_on.smooth_err_z != 0 || rb_on.smooth_err_angle != 0)
	{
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

	if (rb_on.active_mobj_smooth_count > 0)
	{
		uint32_t prev_active = rb_on.active_mobj_smooth_count;
		mobj_decay = pow(0.58, dt);
		for (i = 0; i < RB_MOBJ_SMOOTH_SLOTS; i++)
		{
			rb_mobj_smooth_t *s = &rb_on.mobj_smooth[i];
			if (!s->mo)
				continue;
			if (s->err_x == 0 && s->err_y == 0 && s->err_z == 0 && s->err_angle == 0)
				continue;

			s->err_x = (fixed_t)((double)s->err_x * mobj_decay);
			s->err_y = (fixed_t)((double)s->err_y * mobj_decay);
			s->err_z = (fixed_t)((double)s->err_z * mobj_decay);
			s->err_angle = (int32_t)((double)s->err_angle * mobj_decay);

			if (abs(s->err_x) < FRACUNIT / 4) s->err_x = 0;
			if (abs(s->err_y) < FRACUNIT / 4) s->err_y = 0;
			if (abs(s->err_z) < FRACUNIT / 4) s->err_z = 0;
			if (abs(s->err_angle) < (int32_t)(ANG1 / 4)) s->err_angle = 0;

			if (s->err_x != 0 || s->err_y != 0 || s->err_z != 0 || s->err_angle != 0)
				active_cnt++;
			else if (!s->pre_valid)
				s->mo = NULL;
		}
		rb_on.active_mobj_smooth_count = active_cnt;
		if (active_cnt != prev_active)
			RB_OnlineRebuildMobjSmoothHash();
	}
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

dboolean RB_OnlineGetSmoothMobjOffset(const void *mo_p, fixed_t *ox, fixed_t *oy, fixed_t *oz, int32_t *oang)
{
	const mobj_t *mo = (const mobj_t *)mo_p;
	uint32_t h;

	if (!mo || !rb_on.speculating || rb_on.tail_depth > 0 || !cv_rb_smooth.value)
		return false;

	// Local kart moves in 100% rigid lockstep with the smoothed Player 1 camera
	if (playeringame[consoleplayer] && mo == players[consoleplayer].mo)
	{
		if (rb_on.smooth_err_x == 0 && rb_on.smooth_err_y == 0
			&& rb_on.smooth_err_z == 0 && rb_on.smooth_err_angle == 0)
			return false;
		if (ox) *ox = rb_on.smooth_err_x;
		if (oy) *oy = rb_on.smooth_err_y;
		if (oz) *oz = rb_on.smooth_err_z;
		if (oang) *oang = rb_on.smooth_err_angle;
		return true;
	}

	if (rb_on.active_mobj_smooth_count == 0)
		return false;

	// O(1) open-addressed pointer hash lookup (scales cleanly to 240 / Unlimited FPS)
	h = RB_OnlineHashMobjPtr(mo);
	for (;;)
	{
		uint8_t idx = rb_on.mobj_smooth_ht[h];
		const rb_mobj_smooth_t *s;
		if (idx == 0)
			return false;
		s = &rb_on.mobj_smooth[idx - 1u];
		if (s->mo == mo)
		{
			if (s->err_x == 0 && s->err_y == 0 && s->err_z == 0 && s->err_angle == 0)
				return false;
			if (ox) *ox = s->err_x;
			if (oy) *oy = s->err_y;
			if (oz) *oz = s->err_z;
			if (oang) *oang = s->err_angle;
			return true;
		}
		h = (h + 1u) & RB_MOBJ_SMOOTH_HT_MASK;
	}
}

static void RB_OnlineUpdateInputDelay(uint32_t raw_q_len, uint32_t confirmed_now)
{
	uint32_t raw_delay;

	if (cv_rb_input_delay.value >= 0)
	{
		rb_on.active_input_delay = (uint32_t)cv_rb_input_delay.value;
		rb_on.delay_init = true;
		return;
	}

	// Auto dynamic input-delay buffer (0 on clean low ping, 1 typical/jitter, 2 heavy ping/jitter)
	if (confirmed_now > 0)
	{
		uint32_t q_x16 = raw_q_len << 4u;
		uint32_t diff_x16 = (uint32_t)abs((int32_t)raw_q_len - (int32_t)rb_on.prev_raw_q) << 4u;
		if (rb_on.delay_samples == 0)
		{
			rb_on.ema_q_x16 = q_x16;
			rb_on.ema_jitter_x16 = 0;
		}
		else
		{
			rb_on.ema_q_x16 = (rb_on.ema_q_x16 * 15u + q_x16) / 16u;
			rb_on.ema_jitter_x16 = (rb_on.ema_jitter_x16 * 15u + diff_x16) / 16u;
		}
		rb_on.prev_raw_q = raw_q_len;
		rb_on.delay_samples++;
	}

	if (rb_on.ema_q_x16 <= 36u && rb_on.ema_jitter_x16 <= 12u)
		raw_delay = 0;
	else if (rb_on.ema_q_x16 >= 128u || (rb_on.ema_q_x16 >= 88u && rb_on.ema_jitter_x16 >= 28u))
		raw_delay = 2u;
	else
		raw_delay = 1u;

	// Settle cleanly during race countdown / initial connection without bouncing mid-race
	if (!rb_on.delay_init)
	{
		if (rb_on.delay_samples >= 4u)
		{
			rb_on.active_input_delay = raw_delay;
			rb_on.delay_init = true;
			rb_on.delay_up_streak = 0;
			rb_on.delay_down_streak = 0;
		}
		return;
	}

	if (leveltime < starttime)
	{
		rb_on.active_input_delay = raw_delay;
		rb_on.delay_up_streak = 0;
		rb_on.delay_down_streak = 0;
		return;
	}

	// Strong mid-race hysteresis (~3.0s up, ~5.0s down) so muscle memory never shifts rapidly
	if (raw_delay > rb_on.active_input_delay)
	{
		rb_on.delay_down_streak = 0;
		rb_on.delay_up_streak++;
		if (rb_on.delay_up_streak >= 105u)
		{
			rb_on.active_input_delay++;
			rb_on.delay_up_streak = 0;
		}
	}
	else if (raw_delay < rb_on.active_input_delay)
	{
		rb_on.delay_up_streak = 0;
		rb_on.delay_down_streak++;
		if (rb_on.delay_down_streak >= 175u)
		{
			rb_on.active_input_delay--;
			rb_on.delay_down_streak = 0;
		}
	}
	else
	{
		rb_on.delay_up_streak = 0;
		rb_on.delay_down_streak = 0;
	}
}

void RB_OnlineGetProfSnapshot(rb_online_prof_snap_t *out)
{
	uint32_t cov;
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	out->enabled = (cv_rb_online.value != 0);
	out->mode_pure = (cv_rb_tail_mode.value == 0);
	out->active = rb_on.speculating;
	out->delay_auto = (cv_rb_input_delay.value < 0);
	out->conf_lt = rb_on.confirmed_lt;
	out->spec_lt = rb_on.spec_lt;
	out->q_depth = rb_on.pending_q_depth;
	out->input_delay = (cv_rb_input_delay.value >= 0) ? (uint32_t)cv_rb_input_delay.value : rb_on.active_input_delay;
	out->full_rb = rb_on.spec_depth;
	out->tail_depth = rb_on.tail_depth;
	cov = out->full_rb + out->tail_depth;
	out->eff_lag_tics = (out->q_depth > cov) ? (out->q_depth - cov) : 0u;
	out->cap = rb_on.governed_cap;
	out->max_depth = (uint32_t)cv_rb_max_depth.value;
	out->t0_us = rb_on.avg_first_tic_us;
	out->tn_us = rb_on.avg_next_tic_us;
	out->oh_us = rb_on.avg_overhead_us;
	out->sw_us = rb_on.avg_head_swap_us;
	out->last_us = rb_on.last_frame_rb_us;
	out->total_rb = rb_on.total_rollbacks;
	out->total_sw = rb_on.total_head_swaps;
	out->total_inc = rb_on.total_inc_ticks;
	out->total_spec_tics = rb_on.total_spec_ticks;
	out->total_clamps = rb_on.total_budget_clamps;
	out->total_breaks = rb_on.total_deadline_breaks;
	out->total_stalls = rb_on.total_stall_pauses;
	out->total_rfail = rb_on.total_restore_fails;
	out->snap_lua_used_bytes = rb_on.snap_lua_used_bytes;
}

static void RB_OnlinePrintStatus(const char *tag, dboolean to_console)
{
	rb_world_snap_stats_t sst;
	rb_arena_stats_t lst;
	uint32_t fps_x10 = RB_ProfGetLastFpsX10();
	uint32_t cov = rb_on.spec_depth + rb_on.tail_depth;
	uint32_t lag_t = (rb_on.pending_q_depth > cov) ? (rb_on.pending_q_depth - cov) : 0u;
	char buf[512];
	RB_WorldGetSnapStats(&sst);
	RB_LuaGetArenaStats(&lst);

	snprintf(buf, sizeof(buf), "[%s] mode=%s active=%u fps=%u.%u conf_lt=%u spec_lt=%u q=%u delay=%u(%s) full_rb=%u tail=%u lag_t=%u cap=%u/%d t0_us=%u tn_us=%u oh_us=%u sw_us=%u last_us=%u rb=%u sw=%u inc=%u spec_tics=%u clamps=%u breaks=%u stalls=%u rfail=%u lt(back=%u jump=%u hold=%u) cam_d=%d..%d rec=%u mrec=%u maxrec=%d snd(sp=%u dd=%u st=%u sdd=%u prot=%u) map_kb=%u(%s) hot_kb=%u(%s) lua_kb=%u(%s used=%uK live=%uK) mc=%u\n",
		tag,
		(cv_rb_tail_mode.value == 0) ? "Pure" : "Hybrid",
		rb_on.speculating ? 1u : 0u,
		fps_x10 / 10u, fps_x10 % 10u,
		rb_on.confirmed_lt,
		rb_on.spec_lt,
		rb_on.pending_q_depth,
		rb_on.active_input_delay,
		(cv_rb_input_delay.value < 0) ? "Auto" : "Man",
		rb_on.spec_depth,
		rb_on.tail_depth,
		lag_t,
		rb_on.governed_cap,
		cv_rb_max_depth.value,
		rb_on.avg_first_tic_us,
		rb_on.avg_next_tic_us,
		rb_on.avg_overhead_us,
		rb_on.avg_head_swap_us,
		rb_on.last_frame_rb_us,
		rb_on.total_rollbacks,
		rb_on.total_head_swaps,
		rb_on.total_inc_ticks,
		rb_on.total_spec_ticks,
		rb_on.total_budget_clamps,
		rb_on.total_deadline_breaks,
		rb_on.total_stall_pauses,
		rb_on.total_restore_fails,
		rb_on.total_lt_back,
		rb_on.total_lt_jump,
		rb_on.total_lt_hold,
		rb_on.min_cam_dist >> FRACBITS,
		rb_on.max_cam_dist >> FRACBITS,
		rb_on.total_reconciles,
		rb_on.total_mobj_reconciles,
		rb_on.max_reconcile_xy >> FRACBITS,
		rb_on.total_snd_spec_played,
		rb_on.total_snd_deduped,
		rb_on.total_snd_stop_spec,
		rb_on.total_snd_stop_deduped,
		rb_on.total_snd_protected,
		sst.last_lvl_dirty_kb, sst.lvl_used_fullcopy ? "FC" : "PF",
		sst.last_hot_dirty_kb, sst.hot_used_fullcopy ? "FC" : "PF",
		sst.last_lua_dirty_kb, sst.lua_used_fullcopy ? "FC" : "PF",
		(uint32_t)(lst.used_bytes / 1024u),
		(uint32_t)(lst.live_alloc_bytes / 1024u),
		RB_ArenaGetCachedMemcpyUsPerMB());

	if (to_console)
		CONS_Printf("%s", buf);
	else
		CON_LogMessage(buf);
}

void RB_OnlineAfterLocalTic(tic_t realtics)
{
	cl_pred_cmd_t pending[CLPRED_QUEUE_CAP];
	const dboolean pure_mode = (cv_rb_tail_mode.value == 0);
	uint32_t q_len, max_horizon, target_horizon, desired_full, k;
	uint32_t confirmed_now = rb_on.confirmed_this_frame;
	tic_t base_conf_lt, local_head_lt, desired_lt;
	precise_t t_frame0;

	rb_on.confirmed_this_frame = 0;
	if (realtics == 0)
		realtics = 1;
	if (rb_on.slip_cooldown > 0)
		rb_on.slip_cooldown = (rb_on.slip_cooldown > realtics) ? (rb_on.slip_cooldown - (uint32_t)realtics) : 0;

	if (!RB_OnlineCanRun())
	{
		if (rb_on.head_swap_pending)
		{
			rb_on.head_swap_pending = false;
			RB_WorldDiscardHeadSnapshot();
		}
		if (rb_on.speculating)
			RB_OnlineRestoreToConfirmed();
		if (rb_on.driving_camera0)
		{
			RB_OnlineSetupViewFrame();
			rb_on.driving_camera0 = false;
		}
		rb_on.disp_lt_init = false;
		rb_on.world_stalled = false;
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
				if (rb_on.driving_camera0)
				{
					RB_OnlineSetupViewFrame();
					rb_on.driving_camera0 = false;
				}
				rb_on.disp_lt_init = false;
				rb_on.world_stalled = false;
				rb_on.total_stall_pauses++;
				rb_on.tail_depth = 0;
				CL_PredSetRollbackTail(pure_mode ? CLPRED_QUEUE_CAP : 0, pure_mode);
				return;
			}
		}
		else if (rb_on.ticks_without_confirm > RB_ONLINE_STALL_TICS)
		{
			rb_on.driving_camera0 = false;
			rb_on.disp_lt_init = false;
			rb_on.world_stalled = false;
			CL_PredSetRollbackTail(pure_mode ? CLPRED_QUEUE_CAP : 0, pure_mode);
			return;
		}
	}

	q_len = CL_PredCopyPendingCmds(pending, CLPRED_QUEUE_CAP);
	RB_OnlineUpdateInputDelay(q_len, confirmed_now);
	{
		uint32_t eff_q = (q_len > rb_on.active_input_delay) ? (q_len - rb_on.active_input_delay) : 0u;
		max_horizon = (uint32_t)cv_cl_movement_maxtics.value;
		if (max_horizon > CLPRED_QUEUE_CAP)
			max_horizon = CLPRED_QUEUE_CAP;
		target_horizon = (eff_q < max_horizon) ? eff_q : max_horizon;
		rb_on.pending_q_depth = q_len;
	}

	RB_OnlineUpdateGovernor();

	if (rb_on.governed_cap == 0 || target_horizon == 0)
	{
		if (rb_on.head_swap_pending)
		{
			rb_on.head_swap_pending = false;
			RB_WorldDiscardHeadSnapshot();
		}
		if (rb_on.speculating)
			RB_OnlineRestoreToConfirmed();
		if (rb_on.driving_camera0)
		{
			RB_OnlineSetupViewFrame();
			rb_on.driving_camera0 = false;
		}
		rb_on.disp_lt_init = false;
		rb_on.world_stalled = false;
		rb_on.tail_depth = pure_mode ? 0 : target_horizon;
		rb_on.last_frame_rb_us = 0;
		CL_PredSetRollbackTail(pure_mode ? CLPRED_QUEUE_CAP : 0, pure_mode);
		if (cv_rb_debug.value >= 2 && (leveltime >= rb_on.last_debug_log_lt + TICRATE
			|| rb_on.last_debug_log_lt == 0 || leveltime < rb_on.last_debug_log_lt))
		{
			rb_on.confirmed_lt = leveltime;
			rb_on.spec_lt = leveltime;
			rb_on.last_debug_log_lt = leveltime;
			RB_OnlinePrintStatus("RB_ONLINE", false);
		}
		return;
	}

	t_frame0 = I_GetPreciseTime();

	// Compute the strictly monotonic 35 Hz display clock target (desired_lt):
	// Decoupled from server packet bursts so wild jitter NEVER freezes, teleports +4, or rewinds time!
	base_conf_lt = (rb_on.speculating && confirmed_now == 0) ? rb_on.confirmed_lt : leveltime;
	local_head_lt = base_conf_lt + target_horizon;

	if (!pure_mode)
	{
		// Hybrid mode: cover governed_cap ticks in full BLua and hand any remaining tail to cl_predict.c
		desired_full = (target_horizon < rb_on.governed_cap) ? target_horizon : rb_on.governed_cap;
		desired_lt = base_conf_lt + desired_full;
	}
	else
	{
		if (!rb_on.disp_lt_init || rb_on.disp_lt + RB_ONLINE_STALL_TICS < base_conf_lt)
		{
			uint32_t init_d = (target_horizon < rb_on.governed_cap) ? target_horizon : rb_on.governed_cap;
			if (init_d == 0) init_d = 1;
			rb_on.disp_lt = base_conf_lt + init_d;
			rb_on.disp_lt_init = true;
			rb_on.catchup_streak = 0;
			rb_on.slip_cooldown = 0;
			desired_lt = rb_on.disp_lt;
		}
		else
		{
			// Steady +realtics advance locked to local 35 Hz wall clock
			desired_lt = rb_on.disp_lt + realtics;
		}

		// Never exceed the pending local input queue
		if (desired_lt > local_head_lt)
			desired_lt = local_head_lt;

		// Never fall behind confirmed server time (if a giant burst pushed T_conf past disp_lt)
		if (desired_lt < base_conf_lt + 1u)
			desired_lt = base_conf_lt + 1u;

		desired_full = (uint32_t)(desired_lt - base_conf_lt);

		if (confirmed_now > 0)
		{
			// Path B gentle horizon regulation (NEVER goes backward: at most holds 1 tick during sustained overload!)
			uint32_t soft_cap = rb_on.governed_cap + RB_ONLINE_BURST_CUSHION;
			if (desired_full > soft_cap)
			{
				rb_on.catchup_streak = 0;
				if (desired_lt > rb_on.disp_lt
					&& (rb_on.slip_cooldown == 0 || desired_full > soft_cap + 4u))
				{
					// Slip by holding 1 tick (never rewinding!) so replay depth eases back into CPU budget
					desired_lt = rb_on.disp_lt;
					if (desired_lt < base_conf_lt + 1u)
						desired_lt = base_conf_lt + 1u;
					desired_full = (uint32_t)(desired_lt - base_conf_lt);
					rb_on.slip_cooldown = (desired_full > soft_cap + 4u) ? 4u : 18u;
				}
			}
			else if (desired_full < rb_on.governed_cap && desired_lt < local_head_lt)
			{
				// Gently recover 1 tick of latency every ~0.7s when CPU has steady headroom
				rb_on.catchup_streak++;
				if (rb_on.catchup_streak >= 25u)
				{
					desired_lt++;
					desired_full = (uint32_t)(desired_lt - base_conf_lt);
					rb_on.catchup_streak = 0;
				}
			}
			else
			{
				rb_on.catchup_streak = 0;
			}
		}
	}

	// PATH A: Zero-restore incremental +1 tick advance when no confirmed packets arrived this frame!
	// Stepping +1 tick on the already-live speculative world costs only 1 tick (~0.7ms),
	// so ALWAYS advance during jitter holds to eliminate freeze-then-burst lurches!
	if (rb_on.speculating && confirmed_now == 0)
	{
		if (desired_full > rb_on.spec_depth)
		{
			uint32_t budget_us = (uint32_t)cv_rb_budget_ms.value * 1000u;
			uint32_t deadline_us = (budget_us * 2u > 16000u) ? (budget_us * 2u) : 16000u;

			for (k = rb_on.spec_depth; k < desired_full; k++)
			{
				dboolean is_last = (k + 1u == desired_full)
					|| (k > rb_on.spec_depth && RB_OnlinePreciseToUs(I_GetPreciseTime() - t_frame0) >= deadline_us);
				RB_OnlineStepOneSpecTic(&pending[k].cmd, k, is_last);
				rb_on.spec_depth = k + 1u;
				rb_on.total_inc_ticks++;
				if (is_last && k + 1u < desired_full)
				{
					rb_on.total_deadline_breaks++;
					break;
				}
			}
			rb_on.spec_lt = leveltime;
			rb_on.tail_depth = pure_mode ? 0 : ((target_horizon > rb_on.spec_depth) ? (target_horizon - rb_on.spec_depth) : 0);
			if (rb_on.tail_depth == 0)
			{
				rb_on.world_stalled = (rb_on.spec_lt == rb_on.last_finalized_lt);
				rb_on.driving_camera0 = true;
				RB_OnlineFinalizeRenderView();
			}
			else
			{
				rb_on.driving_camera0 = false;
				rb_on.world_stalled = false;
			}
			rb_on.last_frame_rb_us = RB_OnlinePreciseToUs(I_GetPreciseTime() - t_frame0);
		}
		else
		{
			rb_on.tail_depth = pure_mode ? 0 : ((target_horizon > rb_on.spec_depth) ? (target_horizon - rb_on.spec_depth) : 0);
			rb_on.world_stalled = (rb_on.tail_depth == 0);
			rb_on.last_frame_rb_us = 0;
		}
		CL_PredSetRollbackTail(pure_mode ? CLPRED_QUEUE_CAP : rb_on.spec_depth,
			pure_mode || rb_on.spec_depth > 0);
	}
	else
	{
		// PATH B: Confirmed ticks ran (or first speculative frame) — take 1 fresh restore point at T_conf
		// and either jump straight back to the saved speculative head (when all confirmed inputs matched!)
		// or replay forward to desired_lt, stepping camera[0] 1:1 on every tick.
		uint32_t budget_us = (uint32_t)cv_rb_budget_ms.value * 1000u;
		uint32_t emergency_deadline_us = (budget_us * 3u > 24000u) ? (budget_us * 3u) : 24000u;
		uint32_t start_k = 0;
		uint32_t simulated = 0;
		dboolean used_head_swap = false;

		if (rb_on.speculating)
			RB_OnlineRestoreToConfirmed();

		rb_on.saved_localangle0 = localangle[0];
		rb_on.confirmed_cam0 = camera[0];
		rb_on.confirmed_cam0_valid = true;
		rb_on.confirmed_lt = leveltime;
		if (RB_LuaArenaActive())
		{
			rb_arena_stats_t lst;
			RB_LuaGetArenaStats(&lst);
			rb_on.snap_lua_used_bytes = lst.used_bytes;
		}

		if (!RB_WorldSnapshotBegin())
		{
			rb_on.head_swap_pending = false;
			RB_WorldDiscardHeadSnapshot();
			if (rb_on.driving_camera0)
			{
				RB_OnlineSetupViewFrame();
				rb_on.driving_camera0 = false;
			}
			rb_on.world_stalled = false;
			rb_on.tail_depth = pure_mode ? 0 : target_horizon;
			CL_PredSetRollbackTail(pure_mode ? CLPRED_QUEUE_CAP : 0, pure_mode);
			return;
		}

		rb_on.tail_depth = pure_mode ? 0 : ((target_horizon > desired_full) ? (target_horizon - desired_full) : 0);

		// Clean Speculative-Head Swap: if all confirmed ticks matched our predicted inputs verbatim
		// and at least 1 new frontier tick remains (so T-1 baselines capture cleanly), restore saved head!
		if (rb_on.head_swap_pending
			&& rb_on.head_swap_matched_tics > 0
			&& rb_on.head_swap_matched_tics == confirmed_now
			&& rb_on.head_spec_depth > rb_on.head_swap_matched_tics)
		{
			uint32_t m = rb_on.head_swap_matched_tics;
			uint32_t reuse_depth = rb_on.head_spec_depth - m;
			dboolean local_match = (reuse_depth < desired_full
				&& rb_on.head_spec_lt == leveltime + reuse_depth
				&& reuse_depth <= RB_PRED_CMD_HIST_CAP
				&& m + reuse_depth <= rb_on.pred_cmd_count);

			// Verify pending local queue [0..reuse_depth-1] matches the exact inputs baked into the saved head
			if (local_match)
			{
				uint32_t j;
				for (j = 0; j < reuse_depth; j++)
				{
					ticcmd_t expected = pending[j].cmd;
					expected.latency = RB_OnlineComputeCmdLatency(&players[consoleplayer], expected.latency, leveltime + j);
					if (!RB_OnlineCmdsEqual(&expected, &rb_on.pred_cmds[m + j][consoleplayer]))
					{
						local_match = false;
						break;
					}
				}
			}

			if (local_match)
			{
				precise_t t_ap0 = I_GetPreciseTime();
				if (RB_WorldApplyHeadSnapshot())
				{
					uint32_t apply_us = RB_OnlinePreciseToUs(I_GetPreciseTime() - t_ap0);
					uint32_t swap_total_us = rb_on.head_swap_save_us + apply_us;
					uint32_t j;

					RB_ProfRecordHeadSwap(rb_on.head_swap_save_us, apply_us);

					if (rb_on.avg_head_swap_us == 0)
						rb_on.avg_head_swap_us = swap_total_us;
					else
						rb_on.avg_head_swap_us = (rb_on.avg_head_swap_us * 7u + swap_total_us) / 8u;

					camera[0] = rb_on.head_cam0;
					localangle[0] = rb_on.head_localangle0;

					// Shift predicted command history down so subsequent matched ticks can Head Swap too
					for (j = 0; j < reuse_depth; j++)
					{
						memcpy(rb_on.pred_cmds[j], rb_on.pred_cmds[m + j], sizeof(rb_on.pred_cmds[j]));
						rb_on.pred_ingame_mask[j] = rb_on.pred_ingame_mask[m + j];
					}
					rb_on.pred_cmd_count = reuse_depth;
					rb_on.prev_disp_valid = false; // Zero misprediction -> zero visual reconciliation error

					start_k = reuse_depth;
					simulated = reuse_depth;
					used_head_swap = true;
					rb_on.total_head_swaps++;
				}
			}
		}

		rb_on.head_swap_pending = false;
		rb_on.head_swap_matched_tics = 0;
		if (!used_head_swap)
		{
			RB_WorldDiscardHeadSnapshot();
			rb_on.pred_cmd_count = 0;
			// Check if T_conf itself equals the previous displayed tick
			RB_OnlineReconcileAtCurrentTic();
		}

		for (k = start_k; k < desired_full; k++)
		{
			// Never cut Path B short before reaching at least rb_on.disp_lt (prevents backward time jumps!)
			dboolean past_floor = (!rb_on.disp_lt_init || (leveltime + 1u >= rb_on.disp_lt));
			dboolean emergency_stop = (k > start_k && past_floor
				&& RB_OnlinePreciseToUs(I_GetPreciseTime() - t_frame0) >= emergency_deadline_us);
			dboolean is_last = (k + 1u == desired_full) || emergency_stop;

			RB_OnlineStepOneSpecTic(&pending[k].cmd, k, is_last);
			simulated = k + 1u;

			// Exact same-tick reconciliation: compare pre-rollback pose at prev_disp_lt with new world at prev_disp_lt!
			if (rb_on.prev_disp_valid && leveltime == rb_on.prev_disp_lt)
				RB_OnlineReconcileAtCurrentTic();

			if (emergency_stop)
			{
				rb_on.total_deadline_breaks++;
				break;
			}
		}

		rb_on.speculating = (simulated > 0);
		rb_on.spec_depth = simulated;
		rb_on.spec_lt = leveltime;
		rb_on.tail_depth = pure_mode ? 0 : ((target_horizon > simulated) ? (target_horizon - simulated) : 0);
		rb_on.total_rollbacks++;
		rb_on.last_frame_rb_us = RB_OnlinePreciseToUs(I_GetPreciseTime() - t_frame0);

		if (rb_on.speculating)
		{
			if (rb_on.tail_depth == 0)
			{
				rb_on.world_stalled = (rb_on.spec_lt == rb_on.last_finalized_lt);
				rb_on.driving_camera0 = true;
				RB_OnlineFinalizeRenderView();
			}
			else
			{
				rb_on.driving_camera0 = false;
				rb_on.world_stalled = false;
			}
			CL_PredSetRollbackTail(pure_mode ? CLPRED_QUEUE_CAP : simulated, true);
		}
		else
		{
			RB_WorldSnapshotDiscard();
			if (rb_on.driving_camera0)
			{
				RB_OnlineSetupViewFrame();
				rb_on.driving_camera0 = false;
			}
			rb_on.world_stalled = false;
			CL_PredSetRollbackTail(pure_mode ? CLPRED_QUEUE_CAP : 0, pure_mode);
		}
	}

	if (cv_rb_debug.value >= 2 && (rb_on.confirmed_lt >= rb_on.last_debug_log_lt + TICRATE
		|| rb_on.last_debug_log_lt == 0 || rb_on.confirmed_lt < rb_on.last_debug_log_lt))
	{
		rb_on.last_debug_log_lt = rb_on.confirmed_lt;
		RB_OnlinePrintStatus("RB_ONLINE", false);
	}
}

static void Command_RBStatus_f(void)
{
	RB_OnlinePrintStatus("RB_STATUS", true);
	if (COM_Argc() >= 2)
	{
		CONS_Printf("(Tip: rb_status is a one-shot print. Use \"rb_debug 1\" for live HUD, \"rb_debug 2\" for HUD + log/BLua profiler, or \"rb_profile\" to dump now.)\n");
	}
}

void RB_OnlineRegisterVars(void)
{
	CV_RegisterVar(&cv_rb_online);
	CV_RegisterVar(&cv_rb_tail_mode);
	CV_RegisterVar(&cv_rb_budget_ms);
	CV_RegisterVar(&cv_rb_max_depth);
	CV_RegisterVar(&cv_rb_input_delay);
	CV_RegisterVar(&cv_rb_smooth);
	CV_RegisterVar(&cv_rb_debug);
	COM_AddCommand("rb_status", Command_RBStatus_f);
	RB_ProfRegisterVars();
}
