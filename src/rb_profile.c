// BLANKART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  rb_profile.c
/// \brief Zero-overhead-when-off live Rollback + BLua profiler with accurate
///        nested hook self-timing, confirmed/speculative/HUD separation,
///        Lua arena memory churn/growth & page-fault attribution, on-screen
///        rb_debug HUD, and structured latest-log.txt summaries.

#include "rb_rollback.h"
#include "rb_arena.h"

#include "blua/lua.h"
#include "cl_predict.h"
#include "command.h"
#include "console.h"
#include "doomstat.h"
#include "g_game.h"
#include "i_system.h"
#include "i_video.h"
#include "m_perfstats.h"
#include "v_video.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RB_PROF_MAX_STACK        64u
#define RB_PROF_LABEL_LEN        96u
#define RB_PROF_BUCKETS          3u   // 0 = Confirmed, 1 = Speculative, 2 = HUD
#define RB_PROF_HUD_TOP_CPU      6u
#define RB_PROF_HUD_TOP_MEM      2u
#define RB_PROF_LOG_TOP_CPU      10u
#define RB_PROF_LOG_TOP_MEM      8u
#define RB_PROF_LOG_TOP_PF       5u
#define RB_PROF_REPORT_PERIOD_US 5000000ULL // 5.0 seconds per automatic log report

enum
{
	RB_PROF_B_CONF = 0,
	RB_PROF_B_SPEC = 1,
	RB_PROF_B_HUD  = 2,
};

dboolean g_rb_prof_active = false;

typedef struct rb_prof_hook_acc_s
{
	uint64_t calls;
	uint64_t self_ticks;      // precise_t ticks
	uint64_t alloc_bytes;     // monotonic allocation churn
	int64_t  live_delta;      // net live_bytes delta
	uint64_t lua_faults;
	uint64_t world_faults;
} rb_prof_hook_acc_t;

typedef struct rb_prof_hook_slot_s
{
	dboolean label_init;
	char label[RB_PROF_LABEL_LEN];
	rb_prof_hook_acc_t hud_acc[RB_PROF_BUCKETS]; // 1-second rolling HUD window
	rb_prof_hook_acc_t rep_acc[RB_PROF_BUCKETS]; // 5-second log / rb_profile report window
} rb_prof_hook_slot_t;

typedef struct rb_prof_stack_frame_s
{
	int hook_id;
	uint8_t bucket;
	precise_t start_t;
	uint64_t start_alloc;
	size_t start_live;
	uint32_t start_lua_pf;
	uint32_t start_world_pf;
	uint64_t child_t;
	uint64_t child_alloc;
	int64_t  child_live;
	uint64_t child_lua_pf;
	uint64_t child_world_pf;
} rb_prof_stack_frame_t;

typedef struct rb_prof_win_s
{
	precise_t start_t;
	uint32_t frames;
	uint64_t frame_us_sum;
	uint32_t frame_us_max;

	uint32_t conf_tics;
	uint64_t conf_total_us;
	uint64_t conf_plr_us;
	uint64_t conf_bot_us;
	uint64_t conf_thk_us;
	uint64_t conf_acs_us;

	uint64_t tryrun_us;
	uint64_t rb_loop_us;
	uint64_t clpred_us;
	uint64_t display_us;
	uint64_t swap_us;

	uint32_t snap_count;
	uint64_t snap_us;
	uint64_t restore_us;
	uint32_t hs_count;
	uint64_t hs_save_us;
	uint64_t hs_apply_us;
	uint32_t spec_tics;
	uint64_t spec_sim_us;

	uint64_t lua_calls[RB_PROF_BUCKETS];
	uint64_t lua_ticks[RB_PROF_BUCKETS];
	uint64_t lua_alloc[RB_PROF_BUCKETS];
	int64_t  lua_live[RB_PROF_BUCKETS];
	uint64_t lua_pf[RB_PROF_BUCKETS];
	uint64_t world_pf[RB_PROF_BUCKETS];

	uint64_t start_lua_alloc_total;
	uint32_t start_map_pf;
	uint32_t start_hot_pf;
	uint32_t start_lua_pf;
} rb_prof_win_t;

typedef struct rb_prof_rank_item_s
{
	int hook_id;
	uint64_t total_us;
	uint64_t conf_us;
	uint64_t spec_us;
	uint64_t hud_us;
	uint64_t calls;
	uint64_t alloc_bytes;
	int64_t  live_delta;
	uint64_t lua_pf;
	uint64_t world_pf;
	const char *label;
} rb_prof_rank_item_t;

typedef struct rb_prof_hud_snap_s
{
	dboolean valid;
	uint32_t fps_x10;
	uint32_t frame_avg_us;
	uint32_t frame_max_us;
	uint32_t conf_tic_avg_us;
	uint32_t rb_ms_per_s_x10;
	uint32_t rb_oh_per_s_x10;
	uint32_t rb_sw_per_s_x10;
	uint32_t rb_sim_per_s_x10;
	uint32_t render_ms_per_s_x10;
	uint32_t swap_ms_per_s_x10;
	uint32_t lua_conf_ms_s_x10;
	uint32_t lua_spec_ms_s_x10;
	uint32_t lua_hud_ms_s_x10;
	uint32_t lua_alloc_kb_s;
	uint32_t map_pf_s;
	uint32_t hot_pf_s;
	uint32_t lua_pf_s;
	uint32_t top_cpu_count;
	rb_prof_rank_item_t top_cpu[RB_PROF_HUD_TOP_CPU];
	uint32_t top_mem_count;
	rb_prof_rank_item_t top_mem[RB_PROF_HUD_TOP_MEM];
} rb_prof_hud_snap_t;

typedef struct rb_prof_state_s
{
	rb_prof_hook_slot_t *hooks;
	uint32_t hooks_cap;
	uint32_t hooks_max_id;

	rb_prof_stack_frame_t stack[RB_PROF_MAX_STACK];
	uint32_t stack_depth;
	uint32_t stack_overflow_depth;

	precise_t last_frame_t;
	dboolean last_frame_valid;

	rb_prof_win_t hud_win;
	rb_prof_win_t rep_win;
	rb_prof_hud_snap_t hud_snap;
} rb_prof_state_t;

static rb_prof_state_t g_prof;

