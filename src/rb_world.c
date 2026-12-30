// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_world.c
/// \brief Step 3: Contiguous PU_LEVEL/PU_LEVSPEC gameplay heap arena and
///        full-world snapshot/restore (C/C++ globals, PoolAllocators,
///        thinkers, PRNG, players, C++ containers, ACSVM, and BLua arena).

#include "rb_rollback.h"
#include "rb_arena.h"

#include "acs/interface.h"
#include "cvector.h"
#include "d_player.h"
#include "d_think.h"
#include "doomstat.h"
#include "g_game.h"
#include "i_system.h"
#include "info.h"
#include "k_battle.h"
#include "k_boss.h"
#include "k_bot.h"
#include "k_cluster.hpp"
#include "k_items.h"
#include "k_kart.h"
#include "k_pwrlv.h"
#include "k_specialstage.h"
#include "m_random.h"
#include "p_local.h"
#include "p_mobj.h"
#include "p_polyobj.h"
#include "p_saveg.h"
#include "p_slopes.h"
#include "p_spec.h"
#include "p_tick.h"
#include "r_data.h"
#include "r_fps.h"
#include "r_main.h"
#include "r_sky.h"
#include "r_state.h"
#include "taglist.h"
#include "z_zone.h"

#include <stdlib.h>
#include <string.h>

#define RB_LEVEL_ARENA_RESERVE_BYTES    (256u * 1024u * 1024u)
#define RB_LEVEL_ARENA_INIT_BYTES       (16u * 1024u * 1024u)
#define RB_LEVEL_ARENA_MAX_UNDO_BYTES   (64u * 1024u * 1024u)
#define RB_HOT_ARENA_RESERVE_BYTES      (128u * 1024u * 1024u)
#define RB_HOT_ARENA_INIT_BYTES         (8u * 1024u * 1024u)
#define RB_HOT_ARENA_MAX_UNDO_BYTES     (32u * 1024u * 1024u)
#define RB_ACS_SNAP_BUF_BYTES           (512u * 1024u)

static rb_arena_t *g_level_arena = NULL;
static dboolean g_level_arena_init_attempted = false;
static rb_arena_t *g_hot_arena = NULL;
static dboolean g_hot_arena_init_attempted = false;

static uint32_t RB_WorldPreciseToUs(precise_t ticks)
{
	uint64_t freq = I_GetPrecisePrecision();
	if (freq == 0)
		return 0;
	return (uint32_t)(((uint64_t)ticks * 1000000ULL) / freq);
}

static void RB_EnsureLevelArena(void)
{
	if (g_level_arena || g_level_arena_init_attempted)
		return;
	g_level_arena_init_attempted = true;
	g_level_arena = RB_ArenaCreate("pu_level_map",
		RB_LEVEL_ARENA_RESERVE_BYTES,
		RB_LEVEL_ARENA_INIT_BYTES,
		RB_LEVEL_ARENA_MAX_UNDO_BYTES);
	if (!g_level_arena)
		CONS_Alert(CONS_WARNING, "RB_EnsureLevelArena: map arena creation failed; falling back to libc heap.\n");
}

static void RB_EnsureHotArena(void)
{
	if (g_hot_arena || g_hot_arena_init_attempted)
		return;
	g_hot_arena_init_attempted = true;
	g_hot_arena = RB_ArenaCreate("pu_level_hot",
		RB_HOT_ARENA_RESERVE_BYTES,
		RB_HOT_ARENA_INIT_BYTES,
		RB_HOT_ARENA_MAX_UNDO_BYTES);
	if (!g_hot_arena)
		CONS_Alert(CONS_WARNING, "RB_EnsureHotArena: hot arena creation failed; falling back to libc heap.\n");
}

dboolean RB_LevelArenaEnabled(void)
{
	if (!g_level_arena && !g_level_arena_init_attempted)
		RB_EnsureLevelArena();
	return (g_level_arena != NULL);
}

void *RB_LevelArenaAlloc(size_t size)
{
	if (!g_level_arena)
		RB_EnsureLevelArena();
	if (!g_level_arena)
		return NULL;
	return RB_ArenaAlloc(g_level_arena, size);
}

void RB_LevelArenaFree(void *ptr)
{
	if (!g_level_arena || !ptr)
		return;
	RB_ArenaFree(g_level_arena, ptr);
}

dboolean RB_LevelArenaOwnsPtr(const void *ptr)
{
	return RB_ArenaOwnsPtr(g_level_arena, ptr);
}

dboolean RB_HotArenaEnabled(void)
{
	if (!g_hot_arena && !g_hot_arena_init_attempted)
		RB_EnsureHotArena();
	return (g_hot_arena != NULL);
}

void *RB_HotArenaAlloc(size_t size)
{
	if (!g_hot_arena)
		RB_EnsureHotArena();
	if (!g_hot_arena)
		return NULL;
	return RB_ArenaAlloc(g_hot_arena, size);
}

void RB_HotArenaFree(void *ptr)
{
	if (!g_hot_arena || !ptr)
		return;
	RB_ArenaFree(g_hot_arena, ptr);
}

