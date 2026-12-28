// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 1993-1996 by id Software, Inc.
// Copyright (C) 1998-2000 by DooM Legacy Team.
// Copyright (C) 1999-2020 by Sonic Team Junior.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  z_zone.h
/// \brief Zone Memory Allocation, perhaps NeXT ObjectiveC inspired

#ifndef __Z_ZONE__
#define __Z_ZONE__

#include <stdio.h>
#include "doomtype.h"
#include "doomdef.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __GNUC__ // __attribute__ ((X))
#if (__GNUC__ > 4) || (__GNUC__ == 4 && (__GNUC_MINOR__ >= 3 || (__GNUC_MINOR__ == 2 && __GNUC_PATCHLEVEL__ >= 5)))
#define FUNCALLOC(X) __attribute__((alloc_size(X)))
#endif // odd, it is documented in GCC 4.3.0 but it exists in 4.2.4, at least
#endif

#ifndef FUNCALLOC
#define FUNCALLOC(x)
#endif

//#define ZDEBUG

//
// Purge tags
//
// Now they are an enum! -- Monster Iestyn 15/02/18
//
typedef enum
{
	// Tags < PU_LEVEL are not purged until freed explicitly.
	PU_STATIC                = 0, // static entire execution time
	PU_LUA, // static entire execution time -- used by lua so it doesn't get caught in loops forever
	PU_PERFSTATS, // static between changes to ps_samplesize cvar

	PU_SOUND, // static while playing
	PU_MUSIC, // static while playing

	PU_PATCH, // static entire execution time
	PU_PATCH_LOWPRIORITY, // lower priority patch, static until level exited
	PU_PATCH_ROTATED, // rotated patch, static until level exited or WAD added
	PU_PATCH_WRITECOMPOSITE, // Rotated patch generated with `writecompositesprites`, freed after export
	PU_PATCH_DATA, // patch data, lifetime depends on the patch that owns it
	PU_SPRITE, // sprite patch, static until WAD added
	PU_HUDGFX, // HUD patch, static until WAD added

	PU_HWRPATCHINFO, // Hardware GLPatch_t struct for OpenGL texture cache
	PU_HWRPATCHCOLMIPMAP, // Hardware GLMipmap_t struct colormap variation of patch
	PU_HWRMODELTEXTURE, // Hardware model texture

	PU_HWRCACHE, // static until unlocked
	PU_CACHE, // static until unlocked

	// Tags s.t. PU_LEVEL <= tag < PU_PURGELEVEL are purged at level start
	PU_LEVEL, // rollback-tracked mostly-static map geometry (g_map_arena)
	PU_LEVEL_HOT, // rollback-tracked per-tick dynamic heap: pools, blocknodes, interpolators (g_hot_arena)
	PU_LEVSPEC, // rollback-tracked special thinker in a level (g_hot_arena)
	PU_LEVEL_RENDER, // non-gameplay level renderer/texture/WAD cache (purged at level start, outside rollback arenas)
	PU_HWRPLANE, // if ZPLANALLOC is enabled in hw_bsp.c, this is used to alloc polygons for OpenGL

	// Tags >= PU_PURGELEVEL are purgable whenever needed
	PU_PURGELEVEL, // Note: this is never actually used as a tag
	PU_CACHE_UNLOCKED, // Note: unused
	PU_HWRCACHE_UNLOCKED, // 'unlocked' PU_HWRCACHE memory:
									// 'second-level' cache for graphics
									// stored in hardware format and downloaded as needed
	PU_HWRMODELTEXTURE_UNLOCKED, // 'unlocked' PU_HWRMODELTEXTURE memory

	NUM_PURGETAGS
} ATTRPACK purgetag_e;

//
// Zone memory initialisation
//
void Z_Init(void);

//
// Zone memory allocation
//