static uint64_t RB_ProfTicksToUs(uint64_t ticks)
{
	uint64_t freq = I_GetPrecisePrecision();
	if (freq == 0)
		return 0;
	return (ticks * 1000000ULL) / freq;
}

static double RB_ProfTicksToMsPerSec(uint64_t ticks, double sec)
{
	uint64_t us = RB_ProfTicksToUs(ticks);
	if (sec <= 0.0)
		return 0.0;
	return (double)us / (sec * 1000.0);
}

static void RB_ProfResetWin(rb_prof_win_t *w, dboolean clear_hooks_hud, dboolean clear_hooks_rep)
{
	uint64_t lua_alloc = 0;
	uint32_t map_pf = 0, hot_pf = 0, lua_pf = 0;
	uint32_t i;

	memset(w, 0, sizeof(*w));
	w->start_t = I_GetPreciseTime();

	RB_LuaGetProfCounters(&lua_alloc, NULL, NULL, NULL);
	RB_WorldGetProfFaults(&map_pf, &hot_pf, &lua_pf);
	w->start_lua_alloc_total = lua_alloc;
	w->start_map_pf = map_pf;
	w->start_hot_pf = hot_pf;
	w->start_lua_pf = lua_pf;

	if (g_prof.hooks && (clear_hooks_hud || clear_hooks_rep))
	{
		for (i = 0; i < g_prof.hooks_max_id; i++)
		{
			if (clear_hooks_hud)
				memset(g_prof.hooks[i].hud_acc, 0, sizeof(g_prof.hooks[i].hud_acc));
			if (clear_hooks_rep)
				memset(g_prof.hooks[i].rep_acc, 0, sizeof(g_prof.hooks[i].rep_acc));
		}
	}
}

static const char *RB_ProfLastSlash(const char *s, const char *end)
{
	const char *p = s;
	const char *last = s;
	while (p < end && *p)
	{
		if (*p == '/' || *p == '\\')
			last = p + 1;
		p++;
	}
	return last;
}

static void RB_ProfFormatHookLabel(char *out, size_t out_sz, const char *source, int linedef, const char *hname)
{
	const char *src = (source && source[0]) ? source : "?";
	const char *pipe;
	char short_src[64];

	if (src[0] == '@' || src[0] == '=')
		src++;

	pipe = strchr(src, '|');
	if (pipe)
	{
		// Preserve archive basename + script basename (e.g. "KL_Acrobatics.pk3|main.lua")
		const char *arch_base = RB_ProfLastSlash(src, pipe);
		size_t arch_len = (size_t)(pipe - arch_base);
		const char *lump_full = pipe + 1;
		const char *lump_end = lump_full + strlen(lump_full);
		const char *lump_base = RB_ProfLastSlash(lump_full, lump_end);
		if (arch_len > 28u)
			arch_len = 28u;
		snprintf(short_src, sizeof(short_src), "%.*s|%s", (int)arch_len, arch_base, lump_base);
	}
	else
	{
		const char *base = RB_ProfLastSlash(src, src + strlen(src));
		snprintf(short_src, sizeof(short_src), "%s", base);
	}

	snprintf(out, out_sz, "%s:%d (%s)", short_src, linedef, hname ? hname : "?");
}

static rb_prof_hook_slot_t *RB_ProfEnsureHookSlot(int hook_id)
{
	uint32_t uid;
	if (hook_id < 0 || hook_id > 65535)
		return NULL;
	uid = (uint32_t)hook_id;

	if (uid >= g_prof.hooks_cap)
	{
		uint32_t new_cap = (g_prof.hooks_cap == 0) ? 256u : g_prof.hooks_cap;
		rb_prof_hook_slot_t *nb;
		while (new_cap <= uid)
			new_cap *= 2u;
		nb = (rb_prof_hook_slot_t *)realloc(g_prof.hooks, (size_t)new_cap * sizeof(rb_prof_hook_slot_t));
		if (!nb)
			return NULL;
		memset(nb + g_prof.hooks_cap, 0, (size_t)(new_cap - g_prof.hooks_cap) * sizeof(rb_prof_hook_slot_t));
		g_prof.hooks = nb;
		g_prof.hooks_cap = new_cap;
	}

	if (uid + 1u > g_prof.hooks_max_id)
		g_prof.hooks_max_id = uid + 1u;

	return &g_prof.hooks[uid];
}

void RB_ProfHookBegin(struct lua_State *L, int fn_idx, int hook_id, const char *hook_name, dboolean is_hud)
{
	rb_prof_hook_slot_t *slot;
	rb_prof_stack_frame_t *f;
	uint64_t lua_alloc = 0;
	size_t lua_live = 0;
	uint32_t map_pf = 0, hot_pf = 0, lua_pf = 0;

	if (!g_rb_prof_active)
		return;

	if (g_prof.stack_depth >= RB_PROF_MAX_STACK)
	{
		g_prof.stack_overflow_depth++;
		return;
	}

	slot = RB_ProfEnsureHookSlot(hook_id);
	if (slot && !slot->label_init && L)
	{
		lua_Debug ar;
		memset(&ar, 0, sizeof(ar));
		lua_pushvalue(L, fn_idx);
		if (lua_getinfo(L, ">S", &ar))
			RB_ProfFormatHookLabel(slot->label, sizeof(slot->label), ar.source, ar.linedefined, hook_name);
		else
			snprintf(slot->label, sizeof(slot->label), "hook#%d (%s)", hook_id, hook_name ? hook_name : "?");
		slot->label_init = true;
	}

	RB_LuaGetProfCounters(&lua_alloc, &lua_live, NULL, NULL);
	RB_WorldGetProfFaults(&map_pf, &hot_pf, &lua_pf);

	f = &g_prof.stack[g_prof.stack_depth++];
	f->hook_id = slot ? hook_id : -1;
	f->bucket = is_hud ? (uint8_t)RB_PROF_B_HUD : (RB_IsSpeculative() ? (uint8_t)RB_PROF_B_SPEC : (uint8_t)RB_PROF_B_CONF);
	f->start_alloc = lua_alloc;
	f->start_live = lua_live;
	f->start_lua_pf = lua_pf;
	f->start_world_pf = map_pf + hot_pf;
	f->child_t = 0;
	f->child_alloc = 0;
	f->child_live = 0;
	f->child_lua_pf = 0;
	f->child_world_pf = 0;
	f->start_t = I_GetPreciseTime();
}