dboolean RB_HotArenaOwnsPtr(const void *ptr)
{
	return RB_ArenaOwnsPtr(g_hot_arena, ptr);
}

uint64_t RB_LevelArenaHashBytes(size_t *out_hashed_bytes)
{
	size_t map_b = 0, hot_b = 0;
	uint64_t hm = RB_ArenaHashBytes(g_level_arena, &map_b);
	uint64_t hh = RB_ArenaHashBytes(g_hot_arena, &hot_b);
	uint64_t h = 14695981039346656037ULL;
	uint8_t mix[16];
	size_t i;

	memcpy(mix, &hm, 8);
	memcpy(mix + 8, &hh, 8);
	for (i = 0; i < sizeof(mix); i++)
	{
		h ^= (uint64_t)mix[i];
		h *= 1099511628211ULL;
	}
	if (out_hashed_bytes)
		*out_hashed_bytes = map_b + hot_b;
	return h;
}

void RB_LevelGetArenaStats(rb_arena_stats_t *out)
{
	RB_ArenaGetStats(g_level_arena, out);
}

void RB_HotGetArenaStats(rb_arena_stats_t *out)
{
	RB_ArenaGetStats(g_hot_arena, out);
}

void RB_WorldGetProfFaults(uint32_t *map_faults, uint32_t *hot_faults, uint32_t *lua_faults)
{
	if (map_faults) *map_faults = RB_ArenaGetPageFaultsFast(g_level_arena);
	if (hot_faults) *hot_faults = RB_ArenaGetPageFaultsFast(g_hot_arena);
	if (lua_faults) RB_LuaGetProfCounters(NULL, NULL, NULL, lua_faults);
}

// =========================================================================
// Full-World Snapshot Storage (Single-Restore-Point Model)
// =========================================================================

typedef struct rb_world_snapshot_s
{
	dboolean active;
	rb_arena_mode_t mode;

	// Zone & level PoolAllocator headers
	rb_zone_level_state_t zone_state;

	// Thinker lists, timers, & pointers into PU_LEVEL
	thinker_t thlist_snap[NUM_THINKERLISTS];
	dboolean thinkersCompleted_snap;
	uint32_t thinker_era_snap;
	tic_t leveltime_snap;
	tic_t timeinmap_snap;
	tic_t marathontime_snap;

	actioncache_t actioncache_snap;
	mobj_t *overlaycap_snap;
	mobj_t *kitemcap_snap;
	mobj_t *misccap_snap;
	mobj_t *waypointcap_snap;
	mobj_t *boss3cap_snap;
	mobj_t *skyboxmo_snap[2];
	mobj_t *skyboxviewpnts_snap[16];
	mobj_t *skyboxcenterpnts_snap[16];

	void *freeblocks_snap;
	void *freeiters_snap;
	// Note: validcount is stored in PU_LEVEL_RENDER side arrays and advances monotonically (never rewound).

	tm_t g_tm_snap;
	msecnode_t *sector_list_snap;
	mprecipsecnode_t *precipsector_list_snap;
	int32_t var1_snap;
	int32_t var2_snap;
	state_t *astate_snap;

	void *lvl_interps_snap;
	size_t lvl_interps_len_snap;
	size_t lvl_interps_cap_snap;
	void *mo_interps_snap;
	size_t mo_interps_len_snap;
	size_t mo_interps_cap_snap;

	pslope_t *slopelist_snap;
	uint16_t slopecount_snap;
	extracolormap_t *extra_colormaps_snap;

	mapthing_t *itemrespawnque_snap[ITEMQUESIZE];
	tic_t itemrespawntime_snap[ITEMQUESIZE];
	size_t iquehead_snap;
	size_t iquetail_snap;

	mobj_t *tubewaypoints_snap[NUMTUBEWAYPOINTSEQUENCES][TUBEWAYPOINTSEQUENCESIZE];
	uint16_t numtubewaypoints_snap[NUMTUBEWAYPOINTSEQUENCES];

	// PRNG (both synced gameplay classes and unsynced M_Random)
	uint32_t rng_seed_snap[PRNUMCLASS];
	uint32_t rng_init_snap[PRNUMCLASS];
	uint64_t ext_rng_snap;

	// Players, bots, & ranking
	player_t players_snap[MAXPLAYERS];
	dboolean playeringame_snap[MAXPLAYERS];
	botdata_t botdata_snap[MAXPLAYERS];
	uint32_t newcol_overlap_snap[MAXPLAYERS];
	uint32_t newcol_lua_blocked_snap[MAXPLAYERS];
	int32_t players_racing_snap;
	fixed_t positionfactor_snap;
	uint16_t ranksort_positions_snap[MAXPLAYERS];

	// Dynamic rankscore_tracker cvector snapshots
	size_t rankscore_len[MAXPLAYERS];
	int32_t *rankscore_buf[MAXPLAYERS];
	size_t rankscore_cap[MAXPLAYERS];

	// Dynamic legacygradelap array snapshot
	uint32_t legacygradelap_size_snap;
	int16_t *legacygradelap_buf;
	size_t legacygradelap_cap;

	// Kart, Race, Battle, Boss, SpecialStage, Cluster, Items, Misc globals
	tic_t antibumptime_snap;
	tic_t racecountdown_snap;
	tic_t exitcountdown_snap;
	tic_t mapreset_snap;
	tic_t wantedcalcdelay_snap;
	int32_t mostwanted_snap;
	int32_t battlewanted_snap[4];
	tic_t bombflashtimer_snap;
	uint8_t quake_snap[sizeof(quake)];

	int32_t nummapboxes_snap;
	int32_t numgotboxes_snap;
	uint8_t numtargets_snap;
	dboolean itembreaker_snap;
	uint8_t lastLowestLap_snap;
	int8_t spbplace_snap;
	dboolean thwompsactive_snap;
	dboolean startedInFreePlay_snap;
	tic_t leaderfinishtime_snap;
	tic_t autopartime_snap;
	int32_t comebackscorecap_snap;
	uint8_t spectateGriefed_snap;
	exitcondition_t g_exit_snap;
	dboolean stagefailed_snap;
	dboolean stoppedclock_snap;
	uint32_t bluescore_snap;
	uint32_t redscore_snap;
	uint32_t token_snap;
	uint16_t emeralds_snap;
	fixed_t gravity_snap;
	fixed_t mapobjectscale_snap;
	int32_t modulothing_snap;
	gameaction_t gameaction_snap;

	dboolean kartitems_alt_snap[MAXKARTITEMS];
	tic_t kartresults_cd_snap[MAXKARTRESULTS];

	dboolean clusterplayer_snap[MAXPLAYERS];
	uint32_t clusterid_snap;
	clustermode_e clustermode_snap;
	tic_t clusterjustchanged_snap;
	vector3_t clusterpoint_snap;
	vector3_t clusterdtf_snap;
	player_t *closesttocluster_snap;
	int32_t num_player_clusters_snap;
	clusterdata_t *player_clusters_buf;
	size_t player_clusters_cap;

	uint8_t bossinfo_snap[sizeof(bossinfo)];
	uint8_t specialStage_snap[sizeof(specialStage)];

	int32_t luabanks_snap[NUM_LUABANKS];
	uint8_t globalweather_snap;
	preciptype_t curWeather_snap;
	char globallevelskytexture_snap[9];

	// Taglist mutation guard (0-copy unless Taggroup_Add/Remove fires during speculation)
	uint32_t tag_gen_snap;
	size_t num_tags_snap;
	bitarray_t tags_available_snap[BIT_ARRAY_SIZE(MAXTAGS)];
	taggroup_t **tags_sectors_backup;
	taggroup_t **tags_lines_backup;

	// C++ itemcounter[MAXPLAYERS] opaque snapshot
	void *itemlist_handle;

	// ACSVM snapshot buffer (reused across snapshots; skipped when map has no ACS)
	dboolean acs_saved;
	uint32_t acs_bytes;
	uint8_t *acs_buf;
	size_t acs_cap;

	// Telemetry
	rb_world_snap_stats_t stats;
} rb_world_snapshot_t;