// Z_Free and alloc with alignment, automatically checks for NULL.
#define Z_Free(p)                 Z_Free2(p, __FILE__, __LINE__)
#define Z_MallocAlign(s,t,u,a)    Z_Malloc2(s, t, u, a, __FILE__, __LINE__)
#define Z_CallocAlign(s,t,u,a)    Z_Calloc2(s, t, u, a, __FILE__, __LINE__)
#define Z_ReallocAlign(p,s,t,u,a) Z_Realloc2(p,s, t, u, a, __FILE__, __LINE__)
void Z_Free2(void *ptr, const char *file, int32_t line);
void *Z_Malloc2(size_t size, int32_t tag, void *user, int32_t alignbits, const char *file, int32_t line) FUNCALLOC(1);
void *Z_Calloc2(size_t size, int32_t tag, void *user, int32_t alignbits, const char *file, int32_t line) FUNCALLOC(1);
void *Z_Realloc2(void *ptr, size_t size, int32_t tag, void *user, int32_t alignbits, const char *file, int32_t line) FUNCALLOC(2);

// Alloc with standard alignment
#define Z_Malloc(s,t,u)    Z_MallocAlign(s, t, u, sizeof(void *))
#define Z_Calloc(s,t,u)    Z_CallocAlign(s, t, u, sizeof(void *))
#define Z_Realloc(p,s,t,u) Z_ReallocAlign(p, s, t, u, sizeof(void *))

// Free all memory by tag
// these don't give line numbers currently though
// (perhaps this should be changed in future?)
#define Z_FreeTag(tagnum) Z_FreeTags(tagnum, tagnum)
void Z_FreeTags(int32_t lowtag, int32_t hightag);

// Iterate memory by tag
#define Z_IterateTag(tagnum, func) Z_IterateTags(tagnum, tagnum, func)
void Z_IterateTags(int32_t lowtag, int32_t hightag, dboolean (*iterfunc)(void *));

//
// Utility functions
//
void Z_CheckMemCleanup(void);
void Z_CheckHeap(int32_t i);

//
// Zone memory modification
//
// enable PARANOIA to get the file + line the functions were called from
//
#ifdef PARANOIA
#define Z_ChangeTag(p,t) Z_ChangeTag2(p, t, __FILE__, __LINE__)
#define Z_SetUser(p,u)   Z_SetUser2(p, u, __FILE__, __LINE__)
void Z_ChangeTag2(void *ptr, int32_t tag, const char *file, int32_t line);
void Z_SetUser2(void *ptr, void **newuser, const char *file, int32_t line);
#else
void Z_ChangeTag(void *ptr, int32_t tag);
void Z_SetUser(void *ptr, void **newuser);
#endif

//
// Zone memory usage
//
// Note: These give the memory used in bytes,
// shift down by 10 to convert to KB
//
#define Z_TagUsage(tagnum) Z_TagsUsage(tagnum, tagnum)
size_t Z_TagsUsage(int32_t lowtag, int32_t hightag);
#define Z_TotalUsage() Z_TagsUsage(0, NUM_PURGETAGS-1)

//
// Miscellaneous functions
//
char *Z_StrDup(const char *in);
#define Z_Unlock(p) (void)p // TODO: remove this now that NDS code has been removed

// for use with CLEANUP macro
FUNCINLINE static ATTRINLINE void Z_Pfree(void *p)
{
	Z_Free(*(void **)p);
}

FUNCINLINE static ATTRINLINE void pfree(void *p)
{
	free(*(void **)p);
}

//
// Specialty allocation functions
//
size_t Z_LevelPoolUsage(void);
void *Z_LevelPoolMalloc(size_t size);
void *Z_LevelPoolCalloc(size_t size);
void Z_LevelPoolFree(void *p, size_t size);

// Rollback snapshot state for PU_LEVEL/PU_LEVEL_HOT/PU_LEVSPEC headlists and level pool headers
typedef struct rb_zone_level_state_s
{
	uint8_t head_level[96];
	uint8_t head_level_hot[96];
	uint8_t head_levspec[96];
	void *pool_first_chunk[4];
	void *pool_head[4];
	size_t pool_alloc_blocks[4];
} rb_zone_level_state_t;

void Z_RB_SaveLevelState(rb_zone_level_state_t *out);
void Z_RB_RestoreLevelState(const rb_zone_level_state_t *in);

#ifdef __cplusplus
} // extern "C"
#endif

#endif