void RB_ProfHookEnd(void)
{
	rb_prof_stack_frame_t *f;
	precise_t now;
	uint64_t lua_alloc = 0;
	size_t lua_live = 0;
	uint32_t map_pf = 0, hot_pf = 0, lua_pf = 0;
	uint64_t dt, d_alloc, d_lpf, d_wpf;
	int64_t  d_live;
	uint64_t self_t, self_alloc, self_lpf, self_wpf;
	int64_t  self_live;

	if (g_prof.stack_overflow_depth > 0)
	{
		g_prof.stack_overflow_depth--;
		return;
	}
	if (g_prof.stack_depth == 0)
		return;

	now = I_GetPreciseTime();
	f = &g_prof.stack[--g_prof.stack_depth];

	RB_LuaGetProfCounters(&lua_alloc, &lua_live, NULL, NULL);
	RB_WorldGetProfFaults(&map_pf, &hot_pf, &lua_pf);

	dt = (now >= f->start_t) ? (uint64_t)(now - f->start_t) : 0ULL;
	d_alloc = (lua_alloc >= f->start_alloc) ? (lua_alloc - f->start_alloc) : 0ULL;
	d_live = (int64_t)lua_live - (int64_t)f->start_live;
	d_lpf = (lua_pf >= f->start_lua_pf) ? (uint64_t)(lua_pf - f->start_lua_pf) : 0ULL;
	d_wpf = ((map_pf + hot_pf) >= f->start_world_pf) ? (uint64_t)((map_pf + hot_pf) - f->start_world_pf) : 0ULL;

	self_t = (dt > f->child_t) ? (dt - f->child_t) : 0ULL;
	self_alloc = (d_alloc > f->child_alloc) ? (d_alloc - f->child_alloc) : 0ULL;
	self_live = d_live - f->child_live;
	self_lpf = (d_lpf > f->child_lua_pf) ? (d_lpf - f->child_lua_pf) : 0ULL;
	self_wpf = (d_wpf > f->child_world_pf) ? (d_wpf - f->child_world_pf) : 0ULL;

	if (g_prof.stack_depth > 0)
	{
		rb_prof_stack_frame_t *parent = &g_prof.stack[g_prof.stack_depth - 1u];
		parent->child_t += dt;
		parent->child_alloc += d_alloc;
		parent->child_live += d_live;
		parent->child_lua_pf += d_lpf;
		parent->child_world_pf += d_wpf;
	}

	if (!g_rb_prof_active)
		return;

	{
		uint8_t b = f->bucket;
		if (f->hook_id >= 0 && (uint32_t)f->hook_id < g_prof.hooks_max_id)
		{
			rb_prof_hook_acc_t *ha = &g_prof.hooks[f->hook_id].hud_acc[b];
			rb_prof_hook_acc_t *ra = &g_prof.hooks[f->hook_id].rep_acc[b];

			ha->calls++;
			ha->self_ticks += self_t;
			ha->alloc_bytes += self_alloc;
			ha->live_delta += self_live;
			ha->lua_faults += self_lpf;
			ha->world_faults += self_wpf;

			ra->calls++;
			ra->self_ticks += self_t;
			ra->alloc_bytes += self_alloc;
			ra->live_delta += self_live;
			ra->lua_faults += self_lpf;
			ra->world_faults += self_wpf;
		}

		g_prof.hud_win.lua_calls[b]++;
		g_prof.hud_win.lua_ticks[b] += self_t;
		g_prof.hud_win.lua_alloc[b] += self_alloc;
		g_prof.hud_win.lua_live[b] += self_live;
		g_prof.hud_win.lua_pf[b] += self_lpf;
		g_prof.hud_win.world_pf[b] += self_wpf;

		g_prof.rep_win.lua_calls[b]++;
		g_prof.rep_win.lua_ticks[b] += self_t;
		g_prof.rep_win.lua_alloc[b] += self_alloc;
		g_prof.rep_win.lua_live[b] += self_live;
		g_prof.rep_win.lua_pf[b] += self_lpf;
		g_prof.rep_win.world_pf[b] += self_wpf;
	}
}

void RB_ProfRecordConfirmedTic(uint32_t total_us, uint32_t plr_us, uint32_t bot_us, uint32_t thk_us, uint32_t acs_us)
{
	if (!g_rb_prof_active)
		return;

	g_prof.hud_win.conf_tics++;
	g_prof.hud_win.conf_total_us += total_us;
	g_prof.hud_win.conf_plr_us += plr_us;
	g_prof.hud_win.conf_bot_us += bot_us;
	g_prof.hud_win.conf_thk_us += thk_us;
	g_prof.hud_win.conf_acs_us += acs_us;

	g_prof.rep_win.conf_tics++;
	g_prof.rep_win.conf_total_us += total_us;
	g_prof.rep_win.conf_plr_us += plr_us;
	g_prof.rep_win.conf_bot_us += bot_us;
	g_prof.rep_win.conf_thk_us += thk_us;
	g_prof.rep_win.conf_acs_us += acs_us;
}

void RB_ProfRecordSnapRestore(uint32_t snap_us, uint32_t restore_us)
{
	if (!g_rb_prof_active)
		return;

	g_prof.hud_win.snap_count++;
	g_prof.hud_win.snap_us += snap_us;
	g_prof.hud_win.restore_us += restore_us;

	g_prof.rep_win.snap_count++;
	g_prof.rep_win.snap_us += snap_us;
	g_prof.rep_win.restore_us += restore_us;
}

void RB_ProfRecordHeadSwap(uint32_t save_us, uint32_t apply_us)
{
	if (!g_rb_prof_active)
		return;

	g_prof.hud_win.hs_count++;
	g_prof.hud_win.hs_save_us += save_us;
	g_prof.hud_win.hs_apply_us += apply_us;

	g_prof.rep_win.hs_count++;
	g_prof.rep_win.hs_save_us += save_us;
	g_prof.rep_win.hs_apply_us += apply_us;
}

void RB_ProfRecordSpecTic(uint32_t sim_us)
{
	if (!g_rb_prof_active)
		return;

	g_prof.hud_win.spec_tics++;
	g_prof.hud_win.spec_sim_us += sim_us;

	g_prof.rep_win.spec_tics++;
	g_prof.rep_win.spec_sim_us += sim_us;
}

