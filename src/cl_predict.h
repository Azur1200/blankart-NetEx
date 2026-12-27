// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  cl_predict.h
/// \brief Client-side kart prediction, input numbering, and packet-loss recovery.
//
// Netcode overview — how prediction works:
//   In regular BlanKart, your kart waits for the server to confirm your button
//   presses before moving, so high ping feels sluggish (input delay).
//   This header exposes the prediction system to the rest of the engine:
//     1. Your client numbers every button input and attaches recent backup copies
//        so dropped packets do not stall your kart.
//     2. While waiting for the server, your game runs a safe local copy of your
//        kart ("shadow kart") using BlanKart's real movement, collision, damage,
//        and bounce rules so steering, drifting, boosting, item hits, camera,
//        HUD, and sounds react immediately (zero-ping feel).
//     3. When the server confirms an older game tick, we compare it to our local
//        copy and smoothly blend away any small difference instead of snapping.
//     4. Nearby moving items and rival racers are pushed forward visually using
//        a steady pacing clock, with instant previews for forward throws, smooth
//        rear easing for backward shots, and hit-stop checks on rival karts.

#ifndef __CL_PREDICT__
#define __CL_PREDICT__

#include "doomdef.h"
#include "command.h"
#include "d_ticcmd.h"
#include "d_clisrv.h"