static rb_world_snapshot_t g_wsnap;
static rb_world_snapshot_t g_head_snap;

void RB_LevelArenaReset(void)
{
	if (g_wsnap.active)
		RB_WorldSnapshotDiscard();
	RB_WorldDiscardHeadSnapshot();
	if (g_level_arena)
		RB_ArenaReset(g_level_arena);
	if (g_hot_arena)
		RB_ArenaReset(g_hot_arena);
}

static void RB_SaveRankScores(rb_world_snapshot_t *ws)
{
	int32_t i;
	for (i = 0; i < MAXPLAYERS; i++)
	{
		size_t sz = (rankscore_tracker[i] != NULL) ? cvector_size(rankscore_tracker[i]) : 0;
		ws->rankscore_len[i] = sz;
		if (sz > 0)
		{
			if (ws->rankscore_cap[i] < sz)
			{
				size_t ncap = (sz < 64) ? 64 : (sz * 2);
				int32_t *nb = (int32_t *)realloc(ws->rankscore_buf[i], ncap * sizeof(int32_t));
				if (nb)
				{
					ws->rankscore_buf[i] = nb;
					ws->rankscore_cap[i] = ncap;
				}
			}
			if (ws->rankscore_buf[i] && ws->rankscore_cap[i] >= sz)
				memcpy(ws->rankscore_buf[i], rankscore_tracker[i], sz * sizeof(int32_t));
		}
	}
}

static void RB_RestoreRankScores(const rb_world_snapshot_t *ws)
{
	int32_t i;
	for (i = 0; i < MAXPLAYERS; i++)
	{
		size_t sz = ws->rankscore_len[i];
		if (sz == 0)
		{
			if (rankscore_tracker[i] != NULL)
				cvector_resize(rankscore_tracker[i], 0, 0);
		}
		else
		{
			cvector_resize(rankscore_tracker[i], sz, 0);
			if (ws->rankscore_buf[i])
				memcpy(rankscore_tracker[i], ws->rankscore_buf[i], sz * sizeof(int32_t));
		}
	}
}