void RB_ProfRecordLoopPhases(uint32_t tryrun_us, uint32_t rb_us, uint32_t clpred_us)
{
	if (!g_rb_prof_active)
		return;

	g_prof.hud_win.tryrun_us += tryrun_us;
	g_prof.hud_win.rb_loop_us += rb_us;
	g_prof.hud_win.clpred_us += clpred_us;

	g_prof.rep_win.tryrun_us += tryrun_us;
	g_prof.rep_win.rb_loop_us += rb_us;
	g_prof.rep_win.clpred_us += clpred_us;
}

enum
{
	RB_PROF_RANK_CPU = 0,
	RB_PROF_RANK_MEM = 1,
	RB_PROF_RANK_PF  = 2,
};

static uint64_t RB_ProfRankScore(const rb_prof_rank_item_t *it, int rank_mode)
{
	if (rank_mode == RB_PROF_RANK_MEM)
		return it->alloc_bytes;
	if (rank_mode == RB_PROF_RANK_PF)
		return it->lua_pf + it->world_pf;
	return it->total_us;
}

static void RB_ProfCollectTopHooks(dboolean use_rep_acc, int rank_mode,
	rb_prof_rank_item_t *out, uint32_t max_out, uint32_t *out_count)
{
	uint32_t count = 0;
	uint32_t i;

	if (!g_prof.hooks || max_out == 0)
	{
		*out_count = 0;
		return;
	}

	for (i = 0; i < g_prof.hooks_max_id; i++)
	{
		const rb_prof_hook_slot_t *s = &g_prof.hooks[i];
		const rb_prof_hook_acc_t *a = use_rep_acc ? s->rep_acc : s->hud_acc;
		rb_prof_rank_item_t item;
		uint64_t score;
		uint32_t pos;

		if (!s->label_init)
			continue;

		item.calls = a[0].calls + a[1].calls + a[2].calls;
		if (item.calls == 0)
			continue;

		item.hook_id = (int)i;
		item.conf_us = RB_ProfTicksToUs(a[RB_PROF_B_CONF].self_ticks);
		item.spec_us = RB_ProfTicksToUs(a[RB_PROF_B_SPEC].self_ticks);
		item.hud_us = RB_ProfTicksToUs(a[RB_PROF_B_HUD].self_ticks);
		item.total_us = item.conf_us + item.spec_us + item.hud_us;
		item.alloc_bytes = a[0].alloc_bytes + a[1].alloc_bytes + a[2].alloc_bytes;
		item.live_delta = a[0].live_delta + a[1].live_delta + a[2].live_delta;
		item.lua_pf = a[0].lua_faults + a[1].lua_faults + a[2].lua_faults;
		item.world_pf = a[0].world_faults + a[1].world_faults + a[2].world_faults;
		item.label = s->label;

		score = RB_ProfRankScore(&item, rank_mode);
		if (score == 0)
			continue;

		// Insertion into small sorted top-K buffer (K <= 10)
		pos = count;
		while (pos > 0)
		{
			uint64_t prev_score = RB_ProfRankScore(&out[pos - 1u], rank_mode);
			if (prev_score >= score)
				break;
			if (pos < max_out)
				out[pos] = out[pos - 1u];
			pos--;
		}
		if (pos < max_out)
		{
			out[pos] = item;
			if (count < max_out)
				count++;
		}
	}

	*out_count = count;
}

static void RB_ProfOut(dboolean to_console, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (to_console)
		CONS_Printf("%s", buf);
	else
		CON_LogMessage(buf);
}