#ifdef __cplusplus
extern "C" {
#endif

// Netcode: Max number of unconfirmed local inputs we keep in memory while waiting on the server
#define CLPRED_QUEUE_CAP 48

// Netcode: Fast global flag that is true ONLY while the shadow kart is simulating ahead of the server.
// Gameplay code checks P_IsPredicting() to avoid permanently modifying the real map/world/sounds.
extern dboolean cl_pred_active_flag;

static inline dboolean P_IsPredicting(void)
{
	return cl_pred_active_flag;
}

dboolean CL_PredIsRecordingVisuals(void);
#define P_ShouldRunVisuals() (!P_IsPredicting() || CL_PredIsRecordingVisuals())

// Netcode: One locally pressed input waiting for the server to confirm it
typedef struct cl_pred_cmd_s
{
	uint32_t seq;
	tic_t client_leveltime;
	ticcmd_t cmd;
} cl_pred_cmd_t;

// Netcode: Console settings (CVars) to turn prediction, smoothing, collision, and debug views on/off
extern consvar_t cv_cl_movement;
extern consvar_t cv_cl_movement_maxtics;
extern consvar_t cv_cl_movement_smooth;
extern consvar_t cv_cl_movement_smoothrate;
extern consvar_t cv_cl_netrepeatinput;
extern consvar_t cv_cl_movement_debug;
extern consvar_t cv_cl_movement_selftest;
extern consvar_t cv_cl_newcollision;
extern consvar_t cv_cl_newcollision_hardness;
extern consvar_t cv_cl_movement_extrapitems;
extern consvar_t cv_cl_movement_extrapplayers;

// Netcode: Register all prediction console variables and status commands at startup
void CL_PredRegisterVars(void);
void CL_PredUpgradeLegacyConfig(void);

// Netcode: Shared input compression
// Shrinks repeated button inputs on the wire by only sending fields that changed
uint8_t *CL_EncodeTiccmdDelta(const ticcmd_t *cmd, const ticcmd_t *base, uint8_t *out, const uint8_t *end);
dboolean CL_DecodeTiccmdDelta(ticcmd_t *out_cmd, const ticcmd_t *base, const uint8_t **in, const uint8_t *end);

// Netcode: Server-side input queue and confirmation helpers
// Stores incoming numbered inputs per player, recovers dropped packets, and tells each client which input ran
void SV_PredResetAll(void);
void SV_PredResetNode(int32_t node);
void SV_PredFlushAllQueues(void);
dboolean SV_PredNodeUsesPredCmd(int32_t node);
void SV_PredOnVanillaCmd(int8_t node);
void SV_PredReceiveCmds(int8_t node, uint32_t seq, uint8_t count, const ticcmd_t *cmds);
void SV_PredPopPlayerCmd(int32_t node, tic_t tic, ticcmd_t *out_cmd);
uint8_t SV_PredGetAckFlags(int32_t node);
uint32_t SV_PredGetAckSeqForTic(int32_t node, tic_t tic);

// Netcode: Client-side input tracking & server confirmation helpers
// Records local button presses, bundles recent backups, and matches them against server confirmations
void CL_PredResetSession(void);
void CL_PredResetState(void);
void CL_PredRecordInlineAckTic(tic_t tic, uint32_t seq);
void CL_PredRecordInlineAckFlags(uint8_t flags);
void CL_PredOnSplitscreenFallback(void);
uint32_t CL_PredRecordOutgoingCmd(const ticcmd_t *cmd);
dboolean CL_PredUseEnhancedCmd(void);
uint8_t CL_PredGetTxHistory(uint32_t *out_head_seq, ticcmd_t *out_cmds, uint8_t max_cmds);
void CL_PredBeginConfirmedTic(tic_t executed_tic);
void CL_PredOnConfirmedTic(tic_t executed_tic, const ticcmd_t *confirmed_cmd);
void CL_PredOnLocalTic(tic_t realtics);
uint32_t CL_PredCopyPendingCmds(cl_pred_cmd_t *out_cmds, uint32_t max_cmds);
void CL_PredSetRollbackTail(uint32_t prefix_tics, dboolean rb_active);

// Netcode: Read-only shadow kart physics replay
// Simulates our kart ahead using unconfirmed local inputs without altering the real game world
void CL_PredSelfTestOnTic(tic_t executed_tic, const ticcmd_t *raw_cmd);

// Netcode: Engine hooks that run one safe, read-only physics step for a predicted kart
struct sector_t;
struct subsector_t;
struct line_t;
struct interpmobjstate_t;
struct camera_t;
void P_PredPushMapState(void);
void P_PredPopMapState(void);
int32_t P_PredCollectTouchingSectors(mobj_t *thing, struct sector_t **out_sectors, int32_t max_sectors);
void P_PredInitTouchingSectorsFromMobj(const mobj_t *base_mo);
void P_PredInitTouchingSectorsFromList(struct sector_t *const *secs, int32_t count);
void P_PredUpdateTouchingSectors(mobj_t *thing);
int32_t P_PredGetTouchingSectors(struct sector_t **out_sectors, int32_t max_sectors);
void P_PredPlayerThink(player_t *player);
void P_PredApplySurfaceThinkers(mobj_t *thing);
void P_PredPlayerMobjThink(mobj_t *mobj);
void P_PredCheckDashPanels(player_t *player);
void P_PredCheckSneakerPanelsAtPos(mobj_t *thing);
void P_PredClearCrossedFinishLines(void);
void P_PredRecordCrossedFinishLine(const struct line_t *ld);
void P_PredCheckFinishLine(player_t *player, fixed_t prev_x, fixed_t prev_y);

// Netcode: Sandboxed map-object collision bridge used by P_CheckPosition during shadow kart replay
dboolean CL_PredIsLocalShadowMobj(const mobj_t *mo);
dboolean CL_PredIsMapHazardIgnored(const mobj_t *mo);
dboolean CL_PredIsTrackedExtrapItem(const mobj_t *mo);
void CL_PredOnMapThingRemoved(const mobj_t *real_thing, dboolean is_mine_sound);
void CL_PredSetShadowHazardMap(const mobj_t *shadow_mo, const mobj_t *real_mo);

// Netcode: Soft kart-to-kart push collision (cl_newcollision)
// Replaces harsh online bump-teleports with a gentler side-by-side push that works smoothly with prediction
void K_ResetNewKartCollisionLuaBlock(void);
void K_MarkNewKartCollisionLuaBlocked(const player_t *p1, const player_t *p2);
void K_RunNewKartCollision(void);
void K_PredApplyNewKartCollision(player_t *player, uint32_t pred_step);
dboolean CL_PredNoteShadowKartOverlap(int32_t rival_idx);
dboolean CL_PredGetRivalStepPos(int32_t rival_idx, uint32_t pred_step, fixed_t *out_x, fixed_t *out_y, fixed_t *out_z);

// Netcode: Visual rendering, smoothing, camera & HUD helpers
// Draws our kart, camera, steering feel, and HUD using the smooth predicted position instead of the delayed server one
const player_t *CL_PredGetTurnPlayer(void);
const player_t *CL_PredGetHudPlayer(const player_t *stplyr);
tic_t CL_PredGetHudLeveltime(const player_t *stplyr);
dboolean CL_PredIsDrivingCamera0(void);
dboolean CL_PredIsSteppingCamera0(void);
dboolean CL_PredIsSmoothingActive(void);
dboolean CL_PredIsServerTicStalled(void);

// Netcode: Snapshot native vs. Lua-modified kart visuals and boost tweaks on each confirmed tic
// so client prediction preserves mod animations, colors, tilts, and boost feel with 100% BLua compatibility
void CL_PredCapturePreNativePlayer(player_t *player);
void CL_PredCapturePostNativePlayer(player_t *player);
void CL_PredCapturePostLuaPlayerThink(player_t *player);
void CL_PredCapturePostFullbrightPlayer(player_t *player);
void CL_PredFinalizeLuaDeltas(void);

void CL_PredUpdateVisualSmoothing(fixed_t deltatics_fixed);
dboolean CL_PredShouldRenderMobj(const mobj_t *mobj);
void CL_PredInterpolateMobjState(fixed_t frac, struct interpmobjstate_t *out);
dboolean CL_PredGetInterpolatedMobjPos(const mobj_t *mobj, fixed_t frac, fixed_t *out_x, fixed_t *out_y, fixed_t *out_z);
void CL_PredGetRenderOffsets(const mobj_t *mobj, fixed_t *sprxoff, fixed_t *spryoff, fixed_t *sprzoff, fixed_t *crash_zoffset);
void CL_PredGetRenderSprite(const mobj_t *mobj, spritenum_t *out_sprite, uint8_t *out_sprite2, uint32_t *out_frame);
void CL_PredGetRenderColor(const mobj_t *mobj, uint16_t *out_color, dboolean *out_colorized);
angle_t CL_PredGetRenderRollAngle(const mobj_t *mobj);
uint32_t CL_PredGetRenderFlags2(const mobj_t *mobj);
void CL_PredGetRenderRollingOffsets(const mobj_t *mobj, int16_t *out_rx, int16_t *out_ry);
dboolean CL_PredGetRenderFullBright(const mobj_t *mobj, dboolean *out_fullbright);
struct sector_t *CL_PredGetRenderSector(void);
void CL_PredGetSmoothViewOffset(uint8_t viewnum, fixed_t *ox, fixed_t *oy, fixed_t *oz, int32_t *oang);
dboolean CL_PredGetFirstPersonView(uint8_t viewnum, fixed_t *out_x, fixed_t *out_y, fixed_t *out_z, struct subsector_t **out_subsector);

// Netcode: Keeps drift sparks, tire dust, boost flames, and held/orbiting items glued to predicted karts
void CL_PredNoteVisualOwner(mobj_t *vfx_mo, const mobj_t *owner_mo, dboolean spawn_lock);
const mobj_t *CL_PredGetVisualOwner(const mobj_t *vfx_mo);
void CL_PredSetVisualSpawnScope(const mobj_t *owner_mo);
const mobj_t *CL_PredGetVisualSpawnScope(void);
void CL_PredNoteExtrapChildBurst(mobj_t *vfx_mo, const mobj_t *extrap_parent);
void CL_PredOnMobjRemoved(const mobj_t *mo);
dboolean CL_PredShouldAttachMobj(const mobj_t *mobj);
void CL_PredTransformAttachedState(const mobj_t *mobj, fixed_t frac, struct interpmobjstate_t *out);
void CL_PredPrepareAttachedFrame(void);
struct sector_t *CL_PredGetAttachedRenderSector(const mobj_t *mobj);
uint32_t CL_PredGetAttachedCount(void);
mobj_t *CL_PredGetAttachedMobj(uint32_t idx, struct sector_t **out_sec);

// Netcode: Visually moves nearby thrown items and rival racers forward to match our predicted kart's timeline
dboolean CL_PredShouldExtrapItem(const mobj_t *mobj);
dboolean CL_PredApplyExtrapItemState(const mobj_t *mobj, fixed_t frac, struct interpmobjstate_t *out);
struct sector_t *CL_PredGetExtrapItemRenderSector(const mobj_t *mobj);
uint32_t CL_PredGetExtrapItemCount(void);
mobj_t *CL_PredGetExtrapItemMobj(uint32_t idx, struct sector_t **out_sec);

// Netcode: Client-only 3D visual-effect pool:
// Any cosmetic spark, flash, or smoke spawned during local prediction is placed in a separate
// client-only pool (never touching real world objects, Lua, or random seeds) and hides the late server copy.
mobj_t *CL_PredAllocScratchMobj(mobjtype_t type);
void CL_PredDiscardScratchMobj(mobj_t *mobj);
uint32_t CL_PredGetGhostVfxCount(void);
mobj_t *CL_PredGetGhostVfxMobj(uint32_t idx);
dboolean CL_PredIsGhostVfxMobj(const mobj_t *mobj);

// Netcode: Central sound filter:
// Catches sounds started or stopped during local prediction, plays each sound once right away,
// and mutes the late duplicate when the server confirms the same moment.
void CL_PredOnShadowSound(const void *origin_p, sfxenum_t sfx_id, int32_t volume);
void CL_PredOnShadowStopSound(void *origin_p, sfxenum_t sfx_id);
dboolean CL_PredShouldSuppressSound(const void *origin_p, sfxenum_t sfx_id);
dboolean CL_PredShouldSuppressStopSound(const void *origin_p, sfxenum_t sfx_id);
const void *CL_PredMapSoundOrigin(const void *origin_p, sfxenum_t sfx_id, dboolean *out_pending);

// Netcode: Hide delayed server duplicates of predicted effects, broken item boxes, and hit hazards,
// and mute duplicate sounds when the server confirms a lap line, item box, item hit, or mine blast.
dboolean CL_PredShouldHideMobj(const mobj_t *mobj);
dboolean CL_PredConsumeSuppressedLapSound(const player_t *player, uint8_t new_laps);
dboolean CL_PredConsumeSuppressedItemHitSound(const mobj_t *mo);
dboolean CL_PredConsumeSuppressedMineExplosionSound(const mobj_t *mo);
dboolean CL_PredConsumeSuppressedItemBoxSound(const mobj_t *mo);

// Netcode: Draws instant predicted feedback and the optional debug overlay
void CL_PredDrawHUDFeedback(void);
void CL_PredDrawDebugHUD(void);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // __CL_PREDICT__