static void RB_SaveClusters(rb_world_snapshot_t *ws)
{
	ws->num_player_clusters_snap = num_player_clusters;
	if (num_player_clusters > 0 && player_clusters != NULL)
	{
		size_t need = (size_t)num_player_clusters;
		if (ws->player_clusters_cap < need)
		{
			size_t ncap = (need < 32) ? 32 : (need * 2);
			clusterdata_t *nb = (clusterdata_t *)realloc(ws->player_clusters_buf, ncap * sizeof(clusterdata_t));
			if (nb)
			{
				ws->player_clusters_buf = nb;
				ws->player_clusters_cap = ncap;
			}
		}
		if (ws->player_clusters_buf && ws->player_clusters_cap >= need)
			memcpy(ws->player_clusters_buf, player_clusters, need * sizeof(clusterdata_t));
	}
}

static void RB_RestoreClusters(const rb_world_snapshot_t *ws)
{
	int32_t n = ws->num_player_clusters_snap;
	if (n > 0 && ws->player_clusters_buf && player_clusters != NULL)
	{
		memcpy(player_clusters, ws->player_clusters_buf, (size_t)n * sizeof(clusterdata_t));
	}
	num_player_clusters = n;
}

static void RB_SaveLegacyGradeLap(rb_world_snapshot_t *ws)
{
	ws->legacygradelap_size_snap = (legacygradelap != NULL) ? legacygradelap_size : 0;
	if (ws->legacygradelap_size_snap > 0)
	{
		size_t need = ws->legacygradelap_size_snap;
		if (ws->legacygradelap_cap < need)
		{
			int16_t *nb = (int16_t *)realloc(ws->legacygradelap_buf, need * sizeof(int16_t));
			if (nb)
			{
				ws->legacygradelap_buf = nb;
				ws->legacygradelap_cap = need;
			}
		}
		if (ws->legacygradelap_buf && ws->legacygradelap_cap >= need)
			memcpy(ws->legacygradelap_buf, legacygradelap, need * sizeof(int16_t));
	}
}

static void RB_RestoreLegacyGradeLap(const rb_world_snapshot_t *ws)
{
	if (ws->legacygradelap_size_snap > 0 && ws->legacygradelap_buf && legacygradelap != NULL
		&& legacygradelap_size == ws->legacygradelap_size_snap)
	{
		memcpy(legacygradelap, ws->legacygradelap_buf, ws->legacygradelap_size_snap * sizeof(int16_t));
	}
}