static void RB_ProfEmitReport(const char *tag, const char *reason, dboolean to_console)
{
	precise_t now = I_GetPreciseTime();
	uint64_t win_us = (now >= g_prof.rep_win.start_t)
		? RB_ProfTicksToUs((uint64_t)(now - g_prof.rep_win.start_t)) : 0ULL;
	double sec;
	rb_online_prof_snap_t on;
	rb_world_snap_stats_t sst;
	rb_arena_stats_t map_st, hot_st, lua_st;
	uint64_t lua_alloc_now = 0;
	uint32_t map_pf_now = 0, hot_pf_now = 0, lua_pf_now = 0;
	rb_prof_rank_item_t top_cpu[RB_PROF_LOG_TOP_CPU];
	rb_prof_rank_item_t top_mem[RB_PROF_LOG_TOP_MEM];
	rb_prof_rank_item_t top_pf[RB_PROF_LOG_TOP_PF];
	uint32_t n_cpu = 0, n_mem = 0, n_pf = 0, i;

	if (win_us < 100000ULL) // < 0.1s
		return;
	sec = (double)win_us / 1000000.0;

	RB_OnlineGetProfSnapshot(&on);
	RB_WorldGetSnapStats(&sst);
	RB_LevelGetArenaStats(&map_st);
	RB_HotGetArenaStats(&hot_st);
	RB_LuaGetArenaStats(&lua_st);
	RB_LuaGetProfCounters(&lua_alloc_now, NULL, NULL, NULL);
	RB_WorldGetProfFaults(&map_pf_now, &hot_pf_now, &lua_pf_now);

	{
		const rb_prof_win_t *w = &g_prof.rep_win;
		double fps = (double)w->frames / sec;
		double frame_avg_ms = (w->frames > 0) ? ((double)w->frame_us_sum / (double)w->frames / 1000.0) : 0.0;
		double frame_max_ms = (double)w->frame_us_max / 1000.0;
		double lua_conf_ms_s = RB_ProfTicksToMsPerSec(w->lua_ticks[RB_PROF_B_CONF], sec);
		double lua_spec_ms_s = RB_ProfTicksToMsPerSec(w->lua_ticks[RB_PROF_B_SPEC], sec);
		double lua_hud_ms_s = RB_ProfTicksToMsPerSec(w->lua_ticks[RB_PROF_B_HUD], sec);
		double tryrun_ms_s = (double)w->tryrun_us / (sec * 1000.0);
		double rb_ms_s = (double)w->rb_loop_us / (sec * 1000.0);
		double oh_ms_s = (double)(w->snap_us + w->restore_us) / (sec * 1000.0);
		double sw_ms_s = (double)(w->hs_save_us + w->hs_apply_us) / (sec * 1000.0);
		double sim_ms_s = (double)w->spec_sim_us / (sec * 1000.0);
		double clp_ms_s = (double)w->clpred_us / (sec * 1000.0);
		double disp_ms_s = (double)w->display_us / (sec * 1000.0);
		double swap_ms_s = (double)w->swap_us / (sec * 1000.0);
		double rend_ms_s = disp_ms_s - swap_ms_s - lua_hud_ms_s;
		double conf_avg_us = (w->conf_tics > 0) ? ((double)w->conf_total_us / (double)w->conf_tics) : 0.0;
		double conf_thk_us = (w->conf_tics > 0) ? ((double)w->conf_thk_us / (double)w->conf_tics) : 0.0;
		double conf_plr_us = (w->conf_tics > 0) ? ((double)w->conf_plr_us / (double)w->conf_tics) : 0.0;
		double spec_avg_us = (w->spec_tics > 0) ? ((double)w->spec_sim_us / (double)w->spec_tics) : 0.0;
		int64_t lua_growth_kb = (on.snap_lua_used_bytes > 0)
			? (((int64_t)lua_st.used_bytes - (int64_t)on.snap_lua_used_bytes) / 1024) : 0;
		double lua_alloc_kb_s = (lua_alloc_now >= w->start_lua_alloc_total)
			? ((double)(lua_alloc_now - w->start_lua_alloc_total) / (1024.0 * sec)) : 0.0;
		double map_pf_s = (map_pf_now >= w->start_map_pf) ? ((double)(map_pf_now - w->start_map_pf) / sec) : 0.0;
		double hot_pf_s = (hot_pf_now >= w->start_hot_pf) ? ((double)(hot_pf_now - w->start_hot_pf) / sec) : 0.0;
		double lua_pf_s = (lua_pf_now >= w->start_lua_pf) ? ((double)(lua_pf_now - w->start_lua_pf) / sec) : 0.0;

		if (rend_ms_s < 0.0)
			rend_ms_s = 0.0;

		RB_ProfOut(to_console, "[%s] map=%d lt=%u win=%.1fs (%s) rb=%s mode=%s active=%u q=%u dly=%u(%s) full=%u tail=%u cap=%u/%u lag_t=%u clamps=%u sw=%u/%u\n",
			tag, gamemap, leveltime, sec, reason ? reason : "periodic",
			on.enabled ? "On" : "Off", on.mode_pure ? "Pure" : "Hybrid",
			on.active ? 1u : 0u, on.q_depth, on.input_delay, on.delay_auto ? "Auto" : "Man",
			on.full_rb, on.tail_depth, on.cap, on.max_depth, on.eff_lag_tics,
			on.total_clamps, on.total_sw, on.total_rb);

		RB_ProfOut(to_console, "[%s_FRAME] fps=%.1f frame(avg=%.2fms max=%.2fms) ms/s: tryrun=%.1f rb=%.1f(oh=%.1f sw=%.1f sim=%.1f) clp=%.1f rend=%.1f hud_lua=%.1f swap=%.1f | tic_us: conf=%.0f(thk=%.0f plr=%.0f) spec=%.0f | lua_ms/s: conf=%.1f spec=%.1f hud=%.1f\n",
			tag, fps, frame_avg_ms, frame_max_ms,
			tryrun_ms_s, rb_ms_s, oh_ms_s, sw_ms_s, sim_ms_s, clp_ms_s, rend_ms_s, lua_hud_ms_s, swap_ms_s,
			conf_avg_us, conf_thk_us, conf_plr_us, spec_avg_us,
			lua_conf_ms_s, lua_spec_ms_s, lua_hud_ms_s);

		RB_ProfOut(to_console, "[%s_ARENA] map=%uKB(%s dirty=%uKB pf=%.0f/s) hot=%uKB(%s dirty=%uKB pf=%.0f/s) lua(used=%uKB live=%uKB grow=%+lldKB %s dirty=%uKB churn=%.0fKB/s pf=%.0f/s) memcpy_us_mb=%u\n",
			tag,
			(uint32_t)(map_st.used_bytes / 1024u), sst.lvl_used_fullcopy ? "FC" : "PF", sst.last_lvl_dirty_kb, map_pf_s,
			(uint32_t)(hot_st.used_bytes / 1024u), sst.hot_used_fullcopy ? "FC" : "PF", sst.last_hot_dirty_kb, hot_pf_s,
			(uint32_t)(lua_st.used_bytes / 1024u), (uint32_t)(lua_st.live_alloc_bytes / 1024u), (long long)lua_growth_kb,
			sst.lua_used_fullcopy ? "FC" : "PF", sst.last_lua_dirty_kb, lua_alloc_kb_s, lua_pf_s,
			RB_ArenaGetCachedMemcpyUsPerMB());
	}

	RB_ProfCollectTopHooks(true, RB_PROF_RANK_CPU, top_cpu, RB_PROF_LOG_TOP_CPU, &n_cpu);
	if (n_cpu > 0)
	{
		RB_ProfOut(to_console, "[%s_TOP_CPU] rank | total_ms/s (conf / spec / hud) | calls/s | allocKB/s | liveKB | pf/s | hook\n", tag);
		for (i = 0; i < n_cpu; i++)
		{
			const rb_prof_rank_item_t *it = &top_cpu[i];
			RB_ProfOut(to_console, "[%s_CPU#%u] %6.2fms/s (%5.2f / %5.2f / %5.2f) | %6.0f/s | %6.1fKB/s | %+5lldKB | %4.0fpf/s | %s\n",
				tag, i + 1u,
				(double)it->total_us / (sec * 1000.0),
				(double)it->conf_us / (sec * 1000.0),
				(double)it->spec_us / (sec * 1000.0),
				(double)it->hud_us / (sec * 1000.0),
				(double)it->calls / sec,
				(double)it->alloc_bytes / (1024.0 * sec),
				(long long)(it->live_delta / 1024),
				(double)(it->lua_pf + it->world_pf) / sec,
				it->label);
		}
	}

	RB_ProfCollectTopHooks(true, RB_PROF_RANK_MEM, top_mem, RB_PROF_LOG_TOP_MEM, &n_mem);
	if (n_mem > 0)
	{
		RB_ProfOut(to_console, "[%s_TOP_MEM] rank | allocKB/s | liveKB | lua_pf/s | w_pf/s | total_ms/s | calls/s | hook\n", tag);
		for (i = 0; i < n_mem; i++)
		{
			const rb_prof_rank_item_t *it = &top_mem[i];
			RB_ProfOut(to_console, "[%s_MEM#%u] %7.1fKB/s | %+6lldKB | %5.0flpf/s | %5.0fwpf/s | %6.2fms/s | %6.0f/s | %s\n",
				tag, i + 1u,
				(double)it->alloc_bytes / (1024.0 * sec),
				(long long)(it->live_delta / 1024),
				(double)it->lua_pf / sec,
				(double)it->world_pf / sec,
				(double)it->total_us / (sec * 1000.0),
				(double)it->calls / sec,
				it->label);
		}
	}

	RB_ProfCollectTopHooks(true, RB_PROF_RANK_PF, top_pf, RB_PROF_LOG_TOP_PF, &n_pf);
	if (n_pf > 0)
	{
		RB_ProfOut(to_console, "[%s_TOP_PF] rank | lua_pf/s | w_pf/s | allocKB/s | total_ms/s | calls/s | hook\n", tag);
		for (i = 0; i < n_pf; i++)
		{
			const rb_prof_rank_item_t *it = &top_pf[i];
			RB_ProfOut(to_console, "[%s_PF#%u] %6.0flpf/s | %5.0fwpf/s | %6.1fKB/s | %6.2fms/s | %6.0f/s | %s\n",
				tag, i + 1u,
				(double)it->lua_pf / sec,
				(double)it->world_pf / sec,
				(double)it->alloc_bytes / (1024.0 * sec),
				(double)it->total_us / (sec * 1000.0),
				(double)it->calls / sec,
				it->label);
		}
	}
}

