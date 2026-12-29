// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  cl_predict.c
/// \brief Client-side kart prediction, input numbering, and packet-loss recovery.
//
// Netcode file overview:
//   Main implementation of client-side prediction and input confirmation:
//     1. Console settings (CVars) for prediction, smoothing, soft kart bumping,
//        and the debug overlay.
//     2. Input delta compression so backup inputs add almost no bandwidth.
//     3. Server input queue: keeps numbered inputs in order, recovers dropped
//        packets, adjusts a small per-player jitter cushion, and stamps each
//        server tick with the exact input number it ran.
//     4. Local shadow kart: replays unconfirmed local inputs on an isolated copy
//        of your kart using BlanKart's real movement, collision, damage, and
//        bounce rules without touching other players, Lua, or random seeds,
//        then smoothly blends away any small mismatch when the server confirms.
//     5. Sound filter and client-only 3D effect pool: plays predicted audio and
//        sparks/flashes right away and mutes/hides late server duplicates.
//     6. Visual alignment: keeps your kart, camera, attached effects, held
//        items, forward throw previews, backward rear-easing drops, nearby
//        moving items, and nearby rival karts synced smoothly on screen.

#include "cl_predict.h"
#include "rb_rollback.h"
#include "doomstat.h"
#include "d_net.h"
#include "d_netcmd.h"
#include "i_net.h"
#include "g_game.h"
#include "p_tick.h"
#include "p_local.h"
#include "p_mobj.h"
#include "p_slopes.h"
#include "k_kart.h"
#include "k_collide.h"
#include "k_battle.h"
#include "k_hud.h"
#include "k_bot.h"
#include "lua_hook.h" // Netcode: Check for Lua CameraThinker hooks before driving Player 1's chase camera
#include "m_random.h"
#include "r_main.h"
#include "r_fps.h"
#include "r_state.h"
#include "r_things.h"
#include "w_wad.h"
#include "z_zone.h"
#include "v_video.h"
#include "i_video.h"
#include "i_time.h"
#include "s_sound.h"
#include "console.h"
#include "byteptr.h"

#ifdef HWRENDER
#include "hardware/hw_main.h"
#endif

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// Netcode: Global flag: true ONLY while the shadow kart is simulating ahead of the server
dboolean cl_pred_active_flag = false;

// =========================================================================
// Netcode: Console settings (CVars) for tuning prediction & netcode features
// =========================================================================

static CV_PossibleValue_t cl_movement_maxtics_cons_t[] = {{0, "MIN"}, {24, "MAX"}, {0, NULL}};
static CV_PossibleValue_t cl_movement_smoothrate_cons_t[] = {{1, "MIN"}, {100, "MAX"}, {0, NULL}};
static CV_PossibleValue_t cl_netrepeatinput_cons_t[] = {{0, "MIN"}, {CLPRED_MAX_REPEAT, "MAX"}, {0, NULL}};
static CV_PossibleValue_t cl_movement_debug_cons_t[] = {{0, "MIN"}, {2, "MAX"}, {0, NULL}};
static CV_PossibleValue_t cl_movement_selftest_cons_t[] = {{0, "MIN"}, {12, "MAX"}, {0, NULL}};
static CV_PossibleValue_t cl_newcollision_hardness_cons_t[] = {{0, "MIN"}, {800, "MAX"}, {0, NULL}};

consvar_t cv_cl_movement = CVAR_INIT("cl_movement", "On", CV_SAVE, CV_OnOff, NULL); // Turn client-side kart prediction On/Off
consvar_t cv_cl_movement_maxtics = CVAR_INIT("cl_movement_maxtics", "20", CV_SAVE, cl_movement_maxtics_cons_t, NULL); // Max game tics to predict ahead (20 tics ~= 570 ms)
consvar_t cv_cl_movement_smooth = CVAR_INIT("cl_movement_smooth", "On", CV_SAVE, CV_OnOff, NULL); // Smoothly blend away server corrections instead of snapping
consvar_t cv_cl_movement_smoothrate = CVAR_INIT("cl_movement_smoothrate", "35", CV_SAVE, cl_movement_smoothrate_cons_t, NULL); // How fast visual correction error fades out
consvar_t cv_cl_netrepeatinput = CVAR_INIT("cl_netrepeatinput", "2", CV_SAVE, cl_netrepeatinput_cons_t, NULL); // Extra recent backup inputs packed in each packet for packet loss
consvar_t cv_cl_movement_debug = CVAR_INIT("cl_movement_debug", "0", 0, cl_movement_debug_cons_t, NULL); // Show on-screen prediction stats (1 = HUD, 2 = HUD + console log)
consvar_t cv_cl_movement_selftest = CVAR_INIT("cl_movement_selftest", "0", 0, cl_movement_selftest_cons_t, NULL); // Offline accuracy test comparing shadow physics vs real physics
consvar_t cv_cl_newcollision = CVAR_INIT("cl_newcollision", "On", CV_NETVAR, CV_OnOff, NULL); // Server setting: softer side-by-side kart push instead of harsh bumps
consvar_t cv_cl_newcollision_hardness = CVAR_INIT("cl_newcollision_hardness", "400", CV_NETVAR, cl_newcollision_hardness_cons_t, NULL); // Server setting: tunes cl_newcollision push strength (0 = ghost, 100 = soft, 400 = default classic feel, 800 = max)
consvar_t cv_cl_movement_extrapitems = CVAR_INIT("cl_movement_extrapitems", "On", CV_SAVE, CV_OnOff, NULL); // Visually push nearby moving items ahead to match our kart
consvar_t cv_cl_movement_extrapplayers = CVAR_INIT("cl_movement_extrapplayers", "On", CV_SAVE, CV_OnOff, NULL); // Visually push nearby rival karts ahead to match our kart
static dboolean cl_pred_stepping_cam0 = false;

// =========================================================================
// Netcode: Sequence number helpers (every input gets a unique rising number; 0 = none)
// =========================================================================

static inline uint32_t SeqNext(uint32_t seq)
{
	seq++;
	if (seq == 0)
		seq = 1;
	return seq;
}

static inline uint32_t SeqPrev(uint32_t seq, uint32_t steps)
{
	uint32_t i;
	for (i = 0; i < steps; i++)
		seq = (seq <= 1) ? UINT32_MAX : (seq - 1);
	return seq;
}

// Returns true if sequence number a is strictly newer than b (wrap-safe).
static inline dboolean SeqAfter(uint32_t a, uint32_t b)
{
	if (a == 0)
		return false;
	if (b == 0)
		return true;
	return (int32_t)(a - b) > 0;
}

static inline dboolean SeqAtLeast(uint32_t a, uint32_t b)
{
	return (a != 0 && (a == b || SeqAfter(a, b)));
}

// =========================================================================
// Netcode: Lossless input compression (only sends fields that changed from the previous tic)
// =========================================================================

#define TCMD_MASK_FORWARD  0x01u
#define TCMD_MASK_TURNING  0x02u
#define TCMD_MASK_ANGLE    0x04u
#define TCMD_MASK_BUTTONS  0x08u
#define TCMD_MASK_LATENCY  0x10u
#define TCMD_MASK_FLAGS    0x20u
#define TCMD_MASK_SIDEMOVE 0x40u
#define TCMD_MASK_EXT      0x80u

#define TCMD_EXT_THROWDIR  0x01u
#define TCMD_EXT_AIMING    0x02u

// Netcode: Pack one player input relative to a reference input so unchanged buttons take 0 extra bytes
uint8_t *CL_EncodeTiccmdDelta(const ticcmd_t *cmd, const ticcmd_t *base, uint8_t *out, const uint8_t *end)
{
	static const ticcmd_t zero_cmd = {0};
	const ticcmd_t *ref = base ? base : &zero_cmd;
	uint8_t mask = 0;
	uint8_t ext = 0;
	size_t need = 1;

	if (!cmd || !out || !end || out >= end)
		return NULL;

	if (cmd->forwardmove != ref->forwardmove) { mask |= TCMD_MASK_FORWARD;  need += 1; }
	if (cmd->turning     != ref->turning)     { mask |= TCMD_MASK_TURNING;  need += 2; }
	if (cmd->angle       != ref->angle)       { mask |= TCMD_MASK_ANGLE;    need += 2; }
	if (cmd->buttons     != ref->buttons)     { mask |= TCMD_MASK_BUTTONS;  need += 2; }
	if (cmd->latency     != ref->latency)     { mask |= TCMD_MASK_LATENCY;  need += 1; }
	if (cmd->flags       != ref->flags)       { mask |= TCMD_MASK_FLAGS;    need += 1; }
	if (cmd->sidemove    != ref->sidemove)    { mask |= TCMD_MASK_SIDEMOVE; need += 1; }
	if (cmd->throwdir    != ref->throwdir)    { ext  |= TCMD_EXT_THROWDIR;  need += 2; }
	if (cmd->aiming      != ref->aiming)      { ext  |= TCMD_EXT_AIMING;    need += 2; }
	if (ext != 0)                             { mask |= TCMD_MASK_EXT;      need += 1; }

	if ((size_t)(end - out) < need)
		return NULL;

	WRITEUINT8(out, mask);
	if (mask & TCMD_MASK_FORWARD)  WRITEINT8(out, cmd->forwardmove);
	if (mask & TCMD_MASK_TURNING)  WRITEINT16(out, cmd->turning);
	if (mask & TCMD_MASK_ANGLE)    WRITEINT16(out, cmd->angle);
	if (mask & TCMD_MASK_BUTTONS)  WRITEUINT16(out, cmd->buttons);
	if (mask & TCMD_MASK_LATENCY)  WRITEUINT8(out, cmd->latency);
	if (mask & TCMD_MASK_FLAGS)    WRITEUINT8(out, cmd->flags);
	if (mask & TCMD_MASK_SIDEMOVE) WRITEINT8(out, cmd->sidemove);
	if (mask & TCMD_MASK_EXT)
	{
		WRITEUINT8(out, ext);
		if (ext & TCMD_EXT_THROWDIR) WRITEINT16(out, cmd->throwdir);
		if (ext & TCMD_EXT_AIMING)   WRITEINT16(out, cmd->aiming);
	}

	return out;
}

// Netcode: Unpack a compressed player input back into a full ticcmd_t
dboolean CL_DecodeTiccmdDelta(ticcmd_t *out_cmd, const ticcmd_t *base, const uint8_t **in, const uint8_t *end)
{
	const uint8_t *p;
	uint8_t mask;

	if (!out_cmd || !in || !*in || !end)
		return false;

	p = *in;
	if (p >= end)
		return false;

	if (base)
		*out_cmd = *base;
	else
		memset(out_cmd, 0, sizeof(*out_cmd));

	mask = READUINT8(p);

#define READ_DELTA(bits, flag, readfn, dst) \
	do { \
		if ((bits) & (flag)) { \
			if ((size_t)(end - p) < sizeof(dst)) return false; \
			(dst) = readfn(p); \
		} \
	} while (0)

	READ_DELTA(mask, TCMD_MASK_FORWARD,  READINT8,   out_cmd->forwardmove);
	READ_DELTA(mask, TCMD_MASK_TURNING,  READINT16,  out_cmd->turning);
	READ_DELTA(mask, TCMD_MASK_ANGLE,    READINT16,  out_cmd->angle);
	READ_DELTA(mask, TCMD_MASK_BUTTONS,  READUINT16, out_cmd->buttons);
	READ_DELTA(mask, TCMD_MASK_LATENCY,  READUINT8,  out_cmd->latency);
	READ_DELTA(mask, TCMD_MASK_FLAGS,    READUINT8,  out_cmd->flags);
	READ_DELTA(mask, TCMD_MASK_SIDEMOVE, READINT8,   out_cmd->sidemove);
	if (mask & TCMD_MASK_EXT)
	{
		uint8_t ext;
		if ((size_t)(end - p) < 1)
			return false;
		ext = READUINT8(p);
		READ_DELTA(ext, TCMD_EXT_THROWDIR, READINT16, out_cmd->throwdir);
		READ_DELTA(ext, TCMD_EXT_AIMING,   READINT16, out_cmd->aiming);
	}

#undef READ_DELTA

	*in = p;
	return true;
}

// =========================================================================
// Netcode: Server-side per-player input queue & confirmation (ACK) tracker
// Keeps incoming numbered inputs in order, recovers dropped packets from
// redundant backups, and remembers which input number ran on each game tic.
// =========================================================================

#define CLPRED_SV_QUEUE_CAP      10
#define CLPRED_SV_MAX_QUEUE      7
#define CLPRED_SV_DRAIN_TICS     12
#define CLPRED_SV_MIN_CUSHION    1
#define CLPRED_SV_MAX_CUSHION    3
#define CLPRED_SV_DECAY_TICS     (30 * TICRATE)

typedef struct sv_pred_entry_s
{
	uint32_t seq;
	ticcmd_t cmd;
} sv_pred_entry_t;

typedef struct sv_pred_node_s
{
	dboolean enabled;
	dboolean used_pred_cmd;
	dboolean last_underrun;

	uint32_t last_recv_seq;
	uint32_t last_exec_seq;

	sv_pred_entry_t queue[CLPRED_SV_QUEUE_CAP];
	uint8_t queue_len;
	uint8_t high_queue_tics;
	uint8_t target_cushion;
	uint16_t clean_tics;

	tic_t tic_ack_tic[BACKUPTICS];
	uint32_t tic_ack_seq[BACKUPTICS];
	dboolean tic_ack_valid[BACKUPTICS];

	// Telemetry
	uint32_t packets_recv;
	uint32_t cmds_queued;
	uint32_t cmds_recovered;
	uint32_t underruns;
	uint32_t trimmed;
} sv_pred_node_t;

static sv_pred_node_t sv_pred[MAXNETNODES];

void SV_PredResetNode(int32_t node)
{
	if (node < 0 || node >= MAXNETNODES)
		return;
	memset(&sv_pred[node], 0, sizeof(sv_pred[node]));
}

void SV_PredResetAll(void)
{
	memset(sv_pred, 0, sizeof(sv_pred));
}

void SV_PredFlushAllQueues(void)
{
	int32_t n;

	// Flush stale queued pre-map commands while preserving monotonic seq/ACK state across map changes.
	for (n = 0; n < MAXNETNODES; n++)
	{
		sv_pred[n].queue_len = 0;
		sv_pred[n].high_queue_tics = 0;
		sv_pred[n].last_underrun = false;
	}
}

dboolean SV_PredNodeUsesPredCmd(int32_t node)
{
	return (node > 0 && node < MAXNETNODES && sv_pred[node].enabled && sv_pred[node].used_pred_cmd);
}

void SV_PredOnVanillaCmd(int8_t node)
{
	// Used when a client falls back to classic splitscreen input packets
	if (node <= 0 || node >= MAXNETNODES || !sv_pred[node].enabled)
		return;

	sv_pred[node].used_pred_cmd = false;
	sv_pred[node].queue_len = 0;
	sv_pred[node].high_queue_tics = 0;
}

static void SV_PredQueueShiftOldest(sv_pred_node_t *pn)
{
	if (pn->queue_len == 0)
		return;
	if (pn->queue_len > 1)
		memmove(&pn->queue[0], &pn->queue[1], (pn->queue_len - 1) * sizeof(pn->queue[0]));
	pn->queue_len--;
}

static dboolean SV_PredQueueInsert(sv_pred_node_t *pn, uint32_t seq, const ticcmd_t *cmd)
{
	uint8_t i, pos;

	for (i = 0; i < pn->queue_len; i++)
	{
		if (pn->queue[i].seq == seq)
			return false; // already queued
	}

	if (pn->queue_len >= CLPRED_SV_QUEUE_CAP)
	{
		SV_PredQueueShiftOldest(pn);
		pn->trimmed++;
	}

	// Keep queue sorted in ascending seq order
	pos = pn->queue_len;
	while (pos > 0 && SeqAfter(pn->queue[pos - 1].seq, seq))
	{
		pn->queue[pos] = pn->queue[pos - 1];
		pos--;
	}

	pn->queue[pos].seq = seq;
	pn->queue[pos].cmd = *cmd;
	pn->queue[pos].cmd.flags |= TICCMD_RECEIVED;
	pn->queue_len++;
	return true;
}

// Netcode: Store newly arrived inputs (and any missing backup inputs) into this player's server queue
void SV_PredReceiveCmds(int8_t node, uint32_t seq, uint8_t count, const ticcmd_t *cmds)
{
	sv_pred_node_t *pn;
	int32_t k;

	if (node <= 0 || node >= MAXNETNODES || !cmds || count == 0 || seq == 0)
		return;

	if (count > CLPRED_MAX_CMDS)
		count = CLPRED_MAX_CMDS;

	pn = &sv_pred[node];
	if (!pn->enabled)
	{
		SV_PredResetNode(node);
		pn->enabled = true;
	}

	pn->used_pred_cmd = true;
	pn->packets_recv++;

	// Insert oldest-to-newest so seq order is preserved and redundant copies recover drops.
	for (k = (int32_t)count - 1; k >= 0; k--)
	{
		uint32_t s = SeqPrev(seq, (uint32_t)k);

		if (pn->last_exec_seq != 0 && !SeqAfter(s, pn->last_exec_seq))
			continue; // Already executed on a previous server tic

		if (SV_PredQueueInsert(pn, s, &cmds[k]))
		{
			pn->cmds_queued++;
			if (k > 0)
				pn->cmds_recovered++;
		}
	}

	if (SeqAfter(seq, pn->last_recv_seq))
		pn->last_recv_seq = seq;

	// Prevent runaway queue buildup from bursts
	while (pn->queue_len > CLPRED_SV_MAX_QUEUE)
	{
		SV_PredQueueShiftOldest(pn);
		pn->trimmed++;
	}
}

// Netcode: Pull the next queued input for this player on this server tic and record its sequence number as confirmed
void SV_PredPopPlayerCmd(int32_t node, tic_t tic, ticcmd_t *out_cmd)
{
	sv_pred_node_t *pn;
	uint32_t slot;

	if (node <= 0 || node >= MAXNETNODES || !out_cmd)
		return;

	pn = &sv_pred[node];
	if (!pn->enabled || !pn->used_pred_cmd)
		return;

	if (pn->queue_len > 0)
	{
		// Adaptive per-player post-pop jitter cushion: stays at 1 tic (~28ms) on clean
		// connections, gently widens up to 3 tics (~85ms) after jitter underruns, and
		// tightens back down after 30 seconds of clean delivery.
		uint8_t cushion = (pn->target_cushion >= CLPRED_SV_MIN_CUSHION)
			? pn->target_cushion : CLPRED_SV_MIN_CUSHION;
		uint8_t hard_cap = (uint8_t)(cushion + 2);

		while (pn->queue_len > hard_cap)
		{
			SV_PredQueueShiftOldest(pn);
			pn->trimmed++;
		}

		if (pn->queue_len >= hard_cap)
		{
			pn->high_queue_tics++;
			if (pn->high_queue_tics >= CLPRED_SV_DRAIN_TICS)
			{
				SV_PredQueueShiftOldest(pn);
				pn->trimmed++;
				pn->high_queue_tics = 0;
			}
		}
		else
		{
			pn->high_queue_tics = 0;
		}

		*out_cmd = pn->queue[0].cmd;
		out_cmd->flags |= TICCMD_RECEIVED;
		pn->last_exec_seq = pn->queue[0].seq;
		pn->last_underrun = false;
		SV_PredQueueShiftOldest(pn);

		if (cushion > CLPRED_SV_MIN_CUSHION)
		{
			if (++pn->clean_tics >= CLPRED_SV_DECAY_TICS)
			{
				pn->target_cushion = (uint8_t)(cushion - 1);
				pn->clean_tics = 0;
			}
		}
	}
	else
	{
		// True underrun: hold previous controls, mark not received, and widen this player's
		// jitter cushion by 1 tic per underrun episode (up to CLPRED_SV_MAX_CUSHION).
		pn->high_queue_tics = 0;
		pn->clean_tics = 0;
		if (!pn->last_underrun)
		{
			uint8_t cur = (pn->target_cushion >= CLPRED_SV_MIN_CUSHION)
				? pn->target_cushion : CLPRED_SV_MIN_CUSHION;
			if (cur < CLPRED_SV_MAX_CUSHION)
				pn->target_cushion = (uint8_t)(cur + 1);
		}
		out_cmd->flags &= ~TICCMD_RECEIVED;
		pn->last_underrun = true;
		pn->underruns++;
	}

	slot = tic % BACKUPTICS;
	pn->tic_ack_tic[slot] = tic;
	pn->tic_ack_seq[slot] = pn->last_exec_seq;
	pn->tic_ack_valid[slot] = true;

	if (cv_cl_movement_debug.value >= 2 && (tic % TICRATE) == 0)
	{
		uint8_t cur_cush = (pn->target_cushion >= CLPRED_SV_MIN_CUSHION)
			? pn->target_cushion : CLPRED_SV_MIN_CUSHION;
		CONS_Printf("[SV_PRED] node=%d tic=%u exec_seq=%u recv_seq=%u qlen=%u cush=%u pkts=%u queued=%u recov=%u under=%u trim=%u\n",
			node, tic, pn->last_exec_seq, pn->last_recv_seq, pn->queue_len, cur_cush,
			pn->packets_recv, pn->cmds_queued, pn->cmds_recovered, pn->underruns, pn->trimmed);
	}
}

uint8_t SV_PredGetAckFlags(int32_t node)
{
	if (node <= 0 || node >= MAXNETNODES)
		return 0;
	if (!sv_pred[node].enabled || !sv_pred[node].used_pred_cmd)
		return 0;
	return sv_pred[node].last_underrun ? CLPRED_ACKF_UNDERRUN : 0;
}

uint32_t SV_PredGetAckSeqForTic(int32_t node, tic_t tic)
{
	sv_pred_node_t *pn;
	uint32_t slot;

	if (node <= 0 || node >= MAXNETNODES)
		return 0;

	pn = &sv_pred[node];
	if (!pn->enabled || !pn->used_pred_cmd)
		return 0;

	slot = tic % BACKUPTICS;
	if (pn->tic_ack_valid[slot] && pn->tic_ack_tic[slot] == tic)
		return pn->tic_ack_seq[slot];

	return pn->last_exec_seq;
}

// =========================================================================
// Netcode: Client-side prediction state
// Holds our unconfirmed input queue, our read-only shadow kart copy, visual
// error smoothing offsets, instant sound/VFX deduplication lists, and the
// lists of attached effects, nearby items, and nearby rival karts.
// =========================================================================

#define CLPRED_MAX_ATTACHED 384
#define CLPRED_SNAP_THRESHOLD (256 * FRACUNIT)
#define CLPRED_PAIN_SNAP_THRESHOLD (512 * FRACUNIT)
#define CLPRED_RIVAL_SNAP_THRESHOLD (512 * FRACUNIT)
#define CLPRED_ITEM_SNAP_THRESHOLD (320 * FRACUNIT)
#define CLPRED_VIS_EXTRAP_MAX 6u
#define CLPRED_ITEM_VIS_EXTRAP_MAX 12u
#define CLPRED_VIS_COAST_MAX 2u
#define CLPRED_VIS_COAST_DECAY 35u

typedef struct cl_pred_tx_s
{
	uint32_t seq;
	ticcmd_t cmd;
} cl_pred_tx_t;

typedef struct cl_pred_pose_s
{
	dboolean valid;
	fixed_t x, y, z;
	fixed_t scale, radius, height;
	fixed_t spritexscale, spriteyscale, spritexoffset, spriteyoffset;
	fixed_t sprxoff, spryoff, sprzoff;
	fixed_t crash_zoffset;
	angle_t angle;
	angle_t drawangle;
	angle_t rollangle;
	angle_t pitch, roll, slopepitch, sloperoll;
	spritenum_t sprite;
	uint8_t sprite2;
	uint32_t frame;
	uint32_t renderflags2;
	int16_t rollingxoffset, rollingyoffset;
	uint16_t color;
	dboolean colorized;
	subsector_t *subsector;
} cl_pred_pose_t;

// Netcode: Before/after Lua snapshots on each confirmed tic so client prediction preserves
// mod character animations, tilts, colors, speed/boost tweaks, and sudden mod launches
typedef struct cl_pred_lua_snap_s
{
	dboolean pre_valid;
	dboolean post_nat_valid;
	dboolean post_luapt_valid;
	dboolean has_nat_fullbright;
	dboolean has_afterthink;
	mobj_t *mo;

	// Captured right before native P_PlayerThink (after Lua PreThinkFrame)
	fixed_t pre_boostpower, pre_speedboost, pre_accelboost;
	fixed_t pre_scale;
	fixed_t pre_momx, pre_momy, pre_momz;
	dboolean pre_applyoffroad, pre_dowaterrun;

	// Captured right after native P_PlayerThink (before Lua PlayerThink)
	angle_t nat_drawangle;
	angle_t nat_rollangle;
	angle_t nat_pitch, nat_roll;
	spritenum_t nat_sprite;
	uint8_t nat_sprite2;
	uint32_t nat_frame;
	uint32_t nat_frame_bright;
	uint16_t nat_color;
	dboolean nat_colorized;
	fixed_t nat_spritexscale, nat_spriteyscale;
	fixed_t nat_spritexoffset, nat_spriteyoffset;
	fixed_t nat_sprxoff, nat_spryoff, nat_sprzoff;
	fixed_t nat_boostpower, nat_speedboost, nat_accelboost;
	fixed_t nat_scale;
	fixed_t nat_momx, nat_momy, nat_momz;
	dboolean nat_onground;
	dboolean nat_applyoffroad, nat_dowaterrun;

	// Captured right after Lua PlayerThink (isolates PlayerThink changes from P_MobjThinker)
	dboolean luapt_changed_sprite;
	dboolean luapt_launch;

	// Captured right after P_PlayerAfterThink (after native P_MobjThinker anims/gravity/springs, before ThinkFrame)
	spritenum_t afterthink_sprite;
	uint8_t afterthink_sprite2;
	uint32_t afterthink_frame;
	fixed_t afterthink_momx, afterthink_momy, afterthink_momz;

	// End-of-previous-tic confirmed state (used to detect temporary PreThinkFrame tweaks & PreThinkFrame launches)
	dboolean prev_valid;
	mobj_t *prev_mo;
	fixed_t prev_post_boostpower, prev_post_speedboost, prev_post_accelboost;
	fixed_t prev_post_scale;
	fixed_t prev_post_momx, prev_post_momy, prev_post_momz;
	dboolean prev_post_applyoffroad, prev_post_dowaterrun;
} cl_pred_lua_snap_t;

typedef struct cl_pred_lua_vis_s
{
	dboolean valid;
	mobj_t *mo;

	// Visual overrides written by BLua mods on the last confirmed tic
	dboolean has_drawangle_delta;
	int32_t drawangle_delta;
	int32_t drawangle_vel;
	uint8_t spin_streak;
	dboolean drawangle_airborne;

	dboolean has_rollangle;
	angle_t rollangle;

	dboolean has_pitch;
	angle_t pitch;
	dboolean has_roll;
	angle_t roll;

	dboolean has_sprite;
	spritenum_t sprite;
	uint8_t sprite2;
	uint32_t frame;

	dboolean has_fullbright;
	uint32_t frame_bright;

	dboolean has_color;
	uint16_t color;
	dboolean has_colorized;
	dboolean colorized;

	dboolean has_sprscale;
	fixed_t spritexscale, spriteyscale;

	dboolean has_sproffset;
	fixed_t spritexoffset, spriteyoffset;

	dboolean has_sprxyzoff;
	fixed_t sprxoff, spryoff, sprzoff;

	// Physics/boost tweaks written by BLua mods (applied read-only inside shadow lookahead)
	dboolean has_pre_accelboost;
	fixed_t pre_accelboost_delta;
	dboolean has_pre_scale;
	fixed_t pre_scale_override;

	dboolean has_post_boostpower;
	fixed_t post_boostpower_delta;
	dboolean has_post_speedboost;
	fixed_t post_speedboost_delta;
	dboolean has_post_accelboost;
	fixed_t post_accelboost_delta;
	dboolean has_applyoffroad;
	dboolean applyoffroad_override;
	dboolean has_dowaterrun;
	dboolean dowaterrun_override;
} cl_pred_lua_vis_t;

#define CLPRED_SEQ_SLOTS 4

typedef struct cl_pred_seq_cue_s
{
	uint32_t seq;
	int32_t  tag;
} cl_pred_seq_cue_t;

typedef struct cl_pred_attached_s
{
	mobj_t *mo;
	sector_t *vis_sec;
} cl_pred_attached_t;

typedef struct cl_pred_state_s
{
	uint32_t next_seq;
	uint32_t proto_start_seq;
	uint32_t last_sent_seq;
	uint32_t confirmed_seq;
	uint32_t cur_confirmed_seq; // exact ack_seq currently executing inside G_Ticker
	tic_t last_leveltime;
	dboolean confirmed_dirty;   // true whenever >= 1 confirmed tic ran since last CL_PredOnLocalTic
	tic_t last_debug_log_tic;

	// Transmit history (newest at index 0) for redundant input repeat
	cl_pred_tx_t tx_history[CLPRED_MAX_CMDS];
	uint8_t tx_count;

	// Unconfirmed local commands awaiting server confirmation (oldest at index 0)
	cl_pred_cmd_t queue[CLPRED_QUEUE_CAP];
	uint32_t queue_len;

	// Exact server-tic -> ack_seq ring populated by inline ACKs in PT_SERVERTICS
	tic_t tic_ack_tic[BACKUPTICS];
	uint32_t tic_ack_seq[BACKUPTICS];
	dboolean tic_ack_valid[BACKUPTICS];

	// Telemetry
	uint32_t ack_packets_recv;
	uint32_t exact_ack_ticks;
	uint32_t missing_ack_ticks;
	uint32_t queue_overflows;
	uint32_t max_in_flight;
	uint32_t server_underrun_flags;

	// Read-only shadow kart state
	player_t shadow_player;
	mobj_t shadow_mo;
	dboolean shadow_valid;
	uint32_t predicted_tics;
	fixed_t last_delta_xy;
	fixed_t last_delta_z;
	angle_t last_delta_angle;
	uint32_t shadow_replays;
	uint32_t rng_violations;
	uint32_t state_violations;

	// Visual pose, frame-to-frame blending endpoints, and smooth error correction
	cl_pred_pose_t pose_old;
	cl_pred_pose_t pose_new;
	uint32_t last_head_seq;

	fixed_t smooth_err_x;
	fixed_t smooth_err_y;
	fixed_t smooth_err_z;
	int32_t smooth_err_angle;
	int32_t smooth_err_drawangle;

	fixed_t cam_smooth_err_x;
	fixed_t cam_smooth_err_y;
	fixed_t cam_smooth_err_z;
	int32_t cam_smooth_err_angle;

	uint32_t smooth_reconciles;
	uint32_t smooth_snaps;
	fixed_t max_reconcile_xy;
	tic_t last_hud_countdown_tic;

	// Netcode: Central dynamic sound filter + client-only 3D ghost visual-effect pool
#define CLPRED_MAX_SOUND_EVENTS   64
#define CLPRED_MAX_SOUND_CUES     64
#define CLPRED_MAX_SOUND_STOPS    16
#define CLPRED_MAX_STEP_SPAWNS    24
#define CLPRED_MAX_PENDING_VFX    64
#define CLPRED_MAX_GHOST_VFX      64
#define CLPRED_MAX_VFX_CUES       64
#define CLPRED_SND_SELF           0
#define CLPRED_SND_NEAR_SELF      1
#define CLPRED_SND_GLOBAL         2
#define CLPRED_SND_RAW            3
	dboolean in_confirmed_tic;
	dboolean emitting_pred_audio;
	dboolean recording_kart_bump;
	uint32_t recording_step_seq;
	dboolean recording_step_attack_edge;
	const mobj_t *shadow_work_mo;
	const mobj_t *real_console_mo;
	const mobj_t *shadow_hazard_mo;
	const mobj_t *real_hazard_mo;
	const mobj_t **replay_ignored_mos;
	uint32_t *replay_ignored_count;
	uint32_t replay_ignored_cap;
	uint32_t shadow_kart_overlap_cur;
	uint32_t prev_shadow_kart_overlap;

	struct
	{
		uint32_t seq;
		sfxenum_t sfx;
		int32_t volume;
		uint8_t origin_kind;
		const void *raw_origin;
		uint8_t call_idx;
		dboolean is_stop;
		dboolean exact_seq;
	} shadow_sound_events[CLPRED_MAX_SOUND_EVENTS];
	uint32_t shadow_sound_event_count;
	struct
	{
		uint32_t seq;
		sfxenum_t sfx;
		uint8_t call_idx;
		dboolean is_stop;
	} played_sound_cues[CLPRED_MAX_SOUND_CUES];
	uint32_t played_sound_cue_next;
	struct
	{
		uint32_t seq;
		sfxenum_t sfx;
		uint8_t origin_kind;
		const void *raw_origin;
	} auto_sound_cues[CLPRED_MAX_SOUND_CUES];
	uint32_t auto_sound_cue_next;
	struct
	{
		uint32_t seq;
		sfxenum_t sfx;
	} auto_sound_stops[CLPRED_MAX_SOUND_STOPS];

	// Per-step scratch allocations returned by P_SpawnMobj during P_IsPredicting()
	struct
	{
		mobj_t mo;
		dboolean discarded;
	} scratch_spawns[CLPRED_MAX_STEP_SPAWNS];
	uint32_t scratch_spawn_count;
	mobj_t scratch_sink_mo;

	// Pending ghost spawns accumulated across the shadow replay, flushed once after reconcile smoothing
	struct
	{
		uint32_t seq;
		mobjtype_t type;
		uint8_t call_idx;
		dboolean exact_seq;
		dboolean follow_kart;
		fixed_t rel_x, rel_y, rel_z;
		angle_t rel_angle;
		mobj_t mo;
	} pending_vfx[CLPRED_MAX_PENDING_VFX];
	uint32_t pending_vfx_count;

	// Live client-only 3D ghost mobjs rendered directly by Software (r_things.cpp) & OpenGL (hw_things.c)
	struct
	{
		dboolean active;
		dboolean follow_kart;
		uint32_t spawn_seq;
		uint8_t age;
		uint8_t max_age;
		fixed_t rel_x, rel_y, rel_z;
		angle_t rel_angle;
		mobj_t mo;
	} ghost_vfx[CLPRED_MAX_GHOST_VFX];
	uint32_t ghost_vfx_next;
	struct
	{
		uint32_t seq;
		mobjtype_t type;
		uint8_t call_idx;
	} played_vfx_cues[CLPRED_MAX_VFX_CUES];
	uint32_t played_vfx_cue_next;
	struct
	{
		uint32_t seq;
		mobjtype_t type;
	} auto_vfx_cues[CLPRED_MAX_VFX_CUES];
	uint32_t auto_vfx_cue_next;

	// Instant lap / finish-line sound cue state (exact seq-matched)
	uint8_t prev_shadow_laps;
	cl_pred_seq_cue_t lap_cues[CLPRED_SEQ_SLOTS];

	// Shadow pain handoff & temporary hazard hides / item-box pickup cues (exact seq-matched)
	dboolean prev_shadow_in_pain;
	dboolean prev_server_in_pain;
	cl_pred_seq_cue_t item_hit_cues[CLPRED_SEQ_SLOTS];
	cl_pred_seq_cue_t mine_cues[CLPRED_SEQ_SLOTS];
	mobj_t *shadow_itembox_hit;
	uint32_t shadow_itembox_seq;
	cl_pred_seq_cue_t itembox_cues[CLPRED_SEQ_SLOTS];

#define CLPRED_MAX_PENDING_HIDES   8
	struct
	{
		const mobj_t *mo;
		uint32_t seq;
		dboolean is_mine_sound;
	} pending_hides[CLPRED_MAX_PENDING_HIDES];
	uint32_t pending_hide_count;

#define CLPRED_MAX_BROKEN_BOXES    8
	struct
	{
		const mobj_t *mo;
		uint32_t seq;
	} broken_boxes[CLPRED_MAX_BROKEN_BOXES];

#define CLPRED_MAX_HIT_HAZARDS     24
	struct
	{
		const mobj_t *mo;
		uint32_t seq;
		dboolean hide;
		uint8_t grace;
	} hit_hazards[CLPRED_MAX_HIT_HAZARDS];

	// Automatic 0ms local throw/drop preview pool (rendered via CL_PredGetGhostVfxMobj)
#define CLPRED_MAX_GHOST_PROJS     12
#define CLPRED_MAX_PENDING_THROWS  8
	struct
	{
		dboolean active;
		uint32_t spawn_seq;
		uint8_t age;
		uint8_t max_age;
		dboolean hide_shield;
		dboolean is_missile;
		mobj_t mo;
	} ghost_projs[CLPRED_MAX_GHOST_PROJS];
	uint32_t ghost_proj_next;

	struct
	{
		uint32_t seq;
		dboolean hide_shield;
		dboolean is_missile;
		mobj_t mo;
	} pending_throws[CLPRED_MAX_PENDING_THROWS];
	uint32_t pending_throw_count;

	struct
	{
		uint32_t seq;
		uint8_t idx;
	} played_throw_cues[CLPRED_MAX_VFX_CUES];
	uint32_t played_throw_cue_next;

	// Per-frame cache of attached VFX & held/orbiting items for cross-sector rendering
	cl_pred_attached_t attached[CLPRED_MAX_ATTACHED];
	uint32_t attached_count;

	// Nearby moving offensive items extrapolated visually (cl_movement_extrapitems)
#define CLPRED_MAX_EXTRAP_ITEMS       64
#define CLPRED_MAX_EXTRAP_DEAD        32
#define CLPRED_MAX_EXTRAP_CHILDREN    320
#define CLPRED_MAX_LOCKED_TRAILS      1024
#define CLPRED_LOCKED_HASH_SIZE       2048
#define CLPRED_MAX_VIS_OWNERS         1024
#define CLPRED_VIS_OWNER_HASH_SIZE    2048
#define CLPRED_MAX_LAUNCH_ITEMS       32
#define CLPRED_MAX_NEAR_BOXES         24
#define CLPRED_EXTRAP_STEPS           24
#define CLPRED_MAX_EXTRAP_PLAYERS     16
#define CLPRED_MAX_RIVAL_ATTACHED     768
#define CLPRED_MAX_UNLINKED_FOLLOWERS 128
	struct
	{
		mobj_t *mo;
		fixed_t old_x, old_y, old_z;
		fixed_t new_x, new_y, new_z;
		fixed_t smooth_err_x, smooth_err_y, smooth_err_z;
		fixed_t smooth_vel_x, smooth_vel_y, smooth_vel_z;
		fixed_t step_x[CLPRED_EXTRAP_STEPS];
		fixed_t step_y[CLPRED_EXTRAP_STEPS];
		fixed_t step_z[CLPRED_EXTRAP_STEPS];
		uint32_t step_count;
		tic_t bounce_vfx_tic;
		sector_t *vis_sec;
	} extrap_items[CLPRED_MAX_EXTRAP_ITEMS];
	uint32_t extrap_count;

	// Spawn-locked trails, splashes, shatter shards, explosions & unlinked bursts pinned at their predicted spot
	struct
	{
		mobj_t *mo;
		fixed_t dx, dy, dz;
		sector_t *vis_sec;
	} locked_trails[CLPRED_MAX_LOCKED_TRAILS];
	uint32_t locked_trail_count;
	int16_t locked_trail_hash[CLPRED_LOCKED_HASH_SIZE];

	// Netcode: Purely client-side visual owner table for built-in VFX spawned without mobj->target
	// (sliptide dust/sparks, water wakes/splashes, bubbles, bubble shatter, SPB/Eggman/F-Zero/Karma blasts)
	// Touches ZERO game-state fields so BLua hooks, demos, and vanilla sync stay 100% bit-exact
	struct
	{
		mobj_t *mo;
		const mobj_t *owner_mo;
		dboolean spawn_lock;
		dboolean locked_done;
	} vis_owners[CLPRED_MAX_VIS_OWNERS];
	uint32_t vis_owner_count;
	int16_t vis_owner_hash[CLPRED_VIS_OWNER_HASH_SIZE];
	const mobj_t *vis_spawn_scope_owner;

	// Recently thrown or dropped backward local items eased smoothly from behind our predicted kart to the world spot
	struct
	{
		mobj_t *mo;
		fixed_t off_x, off_y, off_z;
		uint8_t tics_left;
		uint8_t max_tics;
		sector_t *vis_sec;
	} launch_items[CLPRED_MAX_LAUNCH_ITEMS];
	uint32_t launch_count;

	// Short-lived cache of recently disappeared/dying extrap parents so fading MT_GHOST tails
	// and short shatter/explosion animations stay aligned instead of snapping backwards
	struct
	{
		mobj_t *mo;
		fixed_t dx, dy, dz;
		sector_t *vis_sec;
		tic_t expire_tic;
	} extrap_dead[CLPRED_MAX_EXTRAP_DEAD];

#define CLPRED_MAX_ITEM_BUMP_CUES 16
	struct
	{
		fixed_t x, y;
		tic_t expire_tic;
	} item_bump_cues[CLPRED_MAX_ITEM_BUMP_CUES];
	uint32_t item_bump_cue_next;

	// Per-frame cache of trail children (MT_GHOST / MT_DRIFTDUST / MT_OVERLAY) shifted with extrapolated projectiles
	struct
	{
		mobj_t *mo;
		const mobj_t *parent;
		sector_t *vis_sec;
	} extrap_children[CLPRED_MAX_EXTRAP_CHILDREN];
	uint32_t extrap_child_count;

	// Nearby static hazards (Bananas / Mines / Eggman / Sink / stationary Orbinaut & Jawz Dud)
	mobj_t *near_hazards[CLPRED_MAX_EXTRAP_ITEMS];
	uint32_t near_hazard_count;

	// Nearby unbroken item boxes for instant client-side pickup sound and hide feedback
	mobj_t *near_itemboxes[CLPRED_MAX_NEAR_BOXES];
	uint32_t near_itembox_count;

	// Nearby rival karts projected forward visually and for bump/hit-stop checks (cl_movement_extrapplayers)
	struct
	{
		dboolean active;
		int32_t player_idx;
		mobj_t *mo;
		cl_pred_pose_t pose_old;
		cl_pred_pose_t pose_new;
		fixed_t smooth_err_x;
		fixed_t smooth_err_y;
		fixed_t smooth_err_z;
		fixed_t smooth_vel_x;
		fixed_t smooth_vel_y;
		fixed_t smooth_vel_z;
		int32_t smooth_err_drawangle;
		fixed_t step_x[CLPRED_EXTRAP_STEPS];
		fixed_t step_y[CLPRED_EXTRAP_STEPS];
		fixed_t step_z[CLPRED_EXTRAP_STEPS];
		angle_t step_angle[CLPRED_EXTRAP_STEPS];
		angle_t step_drawangle[CLPRED_EXTRAP_STEPS];
		uint32_t step_count;
		sector_t *vis_sec;
	} extrap_players[CLPRED_MAX_EXTRAP_PLAYERS];
	uint32_t extrap_player_count;

	// Per-frame cache of VFX & orbiting items attached to extrapolated rival karts
	struct
	{
		mobj_t *mo;
		int32_t rival_slot;
		sector_t *vis_sec;
	} rival_attached[CLPRED_MAX_RIVAL_ATTACHED];
	uint32_t rival_attached_count;

	// Netcode: Per-player Lua visual/boost override tracking & sudden mod-launch catch-up timer
	cl_pred_lua_snap_t lua_snap[MAXPLAYERS];
	cl_pred_lua_vis_t lua_vis[MAXPLAYERS];
	uint8_t fast_catchup_tics;

	// Netcode: Unlinked persistent visual mod objects (e.g. warning icons teleported onto a kart without setting target)
	struct
	{
		mobj_t *mo;
		const mobj_t *owner_mo;
		int32_t rival_slot; // -1 = local player, >=0 = rival slot
		uint8_t streak;
		tic_t last_seen_tic;
	} unlinked_followers[CLPRED_MAX_UNLINKED_FOLLOWERS];
	uint32_t unlinked_follower_count;
	// Netcode: Steady visual pacing clocks for rivals and items, jitter coast buffer, and late-packet stall flag
	tic_t last_vis_server_tic;
	uint32_t vis_coast_tics;
	uint32_t vis_coast_clean_tics;
	uint32_t last_vis_extrap_n;
	uint32_t last_item_vis_extrap_n;
	double vis_clock_rival;
	double vis_clock_item;
	dboolean vis_clock_init;
	dboolean server_tic_stalled;

	// [Rollback] Hybrid tail handoff from full-world rollback
	uint32_t rb_prefix_tics;
	dboolean rb_active;
} cl_pred_state_t;

static cl_pred_state_t cl_pred;

static dboolean CL_PredIsPlayerEligible(const player_t *p);
static dboolean CL_PredIsCosmeticRngClass(pr_class_t cls);
static dboolean CL_PredStepChaseCamera(player_t *player, camera_t *thiscam, dboolean resetcalled);
static void CL_PredRefreshShadowPhysics(dboolean capture_recon, uint32_t recon_steps, cl_pred_pose_t *out_recon_pose);
static void CL_PredUpdateExtrapItems(uint32_t phys_n, double item_clock, dboolean hold_steady);
static void CL_PredUpdateExtrapPlayers(double rival_clock, uint32_t sv_adv, dboolean hold_steady);
static void CL_PredCheckShadowItemImpact(player_t *player, uint32_t step_idx, uint32_t step_seq,
	const mobj_t **ignored_mos, uint32_t *ignored_count, uint32_t ignored_cap,
	mobj_t **out_hit_box);
static void CL_PredTryRecordLocalThrow(player_t *sp, mobj_t *work_mo, uint32_t step_seq);
static void CL_PredFlushAndStepGhostProjs(uint32_t n);

// Netcode: Shared session guards, math, RNG, lookup, and compaction helpers

static inline dboolean CL_PredIsClientNetgame(void)
{
	return (client && netgame && !demo.playback && !splitscreen);
}

static inline dboolean CL_PredIsEnabled(void)
{
	return (cv_cl_movement.value && CL_PredIsClientNetgame());
}

static inline dboolean CL_PredIsEnabledInLevel(void)
{
	return (CL_PredIsEnabled() && gamestate == GS_LEVEL);
}

static inline dboolean CL_PredShadowReady(void)
{
	return (cl_pred.shadow_valid && CL_PredIsEnabled() && playeringame[consoleplayer]);
}

static inline fixed_t CL_PredLerpFixed(fixed_t from, fixed_t to, fixed_t frac)
{
	return from + FixedMul(frac, to - from);
}

static inline angle_t CL_PredLerpAngle(angle_t from, angle_t to, fixed_t frac)
{
	return from + (angle_t)FixedMul(frac, (fixed_t)(to - from));
}

static inline void CL_PredEvalVec3(
	fixed_t ox, fixed_t oy, fixed_t oz,
	fixed_t nx, fixed_t ny, fixed_t nz,
	fixed_t ex, fixed_t ey, fixed_t ez,
	fixed_t frac, fixed_t *out_x, fixed_t *out_y, fixed_t *out_z)
{
	if (frac >= FRACUNIT)
	{
		*out_x = nx + ex;
		*out_y = ny + ey;
		*out_z = nz + ez;
		return;
	}
	if (frac < 0)
		frac = 0;
	*out_x = CL_PredLerpFixed(ox, nx, frac) + ex;
	*out_y = CL_PredLerpFixed(oy, ny, frac) + ey;
	*out_z = CL_PredLerpFixed(oz, nz, frac) + ez;
}

static inline void CL_PredClampVec3XY(fixed_t *dx, fixed_t *dy, fixed_t *dz, fixed_t maxd)
{
	fixed_t dist = R_PointToDist2(*dx, *dy, 0, 0);
	if (dist > maxd && dist > 0)
	{
		*dx = FixedMul(FixedDiv(*dx, dist), maxd);
		*dy = FixedMul(FixedDiv(*dy, dist), maxd);
		*dz = FixedMul(FixedDiv(*dz, dist), maxd);
	}
}

static inline void CL_PredRotateOffsetXY(fixed_t rx, fixed_t ry, angle_t delta_ang,
	fixed_t origin_x, fixed_t origin_y, fixed_t *out_x, fixed_t *out_y)
{
	fixed_t cos_d = FINECOSINE((delta_ang >> ANGLETOFINESHIFT) & FINEMASK);
	fixed_t sin_d = FINESINE((delta_ang >> ANGLETOFINESHIFT) & FINEMASK);
	*out_x = origin_x + FixedMul(rx, cos_d) - FixedMul(ry, sin_d);
	*out_y = origin_y + FixedMul(rx, sin_d) + FixedMul(ry, cos_d);
}

static inline sector_t *CL_PredSectorAt(fixed_t x, fixed_t y, const subsector_t *fallback_ss)
{
	subsector_t *ss = R_PointInSubsector(x, y);
	return ss ? ss->sector : (fallback_ss ? fallback_ss->sector : NULL);
}

static inline void CL_PredClearLocalSmoothErr(void)
{
	cl_pred.smooth_err_x = 0;
	cl_pred.smooth_err_y = 0;
	cl_pred.smooth_err_z = 0;
	cl_pred.smooth_err_angle = 0;
	cl_pred.smooth_err_drawangle = 0;
	cl_pred.cam_smooth_err_x = 0;
	cl_pred.cam_smooth_err_y = 0;
	cl_pred.cam_smooth_err_z = 0;
	cl_pred.cam_smooth_err_angle = 0;
}

static inline void CL_PredClearRivalSmoothErr(int32_t slot)
{
	cl_pred.extrap_players[slot].smooth_err_x = 0;
	cl_pred.extrap_players[slot].smooth_err_y = 0;
	cl_pred.extrap_players[slot].smooth_err_z = 0;
	cl_pred.extrap_players[slot].smooth_vel_x = 0;
	cl_pred.extrap_players[slot].smooth_vel_y = 0;
	cl_pred.extrap_players[slot].smooth_vel_z = 0;
	cl_pred.extrap_players[slot].smooth_err_drawangle = 0;
}

static inline void CL_PredDecayVec3(fixed_t *x, fixed_t *y, fixed_t *z, double factor)
{
	*x = (fixed_t)((double)(*x) * factor);
	*y = (fixed_t)((double)(*y) * factor);
	*z = (fixed_t)((double)(*z) * factor);
	if (abs(*x) < (FRACUNIT >> 3)) *x = 0;
	if (abs(*y) < (FRACUNIT >> 3)) *y = 0;
	if (abs(*z) < (FRACUNIT >> 3)) *z = 0;
}

// Netcode: Smooth spring decay that blends both position and speed errors back to zero without
// bouncing past the target or creating sharp direction kinks, working identically at any FPS.
// Speed error is stored in map units per game tick (1/35s).
static inline void CL_PredDecayCritDampedAxis(fixed_t *err, fixed_t *vel_per_tic, double omega, double dt_sec)
{
	double e0 = (double)(*err);
	double v0 = (double)(*vel_per_tic) * (double)TICRATE;
	double decay = exp(-omega * dt_sec);
	double c2 = v0 + omega * e0;
	double e_new = (e0 + c2 * dt_sec) * decay;
	double v_new = (v0 - omega * c2 * dt_sec) * decay;
	*err = (fixed_t)e_new;
	*vel_per_tic = (fixed_t)(v_new / (double)TICRATE);
	if (abs(*err) < (FRACUNIT >> 3) && abs(*vel_per_tic) < (FRACUNIT >> 3))
	{
		*err = 0;
		*vel_per_tic = 0;
	}
}

static inline void CL_PredDecayCritDampedVec3(
	fixed_t *ex, fixed_t *ey, fixed_t *ez,
	fixed_t *vx, fixed_t *vy, fixed_t *vz,
	double omega, double dt_sec)
{
	CL_PredDecayCritDampedAxis(ex, vx, omega, dt_sec);
	CL_PredDecayCritDampedAxis(ey, vy, omega, dt_sec);
	CL_PredDecayCritDampedAxis(ez, vz, omega, dt_sec);
}

// Netcode: Read a smooth position partway along a predicted multi-tick path (supports fractional ticks)
static void CL_PredSampleStepPath(
	fixed_t base_x, fixed_t base_y, fixed_t base_z,
	const fixed_t *sx, const fixed_t *sy, const fixed_t *sz, uint32_t count,
	double t, fixed_t *out_x, fixed_t *out_y, fixed_t *out_z)
{
	uint32_t k;
	fixed_t f, ax, ay, az, bx, by, bz;

	if (count == 0 || t <= 0.0)
	{
		*out_x = base_x;
		*out_y = base_y;
		*out_z = base_z;
		return;
	}
	if (t >= (double)count)
	{
		*out_x = sx[count - 1];
		*out_y = sy[count - 1];
		*out_z = sz[count - 1];
		return;
	}

	{
		double fl = floor(t);
		k = (uint32_t)fl;
	}
	if (k >= count)
		k = count - 1;
	f = (fixed_t)((t - (double)k) * (double)FRACUNIT);
	f = CLAMP(f, 0, FRACUNIT);

	ax = (k == 0) ? base_x : sx[k - 1];
	ay = (k == 0) ? base_y : sy[k - 1];
	az = (k == 0) ? base_z : sz[k - 1];
	bx = sx[k];
	by = sy[k];
	bz = sz[k];

	*out_x = CL_PredLerpFixed(ax, bx, f);
	*out_y = CL_PredLerpFixed(ay, by, f);
	*out_z = CL_PredLerpFixed(az, bz, f);
}

// Netcode: Steady visual pacing clock: glides smoothly at normal speed through brief packet stalls
// or bursts, gently nudging toward the target lookahead without jumping on 1-tick upload hiccups.
static double CL_PredAdvanceVisClock(double prev_clock, dboolean init, uint32_t sv_adv, double target, double max_cap)
{
	double natural, err, pull, next;

	if (target <= 0.0)
		return 0.0;
	if (!init)
		return CLAMP(target, 0.0, max_cap);

	natural = prev_clock + (1.0 - (double)sv_adv);
	err = target - natural;
	if (fabs(err) <= 1.5)
	{
		pull = CLAMP(err * 0.08, -0.03, 0.03);
	}
	else
	{
		pull = CLAMP(err * 0.25, -0.35, 0.35);
	}
	next = natural + pull;
	return CLAMP(next, 0.0, max_cap);
}

static inline void CL_PredDecayAngle(int32_t *ang, double factor)
{
	*ang = (int32_t)((double)(*ang) * factor);
	if (abs(*ang) < (int32_t)(ANG1 >> 3))
		*ang = 0;
}

static inline void CL_PredSaveRng(uint32_t saved_rng[PRNUMCLASS])
{
	int32_t c;
	for (c = 0; c < PRNUMCLASS; c++)
		saved_rng[c] = P_GetRandSeed((pr_class_t)c);
}

// Restores all random number seeds after local shadow replay so online sync stays identical.
// Purely cosmetic random classes (particles, voices, lights) may advance during live visual replay.
static void CL_PredRestoreRng(const uint32_t saved_rng[PRNUMCLASS], dboolean allow_cosmetic, dboolean alert_on_viol)
{
	int32_t c;
	for (c = 0; c < PRNUMCLASS; c++)
	{
		uint32_t cur = P_GetRandSeed((pr_class_t)c);
		if (cur == saved_rng[c])
			continue;
		P_SetRandSeed((pr_class_t)c, saved_rng[c]);
		if (allow_cosmetic && CL_PredIsCosmeticRngClass((pr_class_t)c))
			continue;
		cl_pred.rng_violations++;
		if (alert_on_viol)
		{
			CONS_Alert(CONS_WARNING, "[CL_PRED] RNG class %s mutated during prediction (%u -> %u)\n",
				pr_class_name[c], saved_rng[c], cur);
#ifdef PARANOIA
			I_Error("[CL_PRED] RNG class %s mutated during prediction!", pr_class_name[c]);
#endif
		}
	}
}

static inline dboolean CL_PredTypeInList(mobjtype_t type, const mobjtype_t *list, size_t count)
{
	size_t i;
	for (i = 0; i < count; i++)
	{
		if (list[i] == type)
			return true;
	}
	return false;
}

#define CLPRED_TYPE_IN(type, ...) \
	CL_PredTypeInList((type), (const mobjtype_t[]){ __VA_ARGS__ }, \
		sizeof((const mobjtype_t[]){ __VA_ARGS__ }) / sizeof(mobjtype_t))

// Compact an unordered array in place by swapping removed elements with the tail.
#define CLPRED_SWAP_REMOVE(arr, count, cond) \
	do { \
		uint32_t _sr_i = 0; \
		while (_sr_i < (count)) { \
			if (cond) { \
				uint32_t _sr_last = --(count); \
				if (_sr_i < _sr_last) \
					(arr)[_sr_i] = (arr)[_sr_last]; \
				continue; \
			} \
			_sr_i++; \
		} \
	} while (0)

static inline const mobj_t *CL_PredElemMobjAt0(const void *arr, size_t elem_size, uint32_t idx)
{
	const mobj_t *mo;
	memcpy(&mo, (const uint8_t *)arr + (size_t)idx * elem_size, sizeof(mo));
	return mo;
}

// Fast pointer hash for O(1) lookup in locked_trails and vis_owners (both store `mo` at offset 0).
static inline uint32_t CL_PredHashPtr(const void *ptr, uint32_t mask)
{
	uintptr_t v = (uintptr_t)ptr;
	v ^= v >> 16;
	v *= (uintptr_t)0x45d9f3bu;
	v ^= v >> 16;
	return (uint32_t)(v & mask);
}

static inline void CL_PredPtrHashInsert(int16_t *table, uint32_t table_size, const void *ptr, uint32_t slot)
{
	uint32_t mask = table_size - 1;
	uint32_t h = CL_PredHashPtr(ptr, mask);
	while (table[h] >= 0)
		h = (h + 1) & mask;
	table[h] = (int16_t)slot;
}

static void CL_PredPtrHashRebuild(int16_t *table, uint32_t table_size, const void *arr, size_t elem_size, uint32_t count)
{
	uint32_t i;
	memset(table, 0xFF, table_size * sizeof(*table));
	for (i = 0; i < count; i++)
		CL_PredPtrHashInsert(table, table_size, CL_PredElemMobjAt0(arr, elem_size, i), i);
}

static int32_t CL_PredPtrHashFind(const int16_t *table, uint32_t table_size, const void *arr, size_t elem_size, uint32_t count, const mobj_t *mo)
{
	uint32_t mask, h;
	if (!mo || count == 0)
		return -1;
	mask = table_size - 1;
	h = CL_PredHashPtr(mo, mask);
	while (table[h] >= 0)
	{
		int32_t slot = table[h];
		if (CL_PredElemMobjAt0(arr, elem_size, (uint32_t)slot) == mo)
			return slot;
		h = (h + 1) & mask;
	}
	return -1;
}

static inline int32_t CL_PredFindRivalSlotByMobj(const mobj_t *mo, dboolean require_valid_pose)
{
	int32_t i;
	if (!mo)
		return -1;
	for (i = 0; i < CLPRED_MAX_EXTRAP_PLAYERS; i++)
	{
		if (!cl_pred.extrap_players[i].active)
			continue;
		if (require_valid_pose && !cl_pred.extrap_players[i].pose_new.valid)
			continue;
		if (cl_pred.extrap_players[i].mo == mo)
			return i;
	}
	return -1;
}

static inline void CL_PredGetRivalPredPose(int32_t slot, fixed_t *px, fixed_t *py, fixed_t *pz, angle_t *pang)
{
	*px = cl_pred.extrap_players[slot].pose_new.x + cl_pred.extrap_players[slot].smooth_err_x;
	*py = cl_pred.extrap_players[slot].pose_new.y + cl_pred.extrap_players[slot].smooth_err_y;
	*pz = cl_pred.extrap_players[slot].pose_new.z + cl_pred.extrap_players[slot].smooth_err_z;
	if (pang)
		*pang = cl_pred.extrap_players[slot].pose_new.angle + (angle_t)cl_pred.extrap_players[slot].smooth_err_drawangle;
}

static inline dboolean CL_PredApplyLuaPreBoost(player_t *p, mobj_t *mo, const cl_pred_lua_vis_t *lvis, fixed_t *saved_scale)
{
	*saved_scale = mo->scale;
	if (!lvis || P_PlayerInPain(p))
		return false;
	if (lvis->has_applyoffroad)
		p->applyoffroad = lvis->applyoffroad_override;
	if (lvis->has_dowaterrun)
		p->dowaterrun = lvis->dowaterrun_override;
	if (lvis->has_pre_accelboost)
		p->accelboost += lvis->pre_accelboost_delta;
	if (lvis->has_pre_scale && lvis->pre_scale_override > 0 && mo->scale > lvis->pre_scale_override)
	{
		mo->scale = lvis->pre_scale_override;
		return true;
	}
	return false;
}

static inline void CL_PredApplyLuaPostBoost(player_t *p, const cl_pred_lua_vis_t *lvis)
{
	if (!lvis || P_PlayerInPain(p))
		return;
	if (lvis->has_post_boostpower)
	{
		p->boostpower += lvis->post_boostpower_delta;
		if (p->boostpower < (FRACUNIT >> 2))
			p->boostpower = (FRACUNIT >> 2);
	}
	if (lvis->has_post_speedboost)
	{
		p->speedboost += lvis->post_speedboost_delta;
		if (p->speedboost < 0)
			p->speedboost = 0;
	}
	if (lvis->has_post_accelboost)
		p->accelboost += lvis->post_accelboost_delta;
	if (lvis->has_applyoffroad)
		p->applyoffroad = lvis->applyoffroad_override;
	if (lvis->has_dowaterrun)
		p->dowaterrun = lvis->dowaterrun_override;
}

// Mirrors the P_PlayerAfterThink ground and conveyor cleanup (SECTORSPECIALSAFTERTHINK order).
static inline void CL_PredApplyAfterThinkTail(player_t *p, mobj_t *mo)
{
	if (P_IsObjectOnGround(mo))
	{
		p->outrun = 0;
		mo->pmomz = 0;
	}
	if (p->onconveyor != 1 || !P_IsObjectOnGround(mo))
		p->onconveyor = 0;
}

static inline void CL_PredResetSmoothAndError(void)
{
	uint32_t i;
	CL_PredClearLocalSmoothErr();
	for (i = 0; i < CLPRED_MAX_EXTRAP_PLAYERS; i++)
		CL_PredClearRivalSmoothErr((int32_t)i);
	for (i = 0; i < cl_pred.extrap_count; i++)
	{
		cl_pred.extrap_items[i].smooth_err_x = 0;
		cl_pred.extrap_items[i].smooth_err_y = 0;
		cl_pred.extrap_items[i].smooth_err_z = 0;
		cl_pred.extrap_items[i].smooth_vel_x = 0;
		cl_pred.extrap_items[i].smooth_vel_y = 0;
		cl_pred.extrap_items[i].smooth_vel_z = 0;
	}
}

// Netcode: Sequence-matched sound/effect tracker: remembers which input seq already played a sound early
// so we can mute the exact same event when the server confirms it a few tics later
static void CL_PredSeqCueAdd(cl_pred_seq_cue_t *slots, uint32_t count, uint32_t seq, int32_t tag)
{
	uint32_t i, best = 0;

	if (seq == 0)
		return;

	for (i = 0; i < count; i++)
	{
		if (slots[i].seq == 0)
		{
			best = i;
			break;
		}
		if (SeqAfter(slots[best].seq, slots[i].seq))
			best = i;
	}

	slots[best].seq = seq;
	slots[best].tag = tag;
}

static dboolean CL_PredSeqCueMatch(cl_pred_seq_cue_t *slots, uint32_t count,
	uint32_t cur_seq, int32_t tag, dboolean check_tag,
	uint32_t before_tol, uint32_t after_tol, dboolean consume)
{
	uint32_t i;

	if (cur_seq == 0 || P_IsPredicting())
		return false;

	for (i = 0; i < count; i++)
	{
		int32_t diff;
		if (slots[i].seq == 0)
			continue;

		diff = (int32_t)(cur_seq - slots[i].seq);
		if (diff > (int32_t)after_tol)
		{
			slots[i].seq = 0;
			continue;
		}
		if (diff >= -(int32_t)before_tol)
		{
			if (!check_tag || slots[i].tag == tag)
			{
				if (consume)
					slots[i].seq = 0;
				return true;
			}
		}
	}

	return false;
}

static void CL_PredResetVisualState(void)
{
	cl_pred.shadow_valid = false;
	cl_pred.predicted_tics = 0;
	cl_pred.confirmed_dirty = false;
	cl_pred.last_delta_xy = 0;
	cl_pred.last_delta_z = 0;
	cl_pred.last_delta_angle = 0;
	cl_pred.pose_old.valid = false;
	cl_pred.pose_new.valid = false;
	cl_pred.last_head_seq = 0;
	cl_pred.last_hud_countdown_tic = 0;
	CL_PredClearLocalSmoothErr();
	cl_pred.in_confirmed_tic = false;
	cl_pred.emitting_pred_audio = false;
	cl_pred.recording_kart_bump = false;
	cl_pred.recording_step_seq = 0;
	cl_pred.recording_step_attack_edge = false;
	cl_pred.shadow_work_mo = NULL;
	cl_pred.real_console_mo = NULL;
	cl_pred.shadow_hazard_mo = NULL;
	cl_pred.real_hazard_mo = NULL;
	cl_pred.replay_ignored_mos = NULL;
	cl_pred.replay_ignored_count = NULL;
	cl_pred.replay_ignored_cap = 0;
	cl_pred.shadow_kart_overlap_cur = 0;
	cl_pred.prev_shadow_kart_overlap = 0;
	cl_pred.shadow_sound_event_count = 0;
	memset(cl_pred.played_sound_cues, 0, sizeof(cl_pred.played_sound_cues));
	cl_pred.played_sound_cue_next = 0;
	memset(cl_pred.auto_sound_cues, 0, sizeof(cl_pred.auto_sound_cues));
	cl_pred.auto_sound_cue_next = 0;
	memset(cl_pred.auto_sound_stops, 0, sizeof(cl_pred.auto_sound_stops));
	cl_pred.scratch_spawn_count = 0;
	cl_pred.pending_vfx_count = 0;
	memset(cl_pred.ghost_vfx, 0, sizeof(cl_pred.ghost_vfx));
	cl_pred.ghost_vfx_next = 0;
	memset(cl_pred.played_vfx_cues, 0, sizeof(cl_pred.played_vfx_cues));
	cl_pred.played_vfx_cue_next = 0;
	memset(cl_pred.auto_vfx_cues, 0, sizeof(cl_pred.auto_vfx_cues));
	cl_pred.auto_vfx_cue_next = 0;
	cl_pred.prev_shadow_laps = (playeringame[consoleplayer] ? players[consoleplayer].laps : 0);
	memset(cl_pred.lap_cues, 0, sizeof(cl_pred.lap_cues));
	cl_pred.prev_shadow_in_pain = false;
	cl_pred.prev_server_in_pain = false;
	cl_pred.pending_hide_count = 0;
	memset(cl_pred.item_hit_cues, 0, sizeof(cl_pred.item_hit_cues));
	memset(cl_pred.mine_cues, 0, sizeof(cl_pred.mine_cues));
	cl_pred.shadow_itembox_hit = NULL;
	cl_pred.shadow_itembox_seq = 0;
	memset(cl_pred.itembox_cues, 0, sizeof(cl_pred.itembox_cues));
	memset(cl_pred.broken_boxes, 0, sizeof(cl_pred.broken_boxes));
	memset(cl_pred.hit_hazards, 0, sizeof(cl_pred.hit_hazards));
	memset(cl_pred.ghost_projs, 0, sizeof(cl_pred.ghost_projs));
	cl_pred.ghost_proj_next = 0;
	cl_pred.pending_throw_count = 0;
	memset(cl_pred.played_throw_cues, 0, sizeof(cl_pred.played_throw_cues));
	cl_pred.played_throw_cue_next = 0;
	cl_pred.attached_count = 0;
	cl_pred.extrap_count = 0;
	cl_pred.locked_trail_count = 0;
	memset(cl_pred.locked_trail_hash, 0xFF, sizeof(cl_pred.locked_trail_hash));
	cl_pred.vis_owner_count = 0;
	memset(cl_pred.vis_owner_hash, 0xFF, sizeof(cl_pred.vis_owner_hash));
	cl_pred.launch_count = 0;
	cl_pred.extrap_child_count = 0;
	memset(cl_pred.extrap_dead, 0, sizeof(cl_pred.extrap_dead));
	memset(cl_pred.item_bump_cues, 0, sizeof(cl_pred.item_bump_cues));
	cl_pred.item_bump_cue_next = 0;
	cl_pred.near_hazard_count = 0;
	cl_pred.near_itembox_count = 0;
	memset(cl_pred.extrap_players, 0, sizeof(cl_pred.extrap_players));
	cl_pred.extrap_player_count = 0;
	cl_pred.rival_attached_count = 0;
	memset(cl_pred.lua_snap, 0, sizeof(cl_pred.lua_snap));
	memset(cl_pred.lua_vis, 0, sizeof(cl_pred.lua_vis));
	cl_pred.fast_catchup_tics = 0;
	memset(cl_pred.unlinked_followers, 0, sizeof(cl_pred.unlinked_followers));
	cl_pred.unlinked_follower_count = 0;
	cl_pred.last_vis_server_tic = 0;
	cl_pred.vis_coast_tics = 0;
	cl_pred.vis_coast_clean_tics = 0;
	cl_pred.last_vis_extrap_n = 0;
	cl_pred.last_item_vis_extrap_n = 0;
	cl_pred.vis_clock_rival = 0.0;
	cl_pred.vis_clock_item = 0.0;
	cl_pred.vis_clock_init = false;
	cl_pred.server_tic_stalled = false;
}

void CL_PredResetSession(void)
{
	RB_OnlineReset();
	memset(&cl_pred, 0, sizeof(cl_pred));
	memset(cl_pred.locked_trail_hash, 0xFF, sizeof(cl_pred.locked_trail_hash));
	memset(cl_pred.vis_owner_hash, 0xFF, sizeof(cl_pred.vis_owner_hash));
	cl_pred.next_seq = 1;
	cl_pred.proto_start_seq = 1;
}

void CL_PredResetState(void)
{
	RB_OnlineReset();
	cl_pred.queue_len = 0;
	cl_pred.last_leveltime = 0;
	CL_PredResetVisualState();
}

void CL_PredRecordInlineAckTic(tic_t tic, uint32_t seq)
{
	uint32_t slot;

	if (!client)
		return;

	slot = tic % BACKUPTICS;
	cl_pred.tic_ack_tic[slot] = tic;
	cl_pred.tic_ack_seq[slot] = seq;
	cl_pred.tic_ack_valid[slot] = true;
}

void CL_PredRecordInlineAckFlags(uint8_t flags)
{
	if (!client)
		return;

	cl_pred.ack_packets_recv++;
	if (flags & CLPRED_ACKF_UNDERRUN)
		cl_pred.server_underrun_flags++;
}

void CL_PredOnSplitscreenFallback(void)
{
	cl_pred.proto_start_seq = cl_pred.next_seq;
}

// Netcode: Assign a sequence number to our newly pressed local buttons and queue them for shadow replay
uint32_t CL_PredRecordOutgoingCmd(const ticcmd_t *cmd)
{
	uint32_t seq;
	int32_t i;

	if (!cmd)
		return 0;

	if (cl_pred.next_seq == 0)
	{
		cl_pred.next_seq = 1;
		cl_pred.proto_start_seq = 1;
	}

	seq = cl_pred.next_seq;
	cl_pred.next_seq = SeqNext(cl_pred.next_seq);
	cl_pred.last_sent_seq = seq;

	// Push into transmit history (index 0 = newest)
	for (i = CLPRED_MAX_CMDS - 1; i > 0; i--)
		cl_pred.tx_history[i] = cl_pred.tx_history[i - 1];
	cl_pred.tx_history[0].seq = seq;
	cl_pred.tx_history[0].cmd = *cmd;
	if (cl_pred.tx_count < CLPRED_MAX_CMDS)
		cl_pred.tx_count++;

	// Queue unconfirmed command; shadow replay runs once per frame inside CL_PredOnLocalTic()
	if (gamestate == GS_LEVEL && addedtogame && playeringame[consoleplayer] && leveltime >= 1)
	{
		if (cl_pred.queue_len >= CLPRED_QUEUE_CAP)
		{
			memmove(&cl_pred.queue[0], &cl_pred.queue[1], (CLPRED_QUEUE_CAP - 1) * sizeof(cl_pred.queue[0]));
			cl_pred.queue_len = CLPRED_QUEUE_CAP - 1;
			cl_pred.queue_overflows++;
		}

		cl_pred.queue[cl_pred.queue_len].seq = seq;
		cl_pred.queue[cl_pred.queue_len].client_leveltime = leveltime;
		cl_pred.queue[cl_pred.queue_len].cmd = *cmd;
		cl_pred.queue_len++;

		if (cl_pred.queue_len > cl_pred.max_in_flight)
			cl_pred.max_in_flight = cl_pred.queue_len;
	}

	return seq;
}

dboolean CL_PredUseEnhancedCmd(void)
{
	return (!splitscreen && cl_pred.tx_count > 0);
}

// Netcode: Gather our latest input plus recent backup copies to pack into the outgoing network packet
uint8_t CL_PredGetTxHistory(uint32_t *out_head_seq, ticcmd_t *out_cmds, uint8_t max_cmds)
{
	uint8_t want_repeat, want_count, count, k;
	uint32_t head_seq;

	if (!out_cmds || max_cmds == 0 || cl_pred.tx_count == 0)
	{
		if (out_head_seq)
			*out_head_seq = 0;
		return 0;
	}

	want_repeat = (uint8_t)CLAMP(cv_cl_netrepeatinput.value, 0, (int32_t)CLPRED_MAX_REPEAT);
	want_count = 1 + want_repeat;
	if (want_count > cl_pred.tx_count)
		want_count = cl_pred.tx_count;
	if (want_count > CLPRED_MAX_CMDS)
		want_count = CLPRED_MAX_CMDS;
	if (want_count > max_cmds)
		want_count = max_cmds;

	head_seq = cl_pred.tx_history[0].seq;
	count = 0;

	for (k = 0; k < want_count; k++)
	{
		uint32_t expected_seq = SeqPrev(head_seq, k);
		if (cl_pred.tx_history[k].seq != expected_seq)
			break;
		if (cl_pred.proto_start_seq != 0 && !SeqAtLeast(expected_seq, cl_pred.proto_start_seq))
			break;
		out_cmds[count++] = cl_pred.tx_history[k].cmd;
	}

	if (count == 0)
	{
		out_cmds[0] = cl_pred.tx_history[0].cmd;
		count = 1;
	}

	if (out_head_seq)
		*out_head_seq = head_seq;

	return count;
}

// Netcode: Remove old local inputs from our queue once the server has confirmed them
static void CL_PredPruneUpToSeq(uint32_t ack_seq)
{
	uint32_t keep_from = 0;

	if (ack_seq == 0 || cl_pred.queue_len == 0)
		return;

	while (keep_from < cl_pred.queue_len && !SeqAfter(cl_pred.queue[keep_from].seq, ack_seq))
		keep_from++;

	if (keep_from > 0)
	{
		uint32_t remaining = cl_pred.queue_len - keep_from;
		if (remaining > 0)
			memmove(&cl_pred.queue[0], &cl_pred.queue[keep_from], remaining * sizeof(cl_pred.queue[0]));
		cl_pred.queue_len = remaining;
	}
}

// =========================================================================
// Netcode: Read-only shadow kart physics replay
// Copies our server-confirmed kart into a temporary sandbox and replays our
// unconfirmed local button presses step-by-step using real BlanKart physics,
// restoring the real world bit-for-bit afterward so online sync never breaks.
// =========================================================================

// Netcode: Check whether it's safe to predict this kart (skip spectators, bots, zoomtubes, map resets, etc.)
static dboolean CL_PredIsPlayerEligible(const player_t *p)
{
	if (gamestate != GS_LEVEL || !p || !p->mo || P_MobjWasRemoved(p->mo))
		return false;
	if (p->playerstate != PST_LIVE || p->mo->health <= 0)
		return false;
	if (p->spectator || p->exiting || mapreset)
		return false;
	if (p->carry == CR_ZOOMTUBE || p->loop.radius != 0)
		return false;
	if (p->dashRingPullTics != 0 || p->dashRingPushTics != 0)
		return false;
	if (p->bot || K_PlayerUsesBotMovement(p))
		return false;
	// Netcode: Pause prediction if a Lua mod or script freezes or noclips this kart
	if (p->mo->flags & (MF_NOTHINK | MF_NOCLIP))
		return false;
	if (!p->mo->subsector || !p->mo->subsector->sector)
		return false;
	return true;
}

static void CL_PredDetachShadowMobj(mobj_t *mo, player_t *owner)
{
	mo->snext = NULL;
	mo->sprev = NULL;
	mo->blocknode = NULL;
	mo->touching_sectorlist = NULL;
	mo->thinker.prev = NULL;
	mo->thinker.next = NULL;
	mo->thinker.references = 0;
	mo->target = NULL;
	mo->tracer = NULL;
	mo->hnext = NULL;
	mo->hprev = NULL;
	mo->itnext = NULL;
	mo->bubbleplow = NULL;
	mo->player = owner;
}

static void CL_PredCapturePose(const player_t *p, const mobj_t *mo, cl_pred_pose_t *out);

// =========================================================================
// Netcode: BLua mod visual & boost-tweak preservation (100% generic, zero mod hardcoding)
// Compares each kart right before/after native C physics vs. after all Lua hooks finish:
//   - Any visual change made by a mod (Acrobatics spin, color flash, trick pose, rollangle,
//     squash/stretch, offsets) is carried onto the rendered predicted kart (local & rivals).
//   - Any boost/accel/scale tweak made by a mod (Acrobatics, Frontrun, UniStat, Microbalance)
//     is mirrored cleanly inside our read-only shadow replay for smoother mod driving.
//   - Any sudden non-pain velocity launch made by a mod triggers brief crisp visual catch-up.
// =========================================================================

static inline void CL_PredClearSnapFlags(cl_pred_lua_snap_t *snap)
{
	snap->pre_valid = false;
	snap->post_nat_valid = false;
	snap->post_luapt_valid = false;
	snap->has_nat_fullbright = false;
	snap->has_afterthink = false;
}

static inline cl_pred_lua_snap_t *CL_PredGetLuaSnap(const player_t *player, int32_t *out_pidx)
{
	int32_t pidx;
	if (P_IsPredicting() || !CL_PredIsClientNetgame() || gamestate != GS_LEVEL
		|| !player || !player->mo || P_MobjWasRemoved(player->mo))
	{
		return NULL;
	}
	pidx = (int32_t)(player - players);
	if (pidx < 0 || pidx >= MAXPLAYERS)
		return NULL;
	if (out_pidx)
		*out_pidx = pidx;
	return &cl_pred.lua_snap[pidx];
}

static inline dboolean CL_PredIsLaunchDelta(fixed_t dvx, fixed_t dvy, fixed_t dvz, fixed_t obj_scale)
{
	fixed_t scale = (obj_scale > 0) ? obj_scale : FRACUNIT;
	return (R_PointToDist2(dvx, dvy, 0, 0) >= FixedMul(10 * FRACUNIT, scale)
		|| abs(dvz) >= FixedMul(8 * FRACUNIT, scale));
}

void CL_PredCapturePreNativePlayer(player_t *player)
{
	cl_pred_lua_snap_t *snap = CL_PredGetLuaSnap(player, NULL);
	if (!snap)
		return;
	snap->pre_valid = true;
	snap->mo = player->mo;
	snap->pre_boostpower = player->boostpower;
	snap->pre_speedboost = player->speedboost;
	snap->pre_accelboost = player->accelboost;
	snap->pre_scale = player->mo->scale;
	snap->pre_momx = player->mo->momx;
	snap->pre_momy = player->mo->momy;
	snap->pre_momz = player->mo->momz;
	snap->pre_applyoffroad = (player->applyoffroad != false);
	snap->pre_dowaterrun = (player->dowaterrun != false);
}

void CL_PredCapturePostNativePlayer(player_t *player)
{
	cl_pred_lua_snap_t *snap = CL_PredGetLuaSnap(player, NULL);
	const mobj_t *mo;
	if (!snap)
		return;

	mo = player->mo;
	snap->post_nat_valid = true;
	snap->mo = player->mo;
	snap->nat_drawangle = player->drawangle;
	snap->nat_rollangle = mo->rollangle;
	snap->nat_pitch = mo->pitch;
	snap->nat_roll = mo->roll;
	snap->nat_sprite = mo->sprite;
	snap->nat_sprite2 = mo->sprite2;
	snap->nat_frame = mo->frame;
	snap->nat_color = mo->color;
	snap->nat_colorized = mo->colorized;
	snap->nat_spritexscale = mo->spritexscale;
	snap->nat_spriteyscale = mo->spriteyscale;
	snap->nat_spritexoffset = mo->spritexoffset;
	snap->nat_spriteyoffset = mo->spriteyoffset;
	snap->nat_sprxoff = mo->sprxoff;
	snap->nat_spryoff = mo->spryoff;
	snap->nat_sprzoff = mo->sprzoff;
	snap->nat_boostpower = player->boostpower;
	snap->nat_speedboost = player->speedboost;
	snap->nat_accelboost = player->accelboost;
	snap->nat_scale = mo->scale;
	snap->nat_momx = mo->momx;
	snap->nat_momy = mo->momy;
	snap->nat_momz = mo->momz;
	snap->nat_onground = P_IsObjectOnGround(mo);
	snap->nat_applyoffroad = (player->applyoffroad != false);
	snap->nat_dowaterrun = (player->dowaterrun != false);
	snap->post_luapt_valid = false;
	snap->luapt_changed_sprite = false;
	snap->luapt_launch = false;
}

void CL_PredCapturePostLuaPlayerThink(player_t *player)
{
	int32_t pidx = -1;
	cl_pred_lua_snap_t *snap = CL_PredGetLuaSnap(player, &pidx);
	const mobj_t *mo;

	if (!snap || !snap->post_nat_valid || snap->mo != player->mo)
		return;

	mo = player->mo;
	snap->post_luapt_valid = true;
	snap->luapt_changed_sprite = (mo->sprite != snap->nat_sprite
		|| mo->sprite2 != snap->nat_sprite2
		|| (mo->frame & FF_FRAMEMASK) != (snap->nat_frame & FF_FRAMEMASK));

	if (pidx == consoleplayer && !P_PlayerInPain(player))
		snap->luapt_launch = CL_PredIsLaunchDelta(mo->momx - snap->nat_momx, mo->momy - snap->nat_momy, mo->momz - snap->nat_momz, mo->scale);
}

void CL_PredCapturePostFullbrightPlayer(player_t *player)
{
	cl_pred_lua_snap_t *snap = CL_PredGetLuaSnap(player, NULL);
	const mobj_t *mo;

	if (!snap || snap->mo != player->mo)
		return;

	mo = player->mo;

	snap->nat_frame_bright = (mo->frame & FF_BRIGHTMASK);
	snap->has_nat_fullbright = true;
	snap->afterthink_sprite = mo->sprite;
	snap->afterthink_sprite2 = mo->sprite2;
	snap->afterthink_frame = mo->frame;
	snap->afterthink_momx = mo->momx;
	snap->afterthink_momy = mo->momy;
	snap->afterthink_momz = mo->momz;
	snap->has_afterthink = true;
}

void CL_PredFinalizeLuaDeltas(void)
{
	int32_t i;

	if (P_IsPredicting() || !CL_PredIsClientNetgame() || gamestate != GS_LEVEL)
		return;

	for (i = 0; i < MAXPLAYERS; i++)
	{
		cl_pred_lua_snap_t *snap = &cl_pred.lua_snap[i];
		cl_pred_lua_vis_t *vis = &cl_pred.lua_vis[i];
		const player_t *p = &players[i];
		const mobj_t *mo = playeringame[i] ? p->mo : NULL;
		dboolean prev_had_da, prev_air;
		int32_t prev_da;
		uint8_t prev_streak;

		if (!mo || P_MobjWasRemoved(mo) || !snap->post_nat_valid || snap->mo != mo)
		{
			memset(vis, 0, sizeof(*vis));
			CL_PredClearSnapFlags(snap);
			snap->prev_valid = false;
			continue;
		}

		prev_had_da = (vis->valid && vis->mo == mo && vis->has_drawangle_delta);
		prev_da = vis->drawangle_delta;
		prev_streak = vis->spin_streak;
		prev_air = vis->drawangle_airborne;

		memset(vis, 0, sizeof(*vis));
		vis->valid = true;
		vis->mo = p->mo;

		// 1. Kart spin / yaw visual override (e.g. Acrobatics trick spinning)
		{
			int32_t da_delta = (int32_t)(p->drawangle - snap->nat_drawangle);
			if (da_delta != 0)
			{
				vis->has_drawangle_delta = true;
				vis->drawangle_delta = da_delta;
				if (prev_had_da)
				{
					vis->drawangle_vel = (int32_t)((uint32_t)da_delta - (uint32_t)prev_da);
					vis->spin_streak = (prev_streak < 255) ? (uint8_t)(prev_streak + 1) : 255;
					vis->drawangle_airborne = prev_air || !snap->nat_onground;
				}
				else
				{
					vis->drawangle_vel = 0;
					vis->spin_streak = 1;
					vis->drawangle_airborne = !snap->nat_onground;
				}
			}
		}

#define DIFF_FIELD(flag, dst, cur, nat) \
		do { if ((cur) != (nat)) { vis->flag = true; vis->dst = (cur); } } while (0)
#define DIFF_CLAMPED(flag, dst, delta, lo, hi) \
		do { \
			fixed_t _d = (delta); \
			if (_d != 0) { vis->flag = true; vis->dst = CLAMP(_d, (lo), (hi)); } \
		} while (0)

		// 2. Roll/tilt/pitch visual overrides (e.g. MiniTech, barrel-roll & flip mods)
		DIFF_FIELD(has_rollangle, rollangle, mo->rollangle, snap->nat_rollangle);
		DIFF_FIELD(has_pitch,     pitch,     mo->pitch,     snap->nat_pitch);
		DIFF_FIELD(has_roll,      roll,      mo->roll,      snap->nat_roll);

		// 3. Sprite / animation frame / fullbright overrides (only when Lua PlayerThink/ThinkFrame/PostThinkFrame changed them,
		// not when native P_MobjThinker ticked the normal driving animation frame)
		if (snap->luapt_changed_sprite
			|| (snap->has_afterthink
				&& (mo->sprite != snap->afterthink_sprite
					|| mo->sprite2 != snap->afterthink_sprite2
					|| (mo->frame & FF_FRAMEMASK) != (snap->afterthink_frame & FF_FRAMEMASK))))
		{
			vis->has_sprite = true;
			vis->sprite = mo->sprite;
			vis->sprite2 = mo->sprite2;
			vis->frame = mo->frame;
		}
		{
			uint32_t nat_fb = snap->has_nat_fullbright ? snap->nat_frame_bright : (snap->nat_frame & FF_BRIGHTMASK);
			DIFF_FIELD(has_fullbright, frame_bright, mo->frame & FF_BRIGHTMASK, nat_fb);
		}

		// 4. Color & colorized flash overrides (e.g. Acrobatics trick sparkles & buff glows)
		DIFF_FIELD(has_color,     color,     mo->color,     snap->nat_color);
		DIFF_FIELD(has_colorized, colorized, mo->colorized, snap->nat_colorized);

		// 5. Squash/stretch & sprite offset overrides
		if (mo->spritexscale != snap->nat_spritexscale || mo->spriteyscale != snap->nat_spriteyscale)
		{
			vis->has_sprscale = true;
			vis->spritexscale = mo->spritexscale;
			vis->spriteyscale = mo->spriteyscale;
		}
		if (mo->spritexoffset != snap->nat_spritexoffset || mo->spriteyoffset != snap->nat_spriteyoffset)
		{
			vis->has_sproffset = true;
			vis->spritexoffset = mo->spritexoffset;
			vis->spriteyoffset = mo->spriteyoffset;
		}
		if (mo->sprxoff != snap->nat_sprxoff || mo->spryoff != snap->nat_spryoff || mo->sprzoff != snap->nat_sprzoff)
		{
			vis->has_sprxyzoff = true;
			vis->sprxoff = mo->sprxoff;
			vis->spryoff = mo->spryoff;
			vis->sprzoff = mo->sprzoff;
		}

		// 6. Temporary PreThinkFrame physics tweaks (e.g. UniStat accelboost, Microbalance Grow scale)
		if (snap->pre_valid && snap->prev_valid && snap->prev_mo == mo)
		{
			DIFF_CLAMPED(has_pre_accelboost, pre_accelboost_delta,
				snap->pre_accelboost - snap->prev_post_accelboost, -2 * FRACUNIT, 4 * FRACUNIT);

			if (snap->pre_scale != snap->prev_post_scale
				&& snap->pre_scale > 0
				&& snap->nat_scale == snap->pre_scale
				&& mo->scale != snap->pre_scale)
			{
				vis->has_pre_scale = true;
				vis->pre_scale_override = snap->pre_scale;
			}
			if (snap->pre_applyoffroad != snap->prev_post_applyoffroad)
			{
				vis->has_applyoffroad = true;
				vis->applyoffroad_override = snap->pre_applyoffroad;
			}
			if (snap->pre_dowaterrun != snap->prev_post_dowaterrun)
			{
				vis->has_dowaterrun = true;
				vis->dowaterrun_override = snap->pre_dowaterrun;
			}
		}

		// 7. Post-native Lua boost and per-tic terrain flag tweaks (e.g. Acrobatics, Frontrun, custom offroad/water-run)
		DIFF_CLAMPED(has_post_boostpower, post_boostpower_delta,
			p->boostpower - snap->nat_boostpower, -(FRACUNIT >> 1), 2 * FRACUNIT);
		DIFF_CLAMPED(has_post_speedboost, post_speedboost_delta,
			p->speedboost - snap->nat_speedboost, -(FRACUNIT >> 1), 2 * FRACUNIT);
		DIFF_CLAMPED(has_post_accelboost, post_accelboost_delta,
			p->accelboost - snap->nat_accelboost, -2 * FRACUNIT, 4 * FRACUNIT);
		if ((p->applyoffroad != false) != snap->nat_applyoffroad)
		{
			vis->has_applyoffroad = true;
			vis->applyoffroad_override = (p->applyoffroad != false);
		}
		if ((p->dowaterrun != false) != snap->nat_dowaterrun)
		{
			vis->has_dowaterrun = true;
			vis->dowaterrun_override = (p->dowaterrun != false);
		}

#undef DIFF_FIELD
#undef DIFF_CLAMPED

		// 8. Sudden Lua velocity launch/jump detection across exact Lua hook boundaries
		// so native gravity, friction, and springs never false-trigger
		if (i == consoleplayer && !P_PlayerInPain(p))
		{
			dboolean lua_launched = snap->luapt_launch;
			if (!lua_launched && snap->pre_valid && snap->prev_valid && snap->prev_mo == mo)
				lua_launched = CL_PredIsLaunchDelta(snap->pre_momx - snap->prev_post_momx, snap->pre_momy - snap->prev_post_momy, snap->pre_momz - snap->prev_post_momz, mo->scale);
			if (!lua_launched && snap->has_afterthink)
				lua_launched = CL_PredIsLaunchDelta(mo->momx - snap->afterthink_momx, mo->momy - snap->afterthink_momy, mo->momz - snap->afterthink_momz, mo->scale);
			if (lua_launched)
				cl_pred.fast_catchup_tics = 6;
		}

		// Save end-of-tic values for next tic's PreThinkFrame delta check
		snap->prev_valid = true;
		snap->prev_mo = p->mo;
		snap->prev_post_boostpower = p->boostpower;
		snap->prev_post_speedboost = p->speedboost;
		snap->prev_post_accelboost = p->accelboost;
		snap->prev_post_scale = mo->scale;
		snap->prev_post_momx = mo->momx;
		snap->prev_post_momy = mo->momy;
		snap->prev_post_momz = mo->momz;
		snap->prev_post_applyoffroad = (p->applyoffroad != false);
		snap->prev_post_dowaterrun = (p->dowaterrun != false);
		CL_PredClearSnapFlags(snap);
	}
}

// Netcode: Layer any Lua-modified kart visuals (spins, colors, poses, tilts, squash/stretch)
// back onto a predicted pose so native C shadow replay never erases mod animations
static void CL_PredApplyLuaVisualOverrides(
	int32_t pidx,
	const player_t *conf_p,
	const player_t *shadow_p,
	const mobj_t *shadow_mo,
	uint32_t lead_tics,
	cl_pred_pose_t *pose)
{
	const cl_pred_lua_vis_t *vis;
	dboolean fresh_native_pain, fresh_native_pogo, fresh_native_color;

	if (!pose || !pose->valid || pidx < 0 || pidx >= MAXPLAYERS
		|| !conf_p || !conf_p->mo || !shadow_p || !shadow_mo)
	{
		return;
	}

	vis = &cl_pred.lua_vis[pidx];
	if (!vis->valid || vis->mo != conf_p->mo)
		return;

	// If the predicted shadow kart freshly entered a native override state, let native C win immediately
	fresh_native_pain = (P_PlayerInPain(shadow_p) && !P_PlayerInPain(conf_p));
	fresh_native_pogo = (shadow_p->pogospring != 0 && conf_p->pogospring == 0);
	fresh_native_color = ((shadow_p->invincibilitytimer && !conf_p->invincibilitytimer)
		|| (shadow_p->growshrinktimer != 0 && conf_p->growshrinktimer == 0)
		|| (shadow_p->ringboost && !conf_p->ringboost));

	// Spin / yaw visual override + smooth spin catch-up + instant landing stop for airborne spins
	if (vis->has_drawangle_delta && !fresh_native_pain && !fresh_native_pogo)
	{
		dboolean landed_early = (vis->drawangle_airborne && P_IsObjectOnGround(shadow_mo));
		if (!landed_early)
		{
			int32_t delta = vis->drawangle_delta;
			if (vis->spin_streak >= 2 && vis->drawangle_vel != 0
				&& abs(vis->drawangle_vel) <= (int32_t)ANGLE_90 && lead_tics > 0)
			{
				uint32_t clamp_lead = min(lead_tics, 6u);
				delta += (int32_t)((int64_t)vis->drawangle_vel * (int64_t)clamp_lead);
			}
			pose->drawangle += (angle_t)delta;
		}
	}

	if (vis->has_rollangle && !fresh_native_pain)
		pose->rollangle = vis->rollangle;
	if (vis->has_pitch && !fresh_native_pain)
		pose->pitch = vis->pitch;
	if (vis->has_roll && !fresh_native_pain)
		pose->roll = vis->roll;

	if (vis->has_sprite && !fresh_native_pain)
	{
		pose->sprite = vis->sprite;
		pose->sprite2 = vis->sprite2;
		pose->frame = (pose->frame & ~FF_FRAMEMASK) | (vis->frame & FF_FRAMEMASK);
	}
	if (vis->has_fullbright && !fresh_native_color)
	{
		pose->frame = (pose->frame & ~FF_BRIGHTMASK) | (vis->frame_bright & FF_BRIGHTMASK);
	}

	if (!fresh_native_color)
	{
		if (vis->has_color)
			pose->color = vis->color;
		if (vis->has_colorized)
			pose->colorized = vis->colorized;
	}

	if (vis->has_sprscale && !fresh_native_pain)
	{
		pose->spritexscale = vis->spritexscale;
		pose->spriteyscale = vis->spriteyscale;
	}
	if (vis->has_sproffset)
	{
		pose->spritexoffset = vis->spritexoffset;
		pose->spriteyoffset = vis->spriteyoffset;
	}
	if (vis->has_sprxyzoff)
	{
		pose->sprxoff = vis->sprxoff;
		pose->spryoff = vis->spryoff;
		pose->sprzoff = vis->sprzoff;
	}
}

static void CL_PredCollectStepGhostVfx(uint32_t step_seq, dboolean attack_edge, const mobj_t *work_mo);

static dboolean CL_PredIsCosmeticRngClass(pr_class_t c)
{
	switch (c)
	{
		case PR_DECORATION:
		case PR_LIGHTS:
		case PR_TERRAIN:
		case PR_BUBBLE:
		case PR_RANDOMANIM:
		case PR_RANDOMSTATE:
		case PR_SFX:
		case PR_SFX_TOUCHWATER:
		case PR_SFX_ALT:
		case PR_VOICES:
		case PR_BOSSSCREAM:
		case PR_EXPLOSION:
		case PR_SMOLDERING:
		case PR_SPARKLE:
		case PR_ITEM_BOOST:
		case PR_ITEM_DEBRIS:
		case PR_ITEM_RINGS:
			return true;
		default:
			return false;
	}
}

// Netcode: Debug-only sync check (cl_movement_debug 2): hashes every OTHER active player's
// state and shared match counters before and after local prediction to confirm nothing leaked.
static uint64_t CL_PredHashOtherPlayersState(void)
{
	uint64_t h = 14695981039346656037ULL;
	int32_t i;

	h = (h ^ (uint64_t)gamestate) * 1099511628211ULL;
	h = (h ^ (uint64_t)leveltime) * 1099511628211ULL;
	h = (h ^ (uint64_t)numgotboxes) * 1099511628211ULL;

	for (i = 0; i < MAXPLAYERS; i++)
	{
		const uint8_t *bytes;
		size_t b;
		if (i == consoleplayer || !playeringame[i])
			continue;
		bytes = (const uint8_t *)&players[i];
		for (b = 0; b < sizeof(player_t); b++)
			h = (h ^ (uint64_t)bytes[b]) * 1099511628211ULL;
	}
	return h;
}

// Netcode: Core shadow simulator: temporarily steps an isolated copy of our kart forward through
// our unconfirmed local button presses using BlanKart's real movement, collision, damage, and bounce
// rules, then restores the real server-confirmed player, random seeds, and map state untouched.
static void CL_PredReplayOnConsolePlayer(
	const player_t *base_player,
	const mobj_t *base_mo,
	sector_t *const *init_secs,
	int32_t init_sec_count,
	tic_t start_leveltime,
	const ticcmd_t *cmds,
	const uint32_t *cmd_seqs,
	uint32_t count,
	dboolean allow_dynamic_extrap,
	uint32_t recon_steps,
	cl_pred_pose_t *out_recon_pose,
	player_t *out_player,
	mobj_t *out_mo,
	mobj_t **out_hit_box,
	uint32_t *out_box_seq)
{
	player_t saved_player;
	mobj_t work_mo;
	tic_t saved_leveltime;
	uint32_t saved_rng[PRNUMCLASS];
	uint32_t k;
	const mobj_t *ignored_mos[24];
	uint32_t ignored_count = 0;
	mobj_t *hit_box = NULL;
	uint32_t box_seq = 0;
	dboolean check_watchdog = (cv_cl_movement_debug.value >= 2);
	uint64_t pre_state_hash = 0;

	I_Assert(!cl_pred_active_flag);
	I_Assert(base_player != NULL && base_mo != NULL && out_player != NULL && out_mo != NULL);

	if (check_watchdog)
		pre_state_hash = CL_PredHashOtherPlayersState();

	saved_player = players[consoleplayer];
	saved_leveltime = leveltime;
	CL_PredSaveRng(saved_rng);

	cl_pred_active_flag = true;
	P_PredPushMapState();

	if (init_secs != NULL && init_sec_count > 0)
		P_PredInitTouchingSectorsFromList(init_secs, init_sec_count);
	else
		P_PredInitTouchingSectorsFromMobj(base_mo);

	// Run on a temporary copy of our local player with all external object links cleared so
	// shields, orbiting items, and other players in the real world can never be reached or changed.
	players[consoleplayer] = *base_player;
	players[consoleplayer].shieldtracer = NULL;
	players[consoleplayer].arrowbullet = NULL;
	work_mo = *base_mo;
	CL_PredDetachShadowMobj(&work_mo, &players[consoleplayer]);
	players[consoleplayer].mo = &work_mo;
	cl_pred.shadow_work_mo = &work_mo;
	cl_pred.real_console_mo = base_mo;
	cl_pred.replay_ignored_mos = ignored_mos;
	cl_pred.replay_ignored_count = &ignored_count;
	cl_pred.replay_ignored_cap = 24;

	const cl_pred_lua_vis_t *lvis = (allow_dynamic_extrap
		&& cl_pred.lua_vis[consoleplayer].valid
		&& cl_pred.lua_vis[consoleplayer].mo == base_mo)
		? &cl_pred.lua_vis[consoleplayer] : NULL;

	if (out_recon_pose && recon_steps == 0)
		CL_PredCapturePose(&players[consoleplayer], &work_mo, out_recon_pose);

	for (k = 0; k < count; k++)
	{
		ticcmd_t *pcmd = &players[consoleplayer].cmd;
		fixed_t prev_x = work_mo.x, prev_y = work_mo.y;
		uint32_t step_seq = cmd_seqs ? cmd_seqs[k] : 0;
		fixed_t saved_pre_scale = work_mo.scale;
		dboolean applied_pre_scale = false;
		leveltime = start_leveltime + k;
		cl_pred.recording_step_seq = step_seq;
		cl_pred.recording_step_attack_edge = ((cmds[k].buttons & BT_ATTACK) != 0
			&& !(players[consoleplayer].oldcmd.buttons & BT_ATTACK));
		cl_pred.scratch_spawn_count = 0;

		*pcmd = cmds[k];
		pcmd->latency = min(((leveltime & TICCMD_LATENCYMASK) - pcmd->latency) & TICCMD_LATENCYMASK, MAXPREDICTTICS - 1);

		// Netcode: Mirror temporary PreThinkFrame and post-native Lua mod boost tweaks
		applied_pre_scale = CL_PredApplyLuaPreBoost(&players[consoleplayer], &work_mo, lvis, &saved_pre_scale);
		P_PredClearCrossedFinishLines();
		P_PredPlayerThink(&players[consoleplayer]);
		if (applied_pre_scale)
			work_mo.scale = saved_pre_scale;
		CL_PredApplyLuaPostBoost(&players[consoleplayer], lvis);

		// Automatic 0ms forward throw preview captured at exact post-PlayerThink state
		if (allow_dynamic_extrap && cl_pred.recording_kart_bump && cl_pred.recording_step_attack_edge
			&& !P_PlayerInPain(&players[consoleplayer]))
		{
			CL_PredTryRecordLocalThrow(&players[consoleplayer], &work_mo, step_seq);
		}

		// Mirror THINK_MAIN surface thinkers (carrying conveyors, sector/FOF friction, wind/water pushers)
		P_PredApplySurfaceThinkers(&work_mo);
		P_PredPlayerMobjThink(&work_mo);

		if (allow_dynamic_extrap)
		{
			mobj_t *sbox = NULL;
			K_PredApplyNewKartCollision(&players[consoleplayer], k);
			CL_PredCheckShadowItemImpact(&players[consoleplayer], k, step_seq,
				ignored_mos, &ignored_count, 24, &sbox);
			if (sbox && !hit_box)
			{
				hit_box = sbox;
				box_seq = step_seq;
			}
		}

		CL_PredApplyAfterThinkTail(&players[consoleplayer], &work_mo);

		// Read-only static ground dash panel & finish-line prediction
		P_PredCheckDashPanels(&players[consoleplayer]);
		P_PredCheckFinishLine(&players[consoleplayer], prev_x, prev_y);

		if (cl_pred.recording_kart_bump && cl_pred.scratch_spawn_count > 0)
			CL_PredCollectStepGhostVfx(step_seq, cl_pred.recording_step_attack_edge, &work_mo);

		players[consoleplayer].oldcmd = *pcmd;

		if (out_recon_pose && (k + 1) == recon_steps)
		{
			CL_PredCapturePose(&players[consoleplayer], &work_mo, out_recon_pose);
			if (allow_dynamic_extrap)
				CL_PredApplyLuaVisualOverrides(consoleplayer, base_player, &players[consoleplayer], &work_mo, recon_steps, out_recon_pose);
		}
	}
	cl_pred.recording_step_seq = 0;
	cl_pred.recording_step_attack_edge = false;
	cl_pred.shadow_work_mo = NULL;
	cl_pred.real_console_mo = NULL;
	cl_pred.replay_ignored_mos = NULL;
	cl_pred.replay_ignored_count = NULL;
	cl_pred.replay_ignored_cap = 0;
	cl_pred.scratch_spawn_count = 0;

	*out_player = players[consoleplayer];
	*out_mo = work_mo;
	out_player->mo = out_mo;
	out_mo->player = out_player;
	if (out_hit_box)
		*out_hit_box = hit_box;
	if (out_box_seq)
		*out_box_seq = box_seq;

	P_PredPopMapState();
	cl_pred_active_flag = false;

	// Restore authoritative player state and leveltime bit-for-bit
	players[consoleplayer] = saved_player;
	leveltime = saved_leveltime;

	// Restore all random number seeds; cosmetic classes may advance only during live visual replay
	CL_PredRestoreRng(saved_rng, cl_pred.recording_kart_bump, true);

	if (check_watchdog)
	{
		uint64_t post_state_hash = CL_PredHashOtherPlayersState();
		if (post_state_hash != pre_state_hash)
		{
			cl_pred.state_violations++;
			CONS_Alert(CONS_WARNING, "[CL_PRED] Sync watchdog: shared state mutated during prediction! (%016llx -> %016llx)\n",
				(unsigned long long)pre_state_hash, (unsigned long long)post_state_hash);
#ifdef PARANOIA
			I_Error("[CL_PRED] Sync watchdog: shared state mutated during prediction!");
#endif
		}
	}
}

static void CL_PredCapturePose(const player_t *p, const mobj_t *mo, cl_pred_pose_t *out)
{
	out->valid = true;
	out->x = mo->x;
	out->y = mo->y;
	out->z = mo->z;
	out->scale = mo->scale;
	out->radius = mo->radius;
	out->height = mo->height;
	out->spritexscale = mo->spritexscale;
	out->spriteyscale = mo->spriteyscale;
	out->spritexoffset = mo->spritexoffset;
	out->spriteyoffset = mo->spriteyoffset;
	out->sprxoff = mo->sprxoff;
	out->spryoff = mo->spryoff;
	out->sprzoff = mo->sprzoff;
	out->crash_zoffset = p->crash_zoffset;
	out->angle = mo->angle;
	out->drawangle = p->drawangle;
	out->rollangle = mo->rollangle;
	out->pitch = mo->pitch;
	out->roll = mo->roll;
	out->slopepitch = mo->slopepitch;
	out->sloperoll = mo->sloperoll;
	out->sprite = mo->sprite;
	out->sprite2 = mo->sprite2;
	out->frame = mo->frame;
	out->renderflags2 = mo->renderflags2;
	out->rollingxoffset = mo->rollingxoffset;
	out->rollingyoffset = mo->rollingyoffset;
	out->color = mo->color;
	out->colorized = mo->colorized;
	out->subsector = mo->subsector;
}

// Netcode: Rebuild our predicted shadow kart from the latest server state + queued local inputs (in a single pass)
static void CL_PredRefreshShadowPhysics(dboolean capture_recon, uint32_t recon_steps, cl_pred_pose_t *out_recon_pose)
{
	const player_t *p;
	uint32_t maxtics, n, i;
	ticcmd_t cmds[CLPRED_QUEUE_CAP];
	uint32_t cmd_seqs[CLPRED_QUEUE_CAP];

	if (!CL_PredIsEnabled() || cv_cl_movement_maxtics.value <= 0
		|| !addedtogame || !playeringame[consoleplayer])
	{
		CL_PredResetVisualState();
		return;
	}

	p = &players[consoleplayer];
	if (!CL_PredIsPlayerEligible(p))
	{
		CL_PredResetVisualState();
		return;
	}

	maxtics = (uint32_t)cv_cl_movement_maxtics.value;
	n = min(cl_pred.queue_len, maxtics);
	if (n > CLPRED_QUEUE_CAP)
		n = CLPRED_QUEUE_CAP;

	{
		uint32_t prefix = cl_pred.rb_active ? cl_pred.rb_prefix_tics : 0;
		if (prefix >= n)
			n = 0;
		else
			n -= prefix;

		if (recon_steps > n)
			recon_steps = n;

		if (n == 0)
		{
			cl_pred.shadow_player = *p;
			cl_pred.shadow_mo = *p->mo;
			CL_PredDetachShadowMobj(&cl_pred.shadow_mo, &cl_pred.shadow_player);
			cl_pred.shadow_player.mo = &cl_pred.shadow_mo;
			cl_pred.shadow_valid = true;
			cl_pred.pending_hide_count = 0;
			cl_pred.shadow_itembox_hit = NULL;
			cl_pred.shadow_itembox_seq = 0;
			cl_pred.shadow_kart_overlap_cur = 0;
			cl_pred.shadow_sound_event_count = 0;
			cl_pred.pending_vfx_count = 0;
			cl_pred.predicted_tics = 0;
			cl_pred.last_delta_xy = 0;
			cl_pred.last_delta_z = 0;
			cl_pred.last_delta_angle = 0;
			if (capture_recon && out_recon_pose)
				CL_PredCapturePose(&cl_pred.shadow_player, &cl_pred.shadow_mo, out_recon_pose);
			return;
		}

		for (i = 0; i < n; i++)
		{
			cmds[i] = cl_pred.queue[prefix + i].cmd;
			cmd_seqs[i] = cl_pred.queue[prefix + i].seq;
		}
	}

	cl_pred.shadow_kart_overlap_cur = 0;
	cl_pred.shadow_sound_event_count = 0;
	cl_pred.pending_vfx_count = 0;
	cl_pred.pending_throw_count = 0;
	cl_pred.pending_hide_count = 0;
	cl_pred.recording_kart_bump = true;
	CL_PredReplayOnConsolePlayer(p, p->mo, NULL, 0, leveltime, cmds, cmd_seqs, n, true,
		recon_steps, capture_recon ? out_recon_pose : NULL,
		&cl_pred.shadow_player, &cl_pred.shadow_mo,
		&cl_pred.shadow_itembox_hit, &cl_pred.shadow_itembox_seq);
	cl_pred.recording_kart_bump = false;

	cl_pred.shadow_valid = true;
	cl_pred.predicted_tics = n;
	cl_pred.shadow_replays++;
	cl_pred.last_delta_xy = R_PointToDist2(cl_pred.shadow_mo.x, cl_pred.shadow_mo.y, p->mo->x, p->mo->y);
	cl_pred.last_delta_z = abs(cl_pred.shadow_mo.z - p->mo->z);
	cl_pred.last_delta_angle = (angle_t)abs((int32_t)(cl_pred.shadow_mo.angle - p->mo->angle));
}

// Netcode: Compare where we predicted we'd be vs where the server says we are; store the gap so visual smoothing blends it away
static void CL_PredApplyReconcilePose(const player_t *p, const cl_pred_pose_t *recon_pose)
{
	dboolean force_snap;

	if (!cl_pred.pose_new.valid || !recon_pose || !recon_pose->valid)
		return;

	force_snap = (!cv_cl_movement_smooth.value || p->mo->resetinterp);
	if (force_snap)
	{
		cl_pred.pose_old = *recon_pose;
		cl_pred.pose_new = *recon_pose;
		CL_PredClearLocalSmoothErr();
		cl_pred.smooth_snaps++;
		return;
	}

	{
		const dboolean server_in_pain = P_PlayerInPain(p);
		const dboolean shadow_in_pain = (cl_pred.shadow_valid && P_PlayerInPain(&cl_pred.shadow_player));
		const dboolean in_pain = (server_in_pain || shadow_in_pain || cl_pred.prev_shadow_in_pain);
		const dboolean spin_handoff = ((server_in_pain && !cl_pred.prev_server_in_pain && cl_pred.prev_shadow_in_pain)
			|| (!server_in_pain && !shadow_in_pain && cl_pred.prev_shadow_in_pain));
		const fixed_t snap_limit = in_pain ? CLPRED_PAIN_SNAP_THRESHOLD : CLPRED_SNAP_THRESHOLD;
		fixed_t dx = cl_pred.pose_new.x - recon_pose->x;
		fixed_t dy = cl_pred.pose_new.y - recon_pose->y;
		fixed_t dz = cl_pred.pose_new.z - recon_pose->z;
		int32_t dang = (int32_t)(cl_pred.pose_new.angle - recon_pose->angle);
		int32_t ddang = spin_handoff ? 0 : (int32_t)(cl_pred.pose_new.drawangle - recon_pose->drawangle);

		if (spin_handoff)
			cl_pred.smooth_err_drawangle = 0;

		if (dx || dy || dz || dang || ddang)
		{
			fixed_t err_xy = R_PointToDist2(dx, dy, 0, 0);
			if (err_xy > cl_pred.max_reconcile_xy)
				cl_pred.max_reconcile_xy = err_xy;

			if (err_xy > snap_limit || abs(dz) > snap_limit)
			{
				cl_pred.pose_old = *recon_pose;
				cl_pred.pose_new = *recon_pose;
				CL_PredClearLocalSmoothErr();
				cl_pred.smooth_snaps++;
				R_ResetViewInterpolation(1);
			}
			else
			{
				// Clamp the correction offset cleanly so both endpoints stay lined up with zero jump
				fixed_t new_ex = CLAMP(cl_pred.smooth_err_x + dx, -snap_limit, snap_limit);
				fixed_t new_ey = CLAMP(cl_pred.smooth_err_y + dy, -snap_limit, snap_limit);
				fixed_t new_ez = CLAMP(cl_pred.smooth_err_z + dz, -snap_limit, snap_limit);
				fixed_t adx = new_ex - cl_pred.smooth_err_x;
				fixed_t ady = new_ey - cl_pred.smooth_err_y;
				fixed_t adz = new_ez - cl_pred.smooth_err_z;
				// Shortest signed angle difference (prevents stacked angle overflow / long-way-around decay)
				int32_t new_eang = (int32_t)((angle_t)(cl_pred.smooth_err_angle + dang));
				int32_t new_edang = (int32_t)((angle_t)(cl_pred.smooth_err_drawangle + ddang));

				cl_pred.pose_old.x -= adx;
				cl_pred.pose_old.y -= ady;
				cl_pred.pose_old.z -= adz;
				cl_pred.pose_old.angle -= (angle_t)dang;
				cl_pred.pose_old.drawangle -= (angle_t)ddang;

				// [Netcode] Keep camera[0] and pview interpolation strictly paired with cam_smooth_err:
				// - Third-person normal: shift camera & pview by -adx, add +adx to cam_smooth_err, smooth focus yaw
				// - Third-person in_pain: decouple camera & do NOT touch cam_smooth_err (prevents forward teleport on hit!)
				// - First-person (normal or in_pain): shift pview pos & yaw by -adx/-dang and add to cam_smooth_err
				if (displayplayers[0] == consoleplayer)
				{
					if (!camera[0].chase)
					{
						fixed_t new_cx = CLAMP(cl_pred.cam_smooth_err_x + dx, -snap_limit, snap_limit);
						fixed_t new_cy = CLAMP(cl_pred.cam_smooth_err_y + dy, -snap_limit, snap_limit);
						fixed_t new_cz = CLAMP(cl_pred.cam_smooth_err_z + dz, -snap_limit, snap_limit);
						fixed_t acdx = new_cx - cl_pred.cam_smooth_err_x;
						fixed_t acdy = new_cy - cl_pred.cam_smooth_err_y;
						fixed_t acdz = new_cz - cl_pred.cam_smooth_err_z;
						int32_t new_cang = (int32_t)((angle_t)(cl_pred.cam_smooth_err_angle + dang));

						R_PredShiftViewInterpolation(0, -acdx, -acdy, -acdz, (angle_t)(-dang));
						cl_pred.cam_smooth_err_x = new_cx;
						cl_pred.cam_smooth_err_y = new_cy;
						cl_pred.cam_smooth_err_z = new_cz;
						cl_pred.cam_smooth_err_angle = new_cang;
					}
					else if (!in_pain)
					{
						fixed_t new_cx = CLAMP(cl_pred.cam_smooth_err_x + dx, -snap_limit, snap_limit);
						fixed_t new_cy = CLAMP(cl_pred.cam_smooth_err_y + dy, -snap_limit, snap_limit);
						fixed_t new_cz = CLAMP(cl_pred.cam_smooth_err_z + dz, -snap_limit, snap_limit);
						fixed_t acdx = new_cx - cl_pred.cam_smooth_err_x;
						fixed_t acdy = new_cy - cl_pred.cam_smooth_err_y;
						fixed_t acdz = new_cz - cl_pred.cam_smooth_err_z;
						int32_t new_cang = (int32_t)((angle_t)(cl_pred.cam_smooth_err_angle + dang));

						camera[0].x -= acdx;
						camera[0].y -= acdy;
						camera[0].z -= acdz;
						camera[0].old_x -= acdx;
						camera[0].old_y -= acdy;
						camera[0].old_z -= acdz;
						R_PredShiftViewInterpolation(0, -acdx, -acdy, -acdz, 0);
						cl_pred.cam_smooth_err_x = new_cx;
						cl_pred.cam_smooth_err_y = new_cy;
						cl_pred.cam_smooth_err_z = new_cz;
						cl_pred.cam_smooth_err_angle = CLAMP(new_cang, -(int32_t)ANGLE_90, (int32_t)ANGLE_90);
					}
				}

				cl_pred.pose_new = *recon_pose;

				cl_pred.smooth_err_x = new_ex;
				cl_pred.smooth_err_y = new_ey;
				cl_pred.smooth_err_z = new_ez;
				cl_pred.smooth_err_angle = new_eang;
				cl_pred.smooth_err_drawangle = new_edang;
				cl_pred.smooth_reconciles++;
			}
		}
		else
		{
			cl_pred.pose_new = *recon_pose;
		}
	}
}

// Netcode: Called right before a server-confirmed tic runs so sound/VFX deduplication knows its exact input sequence number
void CL_PredBeginConfirmedTic(tic_t executed_tic)
{
	uint32_t slot;

	if (!CL_PredIsClientNetgame())
	{
		cl_pred.cur_confirmed_seq = 0;
		cl_pred.in_confirmed_tic = false;
		return;
	}

	cl_pred.in_confirmed_tic = true;
	slot = executed_tic % BACKUPTICS;
	if (cl_pred.tic_ack_valid[slot] && cl_pred.tic_ack_tic[slot] == executed_tic)
		cl_pred.cur_confirmed_seq = cl_pred.tic_ack_seq[slot];
	else
		cl_pred.cur_confirmed_seq = cl_pred.confirmed_seq;
}

// Netcode: Called right after a server-confirmed tic finishes: drops confirmed inputs from our queue and flags reconciliation
void CL_PredOnConfirmedTic(tic_t executed_tic, const ticcmd_t *confirmed_cmd)
{
	uint32_t slot;
	const player_t *p;

	(void)confirmed_cmd;
	cl_pred.in_confirmed_tic = false;

	if (!client || !netgame || demo.playback)
		return;

	if (gamestate != GS_LEVEL || !addedtogame || !playeringame[consoleplayer]
		|| leveltime == 0 || leveltime < cl_pred.last_leveltime)
	{
		CL_PredResetState();
		cl_pred.last_leveltime = (gamestate == GS_LEVEL) ? leveltime : 0;
		return;
	}

	cl_pred.last_leveltime = leveltime;
	slot = executed_tic % BACKUPTICS;

	if (!splitscreen && cl_pred.tic_ack_valid[slot] && cl_pred.tic_ack_tic[slot] == executed_tic)
	{
		uint32_t ack_seq = cl_pred.tic_ack_seq[slot];
		cl_pred.tic_ack_valid[slot] = false;

		if (ack_seq != 0 && SeqAfter(ack_seq, cl_pred.confirmed_seq))
		{
			cl_pred.confirmed_seq = ack_seq;
			CL_PredPruneUpToSeq(ack_seq);
		}
		else if (ack_seq != 0 && ack_seq == cl_pred.confirmed_seq)
		{
			// Server repeated last_exec_seq (underrun) — prune nothing, queue stays exact
			CL_PredPruneUpToSeq(ack_seq);
		}

		cl_pred.exact_ack_ticks++;
	}
	else if (!splitscreen && cl_pred.queue_len > 0 && cl_pred.exact_ack_ticks > 0)
	{
		cl_pred.missing_ack_ticks++;

		// Safety guard against unbounded queue growth if inline ACKs were skipped
		if (cl_pred.queue_len > 28)
		{
			uint32_t drop = cl_pred.queue_len - 20;
			memmove(&cl_pred.queue[0], &cl_pred.queue[drop], 20 * sizeof(cl_pred.queue[0]));
			cl_pred.queue_len = 20;
		}
	}

	p = &players[consoleplayer];
	if (cv_cl_movement.value && !splitscreen && CL_PredIsPlayerEligible(p))
	{
		// Defer single-pass extrap + reconcile + shadow replay to CL_PredOnLocalTic() right after TryRunTics()
		cl_pred.confirmed_dirty = true;
	}
	else
	{
		CL_PredResetVisualState();
	}

	if (cv_cl_movement_debug.value >= 2 && (executed_tic % TICRATE) == 0)
	{
		cl_pred.last_debug_log_tic = executed_tic;
	}
}

dboolean CL_PredIsRecordingVisuals(void)
{
	return (cl_pred_active_flag && cl_pred.recording_kart_bump && !dedicated && rendermode != render_none);
}

static dboolean CL_PredIsScratchMobj(const void *p)
{
	const uintptr_t addr = (uintptr_t)p;
	const uintptr_t base = (uintptr_t)&cl_pred.scratch_spawns[0];
	const uintptr_t end = base + sizeof(cl_pred.scratch_spawns);
	return (p == &cl_pred.scratch_sink_mo) || (addr >= base && addr < end);
}

static dboolean CL_PredIsGhostMobj(const void *p)
{
	const uintptr_t addr = (uintptr_t)p;
	const uintptr_t vbase = (uintptr_t)&cl_pred.ghost_vfx[0];
	const uintptr_t vend = vbase + sizeof(cl_pred.ghost_vfx);
	const uintptr_t pbase = (uintptr_t)&cl_pred.ghost_projs[0];
	const uintptr_t pend = pbase + sizeof(cl_pred.ghost_projs);
	return (addr >= vbase && addr < vend) || (addr >= pbase && addr < pend);
}

dboolean CL_PredNoteShadowKartOverlap(int32_t rival_idx)
{
	uint32_t bit;

	if (!cl_pred.recording_kart_bump || rival_idx < 0 || rival_idx >= MAXPLAYERS)
		return false;

	bit = (1u << (uint32_t)rival_idx);
	if (cl_pred.shadow_kart_overlap_cur & bit)
		return false;
	cl_pred.shadow_kart_overlap_cur |= bit;
	return !(cl_pred.prev_shadow_kart_overlap & bit);
}

// =========================================================================
// Netcode: Central dynamic sound filter (intercepts S_StartSound / S_StopSoundByID / S_SoundPlaying)
// =========================================================================

const void *CL_PredMapSoundOrigin(const void *origin_p, sfxenum_t sfx_id, dboolean *out_pending)
{
	int32_t i;

	if (out_pending)
		*out_pending = false;

	if (!origin_p || sfx_id == sfx_None || sfx_id >= NUMSFX)
		return origin_p;

	if (origin_p == cl_pred.shadow_work_mo || CL_PredIsScratchMobj(origin_p))
	{
		for (i = (int32_t)cl_pred.shadow_sound_event_count - 1; i >= 0; i--)
		{
			uint8_t kind = cl_pred.shadow_sound_events[i].origin_kind;
			if ((kind == CLPRED_SND_SELF || kind == CLPRED_SND_NEAR_SELF)
				&& cl_pred.shadow_sound_events[i].sfx == sfx_id)
			{
				if (!cl_pred.shadow_sound_events[i].is_stop)
				{
					if (out_pending)
						*out_pending = true;
					return cl_pred.real_console_mo;
				}
				return NULL;
			}
		}
		return cl_pred.real_console_mo;
	}

	if (origin_p == cl_pred.shadow_hazard_mo && cl_pred.real_hazard_mo != NULL)
		return cl_pred.real_hazard_mo;

	return origin_p;
}

void CL_PredOnShadowSound(const void *origin_p, sfxenum_t sfx_id, int32_t volume)
{
	uint32_t seq, idx, i;
	uint8_t kind, call_idx = 0;

	if (!cl_pred.recording_kart_bump || dedicated || rendermode == render_none)
		return;
	if (sfx_id == sfx_None || sfx_id >= NUMSFX)
		return;
	if (cl_pred.shadow_sound_event_count >= CLPRED_MAX_SOUND_EVENTS)
		return;

	seq = cl_pred.recording_step_seq ? cl_pred.recording_step_seq : cl_pred.last_head_seq;
	if (seq == 0)
		return;

	if (origin_p == NULL)
		kind = CLPRED_SND_GLOBAL;
	else if (origin_p == cl_pred.shadow_work_mo || CL_PredIsScratchMobj(origin_p))
		kind = (sfx_id == sfx_s3k49 || sfx_id == sfx_s3k44) ? CLPRED_SND_NEAR_SELF : CLPRED_SND_SELF;
	else if (origin_p == cl_pred.shadow_hazard_mo && cl_pred.real_hazard_mo != NULL)
	{
		kind = CLPRED_SND_RAW;
		origin_p = cl_pred.real_hazard_mo;
	}
	else
		kind = CLPRED_SND_RAW;

	for (i = 0; i < cl_pred.shadow_sound_event_count; i++)
	{
		if (!cl_pred.shadow_sound_events[i].is_stop
			&& cl_pred.shadow_sound_events[i].seq == seq
			&& cl_pred.shadow_sound_events[i].sfx == sfx_id)
		{
			call_idx++;
		}
	}

	idx = cl_pred.shadow_sound_event_count++;
	cl_pred.shadow_sound_events[idx].seq = seq;
	cl_pred.shadow_sound_events[idx].sfx = sfx_id;
	cl_pred.shadow_sound_events[idx].volume = CLAMP(volume, 0, 255);
	cl_pred.shadow_sound_events[idx].origin_kind = kind;
	cl_pred.shadow_sound_events[idx].raw_origin = (kind == CLPRED_SND_RAW) ? origin_p : NULL;
	cl_pred.shadow_sound_events[idx].call_idx = call_idx;
	cl_pred.shadow_sound_events[idx].is_stop = false;
	cl_pred.shadow_sound_events[idx].exact_seq = cl_pred.recording_step_attack_edge;
}

void CL_PredOnShadowStopSound(void *origin_p, sfxenum_t sfx_id)
{
	uint32_t seq, idx;

	if (!cl_pred.recording_kart_bump || dedicated || rendermode == render_none)
		return;
	if (sfx_id == sfx_None || sfx_id >= NUMSFX)
		return;
	if (origin_p != cl_pred.shadow_work_mo && !CL_PredIsScratchMobj(origin_p))
		return;
	if (cl_pred.shadow_sound_event_count >= CLPRED_MAX_SOUND_EVENTS)
		return;

	// Ignore redundant stop calls when the sound isn't playing or pending (e.g. sfx_drift on straightaways)
	if (!S_SoundPlaying(origin_p, sfx_id))
		return;

	seq = cl_pred.recording_step_seq ? cl_pred.recording_step_seq : cl_pred.last_head_seq;
	if (seq == 0)
		return;

	idx = cl_pred.shadow_sound_event_count++;
	cl_pred.shadow_sound_events[idx].seq = seq;
	cl_pred.shadow_sound_events[idx].sfx = sfx_id;
	cl_pred.shadow_sound_events[idx].volume = 0;
	cl_pred.shadow_sound_events[idx].origin_kind = CLPRED_SND_SELF;
	cl_pred.shadow_sound_events[idx].raw_origin = NULL;
	cl_pred.shadow_sound_events[idx].call_idx = 0;
	cl_pred.shadow_sound_events[idx].is_stop = true;
	cl_pred.shadow_sound_events[idx].exact_seq = cl_pred.recording_step_attack_edge;
}

static dboolean CL_PredWasShadowSoundPlayed(uint32_t seq, sfxenum_t sfx, uint8_t call_idx, dboolean is_stop, dboolean exact_seq)
{
	uint32_t j;
	for (j = 0; j < CLPRED_MAX_SOUND_CUES; j++)
	{
		if (cl_pred.played_sound_cues[j].seq != 0
			&& cl_pred.played_sound_cues[j].sfx == sfx
			&& cl_pred.played_sound_cues[j].call_idx == call_idx
			&& cl_pred.played_sound_cues[j].is_stop == is_stop)
		{
			int32_t sdiff = (int32_t)(seq - cl_pred.played_sound_cues[j].seq);
			if (exact_seq ? (sdiff == 0) : (sdiff >= -2 && sdiff <= 2))
				return true;
		}
	}
	return false;
}

static void CL_PredMarkShadowSoundPlayed(uint32_t seq, sfxenum_t sfx, uint8_t call_idx, dboolean is_stop)
{
	uint32_t slot = cl_pred.played_sound_cue_next;
	cl_pred.played_sound_cues[slot].seq = seq;
	cl_pred.played_sound_cues[slot].sfx = sfx;
	cl_pred.played_sound_cues[slot].call_idx = call_idx;
	cl_pred.played_sound_cues[slot].is_stop = is_stop;
	cl_pred.played_sound_cue_next = (slot + 1) % CLPRED_MAX_SOUND_CUES;
}

static void CL_PredSetSoundStopSeq(sfxenum_t sfx, uint32_t seq)
{
	uint32_t i, free_slot = 0;
	for (i = 0; i < CLPRED_MAX_SOUND_STOPS; i++)
	{
		if (cl_pred.auto_sound_stops[i].sfx == sfx)
		{
			cl_pred.auto_sound_stops[i].seq = seq;
			return;
		}
		if (cl_pred.auto_sound_stops[i].seq == 0)
			free_slot = i;
	}
	cl_pred.auto_sound_stops[free_slot].sfx = sfx;
	cl_pred.auto_sound_stops[free_slot].seq = seq;
}

static void CL_PredFlushShadowSounds(void)
{
	mobj_t *pmo;
	dboolean can_play;
	uint32_t i, k;

	if (!cl_pred.shadow_valid || !cv_cl_movement.value || dedicated || rendermode == render_none)
	{
		cl_pred.shadow_sound_event_count = 0;
		memset(cl_pred.played_sound_cues, 0, sizeof(cl_pred.played_sound_cues));
		cl_pred.played_sound_cue_next = 0;
		memset(cl_pred.auto_sound_cues, 0, sizeof(cl_pred.auto_sound_cues));
		cl_pred.auto_sound_cue_next = 0;
		memset(cl_pred.auto_sound_stops, 0, sizeof(cl_pred.auto_sound_stops));
		return;
	}

	pmo = playeringame[consoleplayer] ? players[consoleplayer].mo : NULL;
	can_play = (pmo != NULL && !P_MobjWasRemoved(pmo) && displayplayers[0] == consoleplayer);

	cl_pred.emitting_pred_audio = true;
	for (i = 0; i < cl_pred.shadow_sound_event_count; i++)
	{
		uint32_t sseq = cl_pred.shadow_sound_events[i].seq;
		sfxenum_t ssfx = cl_pred.shadow_sound_events[i].sfx;
		uint8_t cidx = cl_pred.shadow_sound_events[i].call_idx;
		dboolean exact = cl_pred.shadow_sound_events[i].exact_seq;

		if (cl_pred.shadow_sound_events[i].is_stop)
		{
			// If a restart of the same sound follows on this same seq (e.g. K_SneakerPanelStackSound),
			// only stop when that restart itself is brand-new so replays never silence active audio.
			dboolean restart_on_same_seq = false;
			dboolean restart_already_played = false;
			for (k = i + 1; k < cl_pred.shadow_sound_event_count; k++)
			{
				if (!cl_pred.shadow_sound_events[k].is_stop
					&& cl_pred.shadow_sound_events[k].seq == sseq
					&& cl_pred.shadow_sound_events[k].sfx == ssfx)
				{
					restart_on_same_seq = true;
					restart_already_played = CL_PredWasShadowSoundPlayed(
						sseq, ssfx, cl_pred.shadow_sound_events[k].call_idx, false,
						cl_pred.shadow_sound_events[k].exact_seq);
					break;
				}
			}

			if (restart_on_same_seq)
			{
				if (!restart_already_played && can_play)
					S_StopSoundByID(pmo, ssfx);
				continue;
			}

			if (CL_PredWasShadowSoundPlayed(sseq, ssfx, 0, true, exact))
				continue;

			if (can_play)
				S_StopSoundByID(pmo, ssfx);
			CL_PredMarkShadowSoundPlayed(sseq, ssfx, 0, true);
			CL_PredSetSoundStopSeq(ssfx, sseq);
			continue;
		}

		if (CL_PredWasShadowSoundPlayed(sseq, ssfx, cidx, false, exact))
			continue;

		// Clear any older pending stop for this sfx since it just restarted
		CL_PredSetSoundStopSeq(ssfx, 0);

		if (can_play)
		{
			const void *dst_origin = pmo;
			if (cl_pred.shadow_sound_events[i].origin_kind == CLPRED_SND_GLOBAL)
				dst_origin = NULL;

			S_StartSoundAtVolume(dst_origin, ssfx, cl_pred.shadow_sound_events[i].volume);
		}

		{
			uint32_t aslot = cl_pred.auto_sound_cue_next;
			cl_pred.auto_sound_cues[aslot].seq = sseq;
			cl_pred.auto_sound_cues[aslot].sfx = ssfx;
			cl_pred.auto_sound_cues[aslot].origin_kind = cl_pred.shadow_sound_events[i].origin_kind;
			cl_pred.auto_sound_cues[aslot].raw_origin = cl_pred.shadow_sound_events[i].raw_origin;
			cl_pred.auto_sound_cue_next = (aslot + 1) % CLPRED_MAX_SOUND_CUES;
		}
		CL_PredMarkShadowSoundPlayed(sseq, ssfx, cidx, false);
	}
	cl_pred.emitting_pred_audio = false;
}

dboolean CL_PredShouldSuppressSound(const void *origin_p, sfxenum_t sfx_id)
{
	const mobj_t *pmo;
	uint32_t i, cur_seq;
	int32_t best = -1;
	int32_t best_abs = 9999;

	if (cl_pred.emitting_pred_audio || !cl_pred.in_confirmed_tic
		|| !CL_PredShadowReady() || sfx_id == sfx_None)
	{
		return false;
	}

	cur_seq = cl_pred.cur_confirmed_seq;
	if (cur_seq == 0)
		return false;

	pmo = players[consoleplayer].mo;

	// Do not let an older confirmed tic resurrect a looping sound (e.g. sfx_drift) our shadow kart already stopped
	if (pmo && origin_p == pmo)
	{
		for (i = 0; i < CLPRED_MAX_SOUND_STOPS; i++)
		{
			uint32_t stop_seq = cl_pred.auto_sound_stops[i].seq;
			if (stop_seq != 0 && cl_pred.auto_sound_stops[i].sfx == sfx_id)
			{
				int32_t ahead = (int32_t)(stop_seq - cur_seq);
				if (ahead > 0 && ahead <= 16)
					return true;
				cl_pred.auto_sound_stops[i].seq = 0;
			}
		}
	}

	for (i = 0; i < CLPRED_MAX_SOUND_CUES; i++)
	{
		uint32_t cseq = cl_pred.auto_sound_cues[i].seq;
		int32_t diff, adiff;
		dboolean origin_ok = false;

		if (cseq == 0 || cl_pred.auto_sound_cues[i].sfx != sfx_id)
			continue;

		diff = (int32_t)(cur_seq - cseq);
		if (diff < -3 || diff > 3)
			continue;

		switch (cl_pred.auto_sound_cues[i].origin_kind)
		{
			case CLPRED_SND_SELF:
				origin_ok = (pmo != NULL && origin_p == pmo);
				break;
			case CLPRED_SND_NEAR_SELF:
				if (pmo != NULL && origin_p == pmo)
					origin_ok = true;
				else if (pmo != NULL && !P_MobjWasRemoved(pmo) && origin_p != NULL)
				{
					int32_t pj;
					for (pj = 0; pj < MAXPLAYERS; pj++)
					{
						if (playeringame[pj] && players[pj].mo == origin_p && !P_MobjWasRemoved(players[pj].mo))
						{
							if (R_PointToDist2(players[pj].mo->x, players[pj].mo->y, pmo->x, pmo->y)
								< FixedMul(192 * FRACUNIT, pmo->scale))
								origin_ok = true;
							break;
						}
					}
				}
				break;
			case CLPRED_SND_GLOBAL:
				origin_ok = (origin_p == NULL);
				break;
			case CLPRED_SND_RAW:
				origin_ok = (origin_p == cl_pred.auto_sound_cues[i].raw_origin);
				break;
			default:
				break;
		}

		if (!origin_ok)
			continue;

		adiff = (diff < 0) ? -diff : diff;
		if (adiff < best_abs)
		{
			best_abs = adiff;
			best = (int32_t)i;
		}
	}

	if (best >= 0)
	{
		cl_pred.auto_sound_cues[best].seq = 0;
		return true;
	}
	return false;
}

dboolean CL_PredShouldSuppressStopSound(const void *origin_p, sfxenum_t sfx_id)
{
	const mobj_t *pmo;
	uint32_t i, cur_seq;

	if (cl_pred.emitting_pred_audio || !cl_pred.in_confirmed_tic
		|| !CL_PredShadowReady() || sfx_id == sfx_None)
	{
		return false;
	}

	cur_seq = cl_pred.cur_confirmed_seq;
	if (cur_seq == 0)
		return false;

	pmo = players[consoleplayer].mo;
	if (!pmo || origin_p != pmo)
		return false;

	// Protect an early predicted sound from being stopped by:
	//  (a) a delayed server restart pair (S_StopSoundByID right before a suppressed S_StartSound, e.g. Sneakers)
	//  (b) an older confirmed tic before the sound started on our shadow kart (e.g. sfx_drift when starting a drift)
	for (i = 0; i < CLPRED_MAX_SOUND_CUES; i++)
	{
		uint32_t cseq = cl_pred.auto_sound_cues[i].seq;
		int32_t ahead;
		uint8_t kind;

		if (cseq == 0 || cl_pred.auto_sound_cues[i].sfx != sfx_id)
			continue;

		kind = cl_pred.auto_sound_cues[i].origin_kind;
		if (kind != CLPRED_SND_SELF && kind != CLPRED_SND_NEAR_SELF)
			continue;

		ahead = (int32_t)(cseq - cur_seq);
		if (ahead >= -3 && ahead <= 16)
			return true;
	}

	return false;
}

// =========================================================================
// Netcode: Central dynamic 3D ghost visual-effect pool (intercepts P_SpawnMobj)
// =========================================================================

mobj_t *CL_PredAllocScratchMobj(mobjtype_t type)
{
	mobj_t *mo;
	(void)type;

	if (cl_pred.recording_kart_bump && !dedicated && rendermode != render_none
		&& cl_pred.scratch_spawn_count < CLPRED_MAX_STEP_SPAWNS)
	{
		uint32_t idx = cl_pred.scratch_spawn_count++;
		cl_pred.scratch_spawns[idx].discarded = false;
		mo = &cl_pred.scratch_spawns[idx].mo;
	}
	else
	{
		mo = &cl_pred.scratch_sink_mo;
	}

	memset(mo, 0, sizeof(*mo));
	return mo;
}

void CL_PredDiscardScratchMobj(mobj_t *mobj)
{
	uint32_t i;

	if (!mobj)
		return;

	mobj->thinker.function = NULL;
	for (i = 0; i < cl_pred.scratch_spawn_count; i++)
	{
		if (&cl_pred.scratch_spawns[i].mo == mobj)
		{
			cl_pred.scratch_spawns[i].discarded = true;
			return;
		}
	}
}

static dboolean CL_PredIsCosmeticGhostCandidate(const mobj_t *mo)
{
	if (!mo || mo->sprite >= numsprites)
		return false;
	if (mo->sprite == SPR_NULL && !(mo->state && mo->state->nextstate != S_NULL))
		return false;
	if (mo->renderflags & RF_DONTDRAW)
		return false;
	if (mo->player != NULL)
		return false;
	if (mo->flags & (MF_SOLID | MF_SHOOTABLE | MF_ENEMY | MF_BOSS | MF_MISSILE | MF_SPRING | MF_SPECIAL))
		return false;
	return true;
}

static dboolean CL_PredIsFollowKartGhost(const mobj_t *mo, dboolean had_self_target)
{
	if (!had_self_target)
		return false;
	if (mo->momx != 0 || mo->momy != 0 || mo->momz != 0)
		return false;
	return (mo->type == MT_BOOSTFLAME || mo->type == MT_BOOSTSTACK || mo->type == MT_OVERLAY
		|| mo->type == MT_INSTASHIELDA || mo->type == MT_INSTASHIELDB);
}

static dboolean CL_PredIsContinuousTrailType(mobjtype_t type)
{
	return (type == MT_BOOSTSMOKE || type == MT_DRIFTDUST || type == MT_DRIFTSPARK
		|| type == MT_FASTLINE || type == MT_SPARK || type == MT_GHOST);
}

static void CL_PredCollectStepGhostVfx(uint32_t step_seq, dboolean attack_edge, const mobj_t *work_mo)
{
	uint32_t i, j;

	if (step_seq == 0 || !work_mo)
		return;

	for (i = 0; i < cl_pred.scratch_spawn_count; i++)
	{
		const mobj_t *src = &cl_pred.scratch_spawns[i].mo;
		dboolean had_self_target, follow;
		uint8_t call_idx = 0;
		uint32_t pidx;

		if (cl_pred.scratch_spawns[i].discarded)
			continue;
		if (!CL_PredIsCosmeticGhostCandidate(src))
			continue;
		if (cl_pred.pending_vfx_count >= CLPRED_MAX_PENDING_VFX)
			break;

		had_self_target = (src->target == work_mo);
		follow = CL_PredIsFollowKartGhost(src, had_self_target);

		for (j = 0; j < cl_pred.pending_vfx_count; j++)
		{
			if (cl_pred.pending_vfx[j].seq == step_seq && cl_pred.pending_vfx[j].type == src->type)
				call_idx++;
		}

		pidx = cl_pred.pending_vfx_count++;
		cl_pred.pending_vfx[pidx].seq = step_seq;
		cl_pred.pending_vfx[pidx].type = src->type;
		cl_pred.pending_vfx[pidx].call_idx = call_idx;
		cl_pred.pending_vfx[pidx].exact_seq = (attack_edge || CL_PredIsContinuousTrailType(src->type));
		cl_pred.pending_vfx[pidx].follow_kart = follow;
		cl_pred.pending_vfx[pidx].rel_x = src->x - work_mo->x;
		cl_pred.pending_vfx[pidx].rel_y = src->y - work_mo->y;
		cl_pred.pending_vfx[pidx].rel_z = src->z - work_mo->z;
		cl_pred.pending_vfx[pidx].rel_angle = src->angle - work_mo->angle;
		cl_pred.pending_vfx[pidx].mo = *src;

		// Scrub all pointers so ghost mobjs can never reference stack work_mo or freed real mobjs
		cl_pred.pending_vfx[pidx].mo.target = NULL;
		cl_pred.pending_vfx[pidx].mo.tracer = NULL;
		cl_pred.pending_vfx[pidx].mo.hnext = NULL;
		cl_pred.pending_vfx[pidx].mo.hprev = NULL;
		cl_pred.pending_vfx[pidx].mo.itnext = NULL;
		cl_pred.pending_vfx[pidx].mo.snext = NULL;
		cl_pred.pending_vfx[pidx].mo.sprev = NULL;
		cl_pred.pending_vfx[pidx].mo.blocknode = NULL;
		cl_pred.pending_vfx[pidx].mo.touching_sectorlist = NULL;
		cl_pred.pending_vfx[pidx].mo.floorspriteslope = NULL;
		cl_pred.pending_vfx[pidx].mo.bubbleplow = NULL;
		cl_pred.pending_vfx[pidx].mo.player = NULL;
		cl_pred.pending_vfx[pidx].mo.thinker.prev = NULL;
		cl_pred.pending_vfx[pidx].mo.thinker.next = NULL;
		cl_pred.pending_vfx[pidx].mo.thinker.references = 0;
		cl_pred.pending_vfx[pidx].mo.thinker.function = (actionf_p1)P_MobjThinker;
	}
}

static void CL_PredStepGhostAnim(mobj_t *mo, dboolean *out_done)
{
	int32_t hops = 0;

	if (!mo->state)
	{
		*out_done = true;
		return;
	}

	if ((mo->frame & FF_ANIMATE) && mo->anim_duration > 0)
	{
		if (--mo->anim_duration == 0)
		{
			mo->anim_duration = (mo->state->var2 > 0) ? (uint16_t)mo->state->var2 : 1;
			if (mo->sprite != SPR_PLAY)
			{
				const uint8_t start = mo->state->frame & FF_FRAMEMASK;
				uint8_t frame = mo->frame & FF_FRAMEMASK;
				if ((mo->frame & FF_REVERSEANIM ? (start - (--frame)) : ((++frame) - start)) > mo->state->var1)
					frame = start;
				mo->frame = frame | (mo->frame & ~FF_FRAMEMASK);
			}
		}
	}

	if (mo->tics != -1)
	{
		mo->tics--;
		while (mo->tics <= 0 && hops++ < 4)
		{
			statenum_t nxt = mo->state->nextstate;
			if (nxt == S_NULL || nxt >= NUMSTATES)
			{
				*out_done = true;
				return;
			}
			mo->state = &states[nxt];
			mo->tics = mo->state->tics;
			mo->sprite = mo->state->sprite;
			mo->frame = mo->state->frame;
			if (mo->sprite >= numsprites)
			{
				*out_done = true;
				return;
			}
			if (mo->frame & FF_ANIMATE)
				mo->anim_duration = (mo->state->var2 > 0) ? (uint16_t)mo->state->var2 : 1;
		}
	}
}

static uint32_t CL_PredAllocGhostVfxSlot(void)
{
	uint32_t j;
	for (j = 0; j < CLPRED_MAX_GHOST_VFX; j++)
	{
		uint32_t cand = (cl_pred.ghost_vfx_next + j) % CLPRED_MAX_GHOST_VFX;
		if (!cl_pred.ghost_vfx[cand].active)
			return cand;
	}
	return cl_pred.ghost_vfx_next;
}

static inline void CL_PredPushAutoVfxCue(uint32_t seq, mobjtype_t type)
{
	uint32_t aslot = cl_pred.auto_vfx_cue_next;
	cl_pred.auto_vfx_cues[aslot].seq = seq;
	cl_pred.auto_vfx_cues[aslot].type = type;
	cl_pred.auto_vfx_cue_next = (aslot + 1) % CLPRED_MAX_VFX_CUES;
}

static inline void CL_PredPlayLocalSfx(sfxenum_t sfx)
{
	if (playeringame[consoleplayer] && players[consoleplayer].mo && displayplayers[0] == consoleplayer)
		S_StartSound(players[consoleplayer].mo, sfx);
}

static void CL_PredFlushShadowVfx(void)
{
	uint32_t i, j;

	if (!cl_pred.shadow_valid || !cv_cl_movement.value || dedicated || rendermode == render_none
		|| gamestate != GS_LEVEL)
	{
		cl_pred.pending_vfx_count = 0;
		memset(cl_pred.ghost_vfx, 0, sizeof(cl_pred.ghost_vfx));
		memset(cl_pred.played_vfx_cues, 0, sizeof(cl_pred.played_vfx_cues));
		cl_pred.played_vfx_cue_next = 0;
		memset(cl_pred.auto_vfx_cues, 0, sizeof(cl_pred.auto_vfx_cues));
		cl_pred.auto_vfx_cue_next = 0;
		return;
	}

	// 1. Advance existing live 3D ghost effects by one client tic
	for (i = 0; i < CLPRED_MAX_GHOST_VFX; i++)
	{
		mobj_t *mo;
		dboolean done = false;

		if (!cl_pred.ghost_vfx[i].active)
			continue;

		mo = &cl_pred.ghost_vfx[i].mo;
		cl_pred.ghost_vfx[i].age++;
		if (cl_pred.ghost_vfx[i].age >= cl_pred.ghost_vfx[i].max_age)
		{
			cl_pred.ghost_vfx[i].active = false;
			continue;
		}

		// Seamlessly hand off continuous kart-attached overlays (e.g. MT_BOOSTFLAME) when server confirms spawn_seq,
		// while letting one-shot kart impact flashes (MT_INSTASHIELDA/B) finish once and hide the delayed duplicate.
		if (cl_pred.ghost_vfx[i].follow_kart
			&& mo->type != MT_INSTASHIELDA && mo->type != MT_INSTASHIELDB
			&& cl_pred.confirmed_seq != 0
			&& !SeqAfter(cl_pred.ghost_vfx[i].spawn_seq, cl_pred.confirmed_seq))
		{
			cl_pred.ghost_vfx[i].active = false;
			continue;
		}

		mo->old_x = mo->x;
		mo->old_y = mo->y;
		mo->old_z = mo->z;
		mo->old_angle = mo->angle;
		mo->old_scale = mo->scale;
		mo->resetinterp = false;

		if (cl_pred.ghost_vfx[i].follow_kart && cl_pred.pose_new.valid)
		{
			mo->x = cl_pred.pose_new.x + cl_pred.smooth_err_x + cl_pred.ghost_vfx[i].rel_x;
			mo->y = cl_pred.pose_new.y + cl_pred.smooth_err_y + cl_pred.ghost_vfx[i].rel_y;
			mo->z = cl_pred.pose_new.z + cl_pred.smooth_err_z + cl_pred.ghost_vfx[i].rel_z;
			mo->angle = cl_pred.pose_new.drawangle + (angle_t)cl_pred.smooth_err_drawangle + cl_pred.ghost_vfx[i].rel_angle;
		}
		else
		{
			mo->x += mo->momx;
			mo->y += mo->momy;
			mo->z += mo->momz;
			if (!(mo->flags & MF_NOGRAVITY))
			{
				fixed_t grav = FixedMul(gravity, FixedMul(mo->scale, mo->gravity));
				if (mo->eflags & MFE_VERTICALFLIP)
					mo->momz += grav;
				else
					mo->momz -= grav;
			}
		}

		if (mo->scale != mo->destscale)
		{
			fixed_t step = (mo->scalespeed > 0) ? mo->scalespeed : (FRACUNIT / 12);
			if (mo->scale < mo->destscale)
				mo->scale = min(mo->scale + step, mo->destscale);
			else
				mo->scale = max(mo->scale - step, mo->destscale);
			mo->realxscale = mo->realyscale = mo->scale;
			mo->spritexscale = mo->spriteyscale = mo->scale;
		}

		CL_PredStepGhostAnim(mo, &done);
		if (done)
		{
			cl_pred.ghost_vfx[i].active = false;
			continue;
		}

		mo->subsector = R_PointInSubsector(mo->x, mo->y);
		if (!mo->subsector)
		{
			cl_pred.ghost_vfx[i].active = false;
			continue;
		}
	}

	// 2. Commit brand-new ghost effects captured during this frame's shadow replay
	for (i = 0; i < cl_pred.pending_vfx_count; i++)
	{
		uint32_t vseq = cl_pred.pending_vfx[i].seq;
		mobjtype_t vtype = cl_pred.pending_vfx[i].type;
		uint8_t cidx = cl_pred.pending_vfx[i].call_idx;
		dboolean exact = cl_pred.pending_vfx[i].exact_seq;
		dboolean dup = false;
		uint32_t slot = cl_pred.ghost_vfx_next;
		mobj_t *dst;

		for (j = 0; j < CLPRED_MAX_VFX_CUES; j++)
		{
			if (cl_pred.played_vfx_cues[j].seq != 0
				&& cl_pred.played_vfx_cues[j].type == vtype
				&& cl_pred.played_vfx_cues[j].call_idx == cidx)
			{
				int32_t sdiff = (int32_t)(vseq - cl_pred.played_vfx_cues[j].seq);
				if (exact ? (sdiff == 0) : (sdiff >= -2 && sdiff <= 2))
				{
					dup = true;
					break;
				}
			}
		}

		if (dup)
			continue;

		slot = CL_PredAllocGhostVfxSlot();

		cl_pred.ghost_vfx[slot].active = true;
		cl_pred.ghost_vfx[slot].follow_kart = cl_pred.pending_vfx[i].follow_kart;
		cl_pred.ghost_vfx[slot].spawn_seq = vseq;
		cl_pred.ghost_vfx[slot].age = 0;
		cl_pred.ghost_vfx[slot].max_age = cl_pred.pending_vfx[i].follow_kart ? 16 : 24;
		cl_pred.ghost_vfx[slot].rel_x = cl_pred.pending_vfx[i].rel_x;
		cl_pred.ghost_vfx[slot].rel_y = cl_pred.pending_vfx[i].rel_y;
		cl_pred.ghost_vfx[slot].rel_z = cl_pred.pending_vfx[i].rel_z;
		cl_pred.ghost_vfx[slot].rel_angle = cl_pred.pending_vfx[i].rel_angle;
		cl_pred.ghost_vfx[slot].mo = cl_pred.pending_vfx[i].mo;
		cl_pred.ghost_vfx_next = (slot + 1) % CLPRED_MAX_GHOST_VFX;

		dst = &cl_pred.ghost_vfx[slot].mo;
		dst->x += cl_pred.smooth_err_x;
		dst->y += cl_pred.smooth_err_y;
		dst->z += cl_pred.smooth_err_z;
		dst->old_x = dst->x;
		dst->old_y = dst->y;
		dst->old_z = dst->z;
		dst->old_angle = dst->angle;
		dst->old_scale = dst->scale;
		dst->resetinterp = true;
		dst->subsector = R_PointInSubsector(dst->x, dst->y);
		if (!dst->subsector)
			cl_pred.ghost_vfx[slot].active = false;

		{
			uint32_t pslot = cl_pred.played_vfx_cue_next;
			cl_pred.played_vfx_cues[pslot].seq = vseq;
			cl_pred.played_vfx_cues[pslot].type = vtype;
			cl_pred.played_vfx_cues[pslot].call_idx = cidx;
			cl_pred.played_vfx_cue_next = (pslot + 1) % CLPRED_MAX_VFX_CUES;
		}

		// Free particles and one-shot impact flashes (MT_INSTASHIELDA/B) auto-hide delayed server duplicates
		if (!cl_pred.pending_vfx[i].follow_kart || vtype == MT_INSTASHIELDA || vtype == MT_INSTASHIELDB)
			CL_PredPushAutoVfxCue(vseq, vtype);
	}
}

uint32_t CL_PredGetGhostVfxCount(void)
{
	if (!cl_pred.shadow_valid || !CL_PredIsEnabledInLevel()
		|| displayplayers[0] != consoleplayer)
	{
		return 0;
	}
	return CLPRED_MAX_GHOST_VFX + CLPRED_MAX_GHOST_PROJS;
}

mobj_t *CL_PredGetGhostVfxMobj(uint32_t idx)
{
	if (idx < CLPRED_MAX_GHOST_VFX)
	{
		if (!cl_pred.ghost_vfx[idx].active || cl_pred.ghost_vfx[idx].mo.sprite == SPR_NULL)
			return NULL;
		return &cl_pred.ghost_vfx[idx].mo;
	}
	idx -= CLPRED_MAX_GHOST_VFX;
	if (idx < CLPRED_MAX_GHOST_PROJS && cl_pred.ghost_projs[idx].active)
		return &cl_pred.ghost_projs[idx].mo;
	return NULL;
}

dboolean CL_PredIsGhostVfxMobj(const mobj_t *mobj)
{
	return CL_PredIsGhostMobj(mobj);
}

static dboolean CL_PredIsHazardHidden(const mobj_t *mobj)
{
	uint32_t i;
	if (!mobj || mobj->health <= 0)
		return false;

	for (i = 0; i < CLPRED_MAX_HIT_HAZARDS; i++)
	{
		if (cl_pred.hit_hazards[i].mo == mobj && cl_pred.hit_hazards[i].seq != 0)
		{
			int32_t grace = cl_pred.hit_hazards[i].grace ? (int32_t)cl_pred.hit_hazards[i].grace : 3;
			if (cl_pred.confirmed_seq == 0
				|| (int32_t)(cl_pred.confirmed_seq - cl_pred.hit_hazards[i].seq) <= grace)
			{
				if (cl_pred.hit_hazards[i].hide)
					return true;
			}
			else
			{
				cl_pred.hit_hazards[i].mo = NULL;
				cl_pred.hit_hazards[i].seq = 0;
				cl_pred.hit_hazards[i].hide = false;
				cl_pred.hit_hazards[i].grace = 0;
			}
		}
	}
	return false;
}

// Netcode: Automatically hide delayed server-side cosmetic effects that were already rendered early in ghost_vfx[]
// (plus predicted broken item boxes and hit hazards until the server confirms the interaction)
dboolean CL_PredShouldHideMobj(const mobj_t *mobj)
{
	const mobj_t *pmo;
	uint32_t i;

	if (!mobj || CL_PredIsGhostMobj(mobj) || !CL_PredShadowReady() || gamestate != GS_LEVEL)
		return false;

	pmo = players[consoleplayer].mo;
	if (!pmo || P_MobjWasRemoved(pmo))
		return false;

	// Temporarily hide an intact MT_RANDOMITEM or MT_EGGMANITEM until server passes pickup seq
	if ((mobj->type == MT_RANDOMITEM && mobj->threshold != 68) || mobj->type == MT_EGGMANITEM)
	{
		for (i = 0; i < CLPRED_MAX_BROKEN_BOXES; i++)
		{
			if (cl_pred.broken_boxes[i].mo == mobj && cl_pred.broken_boxes[i].seq != 0)
			{
				if (cl_pred.confirmed_seq == 0
					|| (int32_t)(cl_pred.confirmed_seq - cl_pred.broken_boxes[i].seq) <= 3)
					return true;
				cl_pred.broken_boxes[i].mo = NULL;
				cl_pred.broken_boxes[i].seq = 0;
			}
		}
		return false;
	}

	// Temporarily hide unbroken hazards and clashed shield items on predicted contact until the server confirms
	// (plus any fading afterimage or dust trails still coming off a hidden projectile before confirmation).
	// Only hide while alive (health > 0) so dying/shattering item pieces confirmed by the server stay visible.
	if (CL_PredIsHazardHidden(mobj))
		return true;
	if ((mobj->type == MT_GHOST || mobj->type == MT_DRIFTDUST || mobj->type == MT_OVERLAY)
		&& mobj->target != NULL && !P_MobjWasRemoved(mobj->target)
		&& CL_PredIsHazardHidden(mobj->target))
	{
		return true;
	}

	// Hide delayed server MT_BUMP sparks at wall spots where an extrapolated projectile already sparked on contact
	if (mobj->type == MT_BUMP && mobj->target == NULL && mobj->mobjlifetime <= 6)
	{
		fixed_t match_rad = FixedMul(128 * FRACUNIT, mobj->scale > 0 ? mobj->scale : FRACUNIT);
		for (i = 0; i < CLPRED_MAX_ITEM_BUMP_CUES; i++)
		{
			if (cl_pred.item_bump_cues[i].expire_tic != 0 && leveltime <= cl_pred.item_bump_cues[i].expire_tic
				&& R_PointToDist2(mobj->x, mobj->y, cl_pred.item_bump_cues[i].x, cl_pred.item_bump_cues[i].y) <= match_rad)
			{
				return true;
			}
		}
	}

	// Generic duplicate hiding for free cosmetic particles spawned near/on our kart at a predicted seq
	if (cl_pred.confirmed_seq != 0 && mobj->mobjlifetime <= 20 && mobj->player == NULL
		&& !(mobj->flags & (MF_SOLID | MF_SHOOTABLE | MF_ENEMY | MF_BOSS | MF_MISSILE | MF_SPRING | MF_SPECIAL)))
	{
		uint32_t spawn_seq = (cl_pred.confirmed_seq > mobj->mobjlifetime)
			? (cl_pred.confirmed_seq - mobj->mobjlifetime) : 0;
		if (spawn_seq != 0)
		{
			dboolean mine = false;
			if (mobj->target != NULL)
				mine = (mobj->target == pmo);
			else
				mine = (R_PointToDist2(mobj->x, mobj->y, pmo->x, pmo->y) < FixedMul(192 * FRACUNIT, pmo->scale));

			if (mine)
			{
				for (i = 0; i < CLPRED_MAX_VFX_CUES; i++)
				{
					uint32_t cseq = cl_pred.auto_vfx_cues[i].seq;
					if (cseq != 0 && cl_pred.auto_vfx_cues[i].type == mobj->type)
					{
						int32_t diff = (int32_t)(spawn_seq - cseq);
						if (diff >= -2 && diff <= 2)
							return true;
					}
				}
			}
		}
	}

	return false;
}

// Netcode: Play lap / finish-line sound right away when our shadow kart crosses the line
static void CL_PredUpdateLapFeedback(void)
{
	const player_t *sp = &cl_pred.shadow_player;
	uint8_t cur_laps;

	if (!cl_pred.shadow_valid || !cv_cl_movement.value || dedicated || rendermode == render_none
		|| !(gametypes[gametype]->rules & GTR_CIRCUIT))
	{
		cl_pred.prev_shadow_laps = playeringame[consoleplayer] ? players[consoleplayer].laps : 0;
		return;
	}

	cur_laps = sp->laps;
	if (cur_laps > cl_pred.prev_shadow_laps && cl_pred.prev_shadow_laps > 0)
	{
		if (displayplayers[0] == consoleplayer)
		{
			if (cur_laps == numlaps)
				S_StartSound(NULL, cv_usegenericlapsounds.value ? sfx_s3k68 : sfx_finlap);
			else if (cur_laps < numlaps)
				S_StartSound(NULL, cv_usegenericlapsounds.value ? sfx_s221 : sfx_nxtlap);
			else
				S_StartSound(NULL, cv_usegenericlapsounds.value ? sfx_s3k6a : sfx_rcefin);
		}
		CL_PredSeqCueAdd(cl_pred.lap_cues, CLPRED_SEQ_SLOTS, cl_pred.last_head_seq, (int32_t)cur_laps);
	}

	cl_pred.prev_shadow_laps = cur_laps;
}

dboolean CL_PredConsumeSuppressedLapSound(const player_t *player, uint8_t new_laps)
{
	if (!player || !CL_PredShadowReady() || player != &players[consoleplayer])
		return false;

	return CL_PredSeqCueMatch(cl_pred.lap_cues, CLPRED_SEQ_SLOTS,
		cl_pred.cur_confirmed_seq, (int32_t)new_laps, true, 2, 3, true);
}

static void CL_PredPushAutoSoundCue(uint32_t seq, sfxenum_t sfx, uint8_t origin_kind, const void *raw_origin)
{
	uint32_t aslot;
	if (sfx == sfx_None)
		return;
	aslot = cl_pred.auto_sound_cue_next;
	cl_pred.auto_sound_cues[aslot].seq = seq;
	cl_pred.auto_sound_cues[aslot].sfx = sfx;
	cl_pred.auto_sound_cues[aslot].origin_kind = origin_kind;
	cl_pred.auto_sound_cues[aslot].raw_origin = raw_origin;
	cl_pred.auto_sound_cue_next = (aslot + 1) % CLPRED_MAX_SOUND_CUES;
}

static void CL_PredSpawnImpactGhostVfx(mobjtype_t type, uint32_t seq, fixed_t x, fixed_t y, fixed_t z, fixed_t scale)
{
	uint32_t slot = CL_PredAllocGhostVfxSlot();
	mobj_t *dst;
	state_t *st = &states[mobjinfo[type].spawnstate];

	CL_PredPushAutoVfxCue(seq, type);
	memset(&cl_pred.ghost_vfx[slot], 0, sizeof(cl_pred.ghost_vfx[slot]));
	dst = &cl_pred.ghost_vfx[slot].mo;
	dst->thinker.function = (actionf_p1)P_MobjThinker;
	dst->type = type;
	dst->info = &mobjinfo[type];
	dst->flags = dst->info->flags;
	dst->flags2 = dst->info->flags2;
	dst->renderflags = dst->info->renderflags;
	if (cl_pred.shadow_mo.eflags & MFE_VERTICALFLIP)
		dst->eflags |= MFE_VERTICALFLIP;
	dst->state = st;
	dst->tics = st->tics;
	dst->sprite = st->sprite;
	dst->frame = st->frame;
	if (st->frame & FF_ANIMATE)
		dst->anim_duration = (st->var2 > 0) ? (uint16_t)st->var2 : 1;
	dst->scale = dst->destscale = dst->old_scale = (scale > 0) ? scale : FRACUNIT;
	dst->realxscale = dst->realyscale = dst->spritexscale = dst->spriteyscale = dst->scale;
	dst->x = dst->old_x = x + cl_pred.smooth_err_x;
	dst->y = dst->old_y = y + cl_pred.smooth_err_y;
	dst->z = dst->old_z = z + cl_pred.smooth_err_z;
	dst->resetinterp = true;
	dst->subsector = R_PointInSubsector(dst->x, dst->y);
	if (dst->subsector)
	{
		cl_pred.ghost_vfx[slot].active = true;
		cl_pred.ghost_vfx[slot].spawn_seq = seq;
		cl_pred.ghost_vfx[slot].max_age = (type == MT_EXPLODE) ? 24 : 16;
		cl_pred.ghost_vfx_next = (slot + 1) % CLPRED_MAX_GHOST_VFX;
	}
}

// Track a predicted hit hazard (deduplicating sound/VFX and optionally hiding while health > 0).
// Returns true if newly recorded (caller should fire sound + burst VFX), false if already handled.
static dboolean CL_PredTrackHitHazardEx(const mobj_t *mo, uint32_t seq, dboolean hide, uint8_t grace)
{
	uint32_t i, slot = 0;

	if (!mo)
		return true;

	for (i = 0; i < CLPRED_MAX_HIT_HAZARDS; i++)
	{
		int32_t ig = cl_pred.hit_hazards[i].grace ? (int32_t)cl_pred.hit_hazards[i].grace : 3;
		dboolean expired = (cl_pred.hit_hazards[i].mo == NULL
			|| (cl_pred.confirmed_seq != 0 && (int32_t)(cl_pred.confirmed_seq - cl_pred.hit_hazards[i].seq) > ig));
		if (!expired && cl_pred.hit_hazards[i].mo == mo)
		{
			if (hide)
				cl_pred.hit_hazards[i].hide = true;
			return false;
		}
		if (expired)
		{
			slot = i;
		}
		else if (cl_pred.hit_hazards[slot].mo != NULL
			&& SeqAfter(cl_pred.hit_hazards[slot].seq, cl_pred.hit_hazards[i].seq))
		{
			slot = i;
		}
	}

	cl_pred.hit_hazards[slot].mo = mo;
	cl_pred.hit_hazards[slot].seq = seq;
	cl_pred.hit_hazards[slot].hide = hide;
	cl_pred.hit_hazards[slot].grace = grace ? grace : 3;
	return true;
}

static dboolean CL_PredTrackHitHazard(const mobj_t *mo, uint32_t seq, dboolean hide)
{
	return CL_PredTrackHitHazardEx(mo, seq, hide, 3);
}

// Netcode: Play instant sound & visual flash when our shadow kart grabs an item box or gets hit by a hazard/item
static void CL_PredUpdateItemHitFeedback(void)
{
	if (!cl_pred.shadow_valid || !cv_cl_movement.value
		|| dedicated || rendermode == render_none)
	{
		return;
	}

	// Instant client-side Item Box / Eggman Monitor pickup shatter sound + exact-seq local hide
	if (cl_pred.shadow_itembox_hit != NULL && !P_MobjWasRemoved(cl_pred.shadow_itembox_hit))
	{
		const mobj_t *box = cl_pred.shadow_itembox_hit;
		uint32_t box_seq = cl_pred.shadow_itembox_seq ? cl_pred.shadow_itembox_seq : cl_pred.last_head_seq;
		dboolean already_broken = false;
		uint32_t i, slot = 0;

		for (i = 0; i < CLPRED_MAX_BROKEN_BOXES; i++)
		{
			dboolean expired = (cl_pred.broken_boxes[i].mo == NULL
				|| (cl_pred.confirmed_seq != 0 && (int32_t)(cl_pred.confirmed_seq - cl_pred.broken_boxes[i].seq) > 3));
			if (!expired && cl_pred.broken_boxes[i].mo == box)
			{
				already_broken = true;
				break;
			}
			if (expired)
			{
				slot = i;
			}
			else if (cl_pred.broken_boxes[slot].mo != NULL
				&& SeqAfter(cl_pred.broken_boxes[slot].seq, cl_pred.broken_boxes[i].seq))
			{
				slot = i;
			}
		}

		if (!already_broken)
		{
			cl_pred.broken_boxes[slot].mo = box;
			cl_pred.broken_boxes[slot].seq = box_seq;

			CL_PredPlayLocalSfx((box->info && box->info->deathsound) ? box->info->deathsound : sfx_kc2e);
			CL_PredSeqCueAdd(cl_pred.itembox_cues, CLPRED_SEQ_SLOTS, box_seq, 0);
		}
	}

	// Commit temporary client-side hides for hazards consumed by real-engine shadow collision
	// (sounds and sparks/instashield/explosions are already emitted & deduplicated automatically!)
	if (cv_cl_movement_extrapitems.value && cl_pred.pending_hide_count > 0)
	{
		uint32_t hi;
		for (hi = 0; hi < cl_pred.pending_hide_count; hi++)
		{
			const mobj_t *hmo = cl_pred.pending_hides[hi].mo;
			uint32_t hseq = cl_pred.pending_hides[hi].seq ? cl_pred.pending_hides[hi].seq : cl_pred.last_head_seq;
			if (!hmo || P_MobjWasRemoved(hmo))
				continue;
			if (CL_PredTrackHitHazard(hmo, hseq, true) && cl_pred.pending_hides[hi].is_mine_sound)
				CL_PredSeqCueAdd(cl_pred.mine_cues, CLPRED_SEQ_SLOTS, hseq, 0);
		}
	}
	cl_pred.pending_hide_count = 0;
}

dboolean CL_PredConsumeSuppressedItemBoxSound(const mobj_t *mo)
{
	const mobj_t *pmo;

	if (!mo || (mo->type != MT_RANDOMITEM && mo->type != MT_EGGMANITEM) || !CL_PredShadowReady())
		return false;

	pmo = players[consoleplayer].mo;
	if (!pmo || P_MobjWasRemoved(pmo))
		return false;

	if (!(mo->target == pmo || R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) <= FixedMul(256 * FRACUNIT, pmo->scale)))
		return false;

	return CL_PredSeqCueMatch(cl_pred.itembox_cues, CLPRED_SEQ_SLOTS,
		cl_pred.cur_confirmed_seq, 0, false, 2, 3, true);
}

dboolean CL_PredConsumeSuppressedItemHitSound(const mobj_t *mo)
{
	if (!mo || !cv_cl_movement_extrapitems.value || !CL_PredShadowReady() || mo != players[consoleplayer].mo)
		return false;

	return CL_PredSeqCueMatch(cl_pred.item_hit_cues, CLPRED_SEQ_SLOTS,
		cl_pred.cur_confirmed_seq, 0, false, 2, 3, true);
}

dboolean CL_PredConsumeSuppressedMineExplosionSound(const mobj_t *mo)
{
	const mobj_t *pmo;

	if (!mo || !cv_cl_movement_extrapitems.value || !CL_PredShadowReady())
		return false;

	pmo = players[consoleplayer].mo;
	if (!pmo || P_MobjWasRemoved(pmo))
		return false;

	// Only suppress nearby mine boom caused by our own kart (leave distant track explosions audible!)
	if (R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) > FixedMul(384 * FRACUNIT, pmo->scale))
		return false;

	return CL_PredSeqCueMatch(cl_pred.mine_cues, CLPRED_SEQ_SLOTS,
		cl_pred.cur_confirmed_seq, 0, false, 2, 4, true);
}

dboolean CL_PredIsDrivingCamera0(void)
{
	// [Rollback] When true full-world rollback owns Player 1 (Pure mode or zero cl_predict tail),
	// cl_predict.c must not claim camera 0, suppress confirmed P_RunChaseCameras/P_ForceLocalAngle,
	// or activate CL_PredIsServerTicStalled().
	if (RB_OnlineIsDrivingCamera0()
		|| (RB_OnlineIsEnabled() && cv_rb_tail_mode.value == 0)
		|| (cl_pred.rb_active && !cl_pred.shadow_valid))
	{
		return false;
	}

	if (!CL_PredIsEnabledInLevel() || cv_cl_movement_maxtics.value <= 0
		|| !addedtogame || !playeringame[consoleplayer]
		|| displayplayers[0] != consoleplayer || leveltime < 1)
	{
		return false;
	}

	// Netcode: If a Lua mod overrides the camera, let normal P_Ticker run it on the real player/mobj
	if (LUA_HasCameraThinkerHooks())
		return false;

	return CL_PredIsPlayerEligible(&players[consoleplayer]);
}

static void CL_PredMaybePrintDebugLog(void)
{
	tic_t log_tic;
	fixed_t err_xy, cam_s, cam_c;

	if (cv_cl_movement_debug.value < 2 || cl_pred.last_debug_log_tic == 0)
		return;

	log_tic = cl_pred.last_debug_log_tic;
	err_xy = R_PointToDist2(cl_pred.smooth_err_x, cl_pred.smooth_err_y, 0, 0);
	cam_s = (cl_pred.shadow_valid && camera[0].chase)
		? R_PointToDist2(camera[0].x, camera[0].y, cl_pred.shadow_mo.x, cl_pred.shadow_mo.y) : 0;
	cam_c = (playeringame[consoleplayer] && players[consoleplayer].mo && camera[0].chase)
		? R_PointToDist2(camera[0].x, camera[0].y, players[consoleplayer].mo->x, players[consoleplayer].mo->y) : 0;
	cl_pred.last_debug_log_tic = 0;

	CONS_Printf("[CL_PRED] tic=%u sent=%u conf=%u qlen=%u maxq=%u exact=%u miss=%u ackpkts=%u ovf=%u svunder=%u pred=%u dxy=%d dz=%d dang=%u replays=%u rec=%u snap=%u errxy=%d maxrec=%d cams=%d camc=%d att=%u exi=%u exc=%u tr=%u exp=%u lch=%u rngv=%u stv=%u\n",
		log_tic, cl_pred.last_sent_seq, cl_pred.confirmed_seq,
		cl_pred.queue_len, cl_pred.max_in_flight,
		cl_pred.exact_ack_ticks, cl_pred.missing_ack_ticks,
		cl_pred.ack_packets_recv, cl_pred.queue_overflows, cl_pred.server_underrun_flags,
		cl_pred.predicted_tics,
		cl_pred.last_delta_xy >> FRACBITS, cl_pred.last_delta_z >> FRACBITS,
		(uint32_t)(((uint64_t)cl_pred.last_delta_angle * 360ULL) >> 32),
		cl_pred.shadow_replays,
		cl_pred.smooth_reconciles, cl_pred.smooth_snaps,
		err_xy >> FRACBITS, cl_pred.max_reconcile_xy >> FRACBITS,
		cam_s >> FRACBITS, cam_c >> FRACBITS,
		cl_pred.attached_count,
		cl_pred.extrap_count,
		cl_pred.extrap_child_count + cl_pred.locked_trail_count,
		cl_pred.locked_trail_count,
		cl_pred.extrap_player_count,
		cl_pred.launch_count,
		cl_pred.rng_violations,
		cl_pred.state_violations);
}

uint32_t CL_PredCopyPendingCmds(cl_pred_cmd_t *out_cmds, uint32_t max_cmds)
{
	uint32_t n;
	if (!out_cmds || max_cmds == 0)
		return 0;
	n = min(cl_pred.queue_len, max_cmds);
	if (n > 0)
		memcpy(out_cmds, cl_pred.queue, n * sizeof(cl_pred_cmd_t));
	return n;
}

void CL_PredSetRollbackTail(uint32_t prefix_tics, dboolean rb_active)
{
	cl_pred.rb_prefix_tics = prefix_tics;
	cl_pred.rb_active = rb_active;
}

// Netcode: Main 35 Hz heartbeat called once per local game tic right after TryRunTics():
// Updates nearby extrapolated items & rival karts, replays our shadow kart once, blends any server correction,
// triggers instant audio/VFX cues, and steps the chase camera on our predicted kart.
void CL_PredOnLocalTic(tic_t realtics)
{
	const player_t *p;
	uint32_t maxtics, n, recon_n = 0, i, head_seq;
	cl_pred_pose_t recon_pose, next_pose;
	dboolean do_recon, force_snap;

	(void)realtics;

	if (!CL_PredIsEnabledInLevel() || cv_cl_movement_maxtics.value <= 0
		|| !addedtogame || !playeringame[consoleplayer] || leveltime < 1)
	{
		CL_PredResetVisualState();
		CL_PredMaybePrintDebugLog();
		return;
	}

	p = &players[consoleplayer];
	if (!CL_PredIsPlayerEligible(p))
	{
		CL_PredResetVisualState();
		CL_PredMaybePrintDebugLog();
		return;
	}

	maxtics = (uint32_t)cv_cl_movement_maxtics.value;
	if (maxtics > CLPRED_QUEUE_CAP)
		maxtics = CLPRED_QUEUE_CAP;

	n = min(cl_pred.queue_len, maxtics);

	// [Rollback] When true full-world rollback already covered all pending inputs (tail == 0),
	// let the real BLua-simulated world render directly with zero shadow kart or fake extrapolation.
	// When CPU budget capped full rollback below n, predict ONLY the remaining high-ping tail.
	if (cl_pred.rb_active)
	{
		if (n <= cl_pred.rb_prefix_tics)
		{
			CL_PredResetVisualState();
			cl_pred.confirmed_dirty = false;
			CL_PredMaybePrintDebugLog();
			return;
		}
		n -= cl_pred.rb_prefix_tics;
	}

	do_recon = (cl_pred.confirmed_dirty && cl_pred.pose_new.valid);
	cl_pred.confirmed_dirty = false;

	if (do_recon && cl_pred.last_head_seq != 0)
	{
		uint32_t prefix = cl_pred.rb_active ? cl_pred.rb_prefix_tics : 0;
		for (i = prefix; i < cl_pred.queue_len && recon_n < n; i++)
		{
			if (SeqAfter(cl_pred.queue[i].seq, cl_pred.last_head_seq))
				break;
			recon_n++;
		}
	}

	// Compute visual lookahead cap for rival karts & moving items with a small jitter coast buffer
	{
		uint32_t sv_adv = 1;
		uint32_t vis_n;
		dboolean hold_steady;

		if (cl_pred.last_vis_server_tic != 0 && leveltime >= cl_pred.last_vis_server_tic)
			sv_adv = (uint32_t)(leveltime - cl_pred.last_vis_server_tic);
		cl_pred.last_vis_server_tic = leveltime;
		cl_pred.server_tic_stalled = (sv_adv == 0);

		if (n > CLPRED_VIS_EXTRAP_MAX)
		{
			if (sv_adv == 0)
			{
				cl_pred.vis_coast_clean_tics = 0;
				if (cl_pred.vis_coast_tics < CLPRED_VIS_COAST_MAX)
					cl_pred.vis_coast_tics++;
			}
			else if (sv_adv > 1)
			{
				uint32_t drop = sv_adv - 1;
				cl_pred.vis_coast_clean_tics = 0;
				cl_pred.vis_coast_tics = (cl_pred.vis_coast_tics > drop) ? (cl_pred.vis_coast_tics - drop) : 0;
			}
			else if (cl_pred.vis_coast_tics > 0)
			{
				cl_pred.vis_coast_clean_tics++;
				if (cl_pred.vis_coast_clean_tics >= CLPRED_VIS_COAST_DECAY)
				{
					cl_pred.vis_coast_tics--;
					cl_pred.vis_coast_clean_tics = 0;
				}
			}
		}
		else
		{
			cl_pred.vis_coast_tics = 0;
			cl_pred.vis_coast_clean_tics = 0;
		}

		vis_n = min(n, CLPRED_VIS_EXTRAP_MAX + cl_pred.vis_coast_tics);
		if (vis_n > CLPRED_EXTRAP_STEPS)
			vis_n = CLPRED_EXTRAP_STEPS;

		// Steady visual pacing clocks for rival karts and moving projectiles:
		// Glide smoothly through 1-tick packet stalls, bursts, and upload hiccups while catching up on real ping shifts.
		{
			uint32_t item_vis_n = min(n, CLPRED_ITEM_VIS_EXTRAP_MAX + cl_pred.vis_coast_tics);
			double rival_cap, item_cap, prev_rc, prev_ic;
			dboolean item_hold_steady;
			if (item_vis_n > CLPRED_EXTRAP_STEPS)
				item_vis_n = CLPRED_EXTRAP_STEPS;

			rival_cap = (double)min((uint32_t)(CLPRED_VIS_EXTRAP_MAX + CLPRED_VIS_COAST_MAX), (uint32_t)CLPRED_EXTRAP_STEPS);
			item_cap = (double)min((uint32_t)(CLPRED_ITEM_VIS_EXTRAP_MAX + CLPRED_VIS_COAST_MAX), (uint32_t)CLPRED_EXTRAP_STEPS);
			prev_rc = cl_pred.vis_clock_rival;
			prev_ic = cl_pred.vis_clock_item;

			cl_pred.vis_clock_rival = CL_PredAdvanceVisClock(prev_rc, cl_pred.vis_clock_init, sv_adv, (double)vis_n, rival_cap);
			cl_pred.vis_clock_item = CL_PredAdvanceVisClock(prev_ic, cl_pred.vis_clock_init, sv_adv, (double)item_vis_n, item_cap);
			cl_pred.vis_clock_init = (n > 0);

			hold_steady = (sv_adv == 0 && fabs(cl_pred.vis_clock_rival - prev_rc) < 0.01);
			item_hold_steady = (sv_adv == 0 && fabs(cl_pred.vis_clock_item - prev_ic) < 0.01);

			// 1. Update extrapolated rival karts FIRST so moving projectiles can check same-tic rival hit-stop!
			CL_PredUpdateExtrapPlayers(cl_pred.vis_clock_rival, sv_adv, hold_steady);

			// 2. Update nearby projectiles, static hazards, and item boxes using the steady visual clock and fresh rival positions
			CL_PredUpdateExtrapItems(max(n, item_vis_n), cl_pred.vis_clock_item, item_hold_steady);

			cl_pred.last_vis_extrap_n = vis_n;
			cl_pred.last_item_vis_extrap_n = item_vis_n;
		}
	}

	// 3. Single-pass local shadow replay + optional reconciliation pose capture (1 replay instead of 3-4)
	memset(&recon_pose, 0, sizeof(recon_pose));
	CL_PredRefreshShadowPhysics(do_recon, recon_n, do_recon ? &recon_pose : NULL);
	if (!cl_pred.shadow_valid)
		return;

	if (do_recon && recon_pose.valid)
		CL_PredApplyReconcilePose(p, &recon_pose);

	cl_pred.prev_shadow_in_pain = P_PlayerInPain(&cl_pred.shadow_player);
	cl_pred.prev_server_in_pain = P_PlayerInPain(p);

	if (cl_pred.fast_catchup_tics > 0)
		cl_pred.fast_catchup_tics--;

	head_seq = (n > 0) ? cl_pred.queue[n - 1].seq : cl_pred.confirmed_seq;
	CL_PredCapturePose(&cl_pred.shadow_player, &cl_pred.shadow_mo, &next_pose);
	if (cl_pred.predicted_tics > 0)
		CL_PredApplyLuaVisualOverrides(consoleplayer, p, &cl_pred.shadow_player, &cl_pred.shadow_mo, cl_pred.predicted_tics, &next_pose);

	force_snap = (!cl_pred.pose_new.valid
		|| !cv_cl_movement_smooth.value
		|| p->mo->resetinterp);

	if (force_snap)
	{
		cl_pred.pose_old = next_pose;
		cl_pred.pose_new = next_pose;
		CL_PredClearLocalSmoothErr();
		cl_pred.smooth_snaps++;
	}
	else
	{
		cl_pred.pose_old = cl_pred.pose_new;
		cl_pred.pose_new = next_pose;
	}

	cl_pred.last_head_seq = head_seq;
	CL_PredFlushShadowSounds();
	CL_PredFlushShadowVfx();
	CL_PredFlushAndStepGhostProjs(n);
	cl_pred.prev_shadow_kart_overlap = cl_pred.shadow_kart_overlap_cur;
	CL_PredUpdateLapFeedback();
	CL_PredUpdateItemHitFeedback();

	if (CL_PredIsDrivingCamera0())
	{
		// Keep localangle[0] synced to predicted shadow angle for camera & first-person view
		localangle[0] = cl_pred.shadow_mo.angle;

		R_UpdateViewInterpolationSingle(0);

		if (camera[0].chase)
		{
			CL_PredStepChaseCamera(&players[consoleplayer], &camera[0], false);
		}

		if (rendermode != render_none && players[consoleplayer].mo)
		{
			const dboolean skybox = (skyboxmo[0] && cv_skybox.value);
			if (skyVisiblePerPlayer[0] && skybox)
				R_SkyboxFrame(0);
			R_SetupFrame(0, skybox);
		}
	}

	CL_PredMaybePrintDebugLog();
}

// =========================================================================
// Netcode: Built-in accuracy self-test (cl_movement_selftest > 0)
// Replays past offline inputs through our shadow simulator and compares the
// result against real kart physics to verify prediction stays 100% accurate.
// =========================================================================

#define CLPRED_SELFTEST_RING 16

typedef struct cl_pred_st_slot_s
{
	dboolean valid;
	tic_t lt;
	player_t player;
	mobj_t mo;
	sector_t *secs[32];
	int32_t sec_count;
	ticcmd_t raw_cmd; // command executed at (lt - 1) to reach state at lt
} cl_pred_st_slot_t;

typedef struct cl_pred_st_state_s
{
	cl_pred_st_slot_t ring[CLPRED_SELFTEST_RING];
	tic_t last_lt;
	uint32_t samples;
	uint32_t exact;
	uint32_t mismatches;
	fixed_t max_xy;
	fixed_t max_z;
	uint32_t max_ang;
	fixed_t max_mom;
	int32_t max_drift;
	int32_t max_charge;
} cl_pred_st_state_t;

static cl_pred_st_state_t cl_pred_st;

void CL_PredSelfTestOnTic(tic_t executed_tic, const ticcmd_t *raw_cmd)
{
	const player_t *p;
	uint32_t horizon, k;
	cl_pred_st_slot_t *cur_slot;

	(void)executed_tic;

	if (cv_cl_movement_selftest.value <= 0)
		return;

	if (gamestate != GS_LEVEL || !playeringame[consoleplayer] || !raw_cmd || leveltime == 0)
	{
		memset(&cl_pred_st, 0, sizeof(cl_pred_st));
		return;
	}

	p = &players[consoleplayer];
	if (leveltime <= cl_pred_st.last_lt || !CL_PredIsPlayerEligible(p))
	{
		memset(&cl_pred_st, 0, sizeof(cl_pred_st));
		cl_pred_st.last_lt = leveltime;
		return;
	}

	cl_pred_st.last_lt = leveltime;

	cur_slot = &cl_pred_st.ring[leveltime % CLPRED_SELFTEST_RING];
	cur_slot->valid = true;
	cur_slot->lt = leveltime;
	cur_slot->player = *p;
	cur_slot->mo = *p->mo;
	cur_slot->sec_count = 0;
	{
		const msecnode_t *node;
		for (node = p->mo->touching_sectorlist; node && cur_slot->sec_count < 32; node = node->m_sectorlist_next)
		{
			if (node->m_sector)
				cur_slot->secs[cur_slot->sec_count++] = node->m_sector;
		}
	}
	cur_slot->raw_cmd = *raw_cmd;

	horizon = (uint32_t)cv_cl_movement_selftest.value;
	if (horizon > 12)
		horizon = 12;

	if (leveltime > horizon)
	{
		tic_t start_lt = leveltime - horizon;
		const cl_pred_st_slot_t *start_slot = &cl_pred_st.ring[start_lt % CLPRED_SELFTEST_RING];
		dboolean chain_ok = (start_slot->valid && start_slot->lt == start_lt);
		ticcmd_t cmds[12];

		for (k = 0; chain_ok && k < horizon; k++)
		{
			tic_t step_lt = start_lt + 1 + k;
			const cl_pred_st_slot_t *step_slot = &cl_pred_st.ring[step_lt % CLPRED_SELFTEST_RING];
			if (!step_slot->valid || step_slot->lt != step_lt)
				chain_ok = false;
			else
				cmds[k] = step_slot->raw_cmd;
		}

		if (chain_ok)
		{
			player_t pred_p;
			mobj_t pred_mo;
			fixed_t ex, ey, ez, emx, emy, emz, xy_err, mom_err;
			uint32_t ang_err;
			int32_t drift_err, chg_err;

			CL_PredReplayOnConsolePlayer(&start_slot->player, &start_slot->mo,
				start_slot->secs, start_slot->sec_count,
				start_lt, cmds, NULL, horizon, false, 0, NULL,
				&pred_p, &pred_mo, NULL, NULL);

			ex = abs(pred_mo.x - p->mo->x);
			ey = abs(pred_mo.y - p->mo->y);
			ez = abs(pred_mo.z - p->mo->z);
			xy_err = max(ex, ey);
			ang_err = (uint32_t)abs((int32_t)(pred_mo.angle - p->mo->angle));
			emx = abs(pred_mo.momx - p->mo->momx);
			emy = abs(pred_mo.momy - p->mo->momy);
			emz = abs(pred_mo.momz - p->mo->momz);
			mom_err = max(max(emx, emy), emz);
			drift_err = abs((int32_t)pred_p.drift - (int32_t)p->drift);
			chg_err = abs((int32_t)pred_p.driftcharge - (int32_t)p->driftcharge);

			cl_pred_st.samples++;
			if (xy_err > cl_pred_st.max_xy) cl_pred_st.max_xy = xy_err;
			if (ez > cl_pred_st.max_z) cl_pred_st.max_z = ez;
			if (ang_err > cl_pred_st.max_ang) cl_pred_st.max_ang = ang_err;
			if (mom_err > cl_pred_st.max_mom) cl_pred_st.max_mom = mom_err;
			if (drift_err > cl_pred_st.max_drift) cl_pred_st.max_drift = drift_err;
			if (chg_err > cl_pred_st.max_charge) cl_pred_st.max_charge = chg_err;

			if (xy_err == 0 && ez == 0 && ang_err == 0 && mom_err == 0 && drift_err == 0 && chg_err == 0)
			{
				cl_pred_st.exact++;
			}
			else
			{
				cl_pred_st.mismatches++;
				if (cl_pred_st.mismatches <= 15)
				{
					CONS_Printf("[CL_PRED_SELFTEST] MISMATCH lt=%u H=%u dx=%d dy=%d dz=%d dang=%u dmx=%d dmy=%d dmz=%d ddrift=%d dchg=%d (spd=%d drift=%d chg=%d snk=%d/%d fb=%d/%d ns=%u/%u np=%u/%u sb=%d/%d off=%d/%d)\n",
						leveltime, horizon,
						pred_mo.x - p->mo->x, pred_mo.y - p->mo->y, pred_mo.z - p->mo->z,
						ang_err,
						pred_mo.momx - p->mo->momx, pred_mo.momy - p->mo->momy, pred_mo.momz - p->mo->momz,
						(int32_t)pred_p.drift - (int32_t)p->drift,
						(int32_t)pred_p.driftcharge - (int32_t)p->driftcharge,
						p->speed >> FRACBITS, p->drift, p->driftcharge,
						pred_p.sneakertimer, p->sneakertimer,
						pred_p.floorboost, p->floorboost,
						pred_p.numsneakers, p->numsneakers,
						pred_p.numpanels, p->numpanels,
						pred_p.speedboost, p->speedboost,
						pred_p.offroad, p->offroad);
				}
			}
		}
	}

	if ((leveltime % TICRATE) == 0)
	{
		CONS_Printf("[CL_PRED_SELFTEST] lt=%u H=%u samples=%u exact=%u mis=%u max_xy=%d max_z=%d max_ang=%u max_mom=%d max_drift=%d max_chg=%d rng_viol=%u\n",
			leveltime, horizon,
			cl_pred_st.samples, cl_pred_st.exact, cl_pred_st.mismatches,
			cl_pred_st.max_xy, cl_pred_st.max_z, cl_pred_st.max_ang,
			cl_pred_st.max_mom, cl_pred_st.max_drift, cl_pred_st.max_charge,
			cl_pred.rng_violations);
	}
}

// =========================================================================
// Netcode: Visual rendering, smoothing, steering feel & HUD helpers
// Feeds our smooth predicted kart pose into steering input, the HUD,
// high-FPS frame interpolation, and sprite/color rendering.
// =========================================================================

// Netcode: Return our predicted kart so steering sensitivity reacts instantly when drifting or boosting
const player_t *CL_PredGetTurnPlayer(void)
{
	if (!CL_PredShadowReady() || cl_pred.predicted_tics == 0
		|| gamestate != GS_LEVEL || !addedtogame || P_IsPredicting())
	{
		return NULL;
	}
	return &cl_pred.shadow_player;
}

// Netcode: Return our predicted kart for local HUD elements (speedometer, drift meter, laps, items, input display)
const player_t *CL_PredGetHudPlayer(const player_t *stplyr)
{
	if (stplyr && CL_PredShadowReady() && gamestate == GS_LEVEL && stplyr == &players[consoleplayer])
		return &cl_pred.shadow_player;
	return stplyr;
}

// Netcode: Keep the start-of-race "3, 2, 1, GO!" countdown synced to our predicted kart's launch tick
tic_t CL_PredGetHudLeveltime(const player_t *stplyr)
{
	tic_t hudtime;

	if (leveltime < introtime)
		cl_pred.last_hud_countdown_tic = 0;

	if (!stplyr || !CL_PredShadowReady() || gamestate != GS_LEVEL || stplyr != &players[consoleplayer])
		return leveltime;

	hudtime = leveltime + cl_pred.predicted_tics;
	if (hudtime < cl_pred.last_hud_countdown_tic)
		hudtime = cl_pred.last_hud_countdown_tic;
	else
		cl_pred.last_hud_countdown_tic = hudtime;

	return hudtime;
}

// Netcode: True when prediction is actively stepping camera 0 without being stuck at the cap
dboolean CL_PredIsSmoothingActive(void)
{
	return CL_PredIsDrivingCamera0()
		&& cv_cl_movement_maxtics.value > 0
		&& cl_pred.queue_len < (uint32_t)cv_cl_movement_maxtics.value;
}

// Netcode: True during a late-packet tick where 60 FPS smoothing stays on for predicted karts/items
// while unpredicted world objects should hold at their latest confirmed spot instead of rewinding
dboolean CL_PredIsServerTicStalled(void)
{
	return cl_pred.server_tic_stalled && CL_PredIsSmoothingActive();
}

// Netcode: Gradually shrink visual correction offsets each rendered frame so server fixes glide smoothly
void CL_PredUpdateVisualSmoothing(fixed_t deltatics_fixed)
{
	double dt_sec, rate, local_rate, rival_factor, item_factor;
	uint32_t i;

	if (!cl_pred.shadow_valid || !cv_cl_movement.value || !cv_cl_movement_smooth.value)
	{
		CL_PredResetSmoothAndError();
		return;
	}

	dt_sec = FIXED_TO_FLOAT(deltatics_fixed) / (double)TICRATE;
	if (dt_sec <= 0.0)
		return;
	if (dt_sec > 0.25)
		dt_sec = 0.25;

	rate = max((double)cv_cl_movement_smoothrate.value * 0.5, 1.0);

	// Use a gentler bleed rate during pain spinouts (~0.35s convergence), and briefly speed up
	// catch-up after a sudden non-pain Lua velocity launch/jump (e.g. Acrobatics zip-boost).
	local_rate = rate;
	if (playeringame[consoleplayer] && P_PlayerInPain(&players[consoleplayer]))
	{
		local_rate = min(local_rate, 9.0);
	}
	else if (cl_pred.fast_catchup_tics > 0)
	{
		double boost_rate = max(rate * 2.5, 42.0);
		local_rate = max(local_rate, boost_rate);
	}

	if (cl_pred.smooth_err_x || cl_pred.smooth_err_y || cl_pred.smooth_err_z
		|| cl_pred.smooth_err_angle || cl_pred.smooth_err_drawangle
		|| cl_pred.cam_smooth_err_x || cl_pred.cam_smooth_err_y || cl_pred.cam_smooth_err_z
		|| cl_pred.cam_smooth_err_angle)
	{
		double factor = exp(-local_rate * dt_sec);
		CL_PredDecayVec3(&cl_pred.smooth_err_x, &cl_pred.smooth_err_y, &cl_pred.smooth_err_z, factor);
		CL_PredDecayAngle(&cl_pred.smooth_err_angle, factor);
		CL_PredDecayAngle(&cl_pred.smooth_err_drawangle, factor);
		CL_PredDecayVec3(&cl_pred.cam_smooth_err_x, &cl_pred.cam_smooth_err_y, &cl_pred.cam_smooth_err_z, factor);
		CL_PredDecayAngle(&cl_pred.cam_smooth_err_angle, factor);
	}

	rival_factor = exp(-min(rate, 11.0) * dt_sec);
	for (i = 0; i < CLPRED_MAX_EXTRAP_PLAYERS; i++)
	{
		if (!cl_pred.extrap_players[i].active)
			continue;
		if (cl_pred.extrap_players[i].smooth_err_x || cl_pred.extrap_players[i].smooth_err_y
			|| cl_pred.extrap_players[i].smooth_err_z
			|| cl_pred.extrap_players[i].smooth_vel_x || cl_pred.extrap_players[i].smooth_vel_y
			|| cl_pred.extrap_players[i].smooth_vel_z)
		{
			CL_PredDecayCritDampedVec3(
				&cl_pred.extrap_players[i].smooth_err_x,
				&cl_pred.extrap_players[i].smooth_err_y,
				&cl_pred.extrap_players[i].smooth_err_z,
				&cl_pred.extrap_players[i].smooth_vel_x,
				&cl_pred.extrap_players[i].smooth_vel_y,
				&cl_pred.extrap_players[i].smooth_vel_z,
				14.0, dt_sec);
		}
		if (cl_pred.extrap_players[i].smooth_err_drawangle)
			CL_PredDecayAngle(&cl_pred.extrap_players[i].smooth_err_drawangle, rival_factor);
	}

	(void)item_factor;
	for (i = 0; i < cl_pred.extrap_count; i++)
	{
		if (!cl_pred.extrap_items[i].smooth_err_x && !cl_pred.extrap_items[i].smooth_err_y
			&& !cl_pred.extrap_items[i].smooth_err_z
			&& !cl_pred.extrap_items[i].smooth_vel_x && !cl_pred.extrap_items[i].smooth_vel_y
			&& !cl_pred.extrap_items[i].smooth_vel_z)
			continue;
		CL_PredDecayCritDampedVec3(
			&cl_pred.extrap_items[i].smooth_err_x,
			&cl_pred.extrap_items[i].smooth_err_y,
			&cl_pred.extrap_items[i].smooth_err_z,
			&cl_pred.extrap_items[i].smooth_vel_x,
			&cl_pred.extrap_items[i].smooth_vel_y,
			&cl_pred.extrap_items[i].smooth_vel_z,
			22.0, dt_sec);
	}
}

// Netcode: Check if this sprite is our local player's kart and should be drawn at the predicted spot
dboolean CL_PredShouldRenderMobj(const mobj_t *mobj)
{
	return (CL_PredShadowReady()
		&& cl_pred.pose_new.valid
		&& gamestate == GS_LEVEL
		&& mobj != NULL
		&& mobj == players[consoleplayer].mo
		&& !P_IsPredicting());
}

// Netcode: Blend between last tic's and this tic's predicted kart pose (plus smoothing offset) for high-FPS rendering
void CL_PredInterpolateMobjState(fixed_t frac, interpmobjstate_t *out)
{
	const cl_pred_pose_t *a = cl_pred.pose_old.valid ? &cl_pred.pose_old : &cl_pred.pose_new;
	const cl_pred_pose_t *b = &cl_pred.pose_new;
	dboolean at_end = (frac >= FRACUNIT);
	fixed_t f = at_end ? FRACUNIT : max(frac, 0);

	CL_PredEvalVec3(a->x, a->y, a->z, b->x, b->y, b->z,
		cl_pred.smooth_err_x, cl_pred.smooth_err_y, cl_pred.smooth_err_z,
		f, &out->x, &out->y, &out->z);
	out->subsector = R_PointInSubsector(out->x, out->y);
	out->angle = (at_end ? b->drawangle : CL_PredLerpAngle(a->drawangle, b->drawangle, f))
		+ (angle_t)cl_pred.smooth_err_drawangle;

	out->spritexscale = at_end ? b->spritexscale : CL_PredLerpFixed(a->spritexscale, b->spritexscale, f);
	out->spriteyscale = at_end ? b->spriteyscale : CL_PredLerpFixed(a->spriteyscale, b->spriteyscale, f);
	out->spritexoffset = at_end ? b->spritexoffset : CL_PredLerpFixed(a->spritexoffset, b->spritexoffset, f);
	out->spriteyoffset = at_end ? b->spriteyoffset : CL_PredLerpFixed(a->spriteyoffset, b->spriteyoffset, f);

	if (at_end || a->scale == b->scale)
	{
		out->scale = b->scale;
		out->radius = b->radius;
		out->height = b->height;
	}
	else
	{
		out->scale = CL_PredLerpFixed(a->scale, b->scale, f);
		out->radius = (b->scale != 0) ? FixedMul(b->radius, FixedDiv(out->scale, b->scale)) : b->radius;
		out->height = (b->scale != 0) ? FixedMul(b->height, FixedDiv(out->scale, b->scale)) : b->height;
	}

#ifdef HWRENDER
	if (!at_end && rendermode == render_opengl && cv_glmodels.value)
	{
		out->pitch = CL_PredLerpAngle(a->pitch, b->pitch, f);
		out->roll = CL_PredLerpAngle(a->roll, b->roll, f);
		out->slopepitch = CL_PredLerpAngle(a->slopepitch, b->slopepitch, f);
		out->sloperoll = CL_PredLerpAngle(a->sloperoll, b->sloperoll, f);
		return;
	}
#endif
	out->pitch = b->pitch;
	out->roll = b->roll;
	out->slopepitch = b->slopepitch;
	out->sloperoll = b->sloperoll;
}

dboolean CL_PredGetInterpolatedMobjPos(const mobj_t *mobj, fixed_t frac, fixed_t *out_x, fixed_t *out_y, fixed_t *out_z)
{
	if (CL_PredShouldRenderMobj(mobj))
	{
		const cl_pred_pose_t *a = cl_pred.pose_old.valid ? &cl_pred.pose_old : &cl_pred.pose_new;
		const cl_pred_pose_t *b = &cl_pred.pose_new;
		CL_PredEvalVec3(a->x, a->y, a->z, b->x, b->y, b->z,
			cl_pred.smooth_err_x, cl_pred.smooth_err_y, cl_pred.smooth_err_z,
			frac, out_x, out_y, out_z);
		return true;
	}

	if (cv_cl_movement.value && cv_cl_movement_extrapplayers.value && !P_IsPredicting())
	{
		int32_t slot = CL_PredFindRivalSlotByMobj(mobj, false);
		if (slot >= 0)
		{
			const cl_pred_pose_t *a = cl_pred.extrap_players[slot].pose_old.valid
				? &cl_pred.extrap_players[slot].pose_old : &cl_pred.extrap_players[slot].pose_new;
			const cl_pred_pose_t *b = &cl_pred.extrap_players[slot].pose_new;
			CL_PredEvalVec3(a->x, a->y, a->z, b->x, b->y, b->z,
				cl_pred.extrap_players[slot].smooth_err_x,
				cl_pred.extrap_players[slot].smooth_err_y,
				cl_pred.extrap_players[slot].smooth_err_z,
				frac, out_x, out_y, out_z);
			return true;
		}
	}

	return false;
}

void CL_PredGetRenderOffsets(const mobj_t *mobj, fixed_t *sprxoff, fixed_t *spryoff, fixed_t *sprzoff, fixed_t *crash_zoffset)
{
	if (CL_PredShouldRenderMobj(mobj))
	{
		*sprxoff = cl_pred.pose_new.sprxoff;
		*spryoff = cl_pred.pose_new.spryoff;
		*sprzoff = cl_pred.pose_new.sprzoff;
		*crash_zoffset = cl_pred.pose_new.crash_zoffset;
	}
	else
	{
		*sprxoff = mobj->sprxoff;
		*spryoff = mobj->spryoff;
		*sprzoff = mobj->sprzoff;
		*crash_zoffset = mobj->player ? mobj->player->crash_zoffset : 0;
	}
}

void CL_PredGetRenderSprite(const mobj_t *mobj, spritenum_t *out_sprite, uint8_t *out_sprite2, uint32_t *out_frame)
{
	if (CL_PredShouldRenderMobj(mobj))
	{
		if (out_sprite)
			*out_sprite = cl_pred.pose_new.sprite;
		if (out_sprite2)
			*out_sprite2 = cl_pred.pose_new.sprite2;
		if (out_frame)
			*out_frame = (mobj->frame & ~(FF_FRAMEMASK | FF_BRIGHTMASK))
				| (cl_pred.pose_new.frame & (FF_FRAMEMASK | FF_BRIGHTMASK));
	}
	else
	{
		if (out_sprite)
			*out_sprite = mobj->sprite;
		if (out_sprite2)
			*out_sprite2 = mobj->sprite2;
		if (out_frame)
			*out_frame = mobj->frame;
	}
}

angle_t CL_PredGetRenderRollAngle(const mobj_t *mobj)
{
	if (!mobj)
		return 0;

	if (CL_PredShouldRenderMobj(mobj))
	{
		const cl_pred_pose_t *a = cl_pred.pose_old.valid ? &cl_pred.pose_old : &cl_pred.pose_new;
		const cl_pred_pose_t *b = &cl_pred.pose_new;
		fixed_t frac = R_GetTimeFrac(RTF_LEVEL);
		if (frac >= FRACUNIT || a->rollangle == b->rollangle)
			return b->rollangle;
		if (frac < 0)
			frac = 0;
		return CL_PredLerpAngle(a->rollangle, b->rollangle, frac);
	}

	return mobj->rollangle;
}

uint32_t CL_PredGetRenderFlags2(const mobj_t *mobj)
{
	if (!mobj)
		return 0;
	if (CL_PredShouldRenderMobj(mobj))
		return cl_pred.pose_new.renderflags2;
	return mobj->renderflags2;
}

void CL_PredGetRenderRollingOffsets(const mobj_t *mobj, int16_t *out_rx, int16_t *out_ry)
{
	if (!mobj)
	{
		if (out_rx) *out_rx = 0;
		if (out_ry) *out_ry = 0;
		return;
	}
	if (CL_PredShouldRenderMobj(mobj))
	{
		if (out_rx) *out_rx = cl_pred.pose_new.rollingxoffset;
		if (out_ry) *out_ry = cl_pred.pose_new.rollingyoffset;
		return;
	}
	if (out_rx) *out_rx = mobj->rollingxoffset;
	if (out_ry) *out_ry = mobj->rollingyoffset;
}

void CL_PredGetRenderColor(const mobj_t *mobj, uint16_t *out_color, dboolean *out_colorized)
{
	if (CL_PredShouldRenderMobj(mobj))
	{
		if (out_color)
			*out_color = cl_pred.pose_new.color;
		if (out_colorized)
			*out_colorized = cl_pred.pose_new.colorized;
	}
	else if (mobj)
	{
		if (out_color)
			*out_color = mobj->color;
		if (out_colorized)
			*out_colorized = mobj->colorized;
	}
}

dboolean CL_PredGetRenderFullBright(const mobj_t *mobj, dboolean *out_fullbright)
{
	if (!CL_PredShouldRenderMobj(mobj))
		return false;

	if (mobj->renderflags & RF_BRIGHTMASK)
		*out_fullbright = ((mobj->renderflags & RF_BRIGHTMASK) == RF_FULLBRIGHT);
	else
		*out_fullbright = ((cl_pred.pose_new.frame & FF_BRIGHTMASK) == FF_FULLBRIGHT);
	return true;
}

sector_t *CL_PredGetRenderSector(void)
{
	if (!cl_pred.shadow_valid || !cl_pred.pose_new.valid)
		return NULL;
	return CL_PredSectorAt(cl_pred.pose_new.x + cl_pred.smooth_err_x,
		cl_pred.pose_new.y + cl_pred.smooth_err_y, NULL);
}

// =========================================================================
// Netcode: Kart-attached effects & held/orbiting items
// Moves drift sparks, tire dust, boost flames, shields, and orbiting items
// forward from the server kart onto the predicted kart so they stay glued
// instead of floating behind you.
// =========================================================================

static dboolean CL_PredIsKartBoundThokState(const mobj_t *mobj)
{
	statenum_t st;

	if (!mobj || !mobj->state)
		return false;

	st = (statenum_t)(mobj->state - states);
	return ((st >= S_LZIO11 && st <= S_LZIO19)
		|| (st >= S_LZIO21 && st <= S_LZIO29)
		|| (st >= S_KLIT1 && st <= S_KLIT12)
		|| (st >= S_KSPARK1 && st <= S_KSPARK13)
		|| (st >= S_SPLISH1 && st <= S_SPLISH9));
}

static dboolean CL_PredIsDynamicMovingItem(const mobj_t *mo, fixed_t scale);

// Netcode: Returns true if mo is currently tracked as an extrapolated/launched moving projectile
// or qualifies as a dynamic moving item (built-in or custom BLua) whose child VFX should follow it.
static dboolean CL_PredIsTrackedMovingItem(const mobj_t *mo)
{
	uint32_t i;
	fixed_t scale;

	if (!mo || mo->type == MT_PLAYER || P_MobjWasRemoved(mo))
		return false;

	for (i = 0; i < cl_pred.extrap_count; i++)
	{
		if (cl_pred.extrap_items[i].mo == mo)
			return true;
	}
	for (i = 0; i < cl_pred.launch_count; i++)
	{
		if (cl_pred.launch_items[i].mo == mo)
			return true;
	}
	for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
	{
		if (cl_pred.extrap_dead[i].mo == mo && leveltime <= cl_pred.extrap_dead[i].expire_tic)
			return true;
	}

	scale = (mapobjectscale > 0) ? mapobjectscale : FRACUNIT;
	return CL_PredIsDynamicMovingItem(mo, scale);
}

static dboolean CL_PredFindExtrapParentOffset(const mobj_t *parent, const mobj_t *child, fixed_t frac,
	fixed_t *out_dx, fixed_t *out_dy, fixed_t *out_dz)
{
	uint32_t i;

	if (!parent || !cv_cl_movement.value || !cv_cl_movement_extrapitems.value)
		return false;

	for (i = 0; i < cl_pred.extrap_count; i++)
	{
		if (cl_pred.extrap_items[i].mo == parent)
		{
			fixed_t ex, ey, ez, ax, ay, az;
			fixed_t wf = CL_PredIsServerTicStalled() ? FRACUNIT : frac;
			// Anchor to parent's end-of-tic pose when a freshly spawned child (e.g. MT_WATERTRAIL)
			// has old == current while its parent moved, preventing 35 Hz sawtooth jitter.
			dboolean child_uninterp = (child != NULL
				&& child->old_x == child->x && child->old_y == child->y && child->old_z == child->z
				&& (parent->old_x != parent->x || parent->old_y != parent->y || parent->old_z != parent->z));
			fixed_t parent_wf = child_uninterp ? FRACUNIT : wf;
			CL_PredEvalVec3(cl_pred.extrap_items[i].old_x, cl_pred.extrap_items[i].old_y, cl_pred.extrap_items[i].old_z,
				cl_pred.extrap_items[i].new_x, cl_pred.extrap_items[i].new_y, cl_pred.extrap_items[i].new_z,
				cl_pred.extrap_items[i].smooth_err_x, cl_pred.extrap_items[i].smooth_err_y, cl_pred.extrap_items[i].smooth_err_z,
				frac, &ex, &ey, &ez);
			CL_PredEvalVec3(parent->old_x, parent->old_y, parent->old_z,
				parent->x, parent->y, parent->z, 0, 0, 0, parent_wf, &ax, &ay, &az);
			if (out_dx) *out_dx = ex - ax;
			if (out_dy) *out_dy = ey - ay;
			if (out_dz) *out_dz = ez - az;
			return true;
		}
	}

	// Keep trails aligned on recently rear-launched local projectiles too
	for (i = 0; i < cl_pred.launch_count; i++)
	{
		if (cl_pred.launch_items[i].mo == parent && cl_pred.launch_items[i].max_tics > 0)
		{
			fixed_t t_rem = max(((fixed_t)cl_pred.launch_items[i].tics_left * FRACUNIT) - CLAMP(frac, 0, FRACUNIT), 0);
			fixed_t w = FixedDiv(t_rem, (fixed_t)cl_pred.launch_items[i].max_tics * FRACUNIT);
			if (out_dx) *out_dx = FixedMul(cl_pred.launch_items[i].off_x, w);
			if (out_dy) *out_dy = FixedMul(cl_pred.launch_items[i].off_y, w);
			if (out_dz) *out_dz = FixedMul(cl_pred.launch_items[i].off_z, w);
			return true;
		}
	}

	// Keep fading MT_GHOST tails aligned after projectile explodes/stops
	for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
	{
		if (cl_pred.extrap_dead[i].mo == parent && leveltime <= cl_pred.extrap_dead[i].expire_tic)
		{
			if (out_dx) *out_dx = cl_pred.extrap_dead[i].dx;
			if (out_dy) *out_dy = cl_pred.extrap_dead[i].dy;
			if (out_dz) *out_dz = cl_pred.extrap_dead[i].dz;
			return true;
		}
	}

	return false;
}

// Netcode: Pin a newly spawned stationary projectile afterimage (MT_GHOST) directly onto its parent's
// exact end-of-tic visual position so trails never scatter or detach across wall bounces or sub-frame frac
static dboolean CL_PredFindExtrapParentSpawnOffset(const mobj_t *parent, const mobj_t *child,
	fixed_t *out_dx, fixed_t *out_dy, fixed_t *out_dz)
{
	uint32_t i;

	if (!parent || !child || !cv_cl_movement.value || !cv_cl_movement_extrapitems.value)
		return false;

	for (i = 0; i < cl_pred.extrap_count; i++)
	{
		if (cl_pred.extrap_items[i].mo == parent)
		{
			fixed_t vx = cl_pred.extrap_items[i].new_x + cl_pred.extrap_items[i].smooth_err_x;
			fixed_t vy = cl_pred.extrap_items[i].new_y + cl_pred.extrap_items[i].smooth_err_y;
			fixed_t vz = cl_pred.extrap_items[i].new_z + cl_pred.extrap_items[i].smooth_err_z;
			if (out_dx) *out_dx = vx - child->x;
			if (out_dy) *out_dy = vy - child->y;
			if (out_dz) *out_dz = vz - child->z;
			return true;
		}
	}

	for (i = 0; i < cl_pred.launch_count; i++)
	{
		if (cl_pred.launch_items[i].mo == parent && cl_pred.launch_items[i].max_tics > 0)
		{
			fixed_t w = FixedDiv((fixed_t)cl_pred.launch_items[i].tics_left * FRACUNIT,
				(fixed_t)cl_pred.launch_items[i].max_tics * FRACUNIT);
			if (out_dx) *out_dx = FixedMul(cl_pred.launch_items[i].off_x, w);
			if (out_dy) *out_dy = FixedMul(cl_pred.launch_items[i].off_y, w);
			if (out_dz) *out_dz = FixedMul(cl_pred.launch_items[i].off_z, w);
			return true;
		}
	}

	for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
	{
		if (cl_pred.extrap_dead[i].mo == parent && leveltime <= cl_pred.extrap_dead[i].expire_tic)
		{
			if (out_dx) *out_dx = cl_pred.extrap_dead[i].dx;
			if (out_dy) *out_dy = cl_pred.extrap_dead[i].dy;
			if (out_dz) *out_dz = cl_pred.extrap_dead[i].dz;
			return true;
		}
	}

	return false;
}

static void CL_PredRebuildVisOwnerHash(void)
{
	CL_PredPtrHashRebuild(cl_pred.vis_owner_hash, CLPRED_VIS_OWNER_HASH_SIZE,
		cl_pred.vis_owners, sizeof(cl_pred.vis_owners[0]), cl_pred.vis_owner_count);
}

static int32_t CL_PredFindVisOwner(const mobj_t *mo)
{
	return CL_PredPtrHashFind(cl_pred.vis_owner_hash, CLPRED_VIS_OWNER_HASH_SIZE,
		cl_pred.vis_owners, sizeof(cl_pred.vis_owners[0]), cl_pred.vis_owner_count, mo);
}

static void CL_PredPruneVisOwners(void)
{
	uint32_t i, write_i = 0;

	for (i = 0; i < cl_pred.vis_owner_count; i++)
	{
		mobj_t *mo = cl_pred.vis_owners[i].mo;
		const mobj_t *owner = cl_pred.vis_owners[i].owner_mo;
		if (!mo || P_MobjWasRemoved(mo) || mo->thinker.function == (actionf_p1)P_RemoveThinkerDelayed
			|| !owner || P_MobjWasRemoved(owner))
		{
			continue;
		}
		if (write_i != i)
			cl_pred.vis_owners[write_i] = cl_pred.vis_owners[i];
		write_i++;
	}
	if (write_i != cl_pred.vis_owner_count)
	{
		cl_pred.vis_owner_count = write_i;
		CL_PredRebuildVisOwnerHash();
	}
}

// Netcode: Record a purely client-side visual owner for a built-in or mod effect (water wakes,
// splashes, sliptide dust, underwater bubbles, blasts, etc.) owned by either a kart OR a moving
// projectile/item (Orbinaut, Jawz, Ballhog, SPB, EggMine, custom BLua projectile) without touching mobj->target.
void CL_PredNoteVisualOwner(mobj_t *vfx_mo, const mobj_t *owner_mo, dboolean spawn_lock)
{
	int32_t slot;
	const mobj_t *resolved_owner;

	if (!vfx_mo || !owner_mo || vfx_mo == owner_mo || !CL_PredIsEnabledInLevel() || P_IsPredicting())
		return;

	// Keep moving projectiles as their own visual owner (never climb owner_mo->target back to the
	// thrower's kart, which would detach projectile water wakes and splashes onto the player!).
	resolved_owner = owner_mo;
	if (resolved_owner->type != MT_PLAYER && !CL_PredIsTrackedMovingItem(resolved_owner))
	{
		int32_t pslot = CL_PredFindVisOwner(resolved_owner);
		if (pslot >= 0)
			resolved_owner = cl_pred.vis_owners[pslot].owner_mo;
		else if (resolved_owner->target && !P_MobjWasRemoved(resolved_owner->target)
			&& (resolved_owner->target->type == MT_PLAYER || CL_PredIsTrackedMovingItem(resolved_owner->target)))
			resolved_owner = resolved_owner->target;
		else if (resolved_owner->tracer && !P_MobjWasRemoved(resolved_owner->tracer)
			&& (resolved_owner->tracer->type == MT_PLAYER || CL_PredIsTrackedMovingItem(resolved_owner->tracer)))
			resolved_owner = resolved_owner->tracer;
		else
			return;
	}
	if (!resolved_owner || P_MobjWasRemoved(resolved_owner))
		return;

	slot = CL_PredFindVisOwner(vfx_mo);
	if (slot >= 0)
	{
		cl_pred.vis_owners[slot].owner_mo = resolved_owner;
		cl_pred.vis_owners[slot].spawn_lock = spawn_lock;
		cl_pred.vis_owners[slot].locked_done = false;
		return;
	}

	if (cl_pred.vis_owner_count >= CLPRED_MAX_VIS_OWNERS)
	{
		CL_PredPruneVisOwners();
		if (cl_pred.vis_owner_count >= CLPRED_MAX_VIS_OWNERS)
		{
			memmove(&cl_pred.vis_owners[0], &cl_pred.vis_owners[1],
				(CLPRED_MAX_VIS_OWNERS - 1) * sizeof(cl_pred.vis_owners[0]));
			slot = CLPRED_MAX_VIS_OWNERS - 1;
			cl_pred.vis_owners[slot].mo = vfx_mo;
			cl_pred.vis_owners[slot].owner_mo = resolved_owner;
			cl_pred.vis_owners[slot].spawn_lock = spawn_lock;
			cl_pred.vis_owners[slot].locked_done = false;
			CL_PredRebuildVisOwnerHash();
			return;
		}
	}

	slot = (int32_t)(cl_pred.vis_owner_count++);
	cl_pred.vis_owners[slot].mo = vfx_mo;
	cl_pred.vis_owners[slot].owner_mo = resolved_owner;
	cl_pred.vis_owners[slot].spawn_lock = spawn_lock;
	cl_pred.vis_owners[slot].locked_done = false;
	CL_PredPtrHashInsert(cl_pred.vis_owner_hash, CLPRED_VIS_OWNER_HASH_SIZE, vfx_mo, (uint32_t)slot);
}

const mobj_t *CL_PredGetVisualOwner(const mobj_t *vfx_mo)
{
	int32_t slot = CL_PredFindVisOwner(vfx_mo);
	if (slot < 0)
		return NULL;
	if (!cl_pred.vis_owners[slot].owner_mo || P_MobjWasRemoved(cl_pred.vis_owners[slot].owner_mo))
		return NULL;
	return cl_pred.vis_owners[slot].owner_mo;
}

void CL_PredSetVisualSpawnScope(const mobj_t *owner_mo)
{
	cl_pred.vis_spawn_scope_owner = owner_mo;
}

const mobj_t *CL_PredGetVisualSpawnScope(void)
{
	if (!cl_pred.vis_spawn_scope_owner || P_MobjWasRemoved(cl_pred.vis_spawn_scope_owner))
		return NULL;
	return cl_pred.vis_spawn_scope_owner;
}

static void CL_PredRebuildLockedTrailHash(void);
static int32_t CL_PredFindLockedTrail(const mobj_t *mo);
static void CL_PredRegisterLockedTrail(mobj_t *mo, fixed_t dx, fixed_t dy, fixed_t dz);

// Netcode: Shift a burst spawned by an extrapolated moving projectile (e.g. Ballhog boom) to the projectile's predicted spot
void CL_PredNoteExtrapChildBurst(mobj_t *vfx_mo, const mobj_t *extrap_parent)
{
	fixed_t dx, dy, dz;

	if (!vfx_mo || !extrap_parent || !cv_cl_movement_extrapitems.value || !CL_PredIsEnabledInLevel() || P_IsPredicting())
		return;

	if (CL_PredFindExtrapParentOffset(extrap_parent, NULL, FRACUNIT, &dx, &dy, &dz))
		CL_PredRegisterLockedTrail(vfx_mo, dx, dy, dz);
}

static void CL_PredRecordDeadExtrapParent(mobj_t *mo, fixed_t dx, fixed_t dy, fixed_t dz);

// Netcode: Immediately evict removed mobjs from every client-side prediction/render table so
// neither stale subsector=NULL pointers nor recycled heap addresses can ever reach the renderer.
void CL_PredOnMobjRemoved(const mobj_t *mo)
{
	int32_t slot;
	uint32_t i;

	if (!mo || P_IsPredicting())
		return;

	if (cl_pred.vis_spawn_scope_owner == mo)
		cl_pred.vis_spawn_scope_owner = NULL;
	if (cl_pred.shadow_itembox_hit == mo)
		cl_pred.shadow_itembox_hit = NULL;
	if (cl_pred.real_hazard_mo == mo)
		cl_pred.real_hazard_mo = NULL;
	for (i = 0; i < cl_pred.pending_hide_count; i++)
	{
		if (cl_pred.pending_hides[i].mo == mo)
			cl_pred.pending_hides[i].mo = NULL;
	}

	if (cl_pred.vis_owner_count > 0)
	{
		dboolean rebuilt = false;
		slot = CL_PredFindVisOwner(mo);
		if (slot >= 0)
		{
			uint32_t last = --cl_pred.vis_owner_count;
			if ((uint32_t)slot < last)
				cl_pred.vis_owners[slot] = cl_pred.vis_owners[last];
			rebuilt = true;
		}
		if (cl_pred.vis_owner_count > 0)
		{
			uint32_t write_i = 0;
			for (i = 0; i < cl_pred.vis_owner_count; i++)
			{
				if (cl_pred.vis_owners[i].owner_mo == mo)
				{
					rebuilt = true;
					continue;
				}
				if (write_i != i)
					cl_pred.vis_owners[write_i] = cl_pred.vis_owners[i];
				write_i++;
			}
			cl_pred.vis_owner_count = write_i;
		}
		if (rebuilt)
			CL_PredRebuildVisOwnerHash();
	}

	if (cl_pred.locked_trail_count > 0)
	{
		slot = CL_PredFindLockedTrail(mo);
		if (slot >= 0)
		{
			uint32_t last = --cl_pred.locked_trail_count;
			if ((uint32_t)slot < last)
				cl_pred.locked_trails[slot] = cl_pred.locked_trails[last];
			CL_PredRebuildLockedTrailHash();
		}
	}

	if (cl_pred.unlinked_follower_count > 0)
	{
		uint32_t write_i = 0;
		for (i = 0; i < cl_pred.unlinked_follower_count; i++)
		{
			if (cl_pred.unlinked_followers[i].mo == mo || cl_pred.unlinked_followers[i].owner_mo == mo)
				continue;
			if (write_i != i)
				cl_pred.unlinked_followers[write_i] = cl_pred.unlinked_followers[i];
			write_i++;
		}
		cl_pred.unlinked_follower_count = write_i;
	}

	CLPRED_SWAP_REMOVE(cl_pred.attached, cl_pred.attached_count, cl_pred.attached[_sr_i].mo == mo);
	CLPRED_SWAP_REMOVE(cl_pred.rival_attached, cl_pred.rival_attached_count, cl_pred.rival_attached[_sr_i].mo == mo);

	for (i = 0; i < cl_pred.extrap_count; )
	{
		if (cl_pred.extrap_items[i].mo == mo)
		{
			mobj_t *ex_mo = cl_pred.extrap_items[i].mo;
			fixed_t dx = (cl_pred.extrap_items[i].new_x + cl_pred.extrap_items[i].smooth_err_x) - mo->x;
			fixed_t dy = (cl_pred.extrap_items[i].new_y + cl_pred.extrap_items[i].smooth_err_y) - mo->y;
			fixed_t dz = (cl_pred.extrap_items[i].new_z + cl_pred.extrap_items[i].smooth_err_z) - mo->z;
			uint32_t last = --cl_pred.extrap_count;
			if (dx != 0 || dy != 0 || dz != 0)
				CL_PredRecordDeadExtrapParent(ex_mo, dx, dy, dz);
			if (i < last)
				cl_pred.extrap_items[i] = cl_pred.extrap_items[last];
			continue;
		}
		i++;
	}

	CLPRED_SWAP_REMOVE(cl_pred.extrap_children, cl_pred.extrap_child_count,
		cl_pred.extrap_children[_sr_i].mo == mo || cl_pred.extrap_children[_sr_i].parent == mo);
	CLPRED_SWAP_REMOVE(cl_pred.launch_items, cl_pred.launch_count, cl_pred.launch_items[_sr_i].mo == mo);

	if (cl_pred.extrap_player_count > 0)
	{
		for (i = 0; i < CLPRED_MAX_EXTRAP_PLAYERS; i++)
		{
			if (!cl_pred.extrap_players[i].active || cl_pred.extrap_players[i].mo != mo)
				continue;
			cl_pred.extrap_players[i].active = false;
			cl_pred.extrap_players[i].mo = NULL;
			if (cl_pred.extrap_player_count > 0)
				cl_pred.extrap_player_count--;
			CLPRED_SWAP_REMOVE(cl_pred.rival_attached, cl_pred.rival_attached_count,
				cl_pred.rival_attached[_sr_i].rival_slot == (int32_t)i);
		}
	}

	CLPRED_SWAP_REMOVE(cl_pred.near_hazards, cl_pred.near_hazard_count, cl_pred.near_hazards[_sr_i] == mo);
	CLPRED_SWAP_REMOVE(cl_pred.near_itemboxes, cl_pred.near_itembox_count, cl_pred.near_itemboxes[_sr_i] == mo);

	for (i = 0; i < CLPRED_MAX_BROKEN_BOXES; i++)
	{
		if (cl_pred.broken_boxes[i].mo == mo)
		{
			cl_pred.broken_boxes[i].mo = NULL;
			cl_pred.broken_boxes[i].seq = 0;
		}
	}

	for (i = 0; i < CLPRED_MAX_HIT_HAZARDS; i++)
	{
		if (cl_pred.hit_hazards[i].mo == mo)
		{
			cl_pred.hit_hazards[i].mo = NULL;
			cl_pred.hit_hazards[i].seq = 0;
			cl_pred.hit_hazards[i].hide = false;
		}
	}
}

// Netcode: True if this object is a purely visual, non-collidable effect (custom Lua freeslot or
// built-in visual dust/spark/smoke/explosion/splash/bubble type) safe to shift onto its owning kart.
static dboolean CL_PredIsGenericVisualModMobj(const mobj_t *mobj)
{
	if (!mobj || mobj->type == MT_PLAYER)
		return false;

	if (mobj->flags & (MF_SOLID | MF_SPECIAL | MF_MISSILE | MF_SHOOTABLE
		| MF_ENEMY | MF_BOSS | MF_SPRING | MF_MONITOR | MF_PUSHABLE | MF_AMBIENT
		| MF_BOUNCE | MF_GRENADEBOUNCE | MF_PAIN))
	{
		return false;
	}

	if (mobj->type >= MT_FIRSTFREESLOT)
		return true;

	return CLPRED_TYPE_IN(mobj->type,
		MT_SIGNSPARKLE, MT_THOK, MT_GHOST, MT_SPARK,
		MT_BALLHOGBOOM, MT_SPBEXPLOSION, MT_FZEROBOOM, MT_MINEEXPLOSION,
		MT_BOOMEXPLODE, MT_BOOMPARTICLE, MT_EXPLODE, MT_SMOLDERING, MT_SMOKE,
		MT_PARTICLE, MT_AIZDRIFTSTRAT, MT_AIRDROPDUST, MT_DRIFTDUST, MT_FASTDUST,
		MT_WIPEOUTTRAIL, MT_SPARKLETRAIL, MT_BOOSTSMOKE, MT_BOOSTFLAME,
		MT_DRIFTSPARK, MT_FASTLINE, MT_SPLISH, MT_LAVASPLISH,
		MT_SMALLBUBBLE, MT_MEDIUMBUBBLE, MT_WATERZAP, MT_BUBBLESHIELD_DEBRIS,
		MT_KARMAFIREWORK, MT_DEZLASER, MT_ITEMCLASH);
}

static int32_t CL_PredFindUnlinkedFollower(const mobj_t *mo)
{
	uint32_t i;

	for (i = 0; i < cl_pred.unlinked_follower_count; i++)
	{
		if (cl_pred.unlinked_followers[i].mo == mo)
			return (int32_t)i;
	}
	return -1;
}

static void CL_PredPruneUnlinkedFollowers(void)
{
	uint32_t i, write_i = 0;

	for (i = 0; i < cl_pred.unlinked_follower_count; i++)
	{
		mobj_t *mo = cl_pred.unlinked_followers[i].mo;
		const mobj_t *owner = cl_pred.unlinked_followers[i].owner_mo;
		if (!mo || P_MobjWasRemoved(mo) || mo->thinker.function == (actionf_p1)P_RemoveThinkerDelayed
			|| !owner || P_MobjWasRemoved(owner)
			|| (leveltime > cl_pred.unlinked_followers[i].last_seen_tic + 3))
		{
			continue;
		}
		if (R_PointToDist2(mo->x, mo->y, owner->x, owner->y) > FixedMul(320 * FRACUNIT, owner->scale > 0 ? owner->scale : FRACUNIT))
			continue;
		if (write_i != i)
			cl_pred.unlinked_followers[write_i] = cl_pred.unlinked_followers[i];
		write_i++;
	}
	cl_pred.unlinked_follower_count = write_i;
}

static dboolean CL_PredIsKartAttachableType(const mobj_t *mobj)
{
	switch (mobj->type)
	{
		case MT_BATTLEBUMPER:
			return (mobj->health > 0); // popped bumpers fly off freely
		case MT_ROCKETSNEAKER:
			return (mobj->extravalue2 == 0); // detach expired sneakers so they tumble freely
		case MT_THOK:
			return (CL_PredIsKartBoundThokState(mobj) || CL_PredIsGenericVisualModMobj(mobj));
		case MT_RING:
			return (mobj->extravalue1 > 0); // orbiting collect/use rings only, not track rings
		case MT_SMK_MOLE:
			return (mobj->target != NULL && !P_MobjWasRemoved(mobj->target) && mobj->target->player != NULL);
		case MT_TRAPBUBBLE:
			return (mobj->tracer != NULL && !P_MobjWasRemoved(mobj->tracer) && mobj->tracer->player != NULL);
		default:
			break;
	}

	return CLPRED_TYPE_IN(mobj->type,
		MT_KARMAHITBOX, MT_KARMAWHEEL, MT_DRIFTSPARK, MT_DRIFTDUST, MT_FASTDUST,
		MT_AIRDROPDUST, MT_PARTICLE, MT_WATERTRAIL, MT_WATERTRAILUNDERLAY,
		MT_SPLISH, MT_LAVASPLISH, MT_SMALLBUBBLE, MT_MEDIUMBUBBLE,
		MT_BUBBLESHIELD_DEBRIS, MT_DEZLASER, MT_GOTEMERALD, MT_FINISHFLAG,
		MT_BOOSTSMOKE, MT_WIPEOUTTRAIL, MT_SPARKLETRAIL, MT_SIGNSPARKLE,
		MT_WATERZAP, MT_GHOST, MT_BRAKEDRIFT, MT_AIZDRIFTSTRAT,
		MT_BOOSTFLAME, MT_BOOSTSTACK, MT_FASTLINE, MT_INVULNFLASH, MT_OVERLAY,
		MT_FIREDITEM, MT_PLAYERRETICULE, MT_BATTLEPOINT, MT_PLAYERARROW,
		MT_PLAYERWANTED, MT_INSTASHIELDA, MT_INSTASHIELDB, MT_GAINAX, MT_SMOLDERING,
		MT_BANANA_SHIELD, MT_ORBINAUT_SHIELD, MT_JAWZ_SHIELD, MT_EGGMANITEM_SHIELD,
		MT_EGGMINE_SHIELD, MT_SSMINE_SHIELD, MT_SINK_SHIELD,
		MT_FLAMESHIELD, MT_THUNDERSHIELD, MT_ATTRACTIONSHIELD, MT_BUBBLESHIELD,
		MT_FOLLOWER, MT_FOLLOWERBUBBLE_FRONT, MT_FOLLOWERBUBBLE_BACK, MT_FOLLOWERHORN)
		|| CL_PredIsGenericVisualModMobj(mobj);
}

static dboolean CL_PredIsParentOwnedByKart(const mobj_t *parent, const mobj_t *kmo)
{
	int32_t vslot;

	if (!parent || !kmo || P_MobjWasRemoved(parent) || !CL_PredIsKartAttachableType(parent))
		return false;

	if (parent->target == kmo || parent->tracer == kmo)
		return true;

	vslot = CL_PredFindVisOwner(parent);
	if (vslot >= 0 && cl_pred.vis_owners[vslot].owner_mo == kmo)
		return true;

	if (cl_pred.unlinked_follower_count > 0)
	{
		int32_t fslot = CL_PredFindUnlinkedFollower(parent);
		if (fslot >= 0 && cl_pred.unlinked_followers[fslot].streak >= 2
			&& cl_pred.unlinked_followers[fslot].owner_mo == kmo)
			return true;
	}

	return false;
}

static dboolean CL_PredIsOwnedByKart(const mobj_t *mobj, const mobj_t *kmo)
{
	dboolean owned = false;
	dboolean is_mod_vfx;
	int32_t vslot;

	if (!mobj || !kmo || mobj == kmo)
		return false;

	is_mod_vfx = CL_PredIsGenericVisualModMobj(mobj);

	// Netcode: Check purely client-side visual owner table first (sliptide dust/sparks, water wakes, bubbles, etc.)
	vslot = CL_PredFindVisOwner(mobj);
	if (vslot >= 0)
	{
		if (cl_pred.vis_owners[vslot].spawn_lock)
			return false; // Handled via spawn-locked locked_trails instead of rigid attachment
		owned = (cl_pred.vis_owners[vslot].owner_mo == kmo);
	}
	else if (mobj->target == kmo)
	{
		owned = true;
	}
	else if ((mobj->type == MT_THOK || mobj->type == MT_TRAPBUBBLE || mobj->type == MT_OVERLAY || is_mod_vfx)
		&& mobj->tracer == kmo)
	{
		// Trap bubbles enclosing a player, attraction dash trails, and tracer-linked BLua mod effects
		owned = true;
	}
	else if (mobj->type == MT_KARMAWHEEL)
	{
		// Karma Bomb's 4 wheels are linked via hprev chain back to MT_KARMAHITBOX
		const mobj_t *cur = mobj->hprev;
		int32_t hops = 0;
		while (cur && !P_MobjWasRemoved(cur) && hops < 6)
		{
			if (cur->type == MT_KARMAHITBOX)
			{
				owned = (cur->target == kmo);
				break;
			}
			cur = cur->hprev;
			hops++;
		}
	}
	else if (mobj->target && !P_MobjWasRemoved(mobj->target)
		&& (mobj->type == MT_OVERLAY || mobj->type == MT_BOOSTFLAME || mobj->type == MT_BOOSTSMOKE
			|| mobj->type == MT_THOK || mobj->type == MT_GHOST
			|| mobj->type == MT_FOLLOWERBUBBLE_FRONT || mobj->type == MT_FOLLOWERBUBBLE_BACK
			|| mobj->type == MT_FOLLOWERHORN || is_mod_vfx)
		&& CL_PredIsParentOwnedByKart(mobj->target, kmo))
	{
		// Netcode: Universal 2-hop children: playerarrow item icons/counts, trapbubble bg/waves,
		// follower bubble layers and horn popups, rocket sneaker exhaust, shield overlays,
		// and multi-part BLua mod effects
		owned = true;
	}
	else if ((is_mod_vfx || mobj->type == MT_OVERLAY) && cl_pred.unlinked_follower_count > 0)
	{
		// Netcode: Unlinked persistent kart followers (e.g. warning icons teleported onto a kart without target)
		int32_t fslot = CL_PredFindUnlinkedFollower(mobj);
		if (fslot >= 0 && cl_pred.unlinked_followers[fslot].streak >= 2
			&& cl_pred.unlinked_followers[fslot].owner_mo == kmo)
		{
			owned = true;
		}
	}

	if (!owned)
		return false;

	// Don't swing distant stray dust/fastlines/mod particles that already drifted far away from the kart
	if (mobj->type == MT_DRIFTDUST || mobj->type == MT_FASTLINE || mobj->type == MT_PARTICLE)
	{
		fixed_t maxd = FixedMul(180 * FRACUNIT, kmo->scale);
		if (R_PointToDist2(mobj->x, mobj->y, kmo->x, kmo->y) > maxd)
			return false;
	}
	else if (mobj->type >= MT_FIRSTFREESLOT || mobj->type == MT_SIGNSPARKLE
		|| (mobj->type == MT_THOK && !CL_PredIsKartBoundThokState(mobj)))
	{
		fixed_t maxd = FixedMul(300 * FRACUNIT, kmo->scale > 0 ? kmo->scale : FRACUNIT);
		if (R_PointToDist2(mobj->x, mobj->y, kmo->x, kmo->y) > maxd)
			return false;
	}

	return true;
}

dboolean CL_PredShouldAttachMobj(const mobj_t *mobj)
{
	const mobj_t *pmo;

	if (!CL_PredShadowReady() || !cl_pred.pose_new.valid || gamestate != GS_LEVEL || P_IsPredicting())
		return false;

	pmo = players[consoleplayer].mo;
	if (!pmo || P_MobjWasRemoved(pmo) || !mobj || P_MobjWasRemoved(mobj) || mobj == pmo)
		return false;

	// Netcode: Spawn-locked trails/ghosts/bursts render via locked_trails so they stay pinned on the track
	if (cl_pred.locked_trail_count > 0 && CL_PredFindLockedTrail(mobj) >= 0)
		return false;

	if (!CL_PredIsKartAttachableType(mobj))
		return false;

	return CL_PredIsOwnedByKart(mobj, pmo);
}

static dboolean CL_PredIsWorldSpaceAttached(const mobj_t *mobj)
{
	if (!mobj)
		return false;

	if (mobj->type == MT_OVERLAY)
	{
		// Keep overhead item-box icons/counts and trap-bubble backgrounds aligned with their world-space parent
		return (mobj->target != NULL && !P_MobjWasRemoved(mobj->target)
			&& (mobj->target->type == MT_PLAYERARROW || mobj->target->type == MT_TRAPBUBBLE));
	}
	if (mobj->type == MT_THOK)
	{
		// Attraction dash trail and custom Lua thok effects translate without yaw-whipping
		return (mobj->target == NULL || !CL_PredIsKartBoundThokState(mobj));
	}

	return (mobj->type >= MT_FIRSTFREESLOT) || CLPRED_TYPE_IN(mobj->type,
		MT_BATTLEBUMPER, MT_KARMAWHEEL, MT_RING, MT_SPARKLETRAIL, MT_SIGNSPARKLE,
		MT_FASTDUST, MT_AIRDROPDUST, MT_PARTICLE, MT_BOOSTSMOKE, MT_WIPEOUTTRAIL,
		MT_WATERZAP, MT_SPLISH, MT_LAVASPLISH, MT_SMALLBUBBLE, MT_MEDIUMBUBBLE,
		MT_BUBBLESHIELD_DEBRIS, MT_DEZLASER, MT_GOTEMERALD, MT_FINISHFLAG,
		MT_TRAPBUBBLE, MT_GHOST, MT_BATTLEPOINT, MT_PLAYERRETICULE,
		MT_PLAYERARROW, MT_PLAYERWANTED,
		MT_FOLLOWER, MT_FOLLOWERBUBBLE_FRONT, MT_FOLLOWERBUBBLE_BACK, MT_FOLLOWERHORN);
}

// Netcode: Shift (and rotate when kart-aligned) an attached sprite from a confirmed kart onto its predicted pose.
// Callers supply their matching angle error field (smooth_err_angle for local kart, smooth_err_drawangle for rivals).
static void CL_PredTransformKartAttached(
	const mobj_t *kmo, const cl_pred_pose_t *pose_old, const cl_pred_pose_t *pose_new,
	fixed_t err_x, fixed_t err_y, fixed_t err_z, int32_t err_ang,
	const mobj_t *mobj, fixed_t frac, interpmobjstate_t *out)
{
	const cl_pred_pose_t *a = pose_old->valid ? pose_old : pose_new;
	const cl_pred_pose_t *b = pose_new;
	dboolean at_end = (frac >= FRACUNIT);
	fixed_t f = at_end ? FRACUNIT : max(frac, 0);
	fixed_t conf_x, conf_y, conf_z, pred_x, pred_y, pred_z;
	angle_t conf_ang, pred_ang, delta_ang;
	fixed_t rx, ry, rz;

	fixed_t wf = CL_PredIsServerTicStalled() ? FRACUNIT : f;
	dboolean mobj_uninterp;
	fixed_t conf_wf;

	if (!kmo || P_MobjWasRemoved(kmo))
		return;

	// [Netcode] Anchor to kmo's end-of-tic pose ONLY when the attached object itself did not
	// interpolate across the tick while its kart moved (e.g. freshly spawned sparks with old == current).
	// Objects like MT_PLAYERRETICULE set old_x/y/z = targ->mo->old_x/y/z on spawn even with
	// resetinterp=true, and R_InterpolateMobjState still interpolates their position, so they must use wf.
	mobj_uninterp = (mobj->old_x == mobj->x && mobj->old_y == mobj->y && mobj->old_z == mobj->z
		&& (kmo->old_x != kmo->x || kmo->old_y != kmo->y || kmo->old_z != kmo->z));
	conf_wf = mobj_uninterp ? FRACUNIT : wf;

	CL_PredEvalVec3(kmo->old_x, kmo->old_y, kmo->old_z, kmo->x, kmo->y, kmo->z, 0, 0, 0, conf_wf, &conf_x, &conf_y, &conf_z);
	CL_PredEvalVec3(a->x, a->y, a->z, b->x, b->y, b->z, err_x, err_y, err_z, f, &pred_x, &pred_y, &pred_z);
	conf_ang = (conf_wf >= FRACUNIT || kmo->resetinterp) ? kmo->angle : CL_PredLerpAngle(kmo->old_angle, kmo->angle, conf_wf);
	pred_ang = (at_end ? b->angle : CL_PredLerpAngle(a->angle, b->angle, f)) + (angle_t)err_ang;

	rx = out->x - conf_x;
	ry = out->y - conf_y;
	rz = out->z - conf_z;

	// World-space orbiters, overhead indicators, and fading dust/spark trails translate without yaw-whipping
	if (CL_PredIsWorldSpaceAttached(mobj))
	{
		out->x = pred_x + rx;
		out->y = pred_y + ry;
	}
	else
	{
		delta_ang = pred_ang - conf_ang;
		CL_PredRotateOffsetXY(rx, ry, delta_ang, pred_x, pred_y, &out->x, &out->y);
		out->angle += delta_ang;
	}
	out->z = pred_z + rz;
	out->subsector = R_PointInSubsector(out->x, out->y);
}

// Netcode: Shift and rotate an attached effect from the delayed server kart onto our predicted local kart.
void CL_PredTransformAttachedState(const mobj_t *mobj, fixed_t frac, interpmobjstate_t *out)
{
	if (!cl_pred.shadow_valid || !cl_pred.pose_new.valid || !playeringame[consoleplayer])
		return;
	CL_PredTransformKartAttached(players[consoleplayer].mo, &cl_pred.pose_old, &cl_pred.pose_new,
		cl_pred.smooth_err_x, cl_pred.smooth_err_y, cl_pred.smooth_err_z, cl_pred.smooth_err_angle,
		mobj, frac, out);
}

static void CL_PredTransformRivalAttachedState(int32_t slot, const mobj_t *mobj, fixed_t frac, interpmobjstate_t *out)
{
	if (slot < 0 || slot >= CLPRED_MAX_EXTRAP_PLAYERS || !cl_pred.extrap_players[slot].active)
		return;
	CL_PredTransformKartAttached(cl_pred.extrap_players[slot].mo,
		&cl_pred.extrap_players[slot].pose_old, &cl_pred.extrap_players[slot].pose_new,
		cl_pred.extrap_players[slot].smooth_err_x, cl_pred.extrap_players[slot].smooth_err_y,
		cl_pred.extrap_players[slot].smooth_err_z, cl_pred.extrap_players[slot].smooth_err_drawangle,
		mobj, frac, out);
}

static void CL_PredRebuildLockedTrailHash(void)
{
	CL_PredPtrHashRebuild(cl_pred.locked_trail_hash, CLPRED_LOCKED_HASH_SIZE,
		cl_pred.locked_trails, sizeof(cl_pred.locked_trails[0]), cl_pred.locked_trail_count);
}

static void CL_PredPruneLockedTrails(void)
{
	uint32_t i, write_i = 0;

	for (i = 0; i < cl_pred.locked_trail_count; i++)
	{
		mobj_t *mo = cl_pred.locked_trails[i].mo;
		subsector_t *ss;
		if (!mo || P_MobjWasRemoved(mo) || mo->thinker.function == (actionf_p1)P_RemoveThinkerDelayed)
			continue;
		// Keep render sector fresh for moving pinned bursts (e.g. sparkle rings, speed lines, debris)
		ss = R_PointInSubsector(mo->x + cl_pred.locked_trails[i].dx, mo->y + cl_pred.locked_trails[i].dy);
		cl_pred.locked_trails[i].vis_sec = ss ? ss->sector : (mo->subsector ? mo->subsector->sector : NULL);
		if (write_i != i)
			cl_pred.locked_trails[write_i] = cl_pred.locked_trails[i];
		write_i++;
	}
	if (write_i != cl_pred.locked_trail_count)
	{
		cl_pred.locked_trail_count = write_i;
		CL_PredRebuildLockedTrailHash();
	}
}

static int32_t CL_PredFindLockedTrail(const mobj_t *mo)
{
	return CL_PredPtrHashFind(cl_pred.locked_trail_hash, CLPRED_LOCKED_HASH_SIZE,
		cl_pred.locked_trails, sizeof(cl_pred.locked_trails[0]), cl_pred.locked_trail_count, mo);
}

static void CL_PredRegisterLockedTrail(mobj_t *mo, fixed_t dx, fixed_t dy, fixed_t dz)
{
	fixed_t maxd;
	uint32_t slot;
	dboolean need_rebuild = false;

	if (!mo || CL_PredFindLockedTrail(mo) >= 0)
		return;

	maxd = FixedMul(1024 * FRACUNIT, mapobjectscale > 0 ? mapobjectscale : FRACUNIT);
	CL_PredClampVec3XY(&dx, &dy, &dz, maxd);

	if (cl_pred.locked_trail_count >= CLPRED_MAX_LOCKED_TRAILS)
	{
		memmove(&cl_pred.locked_trails[0], &cl_pred.locked_trails[1],
			(CLPRED_MAX_LOCKED_TRAILS - 1) * sizeof(cl_pred.locked_trails[0]));
		slot = CLPRED_MAX_LOCKED_TRAILS - 1;
		need_rebuild = true;
	}
	else
	{
		slot = cl_pred.locked_trail_count++;
	}

	cl_pred.locked_trails[slot].mo = mo;
	cl_pred.locked_trails[slot].dx = dx;
	cl_pred.locked_trails[slot].dy = dy;
	cl_pred.locked_trails[slot].dz = dz;
	cl_pred.locked_trails[slot].vis_sec = CL_PredSectorAt(mo->x + dx, mo->y + dy, mo->subsector);

	if (need_rebuild)
		CL_PredRebuildLockedTrailHash();
	else
		CL_PredPtrHashInsert(cl_pred.locked_trail_hash, CLPRED_LOCKED_HASH_SIZE, mo, slot);
}

// Netcode: True if this kart-emitted trail should be rotated around the kart's predicted heading when pinned to the road
static dboolean CL_PredIsRotatedSpawnLockTrail(mobjtype_t type)
{
	return CLPRED_TYPE_IN(type,
		MT_SNEAKERTRAIL, MT_AIRDROPDUST, MT_PARTICLE, MT_DRIFTDUST,
		MT_FASTDUST, MT_WIPEOUTTRAIL, MT_SPARKLETRAIL, MT_BOOSTSMOKE,
		MT_AIZDRIFTSTRAT);
}

// Netcode: Pin a newly-spawned trail/burst/explosion onto the predicted kart spot (optionally rotating wheel offsets)
static void CL_PredLockMobjToKart(mobj_t *mo, const mobj_t *kmo,
	fixed_t pred_x, fixed_t pred_y, fixed_t pred_z, angle_t pred_ang, dboolean rotate_around_kart)
{
	if (!mo || !kmo)
		return;

	if (rotate_around_kart)
	{
		fixed_t tx, ty;
		CL_PredRotateOffsetXY(mo->x - kmo->x, mo->y - kmo->y, pred_ang - kmo->angle, pred_x, pred_y, &tx, &ty);
		CL_PredRegisterLockedTrail(mo, tx - mo->x, ty - mo->y, pred_z - kmo->z);
	}
	else
	{
		CL_PredRegisterLockedTrail(mo, pred_x - kmo->x, pred_y - kmo->y, pred_z - kmo->z);
	}
}

// Netcode: Confirm this kart is strictly the closest active player to an unlinked mod visual effect
static dboolean CL_PredIsClosestPlayerToMobj(const mobj_t *mo, const mobj_t *kmo, fixed_t kdist)
{
	int32_t j;

	for (j = 0; j < MAXPLAYERS; j++)
	{
		const mobj_t *omo;
		if (!playeringame[j] || players[j].spectator)
			continue;
		omo = players[j].mo;
		if (!omo || omo == kmo || P_MobjWasRemoved(omo))
			continue;
		if (R_PointToDist2(mo->x, mo->y, omo->x, omo->y) <= kdist)
			return false;
	}
	return true;
}

// Netcode: Detect & pin brand-new unlinked mod VFX (e.g. starbursts, trick-fail blasts, speed lines spawned without .target)
// Checks tight proximity to BOTH the kart's origin and 1-tic-ahead (kart + mom) so bursts spawned at p.mo + p.mo.mom are caught
static dboolean CL_PredTrySpawnLockUnlinkedKartVFX(mobj_t *mo, const mobj_t *kmo,
	fixed_t pred_x, fixed_t pred_y, fixed_t pred_z)
{
	fixed_t scale, dist_xy, dist_ahead, min_dist, dz;
	dboolean exact_origin, shared_motion;

	if (!mo || !kmo || mo->mobjlifetime > 2 || mo->target != NULL || mo->tracer != NULL)
		return false;
	if (!CL_PredIsGenericVisualModMobj(mo))
		return false;
	// Only short-lived VFX (ignore permanent map props that have fuse == 0 and tics == -1)
	if (mo->fuse == 0 && (mo->tics <= 0 || mo->tics > 3 * TICRATE))
		return false;

	scale = (kmo->scale > 0) ? kmo->scale : FRACUNIT;
	dist_xy = R_PointToDist2(mo->x, mo->y, kmo->x, kmo->y);
	dist_ahead = R_PointToDist2(mo->x, mo->y, kmo->x + kmo->momx, kmo->y + kmo->momy);
	min_dist = (dist_ahead < dist_xy) ? dist_ahead : dist_xy;
	dz = abs(mo->z - kmo->z);
	if (min_dist > FixedMul(64 * FRACUNIT, scale) || dz > kmo->height + FixedMul(48 * FRACUNIT, scale))
		return false;

	exact_origin = (min_dist <= FixedMul(12 * FRACUNIT, scale) && dz <= kmo->height);
	shared_motion = false;
	if (!exact_origin)
	{
		fixed_t kspd = R_PointToDist2(kmo->momx, kmo->momy, 0, 0);
		fixed_t mspd = R_PointToDist2(mo->momx, mo->momy, 0, 0);
		int64_t dot = (int64_t)mo->momx * (int64_t)kmo->momx + (int64_t)mo->momy * (int64_t)kmo->momy;
		if (kspd > FixedMul(4 * FRACUNIT, scale) && mspd >= (kspd >> 2) && dot > 0)
			shared_motion = true;
	}

	if (!exact_origin && !shared_motion)
		return false;
	if (!CL_PredIsClosestPlayerToMobj(mo, kmo, min_dist))
		return false;

	CL_PredRegisterLockedTrail(mo, pred_x - kmo->x, pred_y - kmo->y, pred_z - kmo->z);
	return true;
}

// Netcode: Detect persistent unlinked visual mod objects that teleport along with a kart across ticks
// (e.g. Elimination warning icons orbiting a player without setting mobj->target)
static void CL_PredTrackUnlinkedFollowerForKart(mobj_t *mo, const mobj_t *kmo, int32_t rival_slot)
{
	fixed_t scale, dist_xy, kdx, kdy, kstep, mstep, diff;
	int32_t slot;

	if (!mo || !kmo || mo->target != NULL || mo->tracer != NULL)
		return;
	if (mo->type != MT_OVERLAY && !CL_PredIsGenericVisualModMobj(mo))
		return;
	if (mo->flags & (MF_SOLID | MF_SPECIAL | MF_MISSILE | MF_SHOOTABLE
		| MF_ENEMY | MF_BOSS | MF_SPRING | MF_MONITOR | MF_PUSHABLE | MF_AMBIENT))
	{
		return;
	}

	scale = (kmo->scale > 0) ? kmo->scale : FRACUNIT;
	dist_xy = R_PointToDist2(mo->x, mo->y, kmo->x, kmo->y);
	if (dist_xy > FixedMul(280 * FRACUNIT, scale) || abs(mo->z - kmo->z) > FixedMul(200 * FRACUNIT, scale))
		return;

	kdx = kmo->x - kmo->old_x;
	kdy = kmo->y - kmo->old_y;
	kstep = R_PointToDist2(kdx, kdy, 0, 0);
	if (kstep <= FixedMul(4 * FRACUNIT, scale))
		return;

	mstep = R_PointToDist2(mo->x - mo->old_x, mo->y - mo->old_y, 0, 0);
	if (mstep <= FixedMul(2 * FRACUNIT, scale))
		return;

	diff = R_PointToDist2((mo->x - mo->old_x) - kdx, (mo->y - mo->old_y) - kdy, 0, 0);
	if (diff > FixedMul(64 * FRACUNIT, scale))
		return;
	if (!CL_PredIsClosestPlayerToMobj(mo, kmo, dist_xy))
		return;

	slot = CL_PredFindUnlinkedFollower(mo);
	if (slot >= 0)
	{
		if (cl_pred.unlinked_followers[slot].owner_mo == kmo)
		{
			if (cl_pred.unlinked_followers[slot].last_seen_tic != leveltime)
			{
				if (cl_pred.unlinked_followers[slot].streak < 255)
					cl_pred.unlinked_followers[slot].streak++;
				cl_pred.unlinked_followers[slot].last_seen_tic = leveltime;
			}
			cl_pred.unlinked_followers[slot].rival_slot = rival_slot;
		}
		else
		{
			cl_pred.unlinked_followers[slot].owner_mo = kmo;
			cl_pred.unlinked_followers[slot].rival_slot = rival_slot;
			cl_pred.unlinked_followers[slot].streak = 1;
			cl_pred.unlinked_followers[slot].last_seen_tic = leveltime;
		}
		return;
	}

	if (cl_pred.unlinked_follower_count < CLPRED_MAX_UNLINKED_FOLLOWERS)
	{
		uint32_t idx = cl_pred.unlinked_follower_count++;
		cl_pred.unlinked_followers[idx].mo = mo;
		cl_pred.unlinked_followers[idx].owner_mo = kmo;
		cl_pred.unlinked_followers[idx].rival_slot = rival_slot;
		cl_pred.unlinked_followers[idx].streak = 1;
		cl_pred.unlinked_followers[idx].last_seen_tic = leveltime;
	}
}

// Netcode: Scan once per frame to list all kart-attached effects and map each one to its predicted render sector
static int32_t CL_PredFindOwningRivalSlot(const mobj_t *mo, dboolean require_valid_pose)
{
	int32_t rslot;
	for (rslot = 0; rslot < CLPRED_MAX_EXTRAP_PLAYERS; rslot++)
	{
		const mobj_t *rmo;
		if (!cl_pred.extrap_players[rslot].active)
			continue;
		if (require_valid_pose && !cl_pred.extrap_players[rslot].pose_new.valid)
			continue;
		rmo = cl_pred.extrap_players[rslot].mo;
		if (rmo && CL_PredIsOwnedByKart(mo, rmo))
			return rslot;
	}
	return -1;
}

static inline void CL_PredInitAttachedTemp(const mobj_t *mo, fixed_t frac, interpmobjstate_t *tmp)
{
	CL_PredEvalVec3(mo->old_x, mo->old_y, mo->old_z, mo->x, mo->y, mo->z, 0, 0, 0, frac, &tmp->x, &tmp->y, &tmp->z);
	tmp->angle = mo->angle;
	tmp->subsector = mo->subsector;
}

void CL_PredPrepareAttachedFrame(void)
{
	thinker_t *th;
	fixed_t frac;
	dboolean have_extrap, have_rivals;
	const mobj_t *pmo;
	fixed_t local_pred_x, local_pred_y, local_pred_z;
	angle_t local_pred_ang;

	cl_pred.attached_count = 0;
	cl_pred.extrap_child_count = 0;
	cl_pred.rival_attached_count = 0;

	if (!playeringame[consoleplayer] || !CL_PredShouldRenderMobj(players[consoleplayer].mo))
	{
		cl_pred.locked_trail_count = 0;
		memset(cl_pred.locked_trail_hash, 0xFF, sizeof(cl_pred.locked_trail_hash));
		cl_pred.vis_owner_count = 0;
		memset(cl_pred.vis_owner_hash, 0xFF, sizeof(cl_pred.vis_owner_hash));
		cl_pred.unlinked_follower_count = 0;
		return;
	}

	CL_PredPruneLockedTrails();
	CL_PredPruneVisOwners();
	CL_PredPruneUnlinkedFollowers();

	pmo = players[consoleplayer].mo;
	frac = R_GetTimeFrac(RTF_LEVEL);
	have_extrap = (cv_cl_movement_extrapitems.value != 0);
	have_rivals = (cv_cl_movement_extrapplayers.value != 0 && cl_pred.extrap_player_count > 0);
	local_pred_x = cl_pred.pose_new.x + cl_pred.smooth_err_x;
	local_pred_y = cl_pred.pose_new.y + cl_pred.smooth_err_y;
	local_pred_z = cl_pred.pose_new.z + cl_pred.smooth_err_z;
	local_pred_ang = cl_pred.pose_new.angle + (angle_t)cl_pred.smooth_err_angle;

	for (th = thlist[THINK_MOBJ].next; th != &thlist[THINK_MOBJ]; th = th->next)
	{
		mobj_t *mo;
		int32_t vslot, rslot;
		fixed_t rpx, rpy, rpz;
		angle_t rpang;

		if (th->function == (actionf_p1)P_RemoveThinkerDelayed)
			continue;

		mo = (mobj_t *)th;
		if (P_MobjWasRemoved(mo) || !mo->subsector || mo == pmo)
			continue;

		// Already pinned to its predicted spawn spot on the track
		if (cl_pred.locked_trail_count > 0 && CL_PredFindLockedTrail(mo) >= 0)
			continue;

		// Netcode: Pin client-tagged spawn-lock effects (slip-dash bursts, splashes, bubbles, blasts, item clashes)
		vslot = (cl_pred.vis_owner_count > 0) ? CL_PredFindVisOwner(mo) : -1;
		if (vslot >= 0 && cl_pred.vis_owners[vslot].spawn_lock)
		{
			if (!cl_pred.vis_owners[vslot].locked_done)
			{
				const mobj_t *owner = cl_pred.vis_owners[vslot].owner_mo;
				dboolean rot = CL_PredIsRotatedSpawnLockTrail(mo->type);
				cl_pred.vis_owners[vslot].locked_done = true;

				if (owner == pmo && cl_pred.pose_new.valid)
				{
					CL_PredLockMobjToKart(mo, pmo, local_pred_x, local_pred_y, local_pred_z, local_pred_ang, rot);
				}
				else if (have_rivals && (rslot = CL_PredFindRivalSlotByMobj(owner, true)) >= 0)
				{
					CL_PredGetRivalPredPose(rslot, &rpx, &rpy, &rpz, &rpang);
					CL_PredLockMobjToKart(mo, owner, rpx, rpy, rpz, rpang, rot);
				}
				else if (have_extrap && owner->type != MT_PLAYER)
				{
					fixed_t dx, dy, dz;
					if (CL_PredFindExtrapParentOffset(owner, NULL, FRACUNIT, &dx, &dy, &dz))
						CL_PredRegisterLockedTrail(mo, dx, dy, dz);
				}
			}
			continue;
		}

		// Netcode: Spawn-lock kart-emitted road/air trails so they curve naturally behind the tires
		if (mo->type != MT_AIZDRIFTSTRAT && CL_PredIsRotatedSpawnLockTrail(mo->type) && mo->mobjlifetime <= 3)
		{
			if (CL_PredIsOwnedByKart(mo, pmo) && cl_pred.pose_new.valid)
			{
				CL_PredLockMobjToKart(mo, pmo, local_pred_x, local_pred_y, local_pred_z, local_pred_ang, true);
				continue;
			}
			if (have_rivals && (rslot = CL_PredFindOwningRivalSlot(mo, true)) >= 0)
			{
				CL_PredGetRivalPredPose(rslot, &rpx, &rpy, &rpz, &rpang);
				CL_PredLockMobjToKart(mo, cl_pred.extrap_players[rslot].mo, rpx, rpy, rpz, rpang, true);
				continue;
			}
			if (mo->type == MT_SNEAKERTRAIL)
				continue;
		}

		// Netcode: Pin fading ghost afterimages and sparkle bursts at spawn so they follow curves cleanly
		if (((mo->type == MT_GHOST && mo->fuse > 0) || mo->type == MT_SIGNSPARKLE) && mo->mobjlifetime <= 2)
		{
			if (CL_PredIsOwnedByKart(mo, pmo))
			{
				CL_PredRegisterLockedTrail(mo, local_pred_x - pmo->x, local_pred_y - pmo->y, local_pred_z - pmo->z);
				continue;
			}
			if (have_rivals && (rslot = CL_PredFindOwningRivalSlot(mo, true)) >= 0)
			{
				const mobj_t *rmo = cl_pred.extrap_players[rslot].mo;
				CL_PredGetRivalPredPose(rslot, &rpx, &rpy, &rpz, NULL);
				CL_PredRegisterLockedTrail(mo, rpx - rmo->x, rpy - rmo->y, rpz - rmo->z);
				continue;
			}
		}

		// Netcode: Catch unlinked mod VFX spawned without .target (bursts pinned at spawn; followers tracked across tics)
		if (vslot < 0 && mo->target == NULL && mo->tracer == NULL)
		{
			dboolean pinned_unlinked = CL_PredTrySpawnLockUnlinkedKartVFX(mo, pmo, local_pred_x, local_pred_y, local_pred_z);
			if (!pinned_unlinked && have_rivals)
			{
				for (rslot = 0; rslot < CLPRED_MAX_EXTRAP_PLAYERS; rslot++)
				{
					const mobj_t *rmo = cl_pred.extrap_players[rslot].mo;
					if (!cl_pred.extrap_players[rslot].active || !cl_pred.extrap_players[rslot].pose_new.valid || !rmo)
						continue;
					CL_PredGetRivalPredPose(rslot, &rpx, &rpy, &rpz, NULL);
					if (CL_PredTrySpawnLockUnlinkedKartVFX(mo, rmo, rpx, rpy, rpz))
					{
						pinned_unlinked = true;
						break;
					}
				}
			}
			if (pinned_unlinked)
				continue;

			CL_PredTrackUnlinkedFollowerForKart(mo, pmo, -1);
			if (have_rivals)
			{
				for (rslot = 0; rslot < CLPRED_MAX_EXTRAP_PLAYERS; rslot++)
				{
					if (cl_pred.extrap_players[rslot].active && cl_pred.extrap_players[rslot].mo)
						CL_PredTrackUnlinkedFollowerForKart(mo, cl_pred.extrap_players[rslot].mo, rslot);
				}
			}
		}

		if (CL_PredShouldAttachMobj(mo))
		{
			if (cl_pred.attached_count < CLPRED_MAX_ATTACHED)
			{
				interpmobjstate_t tmp;
				CL_PredInitAttachedTemp(mo, frac, &tmp);
				CL_PredTransformAttachedState(mo, frac, &tmp);
				cl_pred.attached[cl_pred.attached_count].mo = mo;
				cl_pred.attached[cl_pred.attached_count].vis_sec = tmp.subsector ? tmp.subsector->sector : NULL;
				cl_pred.attached_count++;
			}
			continue;
		}

		// Shift VFX, orbiting shields, and bumpers owned by extrapolated rival karts
		if (have_rivals && cl_pred.rival_attached_count < CLPRED_MAX_RIVAL_ATTACHED
			&& CL_PredIsKartAttachableType(mo)
			&& (rslot = CL_PredFindOwningRivalSlot(mo, false)) >= 0)
		{
			interpmobjstate_t tmp;
			CL_PredInitAttachedTemp(mo, frac, &tmp);
			CL_PredTransformRivalAttachedState(rslot, mo, frac, &tmp);
			cl_pred.rival_attached[cl_pred.rival_attached_count].mo = mo;
			cl_pred.rival_attached[cl_pred.rival_attached_count].rival_slot = rslot;
			cl_pred.rival_attached[cl_pred.rival_attached_count].vis_sec = tmp.subsector ? tmp.subsector->sector : NULL;
			cl_pred.rival_attached_count++;
			continue;
		}

		// Spawn-lock MT_GHOST afterimages directly onto their extrapolated projectile's exact visual position
		if (have_extrap && mo->type == MT_GHOST && mo->target != NULL)
		{
			fixed_t dx, dy, dz;
			if (CL_PredFindLockedTrail(mo) < 0 && mo->mobjlifetime <= 2
				&& CL_PredFindExtrapParentSpawnOffset(mo->target, mo, &dx, &dy, &dz))
			{
				CL_PredRegisterLockedTrail(mo, dx, dy, dz);
			}
			continue;
		}

		// Shift visual child effects (water wakes, overlays, dust, custom BLua children) owned by
		// any extrapolated moving projectile via vis_owners or mobj->target
		if (have_extrap && cl_pred.extrap_child_count < CLPRED_MAX_EXTRAP_CHILDREN)
		{
			const mobj_t *ex_parent = NULL;
			if (vslot >= 0 && !cl_pred.vis_owners[vslot].spawn_lock
				&& cl_pred.vis_owners[vslot].owner_mo
				&& cl_pred.vis_owners[vslot].owner_mo->type != MT_PLAYER)
			{
				ex_parent = cl_pred.vis_owners[vslot].owner_mo;
			}
			else if (mo->target != NULL && mo->target->type != MT_PLAYER
				&& (mo->type == MT_OVERLAY || CL_PredIsGenericVisualModMobj(mo)))
			{
				ex_parent = mo->target;
			}

			if (ex_parent != NULL)
			{
				fixed_t dx, dy, dz;
				if (CL_PredFindExtrapParentOffset(ex_parent, mo, frac, &dx, &dy, &dz))
				{
					fixed_t bx = (frac >= FRACUNIT) ? mo->x : CL_PredLerpFixed(mo->old_x, mo->x, frac);
					fixed_t by = (frac >= FRACUNIT) ? mo->y : CL_PredLerpFixed(mo->old_y, mo->y, frac);
					cl_pred.extrap_children[cl_pred.extrap_child_count].mo = mo;
					cl_pred.extrap_children[cl_pred.extrap_child_count].parent = ex_parent;
					cl_pred.extrap_children[cl_pred.extrap_child_count].vis_sec = CL_PredSectorAt(bx + dx, by + dy, NULL);
					cl_pred.extrap_child_count++;
				}
			}
		}
	}
}

sector_t *CL_PredGetAttachedRenderSector(const mobj_t *mobj)
{
	uint32_t i;

	for (i = 0; i < cl_pred.attached_count; i++)
	{
		if (cl_pred.attached[i].mo == mobj)
			return cl_pred.attached[i].vis_sec;
	}

	return (mobj && mobj->subsector) ? mobj->subsector->sector : NULL;
}

uint32_t CL_PredGetAttachedCount(void)
{
	return cl_pred.attached_count;
}

mobj_t *CL_PredGetAttachedMobj(uint32_t idx, sector_t **out_sec)
{
	mobj_t *mo;
	if (idx >= cl_pred.attached_count)
		return NULL;
	mo = cl_pred.attached[idx].mo;
	if (!mo || P_MobjWasRemoved(mo) || !mo->subsector || CL_PredShouldHideMobj(mo))
		return NULL;
	if (out_sec)
		*out_sec = cl_pred.attached[idx].vis_sec;
	return mo;
}

// =========================================================================
// Netcode: Nearby thrown/moving item extrapolation (cl_movement_extrapitems)
// Gently projects nearby Orbinauts, Jawz, Ballhogs, and Eggboxes forward along
// their current path so dodging and getting hit match what you see on screen.
// =========================================================================

static dboolean CL_PredIsStaticHazardType(mobjtype_t type)
{
	return CLPRED_TYPE_IN(type, MT_BANANA, MT_SSMINE, MT_LANDMINE, MT_EGGMINE, MT_SINK);
}

// Netcode: Dynamic, flag-driven check for any nearby moving projectile or bouncing item
// (built-in kart items AND custom Lua bouncing/thrown items) safe to visually extrapolate
static dboolean CL_PredIsDynamicMovingItem(const mobj_t *mo, fixed_t scale)
{
	if (!mo || mo->type == MT_PLAYER || mo->player != NULL || mo->health <= 0)
		return false;

	// Never extrapolate non-moving map objects, scenery, springs, item monitors, or ambient markers
	if (mo->flags & (MF_NOTHINK | MF_SCENERY | MF_SPRING | MF_MONITOR | MF_AMBIENT | MF_BOXICON))
		return false;

	// Never clash with kart-attached shields, orbiting items, sparks, followers, or visual mod effects
	if (CL_PredIsKartAttachableType(mo))
		return false;

	// Built-in or custom Lua projectiles flagged with missile / bounce / grenade-bounce physics
	if (mo->flags & (MF_MISSILE | MF_BOUNCE | MF_GRENADEBOUNCE))
		return true;

	// Built-in thrown/chasing kart hazards while actively moving
	if (CLPRED_TYPE_IN(mo->type, MT_ORBINAUT, MT_JAWZ, MT_JAWZ_DUD, MT_BALLHOG,
		MT_SPB, MT_BANANA, MT_EGGMANITEM, MT_SSMINE, MT_LANDMINE, MT_EGGMINE, MT_SINK))
	{
		return true;
	}

	// Custom Lua moving gameplay hazards/items with real horizontal velocity
	if (mo->type >= MT_FIRSTFREESLOT
		&& (mo->flags & (MF_SPECIAL | MF_PAIN | MF_SOLID | MF_SHOOTABLE | MF_SLIDEME | MF_ENEMY))
		&& !(mo->flags & MF_BOSS))
	{
		if (R_PointToDist2(0, 0, mo->momx, mo->momy) >= FixedMul(4 * FRACUNIT, scale))
			return true;
	}

	return false;
}

static dboolean CL_PredIsHarmfulExtrapItem(const mobj_t *mo)
{
	if (!mo || mo->type == MT_EGGMANITEM)
		return false;
	if (CLPRED_TYPE_IN(mo->type, MT_ORBINAUT, MT_JAWZ, MT_JAWZ_DUD, MT_BALLHOG,
		MT_SPB, MT_BANANA, MT_SSMINE, MT_LANDMINE, MT_EGGMINE, MT_SINK))
	{
		return true;
	}
	// Custom BLua/SOC types: obey real p_map.c contact-damage flags only (MF_PAIN, or non-special
	// MF_MISSILE) and defer to server confirmation if the type registers Lua collision/damage hooks.
	// Never guess contact damage from MF_ENEMY (which p_map.c never uses for kart contact damage).
	if (mo->type >= MT_FIRSTFREESLOT)
	{
		if (LUA_HasMobjTypeCollisionHooks(mo->type))
			return false;
		if (mo->flags & MF_PAIN)
			return true;
		if ((mo->flags & MF_MISSILE) && !(mo->flags & MF_SPECIAL))
			return true;
	}
	return false;
}

static void CL_PredRecordDeadExtrapParent(mobj_t *mo, fixed_t dx, fixed_t dy, fixed_t dz)
{
	uint32_t i;
	uint32_t slot = 0;
	tic_t oldest = UINT32_MAX;

	if (!mo || P_MobjWasRemoved(mo))
		return;

	for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
	{
		if (cl_pred.extrap_dead[i].mo == mo)
		{
			slot = i;
			break;
		}
		if (cl_pred.extrap_dead[i].mo == NULL || leveltime > cl_pred.extrap_dead[i].expire_tic)
		{
			slot = i;
			oldest = 0;
		}
		else if (cl_pred.extrap_dead[i].expire_tic < oldest)
		{
			oldest = cl_pred.extrap_dead[i].expire_tic;
			slot = i;
		}
	}

	cl_pred.extrap_dead[slot].mo = mo;
	cl_pred.extrap_dead[slot].dx = dx;
	cl_pred.extrap_dead[slot].dy = dy;
	cl_pred.extrap_dead[slot].dz = dz;
	cl_pred.extrap_dead[slot].vis_sec = CL_PredSectorAt(mo->x + dx, mo->y + dy, mo->subsector);
	cl_pred.extrap_dead[slot].expire_tic = leveltime + ((mo->health <= 0) ? 16 : 6);
}

static void CL_PredSpawnProjectileBumpVfx(const mobj_t *src_mo, fixed_t bx, fixed_t by, fixed_t bz, uint32_t vis_n)
{
	uint32_t slot, cslot;
	mobj_t *dst;
	state_t *st;

	if (!src_mo || dedicated || rendermode == render_none)
		return;
	if (src_mo->type != MT_ORBINAUT && src_mo->type != MT_BALLHOG)
		return;

	st = &states[mobjinfo[MT_BUMP].spawnstate];
	slot = CL_PredAllocGhostVfxSlot();
	memset(&cl_pred.ghost_vfx[slot], 0, sizeof(cl_pred.ghost_vfx[slot]));
	dst = &cl_pred.ghost_vfx[slot].mo;
	dst->thinker.function = (actionf_p1)P_MobjThinker;
	dst->type = MT_BUMP;
	dst->info = &mobjinfo[MT_BUMP];
	dst->flags = dst->info->flags;
	dst->flags2 = dst->info->flags2;
	dst->renderflags = dst->info->renderflags;
	if (src_mo->eflags & MFE_VERTICALFLIP)
		dst->eflags |= MFE_VERTICALFLIP;
	dst->state = st;
	dst->tics = st->tics;
	dst->sprite = st->sprite;
	dst->frame = st->frame;
	if (st->frame & FF_ANIMATE)
		dst->anim_duration = (st->var2 > 0) ? (uint16_t)st->var2 : 1;
	dst->scale = dst->destscale = dst->old_scale = (src_mo->scale > 0) ? src_mo->scale : mapobjectscale;
	dst->realxscale = dst->realyscale = dst->spritexscale = dst->spriteyscale = dst->scale;
	dst->x = dst->old_x = bx;
	dst->y = dst->old_y = by;
	dst->z = dst->old_z = bz;
	dst->resetinterp = true;
	dst->subsector = R_PointInSubsector(dst->x, dst->y);
	if (dst->subsector)
	{
		cl_pred.ghost_vfx[slot].active = true;
		cl_pred.ghost_vfx[slot].spawn_seq = cl_pred.last_head_seq;
		cl_pred.ghost_vfx[slot].max_age = 16;
		cl_pred.ghost_vfx_next = (slot + 1) % CLPRED_MAX_GHOST_VFX;
	}

	cslot = cl_pred.item_bump_cue_next;
	cl_pred.item_bump_cues[cslot].x = bx;
	cl_pred.item_bump_cues[cslot].y = by;
	cl_pred.item_bump_cues[cslot].expire_tic = leveltime + vis_n + 6;
	cl_pred.item_bump_cue_next = (cslot + 1) % CLPRED_MAX_ITEM_BUMP_CUES;
}

static dboolean CL_PredIsInLaunchItems(const mobj_t *mo)
{
	uint32_t i;
	for (i = 0; i < cl_pred.launch_count; i++)
	{
		if (cl_pred.launch_items[i].mo == mo)
			return true;
	}
	return false;
}

static dboolean CL_PredIsLaunchItemType(mobjtype_t type)
{
	return CLPRED_TYPE_IN(type,
		MT_ORBINAUT, MT_JAWZ_DUD, MT_BALLHOG, MT_BANANA, MT_EGGMANITEM,
		MT_SSMINE, MT_LANDMINE, MT_EGGMINE, MT_SINK);
}

static dboolean CL_PredIsRivalEligible(const player_t *p)
{
	if (!p || !p->mo || P_MobjWasRemoved(p->mo))
		return false;
	if (p->playerstate != PST_LIVE || p->mo->health <= 0)
		return false;
	if (p->spectator || p->exiting || mapreset)
		return false;
	if (p->respawn != 0)
		return false;
	if (p->carry == CR_ZOOMTUBE || p->loop.radius != 0)
		return false;
	if (p->dashRingPullTics != 0 || p->dashRingPushTics != 0)
		return false;
	if (P_PlayerInPain(p))
		return false;
	if (!p->mo->subsector || !p->mo->subsector->sector)
		return false;
	return true;
}

static void CL_PredRegisterLaunchItem(mobj_t *mo, const mobj_t *pmo)
{
	uint32_t i;
	fixed_t pred_x, pred_y, pred_z;
	fixed_t dx, dy, dz, scale, dist;

	if (!mo || !pmo || !cl_pred.pose_new.valid)
		return;

	for (i = 0; i < cl_pred.launch_count; i++)
	{
		if (cl_pred.launch_items[i].mo == mo)
			return;
	}
	if (cl_pred.launch_count >= CLPRED_MAX_LAUNCH_ITEMS)
		return;

	pred_x = cl_pred.pose_new.x + cl_pred.smooth_err_x;
	pred_y = cl_pred.pose_new.y + cl_pred.smooth_err_y;
	pred_z = cl_pred.pose_new.z + cl_pred.smooth_err_z;
	dx = pred_x - pmo->x;
	dy = pred_y - pmo->y;
	dz = pred_z - pmo->z;
	scale = mapobjectscale > 0 ? mapobjectscale : FRACUNIT;
	dist = R_PointToDist2(dx, dy, 0, 0);
	if (dist < FixedMul(16 * FRACUNIT, scale))
		return;
	CL_PredClampVec3XY(&dx, &dy, &dz, FixedMul(480 * FRACUNIT, scale));

	i = cl_pred.launch_count++;
	cl_pred.launch_items[i].mo = mo;
	cl_pred.launch_items[i].off_x = dx;
	cl_pred.launch_items[i].off_y = dy;
	cl_pred.launch_items[i].off_z = dz;
	cl_pred.launch_items[i].max_tics = 8;
	cl_pred.launch_items[i].tics_left = 8;
	cl_pred.launch_items[i].vis_sec = CL_PredSectorAt(mo->x + dx, mo->y + dy, mo->subsector);
}

static const mobj_t *CL_PredFindCirclingShieldClash(
	const mobj_t *pmo, const mobj_t *smo, const mobj_t *hmo,
	fixed_t hx, fixed_t hy, fixed_t hz,
	const mobj_t *const *ignored_mos, uint32_t ignored_count);

// Netcode: Shared 1-tic read-only projectile physics step used by BOTH extrapolated server projectiles
// and 0ms client-side local throw previews (wall bounces, slopes, ground friction, Orbinaut speed, gravity).
static void CL_PredStepProjectileOneTic(mobj_t *tmp, dboolean *io_shattered, dboolean *out_bounced)
{
	TryMoveResult_t res;
	fixed_t xmove, ymove, oldx, oldy;
	dboolean grounded;
	dboolean bounced_this_step = false;

	if (out_bounced)
		*out_bounced = false;
	if (!tmp || (io_shattered && *io_shattered))
		return;

	xmove = tmp->momx;
	ymove = tmp->momy;
	oldx = tmp->x;
	oldy = tmp->y;
	grounded = P_IsObjectOnGround(tmp);
	memset(&res, 0, sizeof(res));

	// Match P_MobjThinker per-tic movement flag reset so multi-bounce chains don't fall into P_SlideMove
	tmp->eflags &= ~(MFE_PUSHED|MFE_SPRUNG|MFE_JUSTBOUNCEDWALL|MFE_SLOPELAUNCHED|MFE_ALREADYHIT);

	if (tmp->flags & MF_NOCLIP)
	{
		tmp->x += xmove;
		tmp->y += ymove;
		tmp->subsector = R_PointInSubsector(tmp->x, tmp->y);
	}
	else
	{
		// Match P_XYMovement slope quantization (p_mobj.c:1645-1662)
		if (tmp->standingslope && abs(tmp->standingslope->zdelta) > (FRACUNIT >> 8) && grounded)
		{
			vector3_t slopemom = { xmove, ymove, 0 };
			P_QuantizeMomentumToSlope(&slopemom, tmp->standingslope);
			xmove = slopemom.x;
			ymove = slopemom.y;
		}

		if (!P_TryMove(tmp, tmp->x + xmove, tmp->y + ymove, true, &res))
		{
			if (tmp->flags & MF_SLIDEME)
			{
				fixed_t tx = 0, ty = 0;
				if (res.normal.x != 0 || res.normal.y != 0)
				{
					tx = -res.normal.y;
					ty = res.normal.x;
				}
				else if (res.line != NULL)
				{
					fixed_t llen = R_PointToDist2(0, 0, res.line->dx, res.line->dy);
					if (llen > 0)
					{
						tx = FixedDiv(res.line->dx, llen);
						ty = FixedDiv(res.line->dy, llen);
					}
				}
				if (tx != 0 || ty != 0)
				{
					fixed_t tdot = FixedMul(tmp->momx, tx) + FixedMul(tmp->momy, ty);
					tmp->momx = FixedMul(tdot, tx);
					tmp->momy = FixedMul(tdot, ty);
					P_TryMove(tmp, tmp->x + tmp->momx, tmp->y + tmp->momy, true, NULL);
				}
				else
				{
					tmp->momx = tmp->momy = 0;
					if (io_shattered) *io_shattered = true;
				}
			}
			else if ((tmp->flags & (MF_BOUNCE | MF_GRENADEBOUNCE)) && res.line != NULL)
			{
				P_BounceMove(tmp, &res);
				bounced_this_step = true;
				if (tmp->type == MT_ORBINAUT)
				{
					if (tmp->health > 1)
						tmp->health--;
					if (tmp->health <= 1)
					{
						tmp->momx = tmp->momy = 0;
						if (io_shattered) *io_shattered = true;
					}
				}
				else if (tmp->type == MT_JAWZ && tmp->health <= 1)
				{
					tmp->momx = tmp->momy = 0;
					if (io_shattered) *io_shattered = true;
				}
			}
			else if ((tmp->flags & (MF_BOUNCE | MF_GRENADEBOUNCE)) && (res.normal.x != 0 || res.normal.y != 0))
			{
				fixed_t dot = FixedMul(tmp->momx, res.normal.x) + FixedMul(tmp->momy, res.normal.y);
				fixed_t damp = FRACUNIT - (FRACUNIT >> 2) - (FRACUNIT >> 3);
				tmp->momx = FixedMul(tmp->momx - 2 * FixedMul(dot, res.normal.x), damp);
				tmp->momy = FixedMul(tmp->momy - 2 * FixedMul(dot, res.normal.y), damp);
				P_TryMove(tmp, tmp->x + tmp->momx, tmp->y + tmp->momy, true, NULL);
				bounced_this_step = true;
				if (tmp->type == MT_ORBINAUT)
				{
					if (tmp->health > 1)
						tmp->health--;
					if (tmp->health <= 1)
					{
						tmp->momx = tmp->momy = 0;
						if (io_shattered) *io_shattered = true;
					}
				}
			}
			else
			{
				tmp->momx = tmp->momy = 0;
				if (io_shattered) *io_shattered = true;
			}
		}

		// Match P_XYMovement: apply ground friction on EVERY non-shattered tic (including bounce tics!)
		if (!(io_shattered && *io_shattered) && (grounded || bounced_this_step) && P_IsObjectOnGround(tmp)
			&& !(tmp->flags & MF_NOCLIPHEIGHT) && tmp->type != MT_BALLHOG)
		{
			fixed_t fric = (oldx == tmp->x && oldy == tmp->y)
				? ORIG_FRICTION : (tmp->friction ? tmp->friction : ORIG_FRICTION);
			tmp->momx = FixedMul(tmp->momx, fric);
			tmp->momy = FixedMul(tmp->momy, fric);
		}
	}

	// Match MT_ORBINAUT post-movement speed regulation (p_mobj.c:9148-9181)
	if (!(io_shattered && *io_shattered) && tmp->type == MT_ORBINAUT && tmp->movefactor > 0)
	{
		fixed_t finalspeed = tmp->movefactor;
		fixed_t curspd = R_PointToDist2(0, 0, tmp->momx, tmp->momy);
		fixed_t fricsafe = (!P_IsObjectOnGround(tmp))
			? FRACUNIT : ((tmp->friction == 0) ? 1 : tmp->friction);
		fixed_t thrustamount;
		angle_t mang = K_MomentumAngle(tmp);

		if (tmp->health <= 5)
		{
			int32_t bh;
			for (bh = 5; bh >= tmp->health; bh--)
				finalspeed = FixedMul(finalspeed, FRACUNIT - (FRACUNIT / 4));
		}

		if (curspd >= finalspeed)
		{
			thrustamount = FixedDiv(finalspeed, fricsafe) - finalspeed;
		}
		else
		{
			fixed_t beatfriction = FixedDiv(curspd, fricsafe) - curspd;
			thrustamount = beatfriction + FixedDiv(finalspeed - curspd, fricsafe);
		}

		if (curspd > 0 || thrustamount > 0)
			P_Thrust(tmp, mang, thrustamount);
	}

	if (!(io_shattered && *io_shattered) && !(tmp->flags & MF_NOGRAVITY))
	{
		if (tmp->eflags & MFE_VERTICALFLIP)
		{
			if (tmp->z + tmp->height < tmp->ceilingz || tmp->momz < 0)
			{
				tmp->momz += FixedMul((5 * gravity) / 2, tmp->scale);
				tmp->z += tmp->momz;
			}
			if (tmp->z + tmp->height >= tmp->ceilingz)
			{
				tmp->z = tmp->ceilingz - tmp->height;
				if (tmp->flags & MF_GRENADEBOUNCE)
				{
					if (abs(tmp->momz) < tmp->scale)
					{
						tmp->momx = tmp->momy = tmp->momz = 0;
						if (io_shattered) *io_shattered = true;
					}
					else if (tmp->momz > 0)
					{
						tmp->momz = -tmp->momz / 2;
					}
				}
				else if ((tmp->flags & MF_MISSILE) && !(tmp->flags & (MF_BOUNCE | MF_NOCLIP)))
				{
					tmp->momx = tmp->momy = tmp->momz = 0;
					if (io_shattered) *io_shattered = true;
				}
				else
				{
					tmp->momz = 0;
				}
			}
		}
		else
		{
			if (tmp->z > tmp->floorz || tmp->momz > 0)
			{
				tmp->momz -= FixedMul((5 * gravity) / 2, tmp->scale);
				tmp->z += tmp->momz;
			}
			if (tmp->z <= tmp->floorz)
			{
				tmp->z = tmp->floorz;
				if (tmp->flags & MF_GRENADEBOUNCE)
				{
					if (abs(tmp->momz) < tmp->scale)
					{
						tmp->momx = tmp->momy = tmp->momz = 0;
						if (io_shattered) *io_shattered = true;
					}
					else if (tmp->momz < 0)
					{
						tmp->momz = -tmp->momz / 2;
					}
				}
				else if ((tmp->flags & MF_MISSILE) && !(tmp->flags & (MF_BOUNCE | MF_NOCLIP)))
				{
					tmp->momx = tmp->momy = tmp->momz = 0;
					if (io_shattered) *io_shattered = true;
				}
				else
				{
					tmp->momz = 0;
				}
			}
		}
	}
	else if (!(io_shattered && *io_shattered) && tmp->momz != 0)
	{
		tmp->z += tmp->momz;
	}

	if (out_bounced)
		*out_bounced = bounced_this_step;
}

// Netcode: Retire and hand off an active 0ms local throw preview when the server's real projectile arrives
static dboolean CL_PredConsumeMatchingGhostProj(const mobj_t *mo, fixed_t *out_gx, fixed_t *out_gy, fixed_t *out_gz)
{
	uint32_t i;
	int32_t best = -1;
	uint32_t best_seq = 0;

	if (!mo || mo->mobjlifetime > 3)
		return false;

	for (i = 0; i < CLPRED_MAX_GHOST_PROJS; i++)
	{
		if (!cl_pred.ghost_projs[i].active)
			continue;
		if (cl_pred.ghost_projs[i].mo.type != mo->type)
			continue;
		if (cl_pred.confirmed_seq != 0)
		{
			int32_t diff = (int32_t)(cl_pred.confirmed_seq - cl_pred.ghost_projs[i].spawn_seq);
			if (diff < -4 || diff > 5)
				continue;
		}
		if (best < 0 || SeqAfter(best_seq, cl_pred.ghost_projs[i].spawn_seq))
		{
			best = (int32_t)i;
			best_seq = cl_pred.ghost_projs[i].spawn_seq;
		}
	}

	if (best < 0)
		return false;

	if (out_gx) *out_gx = cl_pred.ghost_projs[best].mo.x;
	if (out_gy) *out_gy = cl_pred.ghost_projs[best].mo.y;
	if (out_gz) *out_gz = cl_pred.ghost_projs[best].mo.z;
	cl_pred.ghost_projs[best].active = false;
	return true;
}

// Netcode: Automatic rival hit-stop check for projected moving hazards (both built-in and custom Lua).
// Uses a slightly tighter 80% body width, checks orbiting/trailed shield items first, and skips immune rivals.
static dboolean CL_PredCheckExtrapItemRivalHit(
	const mobj_t *mo, const mobj_t *tmp, uint32_t step_idx,
	dboolean *out_hide, mobjtype_t *out_vfx, const mobj_t **out_clash_shield)
{
	uint32_t r;

	if (!mo || !tmp || !CL_PredIsHarmfulExtrapItem(mo) || cl_pred.extrap_player_count == 0)
		return false;

	for (r = 0; r < CLPRED_MAX_EXTRAP_PLAYERS; r++)
	{
		const player_t *rp;
		const mobj_t *rmo;
		uint32_t rs;
		mobj_t r_stub;
		fixed_t bd;
		const mobj_t *sh;
		dboolean hide = true;

		if (!cl_pred.extrap_players[r].active || cl_pred.extrap_players[r].step_count == 0)
			continue;
		rp = &players[cl_pred.extrap_players[r].player_idx];
		rmo = cl_pred.extrap_players[r].mo;
		if (!rmo || P_MobjWasRemoved(rmo) || P_PlayerInPain(rp))
			continue;
		if (mo->target == rmo && mo->threshold > 0)
			continue;

		rs = (step_idx < cl_pred.extrap_players[r].step_count)
			? step_idx : (cl_pred.extrap_players[r].step_count - 1);

		r_stub = *rmo;
		r_stub.x = cl_pred.extrap_players[r].step_x[rs];
		r_stub.y = cl_pred.extrap_players[r].step_y[rs];
		r_stub.z = cl_pred.extrap_players[r].step_z[rs];
		r_stub.angle = cl_pred.extrap_players[r].step_angle[rs];

		// 1. Check the rival's physical circling or trailed shield items first
		if (!rp->hyudorotimer && !rp->smonitortimer)
		{
			sh = CL_PredFindCirclingShieldClash(rmo, &r_stub, mo, tmp->x, tmp->y, tmp->z, NULL, 0);
			if (sh != NULL)
			{
				if (out_hide) *out_hide = true;
				if (out_vfx) *out_vfx = MT_ITEMCLASH;
				if (out_clash_shield) *out_clash_shield = sh;
				return true;
			}
		}

		// 2. Tight 80% combined radius body overlap so razor-thin dodges don't trigger false stops
		bd = FixedMul(r_stub.radius + tmp->radius, (80 * FRACUNIT) / 100);
		if (abs(r_stub.x - tmp->x) >= bd || abs(r_stub.y - tmp->y) >= bd)
			continue;
		if (r_stub.z > tmp->z + tmp->height || r_stub.z + r_stub.height < tmp->z)
			continue;

		// Skip immune rivals using BlanKart's real immunity rules
		if (rp->hyudorotimer || rp->smonitortimer)
			continue;
		if (K_IsBubbleDefending(rp))
		{
			mobj_t h_stub = *mo;
			if (K_BubbleShieldCanReflect(&h_stub))
				continue;
		}
		if ((gametypes[gametype]->rules & GTR_BUMPERS)
			&& ((rp->bumper <= 0 && rp->karmadelay > 0) || rp->karmamode == KARMAMODE_ITEM))
		{
			continue;
		}
		if (mo->type == MT_SSMINE)
		{
			// Armed MT_SSMINE bypasses flashing; only bubble boost shields through its blast
			if (rp->bubbleboost > 0)
				continue;
		}
		else if (rp->invincibilitytimer || rp->growshrinktimer > 0 || rp->flashing > 0
			|| rp->squishedtimer > 0 || K_AltShrinkArrowBulletCondition(rp))
		{
			continue;
		}
		if (mo->type == MT_EGGMINE && mo->health <= 2)
			continue;
		if (rp->flamestore > 0 && K_GetShieldFromPlayer(rp) == KSHIELD_FLAME && mo->type == MT_EGGMINE)
			hide = false;
		else if (mo->type == MT_SPB && mo->tracer != rmo)
			hide = false;

		if (out_hide) *out_hide = hide;
		if (out_vfx) *out_vfx = (mo->type == MT_SSMINE || mo->type == MT_LANDMINE || (mo->type == MT_SPB && mo->tracer == rmo)) ? MT_EXPLODE : MT_BUMP;
		if (out_clash_shield) *out_clash_shield = NULL;
		return true;
	}

	return false;
}

// Netcode: Project nearby moving hazards and projectiles forward using their live movement flags,
// reading their visual spot along the steady pacing clock with smooth speed blending (cleared on
// wall bounces so rebounds stay crisp) and automatic rival hit-stop.
static void CL_PredUpdateExtrapItems(uint32_t phys_n, double item_clock, dboolean hold_steady)
{
	typedef struct prev_ex_s
	{
		mobj_t *mo;
		fixed_t x, y, z;
		fixed_t vx, vy, vz;
		fixed_t dx, dy, dz;
		tic_t bounce_vfx_tic;
	} prev_ex_t;

	prev_ex_t prev[CLPRED_MAX_EXTRAP_ITEMS];
	uint32_t prev_count = 0;
	const mobj_t *pmo;
	uint32_t pn, vn, i, s;
	fixed_t range_moving, range_static, fwd_cos, fwd_sin, scale_world, vel_clamp;
	thinker_t *th;
	uint32_t saved_rng[PRNUMCLASS];

	// Prune expired/removed extrap_dead entries and refresh vis_sec for dying projectiles
	for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
	{
		mobj_t *dmo = cl_pred.extrap_dead[i].mo;
		if (!dmo || P_MobjWasRemoved(dmo)
			|| dmo->thinker.function == (actionf_p1)P_RemoveThinkerDelayed
			|| leveltime > cl_pred.extrap_dead[i].expire_tic)
		{
			cl_pred.extrap_dead[i].mo = NULL;
			cl_pred.extrap_dead[i].vis_sec = NULL;
			cl_pred.extrap_dead[i].expire_tic = 0;
		}
		else if (dmo->health <= 0)
		{
			cl_pred.extrap_dead[i].vis_sec = CL_PredSectorAt(
				dmo->x + cl_pred.extrap_dead[i].dx,
				dmo->y + cl_pred.extrap_dead[i].dy,
				dmo->subsector);
		}
	}

	for (i = 0; i < cl_pred.extrap_count; i++)
	{
		const mobj_t *old_mo = cl_pred.extrap_items[i].mo;
		fixed_t vx = cl_pred.extrap_items[i].new_x + cl_pred.extrap_items[i].smooth_err_x;
		fixed_t vy = cl_pred.extrap_items[i].new_y + cl_pred.extrap_items[i].smooth_err_y;
		fixed_t vz = cl_pred.extrap_items[i].new_z + cl_pred.extrap_items[i].smooth_err_z;
		prev[prev_count].mo = cl_pred.extrap_items[i].mo;
		prev[prev_count].x = vx;
		prev[prev_count].y = vy;
		prev[prev_count].z = vz;
		prev[prev_count].vx = (cl_pred.extrap_items[i].new_x - cl_pred.extrap_items[i].old_x) + cl_pred.extrap_items[i].smooth_vel_x;
		prev[prev_count].vy = (cl_pred.extrap_items[i].new_y - cl_pred.extrap_items[i].old_y) + cl_pred.extrap_items[i].smooth_vel_y;
		prev[prev_count].vz = (cl_pred.extrap_items[i].new_z - cl_pred.extrap_items[i].old_z) + cl_pred.extrap_items[i].smooth_vel_z;
		prev[prev_count].bounce_vfx_tic = cl_pred.extrap_items[i].bounce_vfx_tic;
		if (old_mo && !P_MobjWasRemoved(old_mo))
		{
			prev[prev_count].dx = vx - old_mo->x;
			prev[prev_count].dy = vy - old_mo->y;
			prev[prev_count].dz = vz - old_mo->z;
		}
		else
		{
			prev[prev_count].dx = 0;
			prev[prev_count].dy = 0;
			prev[prev_count].dz = 0;
		}
		prev_count++;
	}

	cl_pred.extrap_count = 0;
	cl_pred.near_hazard_count = 0;
	cl_pred.near_itembox_count = 0;

	// Slowly fade out the rear-launch visual offset on recently dropped or backward-fired local items
	{
		uint32_t write_i = 0;
		for (i = 0; i < cl_pred.launch_count; i++)
		{
			mobj_t *lmo = cl_pred.launch_items[i].mo;
			if (!lmo || P_MobjWasRemoved(lmo) || lmo->health <= 0 || cl_pred.launch_items[i].tics_left <= 1)
				continue;
			cl_pred.launch_items[i].tics_left--;
			{
				fixed_t w = FixedDiv((fixed_t)cl_pred.launch_items[i].tics_left * FRACUNIT,
					(fixed_t)cl_pred.launch_items[i].max_tics * FRACUNIT);
				subsector_t *ss = R_PointInSubsector(
					lmo->x + FixedMul(cl_pred.launch_items[i].off_x, w),
					lmo->y + FixedMul(cl_pred.launch_items[i].off_y, w));
				cl_pred.launch_items[i].vis_sec = ss ? ss->sector : (lmo->subsector ? lmo->subsector->sector : NULL);
			}
			if (write_i != i)
				cl_pred.launch_items[write_i] = cl_pred.launch_items[i];
			write_i++;
		}
		cl_pred.launch_count = write_i;
	}

	if (!CL_PredIsEnabledInLevel() || !playeringame[consoleplayer])
	{
		cl_pred.launch_count = 0;
		return;
	}

	pmo = players[consoleplayer].mo;
	if (!pmo || P_MobjWasRemoved(pmo))
		return;

	{
		double vc = (item_clock > 0.0) ? ceil(item_clock) : 0.0;
		vn = (uint32_t)vc;
	}
	if (vn > CLPRED_EXTRAP_STEPS)
		vn = CLPRED_EXTRAP_STEPS;
	pn = min(max(phys_n, vn), (uint32_t)CLPRED_EXTRAP_STEPS);
	if (pn == 0)
		return;

	scale_world = mapobjectscale > 0 ? mapobjectscale : FRACUNIT;
	range_moving = FixedMul(2048 * FRACUNIT, scale_world);
	range_static = FixedMul(1024 * FRACUNIT, scale_world);
	vel_clamp = FixedMul(128 * FRACUNIT, scale_world);
	fwd_cos = FINECOSINE((pmo->angle >> ANGLETOFINESHIFT) & FINEMASK);
	fwd_sin = FINESINE((pmo->angle >> ANGLETOFINESHIFT) & FINEMASK);

	CL_PredSaveRng(saved_rng);

	cl_pred_active_flag = true;
	P_PredPushMapState();

	for (th = thlist[THINK_MOBJ].next; th != &thlist[THINK_MOBJ]; th = th->next)
	{
		mobj_t *mo;
		dboolean stationary;

		if (th->function == (actionf_p1)P_RemoveThinkerDelayed)
			continue;

		mo = (mobj_t *)th;
		if (P_MobjWasRemoved(mo) || mo->health <= 0)
			continue;

		// Collect nearby intact MT_RANDOMITEM boxes for instant pickup cue
		if (mo->type == MT_RANDOMITEM && mo->threshold != 68 && (mo->flags & MF_SPECIAL))
		{
			if (cl_pred.near_itembox_count < CLPRED_MAX_NEAR_BOXES
				&& R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) <= range_static)
			{
				cl_pred.near_itemboxes[cl_pred.near_itembox_count++] = mo;
			}
			continue;
		}

		stationary = ((mo->flags2 & MF2_AMBUSH) != 0 || (mo->momx == 0 && mo->momy == 0));

		// Collect nearby MT_EGGMANITEM pickups (never slows/stops kart!) and launch dropped local ones
		if (mo->type == MT_EGGMANITEM)
		{
			if (!(mo->target == pmo && mo->threshold > 0)
				&& cl_pred.near_itembox_count < CLPRED_MAX_NEAR_BOXES
				&& R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) <= range_static)
			{
				cl_pred.near_itemboxes[cl_pred.near_itembox_count++] = mo;
			}

			if (stationary)
			{
				if (mo->target == pmo && mo->mobjlifetime <= 2)
				{
					if (!CL_PredConsumeMatchingGhostProj(mo, NULL, NULL, NULL))
						CL_PredRegisterLaunchItem(mo, pmo);
				}
				continue;
			}
		}

		// Cache stationary kart hazards (Bananas, Mines, Eggmines, Sinks, & stationary custom
		// non-MF_PAIN missile hazards; stationary MF_PAIN map hazards run in PIT_PredCheckMapThing)
		if ((CL_PredIsStaticHazardType(mo->type)
				|| (mo->type >= MT_FIRSTFREESLOT
					&& CL_PredIsHarmfulExtrapItem(mo)
					&& !(mo->flags & MF_PAIN)
					&& !(mo->flags & (MF_NOTHINK | MF_SCENERY | MF_SPRING | MF_MONITOR | MF_AMBIENT | MF_BOXICON | MF_BOSS))
					&& !CL_PredIsKartAttachableType(mo)))
			&& stationary)
		{
			if (mo->target == pmo && mo->mobjlifetime <= 2 && CL_PredIsLaunchItemType(mo->type))
			{
				if (!CL_PredConsumeMatchingGhostProj(mo, NULL, NULL, NULL))
					CL_PredRegisterLaunchItem(mo, pmo);
			}

			if (cv_cl_movement_extrapitems.value
				&& !(mo->flags & MF_NOCLIPTHING)
				&& cl_pred.near_hazard_count < CLPRED_MAX_EXTRAP_ITEMS
				&& R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) <= range_static)
			{
				cl_pred.near_hazards[cl_pred.near_hazard_count++] = mo;
			}
			continue;
		}

		if (!CL_PredIsDynamicMovingItem(mo, scale_world))
			continue;

		// Stationary or MF2_AMBUSH moving-item types never extrapolate (no camera snap!);
		// instead cache Orbinauts / Jawz Duds as static hazards so Grown/normal karts react on contact
		if (stationary)
		{
			if (mo->target == pmo && mo->mobjlifetime <= 2)
			{
				if (!CL_PredConsumeMatchingGhostProj(mo, NULL, NULL, NULL))
					CL_PredRegisterLaunchItem(mo, pmo);
			}

			if (cv_cl_movement_extrapitems.value
				&& (mo->type == MT_ORBINAUT || mo->type == MT_JAWZ_DUD)
				&& !(mo->flags & MF_NOCLIPTHING)
				&& cl_pred.near_hazard_count < CLPRED_MAX_EXTRAP_ITEMS
				&& R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) <= range_static)
			{
				cl_pred.near_hazards[cl_pred.near_hazard_count++] = mo;
			}
			continue;
		}

		// Brand-new backwards-fired local projectiles: ALWAYS ease out smoothly via launch_items[]
		// (never extrapolate backward shots into the chase camera or into shadow collision!)
		if (mo->target == pmo && mo->mobjlifetime <= 2)
		{
			fixed_t fwd_dot = FixedMul(mo->momx, fwd_cos) + FixedMul(mo->momy, fwd_sin);
			if (fwd_dot < 0)
			{
				CL_PredRegisterLaunchItem(mo, pmo);
				if (cv_cl_movement_extrapitems.value && CL_PredIsStaticHazardType(mo->type)
					&& !(mo->flags & MF_NOCLIPTHING)
					&& cl_pred.near_hazard_count < CLPRED_MAX_EXTRAP_ITEMS
					&& R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) <= range_static)
				{
					cl_pred.near_hazards[cl_pred.near_hazard_count++] = mo;
				}
				continue;
			}
		}
		if (CL_PredIsInLaunchItems(mo))
		{
			if (cv_cl_movement_extrapitems.value && CL_PredIsStaticHazardType(mo->type)
				&& !(mo->flags & MF_NOCLIPTHING)
				&& cl_pred.near_hazard_count < CLPRED_MAX_EXTRAP_ITEMS
				&& R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) <= range_static)
			{
				cl_pred.near_hazards[cl_pred.near_hazard_count++] = mo;
			}
			continue;
		}

		if (!cv_cl_movement_extrapitems.value)
			continue;
		if (cl_pred.extrap_count >= CLPRED_MAX_EXTRAP_ITEMS)
			continue;
		if (R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) > range_moving)
			continue;

		// Read-only flag-driven projectile preview (works for built-in and custom Lua bouncing/thrown items)
		{
			mobj_t tmp = *mo;
			uint32_t idx = cl_pred.extrap_count;
			dboolean found_prev = false;
			dboolean shattered = false;
			dboolean any_bounced = false;
			dboolean tip_bounced = false;
			fixed_t tip_bx = tmp.x, tip_by = tmp.y, tip_bz = tmp.z;
			tic_t prev_bounce_tic = 0;
			fixed_t vis_x = tmp.x, vis_y = tmp.y, vis_z = tmp.z;
			fixed_t base_old_x = tmp.x, base_old_y = tmp.y, base_old_z = tmp.z;
			subsector_t *vis_ss = tmp.subsector;
			fixed_t sc = scale_world;
			dboolean had_ghost_handoff = false;
			fixed_t ghost_x = 0, ghost_y = 0, ghost_z = 0;

			if (mo->target == pmo && mo->mobjlifetime <= 3)
				had_ghost_handoff = CL_PredConsumeMatchingGhostProj(mo, &ghost_x, &ghost_y, &ghost_z);

			CL_PredDetachShadowMobj(&tmp, NULL);

			for (s = 0; s < pn; s++)
			{
				if (!shattered)
				{
					dboolean bounced_this_step = false;
					CL_PredStepProjectileOneTic(&tmp, &shattered, &bounced_this_step);
					if (bounced_this_step)
					{
						any_bounced = true;
						if (vn > 0 && s == vn - 1)
						{
							tip_bounced = true;
							tip_bx = tmp.x;
							tip_by = tmp.y;
							tip_bz = tmp.z;
						}
					}

					// Automatic rival hit-stop: stop extrapolated harmful projectiles cleanly on rival contact
					if (!shattered && s < vn)
					{
						dboolean r_hide = true;
						mobjtype_t r_vfx = MT_BUMP;
						const mobj_t *r_sh = NULL;
						if (CL_PredCheckExtrapItemRivalHit(mo, &tmp, s, &r_hide, &r_vfx, &r_sh))
						{
							uint32_t hit_seq = cl_pred.confirmed_seq ? (cl_pred.confirmed_seq + s + 1) : cl_pred.last_head_seq;
							shattered = true;
							tmp.momx = tmp.momy = 0;
							if (CL_PredTrackHitHazardEx(mo, hit_seq, r_hide, 2))
							{
								if (r_sh)
									CL_PredTrackHitHazardEx(r_sh, hit_seq, true, 2);
								CL_PredSpawnImpactGhostVfx(r_vfx, hit_seq, tmp.x, tmp.y, tmp.z + (tmp.height >> 1),
									(mo->scale > 0) ? mo->scale : sc);
							}
						}
					}
				}

				cl_pred.extrap_items[idx].step_x[s] = tmp.x;
				cl_pred.extrap_items[idx].step_y[s] = tmp.y;
				cl_pred.extrap_items[idx].step_z[s] = tmp.z;

				if (s < vn)
					vis_ss = tmp.subsector;
			}

			// Read the projectile's visual position along the steady pacing clock (now and 1 tick earlier)
			CL_PredSampleStepPath(mo->x, mo->y, mo->z,
				cl_pred.extrap_items[idx].step_x, cl_pred.extrap_items[idx].step_y, cl_pred.extrap_items[idx].step_z,
				pn, item_clock, &vis_x, &vis_y, &vis_z);
			if (hold_steady)
			{
				base_old_x = vis_x;
				base_old_y = vis_y;
				base_old_z = vis_z;
			}
			else
			{
				double prev_t = (item_clock > 1.0) ? (item_clock - 1.0) : 0.0;
				CL_PredSampleStepPath(mo->x, mo->y, mo->z,
					cl_pred.extrap_items[idx].step_x, cl_pred.extrap_items[idx].step_y, cl_pred.extrap_items[idx].step_z,
					pn, prev_t, &base_old_x, &base_old_y, &base_old_z);
			}

			cl_pred.extrap_items[idx].mo = mo;
			cl_pred.extrap_items[idx].step_count = pn;
			cl_pred.extrap_items[idx].old_x = base_old_x;
			cl_pred.extrap_items[idx].old_y = base_old_y;
			cl_pred.extrap_items[idx].old_z = base_old_z;
			cl_pred.extrap_items[idx].new_x = vis_x;
			cl_pred.extrap_items[idx].new_y = vis_y;
			cl_pred.extrap_items[idx].new_z = vis_z;
			cl_pred.extrap_items[idx].smooth_err_x = 0;
			cl_pred.extrap_items[idx].smooth_err_y = 0;
			cl_pred.extrap_items[idx].smooth_err_z = 0;
			cl_pred.extrap_items[idx].smooth_vel_x = 0;
			cl_pred.extrap_items[idx].smooth_vel_y = 0;
			cl_pred.extrap_items[idx].smooth_vel_z = 0;

			{
				fixed_t snap_lim = FixedMul(CLPRED_ITEM_SNAP_THRESHOLD, sc);

				for (i = 0; i < prev_count; i++)
				{
					if (prev[i].mo == mo)
					{
						fixed_t ex = prev[i].x - base_old_x;
						fixed_t ey = prev[i].y - base_old_y;
						fixed_t ez = prev[i].z - base_old_z;
						fixed_t edist = R_PointToDist2(ex, ey, 0, 0);
						prev_bounce_tic = prev[i].bounce_vfx_tic;

						if (cv_cl_movement_smooth.value && edist <= snap_lim && abs(ez) <= snap_lim)
						{
							cl_pred.extrap_items[idx].smooth_err_x = ex;
							cl_pred.extrap_items[idx].smooth_err_y = ey;
							cl_pred.extrap_items[idx].smooth_err_z = ez;

							// Only blend speed changes during smooth flight, never across a wall bounce or shatter
							if (!any_bounced && !shattered && !hold_steady)
							{
								fixed_t nvx = vis_x - base_old_x;
								fixed_t nvy = vis_y - base_old_y;
								fixed_t nvz = vis_z - base_old_z;
								// Also skip velocity blend if velocity direction reversed sharply (e.g. bounce just confirmed)
								int64_t vdot = (int64_t)prev[i].vx * nvx + (int64_t)prev[i].vy * nvy;
								if (vdot >= 0)
								{
									cl_pred.extrap_items[idx].smooth_vel_x = CLAMP(prev[i].vx - nvx, -vel_clamp, vel_clamp);
									cl_pred.extrap_items[idx].smooth_vel_y = CLAMP(prev[i].vy - nvy, -vel_clamp, vel_clamp);
									cl_pred.extrap_items[idx].smooth_vel_z = CLAMP(prev[i].vz - nvz, -vel_clamp, vel_clamp);
								}
							}
						}
						found_prev = true;
						break;
					}
				}

				if (!found_prev)
				{
					if (had_ghost_handoff && cv_cl_movement_smooth.value)
					{
						// Seamless 1:1 handoff from 0ms local throw preview!
						fixed_t ex = ghost_x - base_old_x;
						fixed_t ey = ghost_y - base_old_y;
						fixed_t ez = ghost_z - base_old_z;
						if (R_PointToDist2(ex, ey, 0, 0) <= snap_lim && abs(ez) <= snap_lim)
						{
							cl_pred.extrap_items[idx].smooth_err_x = ex;
							cl_pred.extrap_items[idx].smooth_err_y = ey;
							cl_pred.extrap_items[idx].smooth_err_z = ez;
						}
					}
					else if (cv_cl_movement_smooth.value && mo->mobjlifetime > 2
						&& R_PointToDist2(mo->x, mo->y, pmo->x, pmo->y) > FixedMul(1024 * FRACUNIT, sc))
					{
						// Smoothly glide only distant projectiles entering view range
						fixed_t ex = mo->x - base_old_x;
						fixed_t ey = mo->y - base_old_y;
						fixed_t ez = mo->z - base_old_z;
						CL_PredClampVec3XY(&ex, &ey, &ez, snap_lim);
						cl_pred.extrap_items[idx].smooth_err_x = ex;
						cl_pred.extrap_items[idx].smooth_err_y = ey;
						cl_pred.extrap_items[idx].smooth_err_z = ez;
					}
				}

				cl_pred.extrap_items[idx].bounce_vfx_tic = prev_bounce_tic;
				if (tip_bounced && !hold_steady
					&& (prev_bounce_tic == 0 || leveltime >= prev_bounce_tic + 4))
				{
					CL_PredSpawnProjectileBumpVfx(mo, tip_bx, tip_by, tip_bz, vn);
					cl_pred.extrap_items[idx].bounce_vfx_tic = leveltime;
				}

				cl_pred.extrap_items[idx].vis_sec = CL_PredSectorAt(
					vis_x + cl_pred.extrap_items[idx].smooth_err_x,
					vis_y + cl_pred.extrap_items[idx].smooth_err_y,
					vis_ss);
			}

			cl_pred.extrap_count++;
		}
	}

	// Preserve last extrapolated offset briefly for any projectile that just stopped/exploded
	for (i = 0; i < prev_count; i++)
	{
		uint32_t j;
		dboolean still_active = false;
		for (j = 0; j < cl_pred.extrap_count; j++)
		{
			if (cl_pred.extrap_items[j].mo == prev[i].mo)
			{
				still_active = true;
				break;
			}
		}
		if (!still_active && (prev[i].dx != 0 || prev[i].dy != 0 || prev[i].dz != 0))
		{
			CL_PredRecordDeadExtrapParent(prev[i].mo, prev[i].dx, prev[i].dy, prev[i].dz);
		}
	}

	P_PredPopMapState();
	cl_pred_active_flag = false;
	CL_PredRestoreRng(saved_rng, false, false);
}

// =========================================================================
// Netcode: Automatic 0ms local throw/drop preview (built-in throwables & droppables)
// Launches a client-only ghost projectile on frame 0 using exact K_ThrowKartItem speed/angle/gravity
// (no P_SetOrigin, no P_RemoveMobj, no RNG!) and hides 1 consumed orbiting/trailed shield item,
// then hands off 1:1 when the server confirms the real projectile.
// =========================================================================

static fixed_t CL_PredGetThrowProjSpeed(dboolean missile, mobjtype_t type)
{
	if (missile && type != MT_BALLHOG)
	{
		fixed_t spd = mobjinfo[type].speed;
		if (gamespeed == KARTSPEED_EASY)
			spd = FixedMul(spd, FRACUNIT - FRACUNIT / 4);
		else if (gamespeed == KARTSPEED_HARD)
			spd = FixedMul(spd, FRACUNIT + FRACUNIT / 4);
		else if (gamespeed == KARTSPEED_EXPERT)
			spd = FixedMul(spd, FRACUNIT + FRACUNIT / 2);
		return FixedMul(spd, mapobjectscale);
	}
	switch (gamespeed)
	{
		case KARTSPEED_EASY:   return 68 * mapobjectscale;
		case KARTSPEED_HARD:   return 96 * mapobjectscale;
		case KARTSPEED_EXPERT: return 110 * mapobjectscale;
		default:               return 82 * mapobjectscale;
	}
}

static void CL_PredQueueThrowMobj(
	const player_t *sp, mobj_t *work_mo, uint32_t step_seq,
	dboolean missile, mobjtype_t type, angle_t launch_ang, int32_t dir,
	dboolean hide_shield, fixed_t projspeed)
{
	mobj_t *dst;
	state_t *st;
	subsector_t *ss;
	fixed_t x, y, z, finalspeed;
	uint32_t pslot;

	if (cl_pred.pending_throw_count >= CLPRED_MAX_PENDING_THROWS)
		return;
	if (type <= MT_NULL || type >= NUMMOBJTYPES)
		return;

	pslot = cl_pred.pending_throw_count++;
	memset(&cl_pred.pending_throws[pslot], 0, sizeof(cl_pred.pending_throws[pslot]));
	cl_pred.pending_throws[pslot].seq = step_seq;
	cl_pred.pending_throws[pslot].hide_shield = hide_shield;
	cl_pred.pending_throws[pslot].is_missile = missile;

	dst = &cl_pred.pending_throws[pslot].mo;
	st = &states[mobjinfo[type].spawnstate];
	dst->thinker.function = (actionf_p1)P_MobjThinker;
	dst->type = type;
	dst->info = &mobjinfo[type];
	dst->flags = dst->info->flags;
	dst->flags2 = dst->info->flags2;
	dst->renderflags = dst->info->renderflags;
	dst->health = dst->info->spawnhealth;
	dst->state = st;
	dst->tics = st->tics;
	dst->sprite = st->sprite;
	dst->frame = st->frame;
	if (st->frame & FF_ANIMATE)
		dst->anim_duration = (st->var2 > 0) ? (uint16_t)st->var2 : 1;
	dst->scale = dst->destscale = dst->old_scale = (work_mo->scale > 0) ? work_mo->scale : mapobjectscale;
	dst->realxscale = dst->realyscale = dst->spritexscale = dst->spriteyscale = dst->scale;
	dst->radius = FixedMul(dst->info->radius, dst->scale);
	dst->height = FixedMul(dst->info->height, dst->scale);
	dst->friction = ORIG_FRICTION;

	if (type == MT_ORBINAUT || type == MT_BANANA || type == MT_LANDMINE)
		dst->color = sp->skincolor;
	else if (type == MT_EGGMANITEM)
		dst->color = SKINCOLOR_BLACK;
	else
		dst->color = dst->info->spawnhealth ? sp->skincolor : 0;

	if (type == MT_LANDMINE)
	{
		x = work_mo->x;
		y = work_mo->y;
		z = work_mo->z + (work_mo->height / 2);
		dst->angle = work_mo->angle;
		dst->momx = 0;
		dst->momy = 0;
		dst->momz = (30 * mapobjectscale * P_MobjFlip(work_mo)) + work_mo->momz;
		if (work_mo->eflags & MFE_VERTICALFLIP)
		{
			z -= work_mo->height;
			dst->flags2 |= MF2_OBJECTFLIP;
			dst->eflags |= MFE_VERTICALFLIP;
		}
	}
	else if (missile)
	{
		fixed_t raw_speed = (dir == -1 && type != MT_SPB) ? (projspeed * (-dir) / 8) : (projspeed * dir);
		angle_t an = (dir == -1 && type != MT_SPB) ? (launch_ang + ANGLE_180) : launch_ang;
		finalspeed = raw_speed;

		if (sp->speed > K_GetKartSpeed(sp, false, false))
		{
			angle_t input = work_mo->angle - an;
			if (input > ANGLE_180)
				input = InvAngle(input);
			finalspeed = max(raw_speed, FixedMul(raw_speed, FixedMul(
				FixedDiv(sp->speed, K_GetKartSpeed(sp, false, false)),
				(((180 << FRACBITS) - AngleFixed(input)) / 180))));
		}

		x = work_mo->x + work_mo->momx + FixedMul(finalspeed, FINECOSINE((an >> ANGLETOFINESHIFT) & FINEMASK));
		y = work_mo->y + work_mo->momy + FixedMul(finalspeed, FINESINE((an >> ANGLETOFINESHIFT) & FINEMASK));
		z = (P_MobjFlip(work_mo) < 0) ? (work_mo->z + work_mo->height - dst->height) : work_mo->z;
		if (P_MobjFlip(work_mo) < 0)
			dst->eflags |= MFE_VERTICALFLIP;
		dst->angle = an;
		dst->momx = FixedMul(finalspeed, FINECOSINE((an >> ANGLETOFINESHIFT) & FINEMASK));
		dst->momy = FixedMul(finalspeed, FINESINE((an >> ANGLETOFINESHIFT) & FINEMASK));
		if (type == MT_ORBINAUT)
			dst->movefactor = finalspeed;
	}
	else if (dir > 0)
	{
		angle_t fa = (work_mo->angle >> ANGLETOFINESHIFT) & FINEMASK;
		fixed_t h = (20 + (dir * 10)) * mapobjectscale + (work_mo->momz * P_MobjFlip(work_mo));
		x = work_mo->x;
		y = work_mo->y;
		z = work_mo->z + (work_mo->height / 2);
		if (work_mo->eflags & MFE_VERTICALFLIP)
		{
			z -= work_mo->height;
			dst->flags2 |= MF2_OBJECTFLIP;
			dst->eflags |= MFE_VERTICALFLIP;
		}
		dst->angle = work_mo->angle;
		dst->momz = h * P_MobjFlip(dst);
		dst->momx = work_mo->momx + FixedMul(FINECOSINE(fa), projspeed * dir);
		dst->momy = work_mo->momy + FixedMul(FINESINE(fa), projspeed * dir);
		if (work_mo->eflags & MFE_UNDERWATER)
			dst->momz = (117 * dst->momz) / 200;
	}
	else
	{
		fixed_t dropradius = FixedHypot(work_mo->radius, work_mo->radius) + FixedHypot(dst->radius, dst->radius);
		angle_t back_ang = ((work_mo->angle + ANGLE_180) >> ANGLETOFINESHIFT) & FINEMASK;
		x = work_mo->x + FixedMul(dropradius, FINECOSINE(back_ang));
		y = work_mo->y + FixedMul(dropradius, FINESINE(back_ang));
		z = work_mo->z;
		dst->angle = work_mo->angle;
		dst->momx = dst->momy = dst->momz = 0;
		if (work_mo->eflags & MFE_VERTICALFLIP)
		{
			dst->flags2 |= MF2_OBJECTFLIP;
			dst->eflags |= MFE_VERTICALFLIP;
		}
	}

	ss = R_PointInSubsector(x, y);
	dst->x = dst->old_x = x;
	dst->y = dst->old_y = y;
	dst->z = dst->old_z = z;
	dst->subsector = ss;
	if (ss && ss->sector)
	{
		// Read-only P_CheckPosition computes exact floorz/ceilingz including 3D FOF bridges & slopes (zero map links!)
		P_CheckPosition(dst, x, y, NULL);
		dst->floorz = g_tm.floorz;
		dst->ceilingz = g_tm.ceilingz;
		if ((missile || dir <= 0) && type != MT_EGGMINE && type != MT_LANDMINE && P_IsObjectOnGround(work_mo))
			dst->z = dst->old_z = (P_MobjFlip(work_mo) < 0) ? (dst->ceilingz - dst->height) : dst->floorz;
	}
}

static void CL_PredTryRecordLocalThrow(player_t *sp, mobj_t *work_mo, uint32_t step_seq)
{
	kartitemtype_e eq, active;
	int32_t dir = 1;
	dboolean nohyudoro;

	if (!sp || !work_mo || step_seq == 0 || !cv_cl_movement_extrapitems.value)
		return;
	if (P_PlayerInPain(sp) || sp->respawn != 0 || sp->spectator || sp->exiting || mapreset)
		return;
	if ((sp->itemflags & IF_USERINGS) || sp->itemusecooldown != 0 || sp->itemroulette != 0)
		return;
	if (sp->eggmanexplode || sp->growshrinktimer > 0 || K_SMonitorSlotHogging(sp))
		return;
	if (sp->equippeditem == KITEM_NONE && sp->itemblink >= TICRATE - 2)
		return;

	eq = (kartitemtype_e)sp->equippeditem;
	active = (eq != KITEM_NONE) ? eq : (kartitemtype_e)sp->itemtype;
	nohyudoro = (sp->stealingtimer == 0 && sp->stolentimer == 0);
	if (active == KITEM_NONE)
		return;

	// 1. Equipped items ready to fire/drop immediately
	// (Only spawn 0ms ghost preview for FORWARD throws; backward shots/drops ease cleanly via launch_items[]
	// so slow backward projectiles never snap into the chase camera or drift-circle behind the kart!)
	if (eq == KITEM_ORBINAUT)
	{
		dir = (sp->throwdir != 0) ? sp->throwdir : 1;
		if (dir > 0)
			CL_PredQueueThrowMobj(sp, work_mo, step_seq, true, MT_ORBINAUT, work_mo->angle, dir, true,
				CL_PredGetThrowProjSpeed(true, MT_ORBINAUT));
	}
	else if (eq == KITEM_JAWZ)
	{
		if (sp->throwdir != -1)
			CL_PredQueueThrowMobj(sp, work_mo, step_seq, true, MT_JAWZ, work_mo->angle, 1, true,
				CL_PredGetThrowProjSpeed(true, MT_JAWZ));
	}
	else if (eq == KITEM_BANANA)
	{
		dir = (sp->throwdir != 0) ? sp->throwdir : -1;
		if (dir > 0)
			CL_PredQueueThrowMobj(sp, work_mo, step_seq, false, MT_BANANA, work_mo->angle, dir, true,
				CL_PredGetThrowProjSpeed(false, MT_BANANA));
	}
	else if (eq == KITEM_EGGMAN)
	{
		if (K_IsKartItemAlternate(KITEM_EGGMAN))
		{
			if (sp->throwdir == 1)
				CL_PredQueueThrowMobj(sp, work_mo, step_seq, false, MT_EGGMINE, work_mo->angle, 1, true,
					CL_PredGetThrowProjSpeed(false, MT_EGGMINE));
			else
				CL_PredQueueThrowMobj(sp, work_mo, step_seq, true, MT_EGGMINE, work_mo->angle, 4, true,
					CL_PredGetThrowProjSpeed(true, MT_EGGMINE));
		}
		else
		{
			dir = (sp->throwdir != 0) ? sp->throwdir : -1;
			if (dir > 0)
				CL_PredQueueThrowMobj(sp, work_mo, step_seq, false, MT_EGGMANITEM, work_mo->angle, dir, true,
					CL_PredGetThrowProjSpeed(false, MT_EGGMANITEM));
		}
	}
	else if (eq == KITEM_MINE)
	{
		dir = (sp->throwdir == 1) ? 2 : ((sp->throwdir == -1) ? -1 : 1);
		if (dir > 0)
			CL_PredQueueThrowMobj(sp, work_mo, step_seq, false, MT_SSMINE, work_mo->angle, dir, true,
				CL_PredGetThrowProjSpeed(false, MT_SSMINE));
	}
	else if (eq == KITEM_KITCHENSINK)
	{
		dir = (sp->throwdir == 1) ? 2 : 1;
		CL_PredQueueThrowMobj(sp, work_mo, step_seq, false, MT_SINK, work_mo->angle, dir, true,
			CL_PredGetThrowProjSpeed(false, MT_SINK));
	}
	// 2. Direct-throw items (fire on first press without equipping!)
	else if (eq == KITEM_NONE && nohyudoro && sp->itemamount > 0)
	{
		if (active == KITEM_BALLHOG)
		{
			static const int32_t fan_offs[5] = { -0x06000000, -0x03000000, 0, 0x03000000, 0x06000000 };
			fixed_t bspd = CL_PredGetThrowProjSpeed(true, MT_BALLHOG);
			int32_t fi;
			dir = (sp->throwdir != 0) ? sp->throwdir : 1;
			if (dir > 0)
			{
				for (fi = 0; fi < 5; fi++)
					CL_PredQueueThrowMobj(sp, work_mo, step_seq, true, MT_BALLHOG,
						work_mo->angle + (angle_t)fan_offs[fi], dir, false, bspd);
			}
		}
		else if (active == KITEM_SPB)
		{
			CL_PredQueueThrowMobj(sp, work_mo, step_seq, true, MT_SPB, work_mo->angle, 1, false,
				CL_PredGetThrowProjSpeed(true, MT_SPB));
		}
		else if (active == KITEM_MINE && K_IsKartItemAlternate(KITEM_MINE))
		{
			// Landmine drops behind kart; ease cleanly via launch_items[]
		}
		else if (active == KITEM_ORBINAUT || active == KITEM_JAWZ || active == KITEM_BANANA
			|| active == KITEM_MINE || active == KITEM_EGGMAN || active == KITEM_KITCHENSINK)
		{
			// 1st press equips orbiting/trailed items in shadow state so a rapid 2nd press within 1 RTT fires at 0ms!
			sp->equippeditem = active;
			sp->itemflags |= (active == KITEM_EGGMAN && !K_IsKartItemAlternate(KITEM_EGGMAN)) ? IF_EGGMANOUT : IF_ITEMOUT;
			return;
		}
		else
		{
			return;
		}
	}
	else
	{
		return;
	}

	// Decrement shadow inventory so multi-tap throws (e.g. 3 Orbinauts) track count cleanly!
	if (sp->itemamount > 0)
		sp->itemamount--;
	if (sp->itemamount <= 0)
	{
		sp->itemamount = 0;
		sp->equippeditem = KITEM_NONE;
		sp->itemtype = KITEM_NONE;
		sp->itemflags &= ~(IF_ITEMOUT | IF_EGGMANOUT);
	}
	else if (eq == KITEM_MINE || eq == KITEM_KITCHENSINK || eq == KITEM_EGGMAN)
	{
		sp->equippeditem = KITEM_NONE;
		sp->itemflags &= ~(IF_ITEMOUT | IF_EGGMANOUT);
	}
}

static dboolean CL_PredWasThrowPlayed(uint32_t seq, uint8_t idx)
{
	uint32_t i;
	for (i = 0; i < CLPRED_MAX_VFX_CUES; i++)
	{
		if (cl_pred.played_throw_cues[i].seq == seq && cl_pred.played_throw_cues[i].idx == idx)
			return true;
	}
	return false;
}

static void CL_PredHideOneEquippedShield(const mobj_t *pmo, uint32_t seq)
{
	const mobj_t *sh;
	const mobj_t *best = NULL;
	uint32_t guard = 0;

	if (!pmo || P_MobjWasRemoved(pmo))
		return;

	// Match the server's held-item removal order: remove the orbiting or trailed item at the tail of the chain
	for (sh = pmo->hnext; sh && !P_MobjWasRemoved(sh) && guard < 16; sh = sh->hnext, guard++)
	{
		if (sh->health > 0 && P_IsKartEquippedItem(sh->type) && !CL_PredIsHazardHidden(sh))
		{
			if (!best || sh->movedir >= best->movedir)
				best = sh;
		}
	}

	if (best)
		CL_PredTrackHitHazardEx(best, seq, true, 2);
}

static void CL_PredFlushAndStepGhostProjs(uint32_t n)
{
	uint32_t i, saved_rng[PRNUMCLASS];
	const mobj_t *pmo;

	if (!cl_pred.shadow_valid || !cv_cl_movement.value || !cv_cl_movement_extrapitems.value
		|| dedicated || rendermode == render_none || gamestate != GS_LEVEL)
	{
		memset(cl_pred.ghost_projs, 0, sizeof(cl_pred.ghost_projs));
		cl_pred.pending_throw_count = 0;
		return;
	}

	pmo = playeringame[consoleplayer] ? players[consoleplayer].mo : NULL;

	// 1. Step existing 0ms throw previews forward by 1 tic using exact shared projectile physics
	CL_PredSaveRng(saved_rng);
	cl_pred_active_flag = true;
	P_PredPushMapState();

	for (i = 0; i < CLPRED_MAX_GHOST_PROJS; i++)
	{
		mobj_t *mo;
		dboolean done = false;
		dboolean shattered = false;

		if (!cl_pred.ghost_projs[i].active)
			continue;

		cl_pred.ghost_projs[i].age++;
		if (cl_pred.ghost_projs[i].age > cl_pred.ghost_projs[i].max_age
			|| (cl_pred.confirmed_seq != 0
				&& (int32_t)(cl_pred.confirmed_seq - cl_pred.ghost_projs[i].spawn_seq) > 3))
		{
			cl_pred.ghost_projs[i].active = false;
			continue;
		}

		mo = &cl_pred.ghost_projs[i].mo;
		mo->old_x = mo->x;
		mo->old_y = mo->y;
		mo->old_z = mo->z;
		mo->old_angle = mo->angle;
		mo->old_scale = mo->scale;
		mo->resetinterp = false;

		if (mo->momx != 0 || mo->momy != 0 || mo->momz != 0)
		{
			CL_PredStepProjectileOneTic(mo, &shattered, NULL);
			if (shattered)
			{
				cl_pred.ghost_projs[i].active = false;
				continue;
			}
		}

		CL_PredStepGhostAnim(mo, &done);
		if (done || !mo->subsector)
			cl_pred.ghost_projs[i].active = false;
	}

	P_PredPopMapState();
	cl_pred_active_flag = false;
	CL_PredRestoreRng(saved_rng, false, false);

	// 2. Spawn newly recorded throws on frame 0 (deduplicated by seq + call index)
	for (i = 0; i < cl_pred.pending_throw_count; i++)
	{
		uint32_t tseq = cl_pred.pending_throws[i].seq;
		uint8_t cidx = 0;
		uint32_t j, slot;
		mobj_t *dst;

		if (tseq == 0)
			continue;
		if (cl_pred.confirmed_seq != 0 && !SeqAfter(tseq, cl_pred.confirmed_seq))
			continue;

		for (j = 0; j < i; j++)
		{
			if (cl_pred.pending_throws[j].seq == tseq)
				cidx++;
		}
		if (CL_PredWasThrowPlayed(tseq, cidx))
			continue;

		slot = cl_pred.ghost_proj_next;
		for (j = 0; j < CLPRED_MAX_GHOST_PROJS; j++)
		{
			uint32_t cand = (cl_pred.ghost_proj_next + j) % CLPRED_MAX_GHOST_PROJS;
			if (!cl_pred.ghost_projs[cand].active)
			{
				slot = cand;
				break;
			}
		}

		memset(&cl_pred.ghost_projs[slot], 0, sizeof(cl_pred.ghost_projs[slot]));
		cl_pred.ghost_projs[slot].active = true;
		cl_pred.ghost_projs[slot].spawn_seq = tseq;
		cl_pred.ghost_projs[slot].age = 0;
		cl_pred.ghost_projs[slot].max_age = (uint8_t)CLAMP(n + 5, 8, 18);
		cl_pred.ghost_projs[slot].hide_shield = cl_pred.pending_throws[i].hide_shield;
		cl_pred.ghost_projs[slot].is_missile = cl_pred.pending_throws[i].is_missile;
		cl_pred.ghost_projs[slot].mo = cl_pred.pending_throws[i].mo;
		cl_pred.ghost_proj_next = (slot + 1) % CLPRED_MAX_GHOST_PROJS;

		dst = &cl_pred.ghost_projs[slot].mo;
		dst->x += cl_pred.smooth_err_x;
		dst->y += cl_pred.smooth_err_y;
		dst->z += cl_pred.smooth_err_z;
		dst->old_x = dst->x;
		dst->old_y = dst->y;
		dst->old_z = dst->z;
		dst->resetinterp = true;
		dst->subsector = R_PointInSubsector(dst->x, dst->y);
		if (!dst->subsector)
			cl_pred.ghost_projs[slot].active = false;

		{
			uint32_t pslot = cl_pred.played_throw_cue_next;
			cl_pred.played_throw_cues[pslot].seq = tseq;
			cl_pred.played_throw_cues[pslot].idx = cidx;
			cl_pred.played_throw_cue_next = (pslot + 1) % CLPRED_MAX_VFX_CUES;
		}

		// Only hide 1 orbiting/trailed shield and play throw sound once per seq (e.g. 5-Ballhog fan plays 1 sound)
		if (cidx == 0)
		{
			if (cl_pred.pending_throws[i].hide_shield && pmo)
				CL_PredHideOneEquippedShield(pmo, tseq);
			if (dst->info && dst->info->seesound)
			{
				CL_PredPlayLocalSfx(dst->info->seesound);
				CL_PredPushAutoSoundCue(tseq, dst->info->seesound, CLPRED_SND_SELF, NULL);
			}
		}
	}
	cl_pred.pending_throw_count = 0;
}

// =========================================================================
// Netcode: Nearby rival kart extrapolation (cl_movement_extrapplayers)
// Projects the closest racers forward using their last known steering/speed
// so side-by-side racing, bumping, and passing stay aligned on your screen.
// =========================================================================

static angle_t CL_PredSampleStepAngle(angle_t base_ang, const angle_t *s_ang, uint32_t count, double t)
{
	uint32_t k;
	fixed_t f;
	angle_t a, b;

	if (count == 0 || t <= 0.0)
		return base_ang;
	if (t >= (double)count)
		return s_ang[count - 1];

	{
		double fl = floor(t);
		k = (uint32_t)fl;
	}
	if (k >= count)
		k = count - 1;
	f = CLAMP((fixed_t)((t - (double)k) * (double)FRACUNIT), 0, FRACUNIT);
	a = (k == 0) ? base_ang : s_ang[k - 1];
	b = s_ang[k];
	return CL_PredLerpAngle(a, b, f);
}

// Netcode: Simulate one rival kart forward in read-only mode without touching the real world.
// Saves each tick along the path so the steady visual clock and smooth speed blending glide cleanly.
static void CL_PredReplayRivalPlayer(
	int32_t pidx,
	uint32_t steps,
	double sample_t,
	cl_pred_pose_t *out_prev_pose,
	cl_pred_pose_t *out_pose,
	fixed_t *out_sx,
	fixed_t *out_sy,
	fixed_t *out_sz,
	angle_t *out_sang,
	angle_t *out_sdang)
{
	player_t saved_player;
	mobj_t work_mo;
	ticcmd_t held_cmd;
	tic_t saved_leveltime;
	uint32_t saved_rng[PRNUMCLASS];
	uint32_t k;
	dboolean is_human;

	I_Assert(!cl_pred_active_flag);

	saved_player = players[pidx];
	saved_leveltime = leveltime;
	CL_PredSaveRng(saved_rng);

	if (steps == 0)
	{
		CL_PredCapturePose(&saved_player, saved_player.mo, out_pose);
		if (out_prev_pose)
			*out_prev_pose = *out_pose;
		return;
	}

	cl_pred_active_flag = true;
	P_PredPushMapState();
	P_PredInitTouchingSectorsFromMobj(saved_player.mo);

	work_mo = *saved_player.mo;
	CL_PredDetachShadowMobj(&work_mo, &players[pidx]);
	players[pidx].mo = &work_mo;

	const cl_pred_lua_vis_t *lvis = (pidx >= 0 && pidx < MAXPLAYERS
		&& cl_pred.lua_vis[pidx].valid
		&& cl_pred.lua_vis[pidx].mo == saved_player.mo)
		? &cl_pred.lua_vis[pidx] : NULL;

	// Hold rival's last confirmed steering/drift/throttle; never speculate item fires.
	// Leave bot rivals untouched; gently taper extreme sharp turning on later steps for human rivals
	// so holding an old hard turn doesn't sling them sideways off corners.
	held_cmd = saved_player.cmd;
	held_cmd.buttons &= ~BT_ATTACK;
	is_human = (!saved_player.bot && !K_PlayerUsesBotMovement(&saved_player));

	for (k = 0; k < steps; k++)
	{
		fixed_t saved_pre_scale = work_mo.scale;
		dboolean applied_pre_scale = false;
		ticcmd_t step_cmd = held_cmd;
		leveltime = saved_leveltime + k;

		if (is_human && k >= 3 && step_cmd.turning != 0)
		{
			uint32_t t;
			int32_t turn = step_cmd.turning;
			for (t = 3; t <= k; t++)
				turn = (turn * 3) / 4;
			step_cmd.turning = (int16_t)turn;
		}

		players[pidx].cmd = step_cmd;

		applied_pre_scale = CL_PredApplyLuaPreBoost(&players[pidx], &work_mo, lvis, &saved_pre_scale);
		P_PredClearCrossedFinishLines();
		P_PredPlayerThink(&players[pidx]);
		if (applied_pre_scale)
			work_mo.scale = saved_pre_scale;
		CL_PredApplyLuaPostBoost(&players[pidx], lvis);

		P_PredApplySurfaceThinkers(&work_mo);
		P_PredPlayerMobjThink(&work_mo);
		CL_PredApplyAfterThinkTail(&players[pidx], &work_mo);

		P_PredCheckDashPanels(&players[pidx]);

		if (out_sx) out_sx[k] = work_mo.x;
		if (out_sy) out_sy[k] = work_mo.y;
		if (out_sz) out_sz[k] = work_mo.z;
		if (out_sang) out_sang[k] = work_mo.angle;
		if (out_sdang) out_sdang[k] = players[pidx].drawangle;

		players[pidx].oldcmd = step_cmd;
	}

	CL_PredCapturePose(&players[pidx], &work_mo, out_pose);
	CL_PredApplyLuaVisualOverrides(pidx, &saved_player, &players[pidx], &work_mo, steps, out_pose);

	// Read the rival's exact visual pose along the steady pacing clock (now and 1 tick earlier)
	if (out_sx && out_sy && out_sz && out_sang && out_sdang)
	{
		fixed_t bx = saved_player.mo->x, by = saved_player.mo->y, bz = saved_player.mo->z;
		angle_t bang = saved_player.mo->angle, bdang = saved_player.drawangle;
		double prev_t = (sample_t > 1.0) ? (sample_t - 1.0) : 0.0;

		CL_PredSampleStepPath(bx, by, bz, out_sx, out_sy, out_sz, steps, sample_t,
			&out_pose->x, &out_pose->y, &out_pose->z);
		out_pose->angle = CL_PredSampleStepAngle(bang, out_sang, steps, sample_t);
		out_pose->drawangle = CL_PredSampleStepAngle(bdang, out_sdang, steps, sample_t);
		out_pose->subsector = R_PointInSubsector(out_pose->x, out_pose->y);

		if (out_prev_pose)
		{
			*out_prev_pose = *out_pose;
			CL_PredSampleStepPath(bx, by, bz, out_sx, out_sy, out_sz, steps, prev_t,
				&out_prev_pose->x, &out_prev_pose->y, &out_prev_pose->z);
			out_prev_pose->angle = CL_PredSampleStepAngle(bang, out_sang, steps, prev_t);
			out_prev_pose->drawangle = CL_PredSampleStepAngle(bdang, out_sdang, steps, prev_t);
			out_prev_pose->subsector = R_PointInSubsector(out_prev_pose->x, out_prev_pose->y);
		}
	}
	else if (out_prev_pose)
	{
		*out_prev_pose = *out_pose;
	}

	P_PredPopMapState();
	cl_pred_active_flag = false;

	players[pidx] = saved_player;
	leveltime = saved_leveltime;
	CL_PredRestoreRng(saved_rng, false, false);
}

// Netcode: Pick the closest and most relevant rival racers (prioritizing racers ahead in front of us),
// project them forward along the steady visual clock, and blend away any server corrections smoothly.
static void CL_PredUpdateExtrapPlayers(double rival_clock, uint32_t sv_adv, dboolean hold_steady)
{
	typedef struct cand_rival_s
	{
		int32_t pidx;
		fixed_t score;
		dboolean eligible;
	} cand_rival_t;

	cand_rival_t cands[MAXPLAYERS];
	uint32_t cand_count = 0;
	const mobj_t *pmo;
	fixed_t range_rivals, range_fwd, range_exit, exit_eps, sc, fwd_cos, fwd_sin, vel_clamp;
	angle_t aim_ang;
	uint32_t sim_n, i, j;
	dboolean keep_slot[CLPRED_MAX_EXTRAP_PLAYERS];

	if (!cv_cl_movement_extrapplayers.value || !CL_PredIsEnabledInLevel() || !playeringame[consoleplayer])
	{
		memset(cl_pred.extrap_players, 0, sizeof(cl_pred.extrap_players));
		cl_pred.extrap_player_count = 0;
		return;
	}

	pmo = players[consoleplayer].mo;
	if (!pmo || P_MobjWasRemoved(pmo))
	{
		memset(cl_pred.extrap_players, 0, sizeof(cl_pred.extrap_players));
		cl_pred.extrap_player_count = 0;
		return;
	}

	{
		double rc = (rival_clock > 0.0) ? ceil(rival_clock) : 0.0;
		sim_n = (uint32_t)rc;
	}
	if (sim_n > CLPRED_EXTRAP_STEPS)
		sim_n = CLPRED_EXTRAP_STEPS;
	if (sim_n == 0)
	{
		memset(cl_pred.extrap_players, 0, sizeof(cl_pred.extrap_players));
		cl_pred.extrap_player_count = 0;
		return;
	}

	sc = mapobjectscale > 0 ? mapobjectscale : FRACUNIT;
	range_rivals = FixedMul(2048 * FRACUNIT, sc);
	range_fwd = FixedMul(3072 * FRACUNIT, sc);
	range_exit = FixedMul(3584 * FRACUNIT, sc);
	exit_eps = FixedMul(4 * FRACUNIT, sc);
	vel_clamp = FixedMul(96 * FRACUNIT, sc);

	aim_ang = cl_pred.pose_new.valid ? cl_pred.pose_new.angle : pmo->angle;
	fwd_cos = FINECOSINE((aim_ang >> ANGLETOFINESHIFT) & FINEMASK);
	fwd_sin = FINESINE((aim_ang >> ANGLETOFINESHIFT) & FINEMASK);

	// Collect nearby active rivals (prioritizing karts ahead in our aim cone so 25-31p packs
	// behind/beside us never crowd out the target we're actually shooting at!)
	for (i = 0; i < MAXPLAYERS; i++)
	{
		const player_t *rp;
		fixed_t dx, dy, d, fwd_dot, score, active_range;
		dboolean elig;
		dboolean already_tracked = false;

		if ((int32_t)i == consoleplayer || !playeringame[i])
			continue;
		rp = &players[i];
		if (!rp->mo || P_MobjWasRemoved(rp->mo) || rp->playerstate != PST_LIVE || rp->spectator || rp->respawn != 0)
			continue;

		dx = rp->mo->x - pmo->x;
		dy = rp->mo->y - pmo->y;
		d = R_PointToDist2(dx, dy, 0, 0);
		if (d > range_exit)
			continue;

		fwd_dot = (d > 0) ? (FixedMul(FixedDiv(dx, d), fwd_cos) + FixedMul(FixedDiv(dy, d), fwd_sin)) : FRACUNIT;
		active_range = (fwd_dot > (FRACUNIT >> 1)) ? range_fwd : range_rivals;
		score = (fwd_dot > (FRACUNIT >> 1)) ? (d >> 1) : d;

		elig = (d <= active_range) && CL_PredIsRivalEligible(rp);
		if (!elig)
		{
			for (j = 0; j < CLPRED_MAX_EXTRAP_PLAYERS; j++)
			{
				if (cl_pred.extrap_players[j].active
					&& cl_pred.extrap_players[j].player_idx == (int32_t)i
					&& cl_pred.extrap_players[j].mo == rp->mo
					&& cl_pred.extrap_players[j].pose_new.valid)
				{
					fixed_t cur_vx = cl_pred.extrap_players[j].pose_new.x + cl_pred.extrap_players[j].smooth_err_x;
					fixed_t cur_vy = cl_pred.extrap_players[j].pose_new.y + cl_pred.extrap_players[j].smooth_err_y;
					fixed_t rem = R_PointToDist2(cur_vx - rp->mo->x, cur_vy - rp->mo->y, 0, 0);
					if (rem > exit_eps)
						already_tracked = true;
					break;
				}
			}
			if (!already_tracked)
				continue;
		}

		cands[cand_count].pidx = (int32_t)i;
		cands[cand_count].score = score;
		cands[cand_count].eligible = elig;
		cand_count++;
	}

	// Sort candidates by aim-cone priority score (lowest first; small N <= 32)
	for (i = 0; i < cand_count; i++)
	{
		for (j = i + 1; j < cand_count; j++)
		{
			if (cands[j].score < cands[i].score)
			{
				cand_rival_t tmp = cands[i];
				cands[i] = cands[j];
				cands[j] = tmp;
			}
		}
	}
	if (cand_count > CLPRED_MAX_EXTRAP_PLAYERS)
		cand_count = CLPRED_MAX_EXTRAP_PLAYERS;

	memset(keep_slot, 0, sizeof(keep_slot));

	for (i = 0; i < cand_count; i++)
	{
		int32_t pidx = cands[i].pidx;
		const player_t *rp = &players[pidx];
		int32_t slot = -1;
		dboolean existed = false;
		cl_pred_pose_t prev_pose, next_pose;
		uint32_t use_n = cands[i].eligible ? sim_n : 0;
		fixed_t drawn_x = 0, drawn_y = 0, drawn_z = 0;
		fixed_t drawn_vx = 0, drawn_vy = 0, drawn_vz = 0;
		angle_t drawn_ang = 0;
		dboolean had_drawn = false;

		for (j = 0; j < CLPRED_MAX_EXTRAP_PLAYERS; j++)
		{
			if (cl_pred.extrap_players[j].active && cl_pred.extrap_players[j].player_idx == pidx
				&& cl_pred.extrap_players[j].mo == rp->mo)
			{
				slot = (int32_t)j;
				existed = true;
				break;
			}
		}

		if (slot < 0)
		{
			for (j = 0; j < CLPRED_MAX_EXTRAP_PLAYERS; j++)
			{
				if (!cl_pred.extrap_players[j].active && !keep_slot[j])
				{
					slot = (int32_t)j;
					break;
				}
			}
			if (slot < 0)
			{
				for (j = 0; j < CLPRED_MAX_EXTRAP_PLAYERS; j++)
				{
					if (!keep_slot[j])
					{
						slot = (int32_t)j;
						break;
					}
				}
			}
		}

		if (slot < 0)
			continue;

		keep_slot[slot] = true;

		// Remember where this rival was just drawn and how fast they were moving so updates bend smoothly
		if (existed && cl_pred.extrap_players[slot].pose_new.valid)
		{
			const cl_pred_pose_t *po = cl_pred.extrap_players[slot].pose_old.valid
				? &cl_pred.extrap_players[slot].pose_old : &cl_pred.extrap_players[slot].pose_new;
			const cl_pred_pose_t *pn = &cl_pred.extrap_players[slot].pose_new;
			drawn_x = pn->x + cl_pred.extrap_players[slot].smooth_err_x;
			drawn_y = pn->y + cl_pred.extrap_players[slot].smooth_err_y;
			drawn_z = pn->z + cl_pred.extrap_players[slot].smooth_err_z;
			drawn_vx = (pn->x - po->x) + cl_pred.extrap_players[slot].smooth_vel_x;
			drawn_vy = (pn->y - po->y) + cl_pred.extrap_players[slot].smooth_vel_y;
			drawn_vz = (pn->z - po->z) + cl_pred.extrap_players[slot].smooth_vel_z;
			drawn_ang = pn->drawangle + (angle_t)cl_pred.extrap_players[slot].smooth_err_drawangle;
			had_drawn = true;
		}

		memset(&prev_pose, 0, sizeof(prev_pose));
		memset(&next_pose, 0, sizeof(next_pose));

		CL_PredReplayRivalPlayer(pidx, use_n, rival_clock, &prev_pose, &next_pose,
			cl_pred.extrap_players[slot].step_x,
			cl_pred.extrap_players[slot].step_y,
			cl_pred.extrap_players[slot].step_z,
			cl_pred.extrap_players[slot].step_angle,
			cl_pred.extrap_players[slot].step_drawangle);

		if (use_n == 0)
		{
			// Rival is spinning out or leaving range: glide straight toward their confirmed spot without speed overshoot
			prev_pose = next_pose;
			if (sv_adv > 0 && !rp->mo->resetinterp)
			{
				prev_pose.x = rp->mo->old_x;
				prev_pose.y = rp->mo->old_y;
				prev_pose.z = rp->mo->old_z;
				prev_pose.angle = rp->mo->old_angle;
				prev_pose.drawangle = rp->old_drawangle;
			}
		}
		else if (hold_steady)
		{
			// Long stall (>2 tics): hold steady at maxed-out coast pose without oscillating back and forth
			prev_pose = next_pose;
		}

		cl_pred.extrap_players[slot].active = true;
		cl_pred.extrap_players[slot].player_idx = pidx;
		cl_pred.extrap_players[slot].mo = rp->mo;
		cl_pred.extrap_players[slot].step_count = use_n;
		cl_pred.extrap_players[slot].pose_old = prev_pose;
		cl_pred.extrap_players[slot].pose_new = next_pose;

		if (had_drawn && !rp->mo->resetinterp)
		{
			// Start the next tick smoothly from where the rival was just drawn (skip speed blending if spinning out or stopped)
			fixed_t ex = drawn_x - prev_pose.x;
			fixed_t ey = drawn_y - prev_pose.y;
			fixed_t ez = drawn_z - prev_pose.z;
			int32_t edang = (int32_t)(drawn_ang - prev_pose.drawangle);
			dboolean snap = (!cv_cl_movement_smooth.value
				|| R_PointToDist2(ex, ey, 0, 0) > CLPRED_RIVAL_SNAP_THRESHOLD
				|| abs(ez) > CLPRED_RIVAL_SNAP_THRESHOLD);

			if (snap)
			{
				CL_PredClearRivalSmoothErr(slot);
			}
			else
			{
				cl_pred.extrap_players[slot].smooth_err_x = ex;
				cl_pred.extrap_players[slot].smooth_err_y = ey;
				cl_pred.extrap_players[slot].smooth_err_z = ez;
				cl_pred.extrap_players[slot].smooth_err_drawangle = edang;
				if (use_n > 0 && !hold_steady && !P_PlayerInPain(rp))
				{
					fixed_t nvx = next_pose.x - prev_pose.x;
					fixed_t nvy = next_pose.y - prev_pose.y;
					fixed_t nvz = next_pose.z - prev_pose.z;
					cl_pred.extrap_players[slot].smooth_vel_x = CLAMP(drawn_vx - nvx, -vel_clamp, vel_clamp);
					cl_pred.extrap_players[slot].smooth_vel_y = CLAMP(drawn_vy - nvy, -vel_clamp, vel_clamp);
					cl_pred.extrap_players[slot].smooth_vel_z = CLAMP(drawn_vz - nvz, -vel_clamp, vel_clamp);
				}
				else
				{
					cl_pred.extrap_players[slot].smooth_vel_x = 0;
					cl_pred.extrap_players[slot].smooth_vel_y = 0;
					cl_pred.extrap_players[slot].smooth_vel_z = 0;
				}
			}
		}
		else if (cv_cl_movement_smooth.value && !rp->mo->resetinterp && use_n > 0)
		{
			// Newly entering range: glide smoothly from confirmed position into extrapolated trajectory
			fixed_t ex = rp->mo->x - prev_pose.x;
			fixed_t ey = rp->mo->y - prev_pose.y;
			fixed_t ez = rp->mo->z - prev_pose.z;
			if (R_PointToDist2(ex, ey, 0, 0) <= CLPRED_RIVAL_SNAP_THRESHOLD && abs(ez) <= CLPRED_RIVAL_SNAP_THRESHOLD)
			{
				cl_pred.extrap_players[slot].smooth_err_x = ex;
				cl_pred.extrap_players[slot].smooth_err_y = ey;
				cl_pred.extrap_players[slot].smooth_err_z = ez;
				cl_pred.extrap_players[slot].smooth_vel_x = 0;
				cl_pred.extrap_players[slot].smooth_vel_y = 0;
				cl_pred.extrap_players[slot].smooth_vel_z = 0;
				cl_pred.extrap_players[slot].smooth_err_drawangle = (int32_t)(rp->drawangle - prev_pose.drawangle);
			}
			else
			{
				CL_PredClearRivalSmoothErr(slot);
			}
		}
		else
		{
			CL_PredClearRivalSmoothErr(slot);
		}

		cl_pred.extrap_players[slot].vis_sec = CL_PredSectorAt(
			cl_pred.extrap_players[slot].pose_new.x + cl_pred.extrap_players[slot].smooth_err_x,
			cl_pred.extrap_players[slot].pose_new.y + cl_pred.extrap_players[slot].smooth_err_y,
			next_pose.subsector);
	}

	cl_pred.extrap_player_count = 0;
	for (i = 0; i < CLPRED_MAX_EXTRAP_PLAYERS; i++)
	{
		if (!keep_slot[i])
		{
			cl_pred.extrap_players[i].active = false;
			cl_pred.extrap_players[i].mo = NULL;
			cl_pred.extrap_players[i].step_count = 0;
		}
		else if (cl_pred.extrap_players[i].active)
		{
			cl_pred.extrap_player_count++;
		}
	}
}

dboolean CL_PredGetRivalStepPos(int32_t rival_idx, uint32_t pred_step, fixed_t *out_x, fixed_t *out_y, fixed_t *out_z)
{
	uint32_t i;

	if (!cv_cl_movement.value || !cv_cl_movement_extrapplayers.value)
		return false;

	for (i = 0; i < CLPRED_MAX_EXTRAP_PLAYERS; i++)
	{
		if (cl_pred.extrap_players[i].active
			&& cl_pred.extrap_players[i].player_idx == rival_idx
			&& cl_pred.extrap_players[i].step_count > 0)
		{
			uint32_t s = (pred_step < cl_pred.extrap_players[i].step_count)
				? pred_step : (cl_pred.extrap_players[i].step_count - 1);
			if (out_x) *out_x = cl_pred.extrap_players[i].step_x[s];
			if (out_y) *out_y = cl_pred.extrap_players[i].step_y[s];
			if (out_z) *out_z = cl_pred.extrap_players[i].step_z[s];
			return true;
		}
	}

	return false;
}

static dboolean CL_PredIsInIgnoredList(const mobj_t *mo, const mobj_t *const *ignored_mos, uint32_t ignored_count)
{
	uint32_t i;
	for (i = 0; i < ignored_count; i++)
	{
		if (ignored_mos[i] == mo)
			return true;
	}
	return false;
}

static dboolean CL_PredCanHazardClashShield(const mobj_t *hmo)
{
	if (!hmo)
		return false;
	if (CLPRED_TYPE_IN(hmo->type, MT_ORBINAUT, MT_JAWZ, MT_JAWZ_DUD, MT_BANANA, MT_BALLHOG, MT_LANDMINE, MT_EGGMINE))
		return true;
	return (hmo->type >= MT_FIRSTFREESLOT
		&& (hmo->flags & MF_SHOOTABLE) != 0
		&& !LUA_HasMobjTypeCollisionHooks(hmo->type));
}

// Netcode: Check if one of the player's orbiting or trailed shield items physically blocks
// an incoming hazard before it reaches the kart (gaps between orbiting items still let hits through).
static const mobj_t *CL_PredFindCirclingShieldClash(
	const mobj_t *pmo, const mobj_t *smo, const mobj_t *hmo,
	fixed_t hx, fixed_t hy, fixed_t hz,
	const mobj_t *const *ignored_mos, uint32_t ignored_count)
{
	const mobj_t *sh;
	uint32_t guard = 0;

	if (!pmo || !smo || !hmo || !CL_PredCanHazardClashShield(hmo))
		return NULL;

	for (sh = pmo->hnext; sh && !P_MobjWasRemoved(sh) && guard < 16; sh = sh->hnext, guard++)
	{
		fixed_t sx, sy, sz, bd;
		if (sh == hmo || sh->health <= 0 || !P_IsKartEquippedItem(sh->type))
			continue;
		if (CL_PredIsInIgnoredList(sh, ignored_mos, ignored_count))
			continue;
		// Owner's newly-dropped item shouldn't clash with owner's other equipped items while threshold > 0
		if (hmo->target == pmo && (hmo->threshold > 0 || sh->threshold > 0))
			continue;

		CL_PredRotateOffsetXY(sh->x - pmo->x, sh->y - pmo->y, smo->angle - pmo->angle,
			smo->x, smo->y, &sx, &sy);
		sz = sh->z + (smo->z - pmo->z);

		bd = sh->radius + hmo->radius;
		if (abs(sx - hx) >= bd || abs(sy - hy) >= bd)
			continue;
		if (sz > hz + hmo->height || sz + sh->height < hz)
			continue;

		return sh;
	}

	return NULL;
}

// Netcode: Shared overlap check for both extrapolated moving projectiles and static hazards
// (armed MT_SSMINE uses exact A_SSMineSearch proximity radius; moving projectiles use 85% radius
// to prevent razor-thin graze false positives at high ping).
static dboolean CL_PredCheckHazardOverlap(
	const mobj_t *smo, const mobj_t *hmo,
	fixed_t hx, fixed_t hy, fixed_t hz, dboolean is_moving)
{
	if (hmo->type == MT_SSMINE)
	{
		dboolean armed = ((hmo->state >= &states[S_SSMINE1] && hmo->state <= &states[S_SSMINE4])
			|| (hmo->state >= &states[S_SSMINE_DEPLOY8] && hmo->state <= &states[S_SSMINE_DEPLOY13]));
		fixed_t explodedist;

		if (!armed || (hmo->flags2 & MF2_DEBRIS))
			return false;

		explodedist = FixedMul(hmo->info->painchance, mapobjectscale);
		if (hmo->state == &states[S_SSMINE_DEPLOY8])
			explodedist = (3 * explodedist) / 2;

		if (hz - explodedist > smo->z + smo->height)
			return false;
		if (hz + hmo->height + explodedist < smo->z)
			return false;
		return (P_AproxDistance(P_AproxDistance(smo->x - hx, smo->y - hy), smo->z - hz) <= explodedist);
	}

	{
		fixed_t raw_bd = smo->radius + hmo->radius;
		fixed_t bd = is_moving
			? FixedMul(raw_bd, (85 * FRACUNIT) / 100)
			: FixedMul(raw_bd, (95 * FRACUNIT) / 100);
		if (abs(smo->x - hx) >= bd || abs(smo->y - hy) >= bd)
			return false;
		if (smo->z > hz + hmo->height || smo->z + smo->height < hz)
			return false;
		return true;
	}
}

// Netcode: Queue a hit hazard or clashed shield item to stay hidden until the server confirms this input
static void CL_PredPushPendingHide(const mobj_t *mo, uint32_t seq, dboolean is_mine_sound)
{
	uint32_t i;

	if (!mo || !cl_pred.recording_kart_bump)
		return;
	for (i = 0; i < cl_pred.pending_hide_count; i++)
	{
		if (cl_pred.pending_hides[i].mo == mo)
		{
			if (is_mine_sound)
				cl_pred.pending_hides[i].is_mine_sound = true;
			return;
		}
	}
	if (cl_pred.pending_hide_count >= CLPRED_MAX_PENDING_HIDES)
		return;
	i = cl_pred.pending_hide_count++;
	cl_pred.pending_hides[i].mo = mo;
	cl_pred.pending_hides[i].seq = seq;
	cl_pred.pending_hides[i].is_mine_sound = is_mine_sound;
}

dboolean CL_PredIsLocalShadowMobj(const mobj_t *mo)
{
	return (mo != NULL && mo == cl_pred.shadow_work_mo);
}

dboolean CL_PredIsMapHazardIgnored(const mobj_t *mo)
{
	if (!mo || !cl_pred.replay_ignored_mos || !cl_pred.replay_ignored_count)
		return false;
	return CL_PredIsInIgnoredList(mo, cl_pred.replay_ignored_mos, *cl_pred.replay_ignored_count);
}

dboolean CL_PredIsTrackedExtrapItem(const mobj_t *mo)
{
	uint32_t i;
	if (!mo || !cv_cl_movement_extrapitems.value)
		return false;
	for (i = 0; i < cl_pred.extrap_count; i++)
	{
		if (cl_pred.extrap_items[i].mo == mo)
			return true;
	}
	return false;
}

void CL_PredOnMapThingRemoved(const mobj_t *real_thing, dboolean is_mine_sound)
{
	if (!real_thing)
		return;
	if (cl_pred.replay_ignored_mos && cl_pred.replay_ignored_count
		&& *cl_pred.replay_ignored_count < cl_pred.replay_ignored_cap
		&& !CL_PredIsInIgnoredList(real_thing, cl_pred.replay_ignored_mos, *cl_pred.replay_ignored_count))
	{
		cl_pred.replay_ignored_mos[(*cl_pred.replay_ignored_count)++] = real_thing;
	}
	CL_PredPushPendingHide(real_thing, cl_pred.recording_step_seq, is_mine_sound);
}

void CL_PredSetShadowHazardMap(const mobj_t *shadow_mo, const mobj_t *real_mo)
{
	cl_pred.shadow_hazard_mo = shadow_mo;
	cl_pred.real_hazard_mo = real_mo;
}

// Netcode: Make a safe temporary copy of a hazard and a blank placeholder attacker so BlanKart's
// real collision, damage, and bounce code can run on our shadow kart without ever touching another
// player, any real map object, or world lists.
static void CL_PredBuildAirgappedHazard(
	const mobj_t *real_hmo, const mobj_t *real_pmo, mobj_t *work_mo,
	fixed_t hx, fixed_t hy, fixed_t hz, fixed_t hmx, fixed_t hmy, fixed_t hmz,
	mobj_t *out_hmo, mobj_t *out_dummy_src)
{
	*out_hmo = *real_hmo;
	CL_PredDetachShadowMobj(out_hmo, NULL);
	out_hmo->x = hx;
	out_hmo->y = hy;
	out_hmo->z = hz;
	out_hmo->momx = hmx;
	out_hmo->momy = hmy;
	out_hmo->momz = hmz;
	out_hmo->subsector = R_PointInSubsector(hx, hy);
	if (!out_hmo->subsector)
		out_hmo->subsector = work_mo->subsector;

	// Placeholder attacker keeps source non-null (needed for idle Bubble Shield defense) while
	// leaving its player pointer NULL so no other player's state can ever be reached or changed.
	memset(out_dummy_src, 0, sizeof(*out_dummy_src));
	out_dummy_src->type = MT_PLAYER;
	out_dummy_src->health = 1;
	out_dummy_src->scale = (real_hmo->scale > 0) ? real_hmo->scale : mapobjectscale;
	out_dummy_src->x = hx;
	out_dummy_src->y = hy;
	out_dummy_src->z = hz;
	out_dummy_src->subsector = out_hmo->subsector;
	out_dummy_src->thinker.function = (actionf_p1)P_MobjThinker;

	if (real_hmo->target != NULL && !P_MobjWasRemoved(real_hmo->target))
		out_hmo->target = (real_hmo->target == real_pmo) ? work_mo : out_dummy_src;
	if (real_hmo->tracer != NULL && !P_MobjWasRemoved(real_hmo->tracer))
		out_hmo->tracer = (real_hmo->tracer == real_pmo) ? work_mo : NULL;
	if (real_hmo->bubbleplow != NULL && !P_MobjWasRemoved(real_hmo->bubbleplow))
		out_hmo->bubbleplow = (real_hmo->bubbleplow == real_pmo) ? work_mo : NULL;
}

// Netcode: Run BlanKart's real collision, damage, and bounce rules on temporary local copies.
// Automatically matches Grow knockback, Flashing mow-through (no bounce), Flame Shield melt,
// Bubble Shield defense, S-Monitor plow, Hyudoro ghosting, Arrow Bullet tanking, Battle bumpers,
// and exact spinout, wipeout, tumble, flipover, and explosion physics without custom fake tables.
static dboolean CL_PredRunRealHazardCollision(
	player_t *player, const mobj_t *real_pmo, mobj_t *work_mo, const mobj_t *real_hmo,
	fixed_t hx, fixed_t hy, fixed_t hz, fixed_t hmx, fixed_t hmy, fixed_t hmz,
	dboolean is_moving, uint32_t step_seq)
{
	mobj_t shadow_hmo;
	mobj_t dummy_src;
	dboolean was_in_pain;
	fixed_t pre_mx, pre_my, pre_mz;
	tic_t pre_instashield;
	int32_t pre_flamestore;
	int8_t pre_equipped;
	dboolean is_mine_sound = false;
	dboolean interacted;

	CL_PredBuildAirgappedHazard(real_hmo, real_pmo, work_mo, hx, hy, hz, hmx, hmy, hmz,
		&shadow_hmo, &dummy_src);

	// Mirror p_map.c:914 — anything Bubble Shield can reflect phases through an inflating Bubble Shield holder
	if (K_IsBubbleDefending(player) && K_BubbleShieldCanReflect(&shadow_hmo))
	{
		player->bubblegraze = ApproachOneWayUINT32(player->bubblegraze, BUBBLEGRAZE_MAX, BUBBLEGRAZE_INCREMENT);
		return false;
	}

	was_in_pain = P_PlayerInPain(player);
	pre_mx = work_mo->momx;
	pre_my = work_mo->momy;
	pre_mz = work_mo->momz;
	pre_instashield = player->instashield;
	pre_flamestore = player->flamestore;
	pre_equipped = player->equippeditem;

	cl_pred.shadow_hazard_mo = &shadow_hmo;
	cl_pred.real_hazard_mo = real_hmo;
	g_tm.thing = work_mo;
	g_tm.hitthing = NULL;

	switch (shadow_hmo.type)
	{
		case MT_ORBINAUT:
		case MT_JAWZ:
		case MT_JAWZ_DUD:
			K_OrbinautJawzCollide(&shadow_hmo, work_mo);
			break;

		case MT_BANANA:
		case MT_BALLHOG:
			K_BananaBallhogCollide(&shadow_hmo, work_mo);
			break;

		case MT_EGGMINE:
			K_EggMineCollide(&shadow_hmo, work_mo);
			break;

		case MT_LANDMINE:
			K_LandMineCollide(&shadow_hmo, work_mo);
			if (shadow_hmo.health <= 0)
			{
				S_StartSound(work_mo, sfx_s3k4e);
				P_SpawnMobj(hx, hy, hz + (shadow_hmo.height >> 1), MT_EXPLODE);
				is_mine_sound = true;
			}
			break;

		case MT_SSMINE:
		{
			dboolean armed = ((shadow_hmo.state >= &states[S_SSMINE1] && shadow_hmo.state <= &states[S_SSMINE4])
				|| (shadow_hmo.state >= &states[S_SSMINE_DEPLOY8] && shadow_hmo.state <= &states[S_SSMINE_DEPLOY13]));
			if (armed && !(shadow_hmo.flags2 & MF2_DEBRIS))
			{
				// Mirror PIT_SSMineSearch -> A_MineExplode -> MT_MINEEXPLOSION (DMG_EXPLODE)
				dboolean skip_search = ((shadow_hmo.target == work_mo && shadow_hmo.threshold != 0)
					|| player->hyudorotimer > 0
					|| ((gametypes[gametype]->rules & GTR_BUMPERS) && player->bumper <= 0 && player->karmadelay > 0));
				if (!skip_search)
				{
					if (player->bubbleboost == 0)
						P_DamageMobj(work_mo, &shadow_hmo, shadow_hmo.target, 1, DMG_EXPLODE);
					shadow_hmo.health = 0;
					S_StartSound(work_mo, sfx_s3k4e);
					P_SpawnMobj(hx, hy, hz + (shadow_hmo.height >> 1), MT_EXPLODE);
					is_mine_sound = true;
				}
			}
			else
			{
				K_MineCollide(&shadow_hmo, work_mo);
			}
			break;
		}

		case MT_MINEEXPLOSION:
			K_MineExplosionCollide(&shadow_hmo, work_mo);
			break;

		case MT_SPB:
			// Mirror p_inter.c:512-545 (targeted SPB strips buffs and explodes; non-target SPB spins out and keeps flying)
			if (!(shadow_hmo.target == work_mo && shadow_hmo.threshold > 0) && !player->spectator)
			{
				if (shadow_hmo.tracer == work_mo)
				{
					if (player->bubbleblowup > 0)
					{
						K_PopPlayerShield(player);
					}
					else
					{
						mobj_t spb_exp = shadow_hmo;
						spb_exp.type = MT_SPBEXPLOSION;
						spb_exp.extravalue1 = 1;
						player->invincibilitytimer = 0;
						player->smonitortimer = 0;
						player->growshrinktimer = 0;
						player->hyudorotimer = 0;
						P_DamageMobj(work_mo, &spb_exp, shadow_hmo.target, 1, DMG_EXPLODE);
						shadow_hmo.health = 0;
						S_StartSound(work_mo, sfx_s3k4e);
						P_SpawnMobj(hx, hy, hz + (shadow_hmo.height >> 1), MT_EXPLODE);
						is_mine_sound = true;
					}
				}
				else
				{
					P_DamageMobj(work_mo, &shadow_hmo, shadow_hmo.target, 1, DMG_NORMAL);
				}
			}
			break;

		case MT_SINK:
			if (!(shadow_hmo.target == work_mo && shadow_hmo.threshold > 0) && player->flashing == 0)
			{
				P_DamageMobj(work_mo, &shadow_hmo, shadow_hmo.target, 1, DMG_WIPEOUT);
				shadow_hmo.health = 0;
			}
			break;

		default:
			// Custom BLua/SOC MT_FIRSTFREESLOT hazards: obey real p_map.c MF_PAIN and MF_MISSILE
			// rules rather than unconditionally applying DMG_NORMAL to unknown object types.
			if (!LUA_HasMobjTypeCollisionHooks(shadow_hmo.type)
				&& !(shadow_hmo.target == work_mo && shadow_hmo.threshold > 0))
			{
				if (shadow_hmo.flags & MF_PAIN)
				{
					uint32_t damagetype = (shadow_hmo.info && !shadow_hmo.info->compatmode
						&& (shadow_hmo.info->mass & DMG_TYPEMASK))
						? (shadow_hmo.info->mass & DMG_TYPEMASK) : DMG_NORMAL;
					if (work_mo->flags & MF_SHOOTABLE)
						P_DamageMobj(work_mo, &shadow_hmo, &shadow_hmo, 1, damagetype);
				}
				else if ((shadow_hmo.flags & MF_MISSILE) && !(shadow_hmo.flags & MF_SPECIAL))
				{
					uint8_t damagetype = shadow_hmo.info ? (uint8_t)shadow_hmo.info->mass : DMG_NORMAL;
					if (P_DamageMobj(work_mo, &shadow_hmo, shadow_hmo.target, 1, damagetype))
						shadow_hmo.health = 0;
				}
			}
			break;
	}

	// Mirror p_map.c:2588-2612: run REAL K_KartBouncing + post-bounce K_ItemDamage when hitthing was set!
	if (g_tm.hitthing == &shadow_hmo)
	{
		K_KartBouncing(work_mo, &shadow_hmo, false, false);
		if ((shadow_hmo.type == MT_ORBINAUT || shadow_hmo.type == MT_JAWZ || shadow_hmo.type == MT_JAWZ_DUD)
			&& !K_AltShrinkArrowBulletCondition(player))
		{
			K_ItemDamage(&shadow_hmo, work_mo, false);
		}
	}
	g_tm.hitthing = NULL;
	cl_pred.shadow_hazard_mo = NULL;
	cl_pred.real_hazard_mo = NULL;

	if (work_mo->momx != pre_mx || work_mo->momy != pre_my || work_mo->momz != pre_mz)
	{
		// Safety cap on moving projectiles: limit sudden upward launch on a predicted moving hit
		// so a close graze never flings the kart high into the air before the server confirms it.
		if (is_moving && !was_in_pain && P_PlayerInPain(player))
		{
			fixed_t flip = P_MobjFlip(work_mo);
			fixed_t max_up = FixedMul(8 * FRACUNIT, (work_mo->scale > 0) ? work_mo->scale : mapobjectscale);
			if (flip * (work_mo->momz - pre_mz) > max_up)
				work_mo->momz = pre_mz + flip * max_up;
		}
		player->rmomx = work_mo->momx - player->cmomx;
		player->rmomy = work_mo->momy - player->cmomy;
		player->speed = R_PointToDist2(0, 0, player->rmomx, player->rmomy);
	}

	interacted = (shadow_hmo.health <= 0
		|| (P_PlayerInPain(player) != was_in_pain)
		|| work_mo->momx != pre_mx || work_mo->momy != pre_my || work_mo->momz != pre_mz
		|| player->instashield != pre_instashield
		|| player->flamestore != pre_flamestore
		|| player->equippeditem != pre_equipped);

	if (shadow_hmo.health <= 0)
		CL_PredPushPendingHide(real_hmo, step_seq, is_mine_sound);

	return interacted;
}

// Netcode: Check if our shadow kart touched an item box, static hazard, or moving projectile,
// running BlanKart's real collision, damage, and bounce rules on safe temporary copies for instant feedback.
static void CL_PredCheckShadowItemImpact(player_t *player, uint32_t step_idx, uint32_t step_seq,
	const mobj_t **ignored_mos, uint32_t *ignored_count, uint32_t ignored_cap,
	mobj_t **out_hit_box)
{
	const mobj_t *pmo;
	mobj_t *smo;
	uint32_t i;

	if (!player || !player->mo)
		return;

	pmo = cl_pred.real_console_mo;
	smo = player->mo;

	// Check nearby intact MT_RANDOMITEM boxes & MT_EGGMANITEM pickups (zero momentum penalty!)
	if (out_hit_box && cl_pred.near_itembox_count > 0 && !player->spectator && !P_PlayerInPain(player))
	{
		dboolean karma_blocked = ((gametypes[gametype]->rules & GTR_BUMPERS) && player->bumper <= 0
			&& (player->karmamode || player->karmadelay));
		dboolean can_random_box = (!karma_blocked && (itembreaker || P_CanPickupItem(player, PICKUPITEM_ITEM)));
		dboolean can_egg_box = (!karma_blocked && !player->smonitortimer && P_CanPickupItem(player, PICKUPITEM_EGGMAN));

		if (can_random_box || can_egg_box)
		{
			for (i = 0; i < cl_pred.near_itembox_count; i++)
			{
				mobj_t *bmo = cl_pred.near_itemboxes[i];
				fixed_t bd;
				if (!bmo || P_MobjWasRemoved(bmo) || bmo->health <= 0)
					continue;
				if (bmo->type == MT_RANDOMITEM)
				{
					if (!can_random_box || bmo->threshold == 68)
						continue;
				}
				else if (bmo->type == MT_EGGMANITEM)
				{
					if (!can_egg_box || (bmo->target == pmo && bmo->threshold > 0))
						continue;
				}
				else
				{
					continue;
				}
				bd = smo->radius + bmo->radius;
				if (abs(smo->x - bmo->x) >= bd || abs(smo->y - bmo->y) >= bd)
					continue;
				if (smo->z > bmo->z + bmo->height || smo->z + smo->height < bmo->z)
					continue;
				*out_hit_box = bmo;
				break;
			}
		}
	}

	if (!cv_cl_movement_extrapitems.value || P_PlayerInPain(player))
		return;

	// 1. Check extrapolated moving items (built-in & custom Lua harmful projectiles) at full-horizon step_idx
	for (i = 0; i < cl_pred.extrap_count; i++)
	{
		const mobj_t *imo = cl_pred.extrap_items[i].mo;
		const mobj_t *sh;
		uint32_t s;
		fixed_t ix, iy, iz, imx, imy, imz;

		if (!imo || P_MobjWasRemoved(imo) || imo->health <= 0)
			continue;
		if (!CL_PredIsHarmfulExtrapItem(imo))
			continue;
		if (imo->target == pmo && imo->threshold > 0)
			continue;
		if (cl_pred.extrap_items[i].step_count == 0)
			continue;
		if (CL_PredIsInIgnoredList(imo, ignored_mos, *ignored_count))
			continue;

		s = (step_idx < cl_pred.extrap_items[i].step_count) ? step_idx : (cl_pred.extrap_items[i].step_count - 1);
		ix = cl_pred.extrap_items[i].step_x[s];
		iy = cl_pred.extrap_items[i].step_y[s];
		iz = cl_pred.extrap_items[i].step_z[s];
		imx = (s > 0) ? (ix - cl_pred.extrap_items[i].step_x[s - 1]) : imo->momx;
		imy = (s > 0) ? (iy - cl_pred.extrap_items[i].step_y[s - 1]) : imo->momy;
		imz = (s > 0) ? (iz - cl_pred.extrap_items[i].step_z[s - 1]) : imo->momz;

		// Check orbiting or trailed shield items first (gaps between circling items still hit the kart)
		if (!player->hyudorotimer && !player->smonitortimer)
		{
			sh = CL_PredFindCirclingShieldClash(pmo, smo, imo, ix, iy, iz, ignored_mos, *ignored_count);
			if (sh != NULL)
			{
				sfxenum_t dsfx = (imo->info && imo->info->deathsound) ? imo->info->deathsound : sfx_s3k7b;
				P_SpawnMobj(ix, iy, iz + (imo->height >> 1), MT_ITEMCLASH);
				cl_pred.shadow_hazard_mo = imo;
				cl_pred.real_hazard_mo = imo;
				S_StartSound(imo, dsfx);
				if (sh->info && sh->info->deathsound)
				{
					cl_pred.shadow_hazard_mo = sh;
					cl_pred.real_hazard_mo = sh;
					S_StartSound(sh, sh->info->deathsound);
				}
				cl_pred.shadow_hazard_mo = NULL;
				cl_pred.real_hazard_mo = NULL;
				CL_PredPushPendingHide(imo, step_seq, false);
				CL_PredPushPendingHide(sh, step_seq, false);
				if (*ignored_count < ignored_cap) ignored_mos[(*ignored_count)++] = imo;
				if (*ignored_count < ignored_cap) ignored_mos[(*ignored_count)++] = sh;
				continue;
			}
		}

		if (!CL_PredCheckHazardOverlap(smo, imo, ix, iy, iz, true))
			continue;

		if (CL_PredRunRealHazardCollision(player, pmo, smo, imo, ix, iy, iz, imx, imy, imz, true, step_seq))
		{
			if (*ignored_count < ignored_cap)
				ignored_mos[(*ignored_count)++] = imo;
			if (P_PlayerInPain(player))
				return;
		}
	}

	// 2. Check nearby static / freshly-dropped hazards (Banana, Mines, EggMine, Sink, stationary Orbinaut/Jawz Dud, custom Lua)
	for (i = 0; i < cl_pred.near_hazard_count; i++)
	{
		const mobj_t *hmo = cl_pred.near_hazards[i];
		const mobj_t *sh;

		if (!hmo || P_MobjWasRemoved(hmo) || hmo->health <= 0)
			continue;
		if (hmo->target == pmo && hmo->threshold > 0)
			continue;
		if (CL_PredIsInIgnoredList(hmo, ignored_mos, *ignored_count))
			continue;

		if (!player->hyudorotimer && !player->smonitortimer)
		{
			sh = CL_PredFindCirclingShieldClash(pmo, smo, hmo, hmo->x, hmo->y, hmo->z, ignored_mos, *ignored_count);
			if (sh != NULL)
			{
				sfxenum_t dsfx = (hmo->info && hmo->info->deathsound) ? hmo->info->deathsound : sfx_s3k7b;
				P_SpawnMobj(hmo->x, hmo->y, hmo->z + (hmo->height >> 1), MT_ITEMCLASH);
				cl_pred.shadow_hazard_mo = hmo;
				cl_pred.real_hazard_mo = hmo;
				S_StartSound(hmo, dsfx);
				if (sh->info && sh->info->deathsound)
				{
					cl_pred.shadow_hazard_mo = sh;
					cl_pred.real_hazard_mo = sh;
					S_StartSound(sh, sh->info->deathsound);
				}
				cl_pred.shadow_hazard_mo = NULL;
				cl_pred.real_hazard_mo = NULL;
				CL_PredPushPendingHide(hmo, step_seq, false);
				CL_PredPushPendingHide(sh, step_seq, false);
				if (*ignored_count < ignored_cap) ignored_mos[(*ignored_count)++] = hmo;
				if (*ignored_count < ignored_cap) ignored_mos[(*ignored_count)++] = sh;
				continue;
			}
		}

		if (!CL_PredCheckHazardOverlap(smo, hmo, hmo->x, hmo->y, hmo->z, false))
			continue;

		if (CL_PredRunRealHazardCollision(player, pmo, smo, hmo, hmo->x, hmo->y, hmo->z,
			hmo->momx, hmo->momy, hmo->momz, false, step_seq))
		{
			if (*ignored_count < ignored_cap)
				ignored_mos[(*ignored_count)++] = hmo;
			if (P_PlayerInPain(player))
				return;
		}
	}
}

#define FIND_MO(arr, count, target) CL_PredFindMoSlot((arr), sizeof((arr)[0]), (count), (target))

static int32_t CL_PredFindMoSlot(const void *arr, size_t elem_size, uint32_t count, const mobj_t *target)
{
	uint32_t i;
	for (i = 0; i < count; i++)
	{
		if (CL_PredElemMobjAt0(arr, elem_size, i) == target)
			return (int32_t)i;
	}
	return -1;
}

dboolean CL_PredShouldExtrapItem(const mobj_t *mobj)
{
	if (!mobj || !cv_cl_movement.value || P_IsPredicting())
		return false;

	if (cv_cl_movement_extrapitems.value
		&& (FIND_MO(cl_pred.extrap_items, cl_pred.extrap_count, mobj) >= 0
			|| FIND_MO(cl_pred.extrap_children, cl_pred.extrap_child_count, mobj) >= 0))
	{
		return true;
	}
	if (cv_cl_movement_extrapitems.value && mobj->health <= 0)
	{
		uint32_t i;
		for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
		{
			if (cl_pred.extrap_dead[i].mo == mobj && leveltime <= cl_pred.extrap_dead[i].expire_tic)
				return true;
		}
	}
	if (cl_pred.locked_trail_count > 0 && CL_PredFindLockedTrail(mobj) >= 0)
		return true;
	if (FIND_MO(cl_pred.launch_items, cl_pred.launch_count, mobj) >= 0)
		return true;
	if (cv_cl_movement_extrapplayers.value && cl_pred.extrap_player_count > 0
		&& (CL_PredFindRivalSlotByMobj(mobj, false) >= 0
			|| FIND_MO(cl_pred.rival_attached, cl_pred.rival_attached_count, mobj) >= 0))
	{
		return true;
	}
	return false;
}

dboolean CL_PredApplyExtrapItemState(const mobj_t *mobj, fixed_t frac, interpmobjstate_t *out)
{
	int32_t slot;

	if (!mobj || !out || !cv_cl_movement.value)
		return false;

	if (cv_cl_movement_extrapitems.value)
	{
		slot = FIND_MO(cl_pred.extrap_items, cl_pred.extrap_count, mobj);
		if (slot >= 0)
		{
			CL_PredEvalVec3(
				cl_pred.extrap_items[slot].old_x, cl_pred.extrap_items[slot].old_y, cl_pred.extrap_items[slot].old_z,
				cl_pred.extrap_items[slot].new_x, cl_pred.extrap_items[slot].new_y, cl_pred.extrap_items[slot].new_z,
				cl_pred.extrap_items[slot].smooth_err_x, cl_pred.extrap_items[slot].smooth_err_y, cl_pred.extrap_items[slot].smooth_err_z,
				frac, &out->x, &out->y, &out->z);
			out->subsector = R_PointInSubsector(out->x, out->y);
			return true;
		}
		slot = FIND_MO(cl_pred.extrap_children, cl_pred.extrap_child_count, mobj);
		if (slot >= 0)
		{
			fixed_t dx, dy, dz;
			if (!CL_PredFindExtrapParentOffset(cl_pred.extrap_children[slot].parent, mobj, frac, &dx, &dy, &dz))
				return false;
			out->x += dx;
			out->y += dy;
			out->z += dz;
			out->subsector = R_PointInSubsector(out->x, out->y);
			return true;
		}
		if (mobj->health <= 0)
		{
			uint32_t i;
			for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
			{
				if (cl_pred.extrap_dead[i].mo == mobj && leveltime <= cl_pred.extrap_dead[i].expire_tic)
				{
					out->x += cl_pred.extrap_dead[i].dx;
					out->y += cl_pred.extrap_dead[i].dy;
					out->z += cl_pred.extrap_dead[i].dz;
					out->subsector = R_PointInSubsector(out->x, out->y);
					return true;
				}
			}
		}
	}

	if (cl_pred.locked_trail_count > 0 && (slot = CL_PredFindLockedTrail(mobj)) >= 0)
	{
		out->x += cl_pred.locked_trails[slot].dx;
		out->y += cl_pred.locked_trails[slot].dy;
		out->z += cl_pred.locked_trails[slot].dz;
		out->subsector = R_PointInSubsector(out->x, out->y);
		return true;
	}

	slot = FIND_MO(cl_pred.launch_items, cl_pred.launch_count, mobj);
	if (slot >= 0)
	{
		fixed_t t_rem = max(((fixed_t)cl_pred.launch_items[slot].tics_left * FRACUNIT) - CLAMP(frac, 0, FRACUNIT), 0);
		fixed_t w = FixedDiv(t_rem, (fixed_t)cl_pred.launch_items[slot].max_tics * FRACUNIT);
		out->x += FixedMul(cl_pred.launch_items[slot].off_x, w);
		out->y += FixedMul(cl_pred.launch_items[slot].off_y, w);
		out->z += FixedMul(cl_pred.launch_items[slot].off_z, w);
		out->subsector = R_PointInSubsector(out->x, out->y);
		return true;
	}

	if (cv_cl_movement_extrapplayers.value && cl_pred.extrap_player_count > 0)
	{
		slot = CL_PredFindRivalSlotByMobj(mobj, false);
		if (slot >= 0)
		{
			const cl_pred_pose_t *a = cl_pred.extrap_players[slot].pose_old.valid
				? &cl_pred.extrap_players[slot].pose_old : &cl_pred.extrap_players[slot].pose_new;
			const cl_pred_pose_t *b = &cl_pred.extrap_players[slot].pose_new;
			dboolean at_end = (frac >= FRACUNIT);
			fixed_t f = at_end ? FRACUNIT : max(frac, 0);
			CL_PredEvalVec3(a->x, a->y, a->z, b->x, b->y, b->z,
				cl_pred.extrap_players[slot].smooth_err_x,
				cl_pred.extrap_players[slot].smooth_err_y,
				cl_pred.extrap_players[slot].smooth_err_z,
				f, &out->x, &out->y, &out->z);
			out->angle = (at_end ? b->drawangle : CL_PredLerpAngle(a->drawangle, b->drawangle, f))
				+ (angle_t)cl_pred.extrap_players[slot].smooth_err_drawangle;
			out->pitch = at_end ? b->pitch : CL_PredLerpAngle(a->pitch, b->pitch, f);
			out->roll = at_end ? b->roll : CL_PredLerpAngle(a->roll, b->roll, f);
			out->slopepitch = at_end ? b->slopepitch : CL_PredLerpAngle(a->slopepitch, b->slopepitch, f);
			out->sloperoll = at_end ? b->sloperoll : CL_PredLerpAngle(a->sloperoll, b->sloperoll, f);
			out->subsector = R_PointInSubsector(out->x, out->y);
			return true;
		}
		slot = FIND_MO(cl_pred.rival_attached, cl_pred.rival_attached_count, mobj);
		if (slot >= 0)
		{
			CL_PredTransformRivalAttachedState(cl_pred.rival_attached[slot].rival_slot, mobj, frac, out);
			return true;
		}
	}

	return false;
}

sector_t *CL_PredGetExtrapItemRenderSector(const mobj_t *mobj)
{
	int32_t slot;

	if ((slot = FIND_MO(cl_pred.extrap_items, cl_pred.extrap_count, mobj)) >= 0)
		return cl_pred.extrap_items[slot].vis_sec;
	if ((slot = FIND_MO(cl_pred.extrap_children, cl_pred.extrap_child_count, mobj)) >= 0)
		return cl_pred.extrap_children[slot].vis_sec;
	if (mobj && mobj->health <= 0)
	{
		uint32_t i;
		for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
		{
			if (cl_pred.extrap_dead[i].mo == mobj && leveltime <= cl_pred.extrap_dead[i].expire_tic)
				return cl_pred.extrap_dead[i].vis_sec;
		}
	}
	if (cl_pred.locked_trail_count > 0 && (slot = CL_PredFindLockedTrail(mobj)) >= 0)
		return cl_pred.locked_trails[slot].vis_sec;
	if ((slot = FIND_MO(cl_pred.launch_items, cl_pred.launch_count, mobj)) >= 0)
		return cl_pred.launch_items[slot].vis_sec;
	if ((slot = CL_PredFindRivalSlotByMobj(mobj, false)) >= 0)
		return cl_pred.extrap_players[slot].vis_sec;
	if ((slot = FIND_MO(cl_pred.rival_attached, cl_pred.rival_attached_count, mobj)) >= 0)
		return cl_pred.rival_attached[slot].vis_sec;

	return (mobj && mobj->subsector) ? mobj->subsector->sector : NULL;
}

#undef FIND_MO

uint32_t CL_PredGetExtrapItemCount(void)
{
	uint32_t dead_active = 0, i;
	for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
	{
		mobj_t *dmo = cl_pred.extrap_dead[i].mo;
		if (dmo && !P_MobjWasRemoved(dmo) && dmo->health <= 0
			&& dmo->thinker.function != (actionf_p1)P_RemoveThinkerDelayed
			&& leveltime <= cl_pred.extrap_dead[i].expire_tic)
		{
			dead_active++;
		}
	}
	return cl_pred.extrap_count + cl_pred.extrap_child_count + cl_pred.locked_trail_count
		+ cl_pred.launch_count + cl_pred.extrap_player_count + cl_pred.rival_attached_count + dead_active;
}

mobj_t *CL_PredGetExtrapItemMobj(uint32_t idx, sector_t **out_sec)
{
	mobj_t *mo = NULL;
	sector_t *sec = NULL;

	if (idx < cl_pred.extrap_count)
	{
		mo = cl_pred.extrap_items[idx].mo;
		sec = cl_pred.extrap_items[idx].vis_sec;
	}
	else if ((idx -= cl_pred.extrap_count) < cl_pred.extrap_child_count)
	{
		mo = cl_pred.extrap_children[idx].mo;
		sec = cl_pred.extrap_children[idx].vis_sec;
	}
	else if ((idx -= cl_pred.extrap_child_count) < cl_pred.locked_trail_count)
	{
		mo = cl_pred.locked_trails[idx].mo;
		sec = cl_pred.locked_trails[idx].vis_sec;
	}
	else if ((idx -= cl_pred.locked_trail_count) < cl_pred.launch_count)
	{
		mo = cl_pred.launch_items[idx].mo;
		sec = cl_pred.launch_items[idx].vis_sec;
	}
	else if ((idx -= cl_pred.launch_count) < cl_pred.extrap_player_count)
	{
		uint32_t i, seen = 0;
		for (i = 0; i < CLPRED_MAX_EXTRAP_PLAYERS; i++)
		{
			if (!cl_pred.extrap_players[i].active)
				continue;
			if (seen++ == idx)
			{
				mo = cl_pred.extrap_players[i].mo;
				sec = cl_pred.extrap_players[i].vis_sec;
				break;
			}
		}
	}
	else if ((idx -= cl_pred.extrap_player_count) < cl_pred.rival_attached_count)
	{
		mo = cl_pred.rival_attached[idx].mo;
		sec = cl_pred.rival_attached[idx].vis_sec;
	}
	else
	{
		uint32_t i, seen = 0;
		idx -= cl_pred.rival_attached_count;
		for (i = 0; i < CLPRED_MAX_EXTRAP_DEAD; i++)
		{
			mobj_t *dmo = cl_pred.extrap_dead[i].mo;
			if (!dmo || P_MobjWasRemoved(dmo) || dmo->health > 0
				|| dmo->thinker.function == (actionf_p1)P_RemoveThinkerDelayed
				|| leveltime > cl_pred.extrap_dead[i].expire_tic)
				continue;
			if (seen++ == idx)
			{
				mo = dmo;
				sec = cl_pred.extrap_dead[i].vis_sec;
				break;
			}
		}
	}

	if (!mo || P_MobjWasRemoved(mo) || !mo->subsector || CL_PredShouldHideMobj(mo))
		return NULL;
	if (out_sec)
		*out_sec = sec;
	return mo;
}

// Netcode: Predicted visual effects are now rendered directly in 3D via ghost_vfx[] in r_things.cpp & hw_things.c
void CL_PredDrawHUDFeedback(void)
{
}

// Netcode: Return the remaining visual smoothing offset so the camera glides together with our predicted kart
void CL_PredGetSmoothViewOffset(uint8_t viewnum, fixed_t *ox, fixed_t *oy, fixed_t *oz, int32_t *oang)
{
	if (viewnum == 0 && cl_pred.shadow_valid && cl_pred.pose_new.valid
		&& CL_PredIsEnabledInLevel() && displayplayers[0] == consoleplayer
		&& !camera[0].freecam && !players[consoleplayer].awayviewtics)
	{
		*ox = cl_pred.cam_smooth_err_x;
		*oy = cl_pred.cam_smooth_err_y;
		*oz = cl_pred.cam_smooth_err_z;
		if (oang)
			*oang = !camera[0].chase ? cl_pred.cam_smooth_err_angle : 0;
	}
	else
	{
		*ox = 0;
		*oy = 0;
		*oz = 0;
		if (oang)
			*oang = 0;
	}
}

// Netcode: Place the first-person camera on our predicted kart so looking/steering feels instant
dboolean CL_PredGetFirstPersonView(uint8_t viewnum, fixed_t *out_x, fixed_t *out_y, fixed_t *out_z, subsector_t **out_subsector)
{
	fixed_t vx, vy, vz;
	const mobj_t *smo;
	const player_t *sp;

	if (viewnum != 0 || !cl_pred.shadow_valid || !cl_pred.pose_new.valid
		|| !CL_PredIsEnabledInLevel() || displayplayers[0] != consoleplayer)
		return false;

	sp = &cl_pred.shadow_player;
	smo = &cl_pred.shadow_mo;

	vx = cl_pred.pose_new.x;
	vy = cl_pred.pose_new.y;
	if (smo->eflags & MFE_VERTICALFLIP)
		vz = cl_pred.pose_new.z + smo->height - sp->viewheight;
	else
		vz = cl_pred.pose_new.z + sp->viewheight;

	*out_x = vx;
	*out_y = vy;
	*out_z = vz;
	if (out_subsector)
		*out_subsector = R_PointInSubsector(vx, vy);
	return true;
}

dboolean CL_PredIsSteppingCamera0(void)
{
	return cl_pred_stepping_cam0;
}

// Netcode: Run the chase camera on our shadow kart temporarily, then restore the real player untouched
static dboolean CL_PredStepChaseCamera(player_t *player, camera_t *thiscam, dboolean resetcalled)
{
	player_t saved_player;
	mobj_t cam_mo;
	dboolean ret;

	if (!player || !thiscam || thiscam != &camera[0]
		|| !cl_pred.shadow_valid || !cl_pred.pose_new.valid
		|| !CL_PredIsEnabled() || player != &players[consoleplayer])
	{
		return P_MoveChaseCamera(player, thiscam, resetcalled);
	}

	// Swap players[consoleplayer] temporarily with the read-only shadow kart so
	// P_IsMachineLocalPlayer(player) and (player - players) stay exact inside
	// P_MoveChaseCamera, then restore the authoritative player bit-for-bit.
	saved_player = players[consoleplayer];
	players[consoleplayer] = cl_pred.shadow_player;
	cam_mo = cl_pred.shadow_mo;
	// Smooth chase camera focus heading across bump/wall-scrape reconciliations
	cam_mo.angle = cl_pred.shadow_mo.angle + (angle_t)cl_pred.cam_smooth_err_angle;
	cam_mo.player = &players[consoleplayer];
	players[consoleplayer].mo = &cam_mo;

	cl_pred_stepping_cam0 = true;
	ret = P_MoveChaseCamera(&players[consoleplayer], thiscam, resetcalled);
	cl_pred_stepping_cam0 = false;

	players[consoleplayer] = saved_player;
	return ret;
}

// Netcode: Draw the optional prediction debug overlay (enabled with cl_movement_debug 1 or 2)
void CL_PredDrawDebugHUD(void)
{
	fixed_t err_xy;
	int32_t deg;
	char line1[128];
	char line2[128];

	if (cv_cl_movement_debug.value <= 0 || gamestate != GS_LEVEL || !client || !netgame || demo.playback)
		return;

	err_xy = R_PointToDist2(cl_pred.smooth_err_x, cl_pred.smooth_err_y, 0, 0);
	deg = (int32_t)(((uint64_t)cl_pred.last_delta_angle * 360ULL) >> 32);

	snprintf(line1, sizeof(line1), "PRED %s  tics:%u/%d  q:%u  rec:%u  snap:%u",
		(cv_cl_movement.value && cl_pred.shadow_valid) ? "ON" : "OFF",
		cl_pred.predicted_tics,
		cv_cl_movement_maxtics.value,
		cl_pred.queue_len,
		cl_pred.smooth_reconciles,
		cl_pred.smooth_snaps);

	snprintf(line2, sizeof(line2), "dXY:%d  dZ:%d  dAng:%d  errXY:%d  maxRec:%d",
		cl_pred.last_delta_xy >> FRACBITS,
		cl_pred.last_delta_z >> FRACBITS,
		deg,
		err_xy >> FRACBITS,
		cl_pred.max_reconcile_xy >> FRACBITS);

	V_DrawThinString(4, 4, V_SNAPTOTOP|V_SNAPTOLEFT|V_ALLOWLOWERCASE, line1);
	V_DrawThinString(4, 14, V_SNAPTOTOP|V_SNAPTOLEFT|V_ALLOWLOWERCASE, line2);

	if (cv_cl_movement_debug.value >= 2)
	{
		char line3[128];
		snprintf(line3, sizeof(line3), "seq:%u/%u  ex:%u  miss:%u  ovf:%u  und:%u  att:%u",
			cl_pred.last_sent_seq,
			cl_pred.confirmed_seq,
			cl_pred.exact_ack_ticks,
			cl_pred.missing_ack_ticks,
			cl_pred.queue_overflows,
			cl_pred.server_underrun_flags,
			cl_pred.attached_count);
		V_DrawThinString(4, 24, V_SNAPTOTOP|V_SNAPTOLEFT|V_ALLOWLOWERCASE, line3);
	}
}

// =========================================================================
// Netcode: "cl_movement_status" console command & CVar registration
// =========================================================================

// Netcode: Console command "cl_movement_status": prints live prediction, queue, and smoothing stats
static void Command_CLMovementStatus_f(void)
{
	if (server)
	{
		int32_t n;
		int32_t active = 0;
		CONS_Printf("[SV_PRED] Server prediction status:\n");
		for (n = 1; n < MAXNETNODES; n++)
		{
			if (!nodeingame[n])
				continue;
			if (sv_pred[n].enabled)
			{
				CONS_Printf("  node %d: native (used=%d, exec_seq=%u, recv_seq=%u, qlen=%u, pkts=%u, queued=%u, recov=%u, under=%u, trim=%u)\n",
					n, sv_pred[n].used_pred_cmd ? 1 : 0,
					sv_pred[n].last_exec_seq, sv_pred[n].last_recv_seq,
					sv_pred[n].queue_len, sv_pred[n].packets_recv,
					sv_pred[n].cmds_queued, sv_pred[n].cmds_recovered,
					sv_pred[n].underruns, sv_pred[n].trimmed);
				active++;
			}
			else
			{
				CONS_Printf("  node %d: splitscreen/inactive\n", n);
			}
		}
		if (!active)
			CONS_Printf("  (no native prediction clients connected)\n");
	}
	else if (client)
	{
		fixed_t err_xy = R_PointToDist2(cl_pred.smooth_err_x, cl_pred.smooth_err_y, 0, 0);
		CONS_Printf("[CL_PRED] enabled=%d maxtics=%d repeat=%d newcol=%d newcol_hard=%d extrapitems=%d extrapplayers=%d\n",
			cv_cl_movement.value, cv_cl_movement_maxtics.value, cv_cl_netrepeatinput.value,
			cv_cl_newcollision.value, cv_cl_newcollision_hardness.value,
			cv_cl_movement_extrapitems.value, cv_cl_movement_extrapplayers.value);
		CONS_Printf("[CL_PRED] seq: sent=%u conf=%u qlen=%u maxq=%u exact_acks=%u missing_acks=%u ack_pkts=%u ovf=%u sv_underrun=%u\n",
			cl_pred.last_sent_seq, cl_pred.confirmed_seq,
			cl_pred.queue_len, cl_pred.max_in_flight,
			cl_pred.exact_ack_ticks, cl_pred.missing_ack_ticks,
			cl_pred.ack_packets_recv, cl_pred.queue_overflows, cl_pred.server_underrun_flags);
		CONS_Printf("[CL_PRED] shadow: valid=%d pred_tics=%u dxy=%d dz=%d dang=%u replays=%u rng_viol=%u state_viol=%u att=%u exi=%u exp=%u\n",
			cl_pred.shadow_valid ? 1 : 0, cl_pred.predicted_tics,
			cl_pred.last_delta_xy >> FRACBITS, cl_pred.last_delta_z >> FRACBITS,
			(uint32_t)(((uint64_t)cl_pred.last_delta_angle * 360ULL) >> 32),
			cl_pred.shadow_replays, cl_pred.rng_violations, cl_pred.state_violations, cl_pred.attached_count, cl_pred.extrap_count, cl_pred.extrap_player_count);
		CONS_Printf("[CL_PRED] smooth: on=%d rate=%d rec=%u snap=%u errxy=%d maxrec=%d\n",
			cv_cl_movement_smooth.value, cv_cl_movement_smoothrate.value,
			cl_pred.smooth_reconciles, cl_pred.smooth_snaps,
			err_xy >> FRACBITS, cl_pred.max_reconcile_xy >> FRACBITS);
	}
	else
	{
		CONS_Printf("[CL_PRED] offline (cl_movement=%d maxtics=%d repeat=%d)\n",
			cv_cl_movement.value, cv_cl_movement_maxtics.value, cv_cl_netrepeatinput.value);
	}
}

// Netcode: Auto-bump legacy saved cl_movement_maxtics defaults (12 or 16) up to 20 after config load
void CL_PredUpgradeLegacyConfig(void)
{
	if (cv_cl_movement_maxtics.value == 12 || cv_cl_movement_maxtics.value == 16)
		CV_StealthSetValue(&cv_cl_movement_maxtics, 20);
}

// Netcode: Register all prediction console settings and commands at startup
void CL_PredRegisterVars(void)
{
	CV_RegisterVar(&cv_cl_movement);
	CV_RegisterVar(&cv_cl_movement_maxtics);
	CV_RegisterVar(&cv_cl_movement_smooth);
	CV_RegisterVar(&cv_cl_movement_smoothrate);
	CV_RegisterVar(&cv_cl_netrepeatinput);
	CV_RegisterVar(&cv_cl_movement_debug);
	CV_RegisterVar(&cv_cl_movement_selftest);
	CV_RegisterVar(&cv_cl_newcollision);
	CV_RegisterVar(&cv_cl_newcollision_hardness);
	CV_RegisterVar(&cv_cl_movement_extrapitems);
	CV_RegisterVar(&cv_cl_movement_extrapplayers);
	COM_AddCommand("cl_movement_status", Command_CLMovementStatus_f);
	I_Assert((const void *)&cl_pred.vis_owners[0].mo == (const void *)&cl_pred.vis_owners[0]);
	I_Assert((const void *)&cl_pred.locked_trails[0].mo == (const void *)&cl_pred.locked_trails[0]);
	I_Assert((const void *)&cl_pred.extrap_items[0].mo == (const void *)&cl_pred.extrap_items[0]);
	I_Assert((const void *)&cl_pred.extrap_children[0].mo == (const void *)&cl_pred.extrap_children[0]);
	I_Assert((const void *)&cl_pred.launch_items[0].mo == (const void *)&cl_pred.launch_items[0]);
	I_Assert((const void *)&cl_pred.rival_attached[0].mo == (const void *)&cl_pred.rival_attached[0]);
	CL_PredResetSession();
	SV_PredResetAll();
}