static void RB_WorldSaveGlobals(rb_world_snapshot_t *ws)
{
	size_t i;

	Z_RB_SaveLevelState(&ws->zone_state);

	memcpy(ws->thlist_snap, thlist, sizeof(ws->thlist_snap));
	ws->thinkersCompleted_snap = thinkersCompleted;
	ws->thinker_era_snap = thinker_era;
	ws->leveltime_snap = leveltime;
	ws->timeinmap_snap = timeinmap;
	ws->marathontime_snap = marathontime;

	ws->actioncache_snap = actioncachehead;
	ws->overlaycap_snap = P_RB_GetOverlayCap();
	ws->kitemcap_snap = kitemcap;
	ws->misccap_snap = misccap;
	ws->waypointcap_snap = waypointcap;
	ws->boss3cap_snap = boss3cap;
	memcpy(ws->skyboxmo_snap, skyboxmo, sizeof(skyboxmo));
	memcpy(ws->skyboxviewpnts_snap, skyboxviewpnts, sizeof(skyboxviewpnts));
	memcpy(ws->skyboxcenterpnts_snap, skyboxcenterpnts, sizeof(skyboxcenterpnts));

	P_RB_SaveMapUtlState(&ws->freeblocks_snap, &ws->freeiters_snap);

	ws->g_tm_snap = g_tm;
	ws->sector_list_snap = sector_list;
	ws->precipsector_list_snap = precipsector_list;
	ws->var1_snap = var1;
	ws->var2_snap = var2;
	ws->astate_snap = astate;

	R_RB_SaveInterpState(&ws->lvl_interps_snap, &ws->lvl_interps_len_snap, &ws->lvl_interps_cap_snap,
		&ws->mo_interps_snap, &ws->mo_interps_len_snap, &ws->mo_interps_cap_snap);

	ws->slopelist_snap = slopelist;
	ws->slopecount_snap = slopecount;
	ws->extra_colormaps_snap = extra_colormaps;

	memcpy(ws->itemrespawnque_snap, itemrespawnque, sizeof(itemrespawnque));
	memcpy(ws->itemrespawntime_snap, itemrespawntime, sizeof(itemrespawntime));
	ws->iquehead_snap = iquehead;
	ws->iquetail_snap = iquetail;

	memcpy(ws->tubewaypoints_snap, tubewaypoints, sizeof(tubewaypoints));
	memcpy(ws->numtubewaypoints_snap, numtubewaypoints, sizeof(numtubewaypoints));

	P_RB_SaveRNG(ws->rng_seed_snap, ws->rng_init_snap, &ws->ext_rng_snap);

	memcpy(ws->players_snap, players, sizeof(players));
	memcpy(ws->playeringame_snap, playeringame, sizeof(playeringame));
	memcpy(ws->botdata_snap, K_GetBotData(0), sizeof(ws->botdata_snap));
	K_RB_SaveNewColState(ws->newcol_overlap_snap, ws->newcol_lua_blocked_snap);
	ws->players_racing_snap = players_racing;
	ws->positionfactor_snap = positionfactor;
	memcpy(ws->ranksort_positions_snap, ranksort_positions, sizeof(ranksort_positions));

	RB_SaveRankScores(ws);
	RB_SaveLegacyGradeLap(ws);

	ws->antibumptime_snap = antibumptime;
	ws->racecountdown_snap = racecountdown;
	ws->exitcountdown_snap = exitcountdown;
	ws->mapreset_snap = mapreset;
	ws->wantedcalcdelay_snap = wantedcalcdelay;
	ws->mostwanted_snap = mostwanted;
	memcpy(ws->battlewanted_snap, battlewanted, sizeof(battlewanted));
	ws->bombflashtimer_snap = bombflashtimer;
	memcpy(ws->quake_snap, &quake, sizeof(quake));

	ws->nummapboxes_snap = nummapboxes;
	ws->numgotboxes_snap = numgotboxes;
	ws->numtargets_snap = numtargets;
	ws->itembreaker_snap = itembreaker;
	ws->lastLowestLap_snap = lastLowestLap;
	ws->spbplace_snap = spbplace;
	ws->thwompsactive_snap = thwompsactive;
	ws->startedInFreePlay_snap = startedInFreePlay;
	ws->leaderfinishtime_snap = leaderfinishtime;
	ws->autopartime_snap = autopartime;
	ws->comebackscorecap_snap = comebackscorecap;
	ws->spectateGriefed_snap = spectateGriefed;
	ws->g_exit_snap = g_exit;
	ws->stagefailed_snap = stagefailed;
	ws->stoppedclock_snap = stoppedclock;
	ws->bluescore_snap = bluescore;
	ws->redscore_snap = redscore;
	ws->token_snap = token;
	ws->emeralds_snap = emeralds;
	ws->gravity_snap = gravity;
	ws->mapobjectscale_snap = mapobjectscale;
	ws->modulothing_snap = modulothing;
	ws->gameaction_snap = gameaction;

	for (i = 0; i < numkartitems && i < MAXKARTITEMS; i++)
		ws->kartitems_alt_snap[i] = kartitems[i].altenabled;
	for (i = 0; i < numkartresults && i < MAXKARTRESULTS; i++)
		ws->kartresults_cd_snap[i] = kartresults[i].cooldown;

	memcpy(ws->clusterplayer_snap, clusterplayer, sizeof(clusterplayer));
	ws->clusterid_snap = clusterid;
	ws->clustermode_snap = clustermode;
	ws->clusterjustchanged_snap = clusterjustchanged;
	ws->clusterpoint_snap = clusterpoint;
	ws->clusterdtf_snap = clusterdtf;
	ws->closesttocluster_snap = closesttocluster;
	RB_SaveClusters(ws);

	memcpy(ws->bossinfo_snap, &bossinfo, sizeof(bossinfo));
	memcpy(ws->specialStage_snap, &specialStage, sizeof(specialStage));

	memcpy(ws->luabanks_snap, luabanks, sizeof(luabanks));
	ws->globalweather_snap = globalweather;
	ws->curWeather_snap = curWeather;
	memcpy(ws->globallevelskytexture_snap, globallevelskytexture, sizeof(globallevelskytexture));

	ws->tag_gen_snap = Tag_RB_GetMutationGen();
	ws->num_tags_snap = num_tags;
	memcpy(ws->tags_available_snap, tags_available, sizeof(ws->tags_available_snap));

	// Snapshot C++ itemcounter[MAXPLAYERS]
	K_RB_SaveItemList(&ws->itemlist_handle);

	// Snapshot ACSVM only if this map actually has ACS modules or active threads (0 us otherwise!)
	ws->acs_saved = false;
	ws->acs_bytes = 0;
	if (ACS_RB_HasState())
	{
		savebuffer_t sb;
		if (!ws->acs_buf)
		{
			ws->acs_cap = RB_ACS_SNAP_BUF_BYTES;
			ws->acs_buf = (uint8_t *)malloc(ws->acs_cap);
		}
		if (ws->acs_buf)
		{
			memset(&sb, 0, sizeof(sb));
			sb.buffer = ws->acs_buf;
			sb.p = ws->acs_buf;
			sb.size = ws->acs_cap;
			sb.write = true;
			ACS_RB_Snapshot(&sb);
			ws->acs_bytes = (uint32_t)(sb.p - sb.buffer);
			ws->acs_saved = true;
		}
	}
}