static void RB_ProfRollHudSnapshot(uint64_t hud_win_us)
{
	const rb_prof_win_t *w = &g_prof.hud_win;
	rb_prof_hud_snap_t *s = &g_prof.hud_snap;
	double sec = (double)hud_win_us / 1000000.0;
	uint64_t lua_alloc_now = 0;
	uint32_t map_pf_now = 0, hot_pf_now = 0, lua_pf_now = 0;
	double disp_ms_s, swap_ms_s, hud_lua_ms_s, rend_ms_s;

	if (sec <= 0.01)
		return;

	RB_LuaGetProfCounters(&lua_alloc_now, NULL, NULL, NULL);
	RB_WorldGetProfFaults(&map_pf_now, &hot_pf_now, &lua_pf_now);

	s->valid = true;
	s->fps_x10 = (uint32_t)(((double)w->frames * 10.0) / sec + 0.5);
	s->frame_avg_us = (w->frames > 0) ? (uint32_t)(w->frame_us_sum / w->frames) : 0u;
	s->frame_max_us = w->frame_us_max;
	s->conf_tic_avg_us = (w->conf_tics > 0) ? (uint32_t)(w->conf_total_us / w->conf_tics) : 0u;
	s->rb_ms_per_s_x10 = (uint32_t)(((double)w->rb_loop_us / (sec * 100.0)) + 0.5);
	s->rb_oh_per_s_x10 = (uint32_t)(((double)(w->snap_us + w->restore_us) / (sec * 100.0)) + 0.5);
	s->rb_sw_per_s_x10 = (uint32_t)(((double)(w->hs_save_us + w->hs_apply_us) / (sec * 100.0)) + 0.5);
	s->rb_sim_per_s_x10 = (uint32_t)(((double)w->spec_sim_us / (sec * 100.0)) + 0.5);

	disp_ms_s = (double)w->display_us / (sec * 1000.0);
	swap_ms_s = (double)w->swap_us / (sec * 1000.0);
	hud_lua_ms_s = RB_ProfTicksToMsPerSec(w->lua_ticks[RB_PROF_B_HUD], sec);
	rend_ms_s = disp_ms_s - swap_ms_s - hud_lua_ms_s;
	if (rend_ms_s < 0.0)
		rend_ms_s = 0.0;

	s->render_ms_per_s_x10 = (uint32_t)(rend_ms_s * 10.0 + 0.5);
	s->swap_ms_per_s_x10 = (uint32_t)(swap_ms_s * 10.0 + 0.5);
	s->lua_conf_ms_s_x10 = (uint32_t)(RB_ProfTicksToMsPerSec(w->lua_ticks[RB_PROF_B_CONF], sec) * 10.0 + 0.5);
	s->lua_spec_ms_s_x10 = (uint32_t)(RB_ProfTicksToMsPerSec(w->lua_ticks[RB_PROF_B_SPEC], sec) * 10.0 + 0.5);
	s->lua_hud_ms_s_x10 = (uint32_t)(hud_lua_ms_s * 10.0 + 0.5);

	s->lua_alloc_kb_s = (lua_alloc_now >= w->start_lua_alloc_total)
		? (uint32_t)((double)(lua_alloc_now - w->start_lua_alloc_total) / (1024.0 * sec) + 0.5) : 0u;
	s->map_pf_s = (map_pf_now >= w->start_map_pf) ? (uint32_t)((double)(map_pf_now - w->start_map_pf) / sec + 0.5) : 0u;
	s->hot_pf_s = (hot_pf_now >= w->start_hot_pf) ? (uint32_t)((double)(hot_pf_now - w->start_hot_pf) / sec + 0.5) : 0u;
	s->lua_pf_s = (lua_pf_now >= w->start_lua_pf) ? (uint32_t)((double)(lua_pf_now - w->start_lua_pf) / sec + 0.5) : 0u;

	RB_ProfCollectTopHooks(false, RB_PROF_RANK_CPU, s->top_cpu, RB_PROF_HUD_TOP_CPU, &s->top_cpu_count);
	RB_ProfCollectTopHooks(false, RB_PROF_RANK_MEM, s->top_mem, RB_PROF_HUD_TOP_MEM, &s->top_mem_count);
}