static void RB_WorldRestoreGlobals(const rb_world_snapshot_t *ws)
{
	size_t i;

	Z_RB_RestoreLevelState(&ws->zone_state);

	memcpy(thlist, ws->thlist_snap, sizeof(ws->thlist_snap));
	thinkersCompleted = ws->thinkersCompleted_snap;
	thinker_era = ws->thinker_era_snap;
	leveltime = ws->leveltime_snap;
	timeinmap = ws->timeinmap_snap;
	marathontime = ws->marathontime_snap;

	actioncachehead = ws->actioncache_snap;
	P_RB_SetOverlayCap(ws->overlaycap_snap);
	kitemcap = ws->kitemcap_snap;
	misccap = ws->misccap_snap;
	waypointcap = ws->waypointcap_snap;
	boss3cap = ws->boss3cap_snap;
	memcpy(skyboxmo, ws->skyboxmo_snap, sizeof(skyboxmo));
	memcpy(skyboxviewpnts, ws->skyboxviewpnts_snap, sizeof(skyboxviewpnts));
	memcpy(skyboxcenterpnts, ws->skyboxcenterpnts_snap, sizeof(skyboxcenterpnts));

	P_RB_RestoreMapUtlState(ws->freeblocks_snap, ws->freeiters_snap);

	g_tm = ws->g_tm_snap;
	sector_list = ws->sector_list_snap;
	precipsector_list = ws->precipsector_list_snap;
	var1 = ws->var1_snap;
	var2 = ws->var2_snap;
	astate = ws->astate_snap;

	R_RB_RestoreInterpState(ws->lvl_interps_snap, ws->lvl_interps_len_snap, ws->lvl_interps_cap_snap,
		ws->mo_interps_snap, ws->mo_interps_len_snap, ws->mo_interps_cap_snap);

	slopelist = ws->slopelist_snap;
	slopecount = ws->slopecount_snap;
	extra_colormaps = ws->extra_colormaps_snap;

	memcpy(itemrespawnque, ws->itemrespawnque_snap, sizeof(itemrespawnque));
	memcpy(itemrespawntime, ws->itemrespawntime_snap, sizeof(itemrespawntime));
	iquehead = ws->iquehead_snap;
	iquetail = ws->iquetail_snap;

	memcpy(tubewaypoints, ws->tubewaypoints_snap, sizeof(tubewaypoints));
	memcpy(numtubewaypoints, ws->numtubewaypoints_snap, sizeof(numtubewaypoints));

	P_RB_RestoreRNG(ws->rng_seed_snap, ws->rng_init_snap, ws->ext_rng_snap);

	memcpy(players, ws->players_snap, sizeof(players));
	memcpy(playeringame, ws->playeringame_snap, sizeof(playeringame));
	memcpy(K_GetBotData(0), ws->botdata_snap, sizeof(ws->botdata_snap));
	K_RB_RestoreNewColState(ws->newcol_overlap_snap, ws->newcol_lua_blocked_snap);
	players_racing = ws->players_racing_snap;
	positionfactor = ws->positionfactor_snap;
	memcpy(ranksort_positions, ws->ranksort_positions_snap, sizeof(ranksort_positions));

	RB_RestoreRankScores(ws);
	RB_RestoreLegacyGradeLap(ws);

	antibumptime = ws->antibumptime_snap;
	racecountdown = ws->racecountdown_snap;
	exitcountdown = ws->exitcountdown_snap;
	mapreset = ws->mapreset_snap;
	wantedcalcdelay = ws->wantedcalcdelay_snap;
	mostwanted = ws->mostwanted_snap;
	memcpy(battlewanted, ws->battlewanted_snap, sizeof(battlewanted));
	bombflashtimer = ws->bombflashtimer_snap;
	memcpy(&quake, ws->quake_snap, sizeof(quake));

	nummapboxes = ws->nummapboxes_snap;
	numgotboxes = ws->numgotboxes_snap;
	numtargets = ws->numtargets_snap;
	itembreaker = ws->itembreaker_snap;
	lastLowestLap = ws->lastLowestLap_snap;
	spbplace = ws->spbplace_snap;
	thwompsactive = ws->thwompsactive_snap;
	startedInFreePlay = ws->startedInFreePlay_snap;
	leaderfinishtime = ws->leaderfinishtime_snap;
	autopartime = ws->autopartime_snap;
	comebackscorecap = ws->comebackscorecap_snap;
	spectateGriefed = ws->spectateGriefed_snap;
	g_exit = ws->g_exit_snap;
	stagefailed = ws->stagefailed_snap;
	stoppedclock = ws->stoppedclock_snap;
	bluescore = ws->bluescore_snap;
	redscore = ws->redscore_snap;
	token = ws->token_snap;
	emeralds = ws->emeralds_snap;
	gravity = ws->gravity_snap;
	mapobjectscale = ws->mapobjectscale_snap;
	modulothing = ws->modulothing_snap;
	gameaction = ws->gameaction_snap;

	for (i = 0; i < numkartitems && i < MAXKARTITEMS; i++)
		kartitems[i].altenabled = ws->kartitems_alt_snap[i];
	for (i = 0; i < numkartresults && i < MAXKARTRESULTS; i++)
		kartresults[i].cooldown = ws->kartresults_cd_snap[i];

	memcpy(clusterplayer, ws->clusterplayer_snap, sizeof(clusterplayer));
	clusterid = ws->clusterid_snap;
	clustermode = ws->clustermode_snap;
	clusterjustchanged = ws->clusterjustchanged_snap;
	clusterpoint = ws->clusterpoint_snap;
	clusterdtf = ws->clusterdtf_snap;
	closesttocluster = ws->closesttocluster_snap;
	RB_RestoreClusters(ws);

	memcpy(&bossinfo, ws->bossinfo_snap, sizeof(bossinfo));
	memcpy(&specialStage, ws->specialStage_snap, sizeof(specialStage));

	memcpy(luabanks, ws->luabanks_snap, sizeof(luabanks));
	globalweather = ws->globalweather_snap;
	curWeather = ws->curWeather_snap;
	memcpy(globallevelskytexture, ws->globallevelskytexture_snap, sizeof(globallevelskytexture));

	// Rebuild tag tables only if a script/ACS mutated sector/line tags during speculation
	if (Tag_RB_GetMutationGen() != ws->tag_gen_snap)
	{
		num_tags = ws->num_tags_snap;
		memcpy(tags_available, ws->tags_available_snap, sizeof(ws->tags_available_snap));
		Taglist_InitGlobalTables();
	}

	// Restore C++ itemcounter[MAXPLAYERS]
	K_RB_RestoreItemList(ws->itemlist_handle);

	// Restore ACSVM state (if map has ACS)
	if (ws->acs_saved && ws->acs_buf && ws->acs_bytes > 0)
	{
		savebuffer_t sb;
		memset(&sb, 0, sizeof(sb));
		sb.buffer = ws->acs_buf;
		sb.p = ws->acs_buf;
		sb.size = ws->acs_bytes;
		sb.write = false;
		ACS_RB_Restore(&sb);
	}
}

dboolean RB_WorldSnapshotBeginMode(rb_arena_mode_t mode)
{
	rb_world_snapshot_t *ws = &g_wsnap;
	precise_t t0;

	if (ws->active || gamestate != GS_LEVEL)
		return false;

	RB_EnsureLevelArena();
	RB_EnsureHotArena();
	if (!g_level_arena || !g_hot_arena)
		return false;

	t0 = I_GetPreciseTime();

	// 1. Snapshot fixed globals, C++ containers, & ACSVM (before write-protecting arenas!)
	RB_WorldSaveGlobals(ws);

	// 2. Arm snapshots on all three contiguous arenas using the self-tuning cost model
	//    (measures real RAM memcpy speed vs live dirty-page cost per arena when mode == PageFault)
	{
		rb_arena_mode_t map_mode = mode;
		rb_arena_mode_t hot_mode = mode;
		rb_arena_mode_t lua_mode = mode;

		if (mode == RB_ARENA_MODE_PAGEFAULT)
		{
			map_mode = RB_ArenaRecommendMode(g_level_arena);
			hot_mode = RB_ArenaRecommendMode(g_hot_arena);
			if (RB_LuaArenaActive())
				lua_mode = RB_LuaRecommendMode();
		}

		if (!RB_ArenaSnapshotBegin(g_level_arena, map_mode))
			return false;

		if (!RB_ArenaSnapshotBegin(g_hot_arena, hot_mode))
		{
			RB_ArenaSnapshotDiscard(g_level_arena);
			return false;
		}

		if (RB_LuaArenaActive())
		{
			if (!RB_LuaSnapshotBeginMode(lua_mode))
			{
				RB_ArenaSnapshotDiscard(g_hot_arena);
				RB_ArenaSnapshotDiscard(g_level_arena);
				return false;
			}
		}

		ws->stats.lvl_used_fullcopy = (map_mode == RB_ARENA_MODE_FULLCOPY);
		ws->stats.hot_used_fullcopy = (hot_mode == RB_ARENA_MODE_FULLCOPY);
		ws->stats.lua_used_fullcopy = (lua_mode == RB_ARENA_MODE_FULLCOPY);
	}

	ws->active = true;
	ws->mode = mode;
	ws->stats.snapshot_active = true;
	ws->stats.acs_saved = ws->acs_saved;
	ws->stats.last_acs_bytes = ws->acs_bytes;
	ws->stats.last_snap_us = RB_WorldPreciseToUs(I_GetPreciseTime() - t0);
	return true;
}

dboolean RB_WorldSnapshotBegin(void)
{
	return RB_WorldSnapshotBeginMode((rb_arena_mode_t)cv_rb_arena_mode.value);
}