void RB_ProfRecordDisplayFrame(uint32_t display_us, uint32_t swap_us)
{
	precise_t now;
	uint64_t hud_win_us, rep_win_us;

	if (!g_rb_prof_active)
		return;

	now = I_GetPreciseTime();
	if (g_prof.hud_win.start_t == 0)
		RB_ProfResetWin(&g_prof.hud_win, true, false);
	if (g_prof.rep_win.start_t == 0)
		RB_ProfResetWin(&g_prof.rep_win, false, true);

	if (g_prof.last_frame_valid && now >= g_prof.last_frame_t)
	{
		uint32_t fus = (uint32_t)RB_ProfTicksToUs((uint64_t)(now - g_prof.last_frame_t));
		if (fus < 2000000u)
		{
			g_prof.hud_win.frame_us_sum += fus;
			if (fus > g_prof.hud_win.frame_us_max)
				g_prof.hud_win.frame_us_max = fus;
			g_prof.rep_win.frame_us_sum += fus;
			if (fus > g_prof.rep_win.frame_us_max)
				g_prof.rep_win.frame_us_max = fus;
		}
	}
	g_prof.last_frame_t = now;
	g_prof.last_frame_valid = true;

	g_prof.hud_win.frames++;
	g_prof.hud_win.display_us += display_us;
	g_prof.hud_win.swap_us += swap_us;

	g_prof.rep_win.frames++;
	g_prof.rep_win.display_us += display_us;
	g_prof.rep_win.swap_us += swap_us;

	hud_win_us = (now >= g_prof.hud_win.start_t)
		? RB_ProfTicksToUs((uint64_t)(now - g_prof.hud_win.start_t)) : 0ULL;
	if (hud_win_us >= 1000000ULL)
	{
		RB_ProfRollHudSnapshot(hud_win_us);
		RB_ProfResetWin(&g_prof.hud_win, true, false);
	}

	if (cv_rb_debug.value >= 2)
	{
		rep_win_us = (now >= g_prof.rep_win.start_t)
			? RB_ProfTicksToUs((uint64_t)(now - g_prof.rep_win.start_t)) : 0ULL;
		if (rep_win_us >= RB_PROF_REPORT_PERIOD_US)
		{
			RB_ProfEmitReport("RB_PROF", "5s", false);
			RB_ProfResetWin(&g_prof.rep_win, false, true);
		}
	}
}

void RB_ProfDrawHUD(void)
{
	const rb_prof_hud_snap_t *s = &g_prof.hud_snap;
	rb_online_prof_snap_t on;
	rb_world_snap_stats_t sst;
	rb_arena_stats_t map_st, hot_st, lua_st;
	int32_t y;
	int32_t base_flags = V_SNAPTOTOP|V_SNAPTOLEFT|V_ALLOWLOWERCASE|V_MONOSPACE;
	char line[160];
	uint32_t i;

	if (cv_rb_debug.value <= 0 || dedicated || rendermode == render_none)
		return;

	// Avoid overlapping cl_movement_debug when both are enabled
	y = (cv_cl_movement_debug.value > 0 && gamestate == GS_LEVEL && client && netgame) ? 36 : 4;

	RB_OnlineGetProfSnapshot(&on);
	RB_WorldGetSnapStats(&sst);
	RB_LevelGetArenaStats(&map_st);
	RB_HotGetArenaStats(&hot_st);
	RB_LuaGetArenaStats(&lua_st);

	// Line 1: Rollback state, FPS, input delay, cap, effective lag
	{
		int32_t col = 0;
		if (on.enabled && on.q_depth > 0 && (on.cap == 0 || on.eff_lag_tics >= 3u))
			col = V_REDMAP;
		else if (on.enabled && on.total_clamps > 0 && on.cap < on.q_depth)
			col = V_YELLOWMAP;
		else if (on.active)
			col = V_GREENMAP;

		snprintf(line, sizeof(line),
			"RB:%s/%s %s FPS:%u.%u(%.1f/%.1fms) q:%u d:%u(%s) rb:%u+%u cap:%u/%u lag:%ut%s",
			on.enabled ? "ON" : "OFF",
			on.mode_pure ? "Pure" : "Hyb",
			on.active ? "ACT" : "IDLE",
			s->fps_x10 / 10u, s->fps_x10 % 10u,
			(double)s->frame_avg_us / 1000.0, (double)s->frame_max_us / 1000.0,
			on.q_depth, on.input_delay, on.delay_auto ? "A" : "M",
			on.full_rb, on.tail_depth, on.cap, on.max_depth, on.eff_lag_tics,
			(cv_rb_debug.value >= 2) ? " [LOG]" : "");
		V_DrawSmallString(4, y, base_flags|col, line);
		y += 6;
	}

	// Line 2: Per-second CPU budget split (ms spent per 1000ms wall second)
	{
		snprintf(line, sizeof(line),
			"ms/s RB:%u.%u(oh:%u.%u sw:%u.%u sim:%u.%u) Rnd:%u.%u Lua:%u.%u/%u.%u/%u.%u tic:%uus",
			s->rb_ms_per_s_x10 / 10u, s->rb_ms_per_s_x10 % 10u,
			s->rb_oh_per_s_x10 / 10u, s->rb_oh_per_s_x10 % 10u,
			s->rb_sw_per_s_x10 / 10u, s->rb_sw_per_s_x10 % 10u,
			s->rb_sim_per_s_x10 / 10u, s->rb_sim_per_s_x10 % 10u,
			s->render_ms_per_s_x10 / 10u, s->render_ms_per_s_x10 % 10u,
			s->lua_conf_ms_s_x10 / 10u, s->lua_conf_ms_s_x10 % 10u,
			s->lua_spec_ms_s_x10 / 10u, s->lua_spec_ms_s_x10 % 10u,
			s->lua_hud_ms_s_x10 / 10u, s->lua_hud_ms_s_x10 % 10u,
			s->conf_tic_avg_us);
		V_DrawSmallString(4, y, base_flags, line);
		y += 6;
	}

	// Line 3: Arenas, Lua growth/churn, page faults, memcpy probe
	{
		int64_t lua_grow_kb = (on.snap_lua_used_bytes > 0)
			? (((int64_t)lua_st.used_bytes - (int64_t)on.snap_lua_used_bytes) / 1024) : 0;
		int32_t col = (lua_grow_kb > 512 || sst.lua_used_fullcopy) ? V_REDMAP
			: ((lua_grow_kb > 128) ? V_YELLOWMAP : 0);

		snprintf(line, sizeof(line),
			"Mem map:%uK(%s) hot:%uK(%s) lua:%uK(%s %+lldK) +%uK/s pf:%u/%u/%u mc:%u",
			(uint32_t)(map_st.used_bytes / 1024u), sst.lvl_used_fullcopy ? "FC" : "PF",
			(uint32_t)(hot_st.used_bytes / 1024u), sst.hot_used_fullcopy ? "FC" : "PF",
			(uint32_t)(lua_st.used_bytes / 1024u), sst.lua_used_fullcopy ? "FC" : "PF",
			(long long)lua_grow_kb,
			s->lua_alloc_kb_s,
			s->map_pf_s, s->hot_pf_s, s->lua_pf_s,
			RB_ArenaGetCachedMemcpyUsPerMB());
		V_DrawSmallString(4, y, base_flags|col, line);
		y += 7;
	}

	if (!s->valid)
	{
		V_DrawSmallString(4, y, base_flags|V_GRAYMAP, "BLua profiler: collecting first 1s sample...");
		return;
	}

	// Top BLua hooks by CPU (ms per second, split C/S/H + alloc KB/s)
	if (s->top_cpu_count > 0)
	{
		V_DrawSmallString(4, y, base_flags|V_AQUAMAP, "Top BLua CPU (ms/s  C/S/H  allocK/s  pf/s):");
		y += 6;
		for (i = 0; i < s->top_cpu_count; i++)
		{
			const rb_prof_rank_item_t *it = &s->top_cpu[i];
			double tot_ms = (double)it->total_us / 1000.0;
			int32_t col = (tot_ms >= 50.0) ? V_REDMAP : ((tot_ms >= 15.0) ? V_YELLOWMAP : 0);
			snprintf(line, sizeof(line), " %5.1f (%4.1f/%4.1f/%4.1f) %4.0fK %3llupf %s",
				tot_ms,
				(double)it->conf_us / 1000.0,
				(double)it->spec_us / 1000.0,
				(double)it->hud_us / 1000.0,
				(double)it->alloc_bytes / 1024.0,
				(unsigned long long)(it->lua_pf + it->world_pf),
				it->label);
			V_DrawSmallString(4, y, base_flags|col, line);
			y += 6;
		}
	}

	// Top BLua hooks by Lua memory churn / growth (alloc KB/s + net live KB)
	if (s->top_mem_count > 0)
	{
		y += 1;
		V_DrawSmallString(4, y, base_flags|V_AQUAMAP, "Top BLua Mem (allocK/s  netK  lpf/s):");
		y += 6;
		for (i = 0; i < s->top_mem_count; i++)
		{
			const rb_prof_rank_item_t *it = &s->top_mem[i];
			double ak = (double)it->alloc_bytes / 1024.0;
			int32_t col = (ak >= 200.0 || it->live_delta >= 64 * 1024) ? V_REDMAP
				: ((ak >= 50.0) ? V_YELLOWMAP : 0);
			snprintf(line, sizeof(line), " %6.1fK/s %+5lldK %4llulpf %s",
				ak,
				(long long)(it->live_delta / 1024),
				(unsigned long long)it->lua_pf,
				it->label);
			V_DrawSmallString(4, y, base_flags|col, line);
			y += 6;
		}
	}
}