dboolean RB_WorldSnapshotRestore(void)
{
	rb_world_snapshot_t *ws = &g_wsnap;
	precise_t t0;
	rb_arena_stats_t lvl_st, hot_st, lua_st;
	dboolean lvl_ok, hot_ok, lua_ok = true;

	if (!ws->active || !g_level_arena || !g_hot_arena)
		return false;

	t0 = I_GetPreciseTime();
	RB_SetRestoring(true);

	// 1. Restore all contiguous arenas FIRST so all in-arena objects, links, and refcounts revert bit-for-bit
	lvl_ok = RB_ArenaSnapshotRestore(g_level_arena);
	hot_ok = RB_ArenaSnapshotRestore(g_hot_arena);
	if (RB_LuaArenaActive())
		lua_ok = RB_LuaSnapshotRestore();

	// 2. Restore zone headlists, PoolAllocators, globals, C++ containers, & ACSVM
	RB_WorldRestoreGlobals(ws);

	RB_SetRestoring(false);

	RB_ArenaGetStats(g_level_arena, &lvl_st);
	RB_ArenaGetStats(g_hot_arena, &hot_st);
	RB_LuaGetArenaStats(&lua_st);

	ws->active = false;
	ws->stats.snapshot_active = false;
	ws->stats.last_lvl_dirty_pages = lvl_st.last_dirty_pages;
	ws->stats.last_lvl_dirty_kb = lvl_st.last_dirty_kb;
	ws->stats.last_hot_dirty_pages = hot_st.last_dirty_pages;
	ws->stats.last_hot_dirty_kb = hot_st.last_dirty_kb;
	ws->stats.last_lua_dirty_pages = lua_st.last_dirty_pages;
	ws->stats.last_lua_dirty_kb = lua_st.last_dirty_kb;
	ws->stats.last_restore_us = RB_WorldPreciseToUs(I_GetPreciseTime() - t0);

	return (lvl_ok && hot_ok && lua_ok);
}

dboolean RB_WorldSaveHeadSnapshot(void)
{
	if (!g_wsnap.active || !g_level_arena || !g_hot_arena || gamestate != GS_LEVEL)
		return false;

	// If dynamic sector/line tags mutated during speculation, fall back to clean full replay
	if (Tag_RB_GetMutationGen() != g_wsnap.tag_gen_snap)
		return false;

	g_head_snap.active = false;

	// Save map arena dirty pages only, hot arena full (compact ~1.5 MB), Lua arena full (immune to confirmed Lua GC)
	if (!RB_ArenaSaveHead(g_level_arena, false))
		return false;
	if (!RB_ArenaSaveHead(g_hot_arena, true))
	{
		RB_ArenaDiscardHead(g_level_arena);
		return false;
	}
	if (RB_LuaArenaActive() && !RB_LuaSaveHead())
	{
		RB_ArenaDiscardHead(g_hot_arena);
		RB_ArenaDiscardHead(g_level_arena);
		return false;
	}

	RB_WorldSaveGlobals(&g_head_snap);
	g_head_snap.active = true;
	return true;
}

dboolean RB_WorldApplyHeadSnapshot(void)
{
	dboolean applied = true;

	if (!g_wsnap.active || !g_head_snap.active || !g_level_arena || !g_hot_arena)
		return false;

	RB_SetRestoring(true);
	if (!RB_ArenaApplyHead(g_level_arena))
		applied = false;
	if (applied && !RB_ArenaApplyHead(g_hot_arena))
		applied = false;
	if (applied && RB_LuaArenaActive() && !RB_LuaApplyHead())
		applied = false;

	if (applied)
		RB_WorldRestoreGlobals(&g_head_snap);
	RB_SetRestoring(false);

	g_head_snap.active = false;
	if (!applied)
		RB_WorldDiscardHeadSnapshot();
	return applied;
}

void RB_WorldDiscardHeadSnapshot(void)
{
	g_head_snap.active = false;
	if (g_level_arena)
		RB_ArenaDiscardHead(g_level_arena);
	if (g_hot_arena)
		RB_ArenaDiscardHead(g_hot_arena);
	RB_LuaDiscardHead();
}

void RB_WorldSnapshotDiscard(void)
{
	rb_world_snapshot_t *ws = &g_wsnap;
	rb_arena_stats_t lvl_st, hot_st, lua_st;

	if (!ws->active)
		return;

	if (g_level_arena)
		RB_ArenaSnapshotDiscard(g_level_arena);
	if (g_hot_arena)
		RB_ArenaSnapshotDiscard(g_hot_arena);
	if (RB_LuaArenaActive())
		RB_LuaSnapshotDiscard();

	RB_ArenaGetStats(g_level_arena, &lvl_st);
	RB_ArenaGetStats(g_hot_arena, &hot_st);
	RB_LuaGetArenaStats(&lua_st);

	ws->active = false;
	ws->stats.snapshot_active = false;
	ws->stats.last_lvl_dirty_pages = lvl_st.last_dirty_pages;
	ws->stats.last_lvl_dirty_kb = lvl_st.last_dirty_kb;
	ws->stats.last_hot_dirty_pages = hot_st.last_dirty_pages;
	ws->stats.last_hot_dirty_kb = hot_st.last_dirty_kb;
	ws->stats.last_lua_dirty_pages = lua_st.last_dirty_pages;
	ws->stats.last_lua_dirty_kb = lua_st.last_dirty_kb;
}

dboolean RB_WorldSnapshotActive(void)
{
	return g_wsnap.active;
}

void RB_WorldGetSnapStats(rb_world_snap_stats_t *out)
{
	if (!out)
		return;
	*out = g_wsnap.stats;
}