uint32_t RB_ProfGetLastFpsX10(void)
{
	return g_prof.hud_snap.fps_x10;
}

void RB_ProfOnDebugChange(void)
{
	dboolean now_active = (cv_rb_debug.value > 0);

	if (now_active && !g_rb_prof_active)
	{
		g_prof.stack_depth = 0;
		g_prof.stack_overflow_depth = 0;
		g_prof.last_frame_valid = false;
		memset(&g_prof.hud_snap, 0, sizeof(g_prof.hud_snap));
		RB_ProfResetWin(&g_prof.hud_win, true, false);
		RB_ProfResetWin(&g_prof.rep_win, false, true);
		g_rb_prof_active = true;
	}
	else if (!now_active && g_rb_prof_active)
	{
		if (g_prof.rep_win.frames > 0 && !RB_IsSpeculative())
			RB_ProfEmitReport("RB_PROF", "off", false);
		g_rb_prof_active = false;
		g_prof.stack_depth = 0;
		g_prof.stack_overflow_depth = 0;
		g_prof.last_frame_valid = false;
	}
}

void RB_ProfOnLuaStateReset(void)
{
	if (g_rb_prof_active && cv_rb_debug.value >= 2 && g_prof.rep_win.frames > 0 && !RB_IsSpeculative())
		RB_ProfEmitReport("RB_PROF", "lua_reset", false);

	free(g_prof.hooks);
	g_prof.hooks = NULL;
	g_prof.hooks_cap = 0;
	g_prof.hooks_max_id = 0;
	g_prof.stack_depth = 0;
	g_prof.stack_overflow_depth = 0;
	memset(&g_prof.hud_snap, 0, sizeof(g_prof.hud_snap));
	if (g_rb_prof_active)
	{
		RB_ProfResetWin(&g_prof.hud_win, false, false);
		RB_ProfResetWin(&g_prof.rep_win, false, false);
	}
}

void RB_ProfOnMapReset(const char *reason)
{
	if (!g_rb_prof_active)
		return;

	if (cv_rb_debug.value >= 2 && !RB_IsSpeculative())
	{
		precise_t now = I_GetPreciseTime();
		uint64_t win_us = (now >= g_prof.rep_win.start_t)
			? RB_ProfTicksToUs((uint64_t)(now - g_prof.rep_win.start_t)) : 0ULL;
		if (win_us >= 1000000ULL && (g_prof.rep_win.frames > 0 || g_prof.rep_win.conf_tics > 0))
			RB_ProfEmitReport("RB_PROF", reason ? reason : "map_reset", false);
	}

	g_prof.last_frame_valid = false;
	RB_ProfResetWin(&g_prof.hud_win, true, false);
	RB_ProfResetWin(&g_prof.rep_win, false, true);
}

static void Command_RBProfile_f(void)
{
	if (COM_Argc() >= 2 && stricmp(COM_Argv(1), "reset") == 0)
	{
		g_prof.last_frame_valid = false;
		memset(&g_prof.hud_snap, 0, sizeof(g_prof.hud_snap));
		RB_ProfResetWin(&g_prof.hud_win, true, false);
		RB_ProfResetWin(&g_prof.rep_win, false, true);
		CONS_Printf("[RB_PROF] Profiler accumulators reset.\n");
		return;
	}

	if (!g_rb_prof_active)
	{
		CONS_Printf("[RB_PROF] Profiler is currently OFF. Run \"rb_debug 1\" (HUD) or \"rb_debug 2\" (HUD + auto 5s log) first, then run \"rb_profile\" anytime to dump.\n");
		return;
	}

	RB_ProfEmitReport("RB_PROF", "manual", true);
}

void RB_ProfRegisterVars(void)
{
	COM_AddCommand("rb_profile", Command_RBProfile_f);
}
