// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 2006      by Graue.
// Copyright (C) 2006-2020 by Sonic Team Junior.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  z_zone.c
/// \brief Zone memory allocation.
///        This file does zone memory allocation. Each allocation is done with a
///        tag, and this file keeps track of all the allocations made. Later, you
///        can purge everything with a given tag.
///
///        Some tags (PU_CACHE, for example) may be automatically purged whenever
///        the space is needed, so memory allocated with these tags is no longer
///        guaranteed to be valid after another call to Z_Malloc().
///
///        The original implementation allocated a large block (48 MB, as of the
///        last version of SRB2 that did this) upfront, and Z_Malloc() carved
///        pieces out of that. Unfortunately, this had the effect of masking a
///        lot of read/write past end of buffer type bugs which we have since
///        caught with this direct-malloc version. We also suspected that SRB2's
///        allocator was fragmenting badly. Finally, this version is a bit
///        simpler (about half the lines of code).

#include <stddef.h>
#include <stdalign.h>

//#include <tracy/tracy/TracyC.h>

#include "core/memory.h"
#include "doomdef.h"
#include "doomstat.h"
#include "r_patch.h"
#include "r_picformats.h"
#include "i_system.h" // I_GetFreeMem
#include "i_video.h" // rendermode
#include "z_zone.h"
#include "lua_script.h"
#include "i_threads.h"
#include "rb_rollback.h"

#include <tracy/tracy/TracyC.h>

#ifdef HWRENDER
#include "hardware/hw_main.h" // For hardware memory info
#endif

#ifdef HAVE_VALGRIND
#include "valgrind.h"
static dboolean Z_calloc = false;
#endif

#define ZONEID 0xa441d13d

typedef struct memblock_s
{
	void **user;
	int32_t tag; // purgelevel
	uint32_t id; // Should be ZONEID

	size_t size; // including the header and blocks
	size_t realsize; // size of real data only

	const char *ownerfile;
	int32_t ownerline;

	struct memblock_s *next, *prev;
} memblock_t;

#define ALIGNPAD (((sizeof (memblock_t) + (alignof (max_align_t) - 1)) & ~(alignof (max_align_t) - 1)) - sizeof (memblock_t))
#define MEMORY(x) (void *)((uintptr_t)(x) + sizeof(memblock_t) + ALIGNPAD)
#define MEMBLOCK(x) (memblock_t *)((uintptr_t)(x) - ALIGNPAD - sizeof(memblock_t))

static I_mutex alloc_mutex;

// both the head and tail of the zone memory block list
static memblock_t headlist[NUM_PURGETAGS];

static constexpr size_t kLevelLargePoolBlockSize = sizeof(mobj_t);
static constexpr size_t kLevelMedPoolBlockSize = sizeof(precipmobj_t);
static constexpr size_t kLevelSmallPoolBlockSize = 128;
static constexpr size_t kLevelTinyPoolBlockSize = 64;

static srb2::PoolAllocator g_level_large_pool { kLevelLargePoolBlockSize, 1024, PU_LEVEL_HOT };
static srb2::PoolAllocator g_level_med_pool { kLevelMedPoolBlockSize, 1024, PU_LEVEL_HOT };
static srb2::PoolAllocator g_level_small_pool { kLevelSmallPoolBlockSize, 4096, PU_LEVEL_HOT };
static srb2::PoolAllocator g_level_tiny_pool { kLevelTinyPoolBlockSize, 8192, PU_LEVEL_HOT };

//
// Function prototypes
//
static void Command_Memfree_f(void);
static void Command_Memdump_f(void);

// --------------------------
// Zone memory initialisation
// --------------------------

/** Initialises zone memory.
  * Used at game startup.
  *
  * \sa I_GetFreeMem, Command_Memfree_f, Command_Memdump_f
  */
void Z_Init(void)
{
	uint32_t total, memfree;
	size_t i;

	memset(&headlist, 0x00, sizeof(headlist));


	for (i = 0; i < NUM_PURGETAGS; i++)
	{
		headlist[i].next = headlist[i].prev = &headlist[i];
	}

	memfree = I_GetFreeMem(&total)>>20;
	CONS_Printf("System memory: %uMB - Free: %uMB\n", total>>20, memfree);

	// Note: This allocates memory. Watch out.
	COM_AddCommand("memfree", Command_Memfree_f);
	COM_AddCommand("memdump", Command_Memdump_f);
}


// ----------------------
// Zone memory allocation
// ----------------------

/** Frees allocated memory.
  *
  * \param ptr A pointer to allocated memory,
  *             assumed to have been allocated with Z_Malloc/Z_Calloc.
  * 			These free functions also automatically check for NULL!
  * \sa Z_FreeTags
  */
void Z_Free2(void *ptr, const char *file, int32_t line)
{
	memblock_t *block;

	if (ptr == NULL)
		return;

	I_lock_mutex(&alloc_mutex);

/*
// Sal: There's a print exactly like this just below?
#ifdef ZDEBUG
	CONS_Debug(DBG_MEMORY, "Z_Free %s:%d\n", file, line);
#endif
*/

	block = MEMBLOCK(ptr);
#ifdef PARANOIA
	if (block->id != ZONEID)
		I_Error("Z_Free at %s:%d: wrong id", file, line);
#endif

	// Write every Z_Free call to a debug file.
	CONS_Debug(DBG_MEMORY, "Z_Free at %s:%d\n", file, line);

	// anything that isn't by lua gets passed to lua just in case.
	if (block->tag != PU_LUA)
		LUA_InvalidateUserdata(ptr);

	// TODO: if zdebugging, make sure no other block has a user
	// that is about to be freed.

	// Clear the user's mark.
	if (block->user != NULL)
		*block->user = NULL;

#ifdef HAVE_VALGRIND
	VALGRIND_DESTROY_MEMPOOL(block);
#endif
	block->prev->next = block->next;
	block->next->prev = block->prev;
	TracyCFree(block);
	const bool in_hot_arena = RB_HotArenaOwnsPtr(block);
	const bool in_map_arena = (!in_hot_arena && RB_LevelArenaOwnsPtr(block));
	I_unlock_mutex(alloc_mutex);

	if (in_hot_arena)
		RB_HotArenaFree(block);
	else if (in_map_arena)
		RB_LevelArenaFree(block);
	else
		free(block);
}

/** malloc() that doesn't accept failure.
  *
  * \param size Amount of memory to be allocated, in bytes.
  * \return A pointer to the allocated memory.
  */
static void *xm(size_t size)
{
	const size_t padedsize = size+sizeof (size_t);
	void *p;

	if (padedsize < size)/* overflow check */
		I_Error("You are allocating memory too large!");
	p = malloc(padedsize);

	if (p == NULL)
	{
		// Oh crumbs: we're out of heap. Try purging the cache and reallocating.
		Z_FreeTags(PU_PURGELEVEL, NUM_PURGETAGS-1);
		p = malloc(padedsize);

		if (p == NULL)
		{
			I_Error("Out of memory allocating %s bytes", sizeu1(size));
		}
	}

	return p;
}

/** The Z_MallocAlign function.
  * Allocates a block of memory, adds it to a linked list so we can keep track of it.
  *
  * \param size Amount of memory to be allocated, in bytes.
  * \param tag Purge tag.
  * \param user The address of a pointer to the memory to be allocated.
  *             When the memory is freed by Z_Free later,
  *             the pointer at this address will then be automatically set to NULL.
  * \param alignbits The alignment of the memory to be allocated, in bits. Can be 0.
  * \note You can pass Z_Malloc() a NULL user if the tag is less than PU_PURGELEVEL.
  * \sa Z_CallocAlign, Z_ReallocAlign
  */
void *Z_Malloc2(size_t size, int32_t tag, void *user, int32_t alignbits,
	const char *file, int32_t line)
{
	memblock_t *block;
	void *ptr;

	(void)(alignbits); // no longer used, so silence warnings. TODO we should figure out a solution for this

#ifdef ZDEBUG
	CONS_Debug(DBG_MEMORY, "Z_Malloc %s:%d\n", file, line);
#endif

	const size_t alloc_bytes = sizeof (memblock_t) + ALIGNPAD + size;
	if ((tag == PU_LEVEL_HOT || tag == PU_LEVSPEC) && RB_HotArenaEnabled())
	{
		block = (memblock_t*)RB_HotArenaAlloc(alloc_bytes);
		if (block == NULL)
			I_Error("Out of hot level rollback arena memory allocating %s bytes", sizeu1(size));
	}
	else if (tag == PU_LEVEL && RB_LevelArenaEnabled())
	{
		block = (memblock_t*)RB_LevelArenaAlloc(alloc_bytes);
		if (block == NULL)
			I_Error("Out of level rollback arena memory allocating %s bytes", sizeu1(size));
	}
	else
	{
		block = (memblock_t*)xm(alloc_bytes);
	}
	//TracyCAlloc(block, sizeof (memblock_t) + ALIGNPAD + size);
	ptr = MEMORY(block);
	I_Assert((intptr_t)ptr % alignof (max_align_t) == 0);

	I_lock_mutex(&alloc_mutex);

	block->next = headlist[tag].next;
	block->prev = &headlist[tag];
	headlist[tag].next = block;
	block->next->prev = block;

	block->tag = tag;
	block->user = NULL;
	block->ownerline = line;
	block->ownerfile = file;
	block->size = sizeof (memblock_t) + size;
	block->realsize = size;

#ifdef HAVE_VALGRIND
	VALGRIND_CREATE_MEMPOOL(block, size, Z_calloc);
	Z_calloc = false;
#endif

	block->id = ZONEID;

	I_unlock_mutex(alloc_mutex);

	if (user != NULL)
	{
		block->user = (void**)user;
		*(void **)user = ptr;
	}
	else if (tag >= PU_PURGELEVEL)
		I_Error("Z_Malloc: attempted to allocate purgable block "
			"(size %s) with no user", sizeu1(size));

	return ptr;
}

/** The Z_CallocAlign function.
  * Allocates a block of memory, adds it to a linked list so we can keep track of it.
  * Unlike Z_MallocAlign, this also initialises the bytes to zero.
  *
  * \param size Amount of memory to be allocated, in bytes.
  * \param tag Purge tag.
  * \param user The address of a pointer to the memory to be allocated.
  *             When the memory is freed by Z_Free later,
  *             the pointer at this address will then be automatically set to NULL.
  * \param alignbits The alignment of the memory to be allocated, in bits. Can be 0.
  * \note You can pass Z_Calloc() a NULL user if the tag is less than PU_PURGELEVEL.
  * \sa Z_MallocAlign, Z_ReallocAlign
  */
void *Z_Calloc2(size_t size, int32_t tag, void *user, int32_t alignbits, const char *file, int32_t line)
{
#ifdef HAVE_VALGRIND
	Z_calloc = true;
#endif
	return memset(Z_Malloc2    (size, tag, user, alignbits, file, line), 0, size);
}

/** The Z_ReallocAlign function.
  * Reallocates a block of memory with a new size.
  *
  * \param ptr A pointer to allocated memory,
  *             assumed to have been allocated with Z_Malloc/Z_Calloc.
  *             If NULL, this function instead acts as a wrapper for Z_CallocAlign.
  * \param size New size of memory block, in bytes.
  *             If zero, then the memory is freed and NULL is returned.
  * \param tag New purge tag.
  * \param user The address of a pointer to the memory to be reallocated.
  *             This can be a different user to the one originally assigned to the memory block.
  * \param alignbits The alignment of the memory to be allocated, in bits. Can be 0.
  * \return A pointer to the reallocated memory. Can be NULL if memory was freed.
  * \note You can pass Z_Realloc() a NULL user if the tag is less than PU_PURGELEVEL.
  * \sa Z_MallocAlign, Z_CallocAlign
  */
void *Z_Realloc2(void *ptr, size_t size, int32_t tag, void *user, int32_t alignbits, const char *file, int32_t line)
{
	void *rez;
	memblock_t *block;
	size_t copysize;

#ifdef ZDEBUG
	CONS_Debug(DBG_MEMORY, "Z_Realloc %s:%d\n", file, line);
#endif

	if (!size)
	{
		Z_Free(ptr);
		return NULL;
	}

	if (!ptr)
	{
		return Z_Calloc2(size, tag, user, alignbits, file , line);
	}

	block = MEMBLOCK(ptr);
#ifdef PARANOIA
	if (block->id != ZONEID)
		I_Error("Z_ReallocAlign at %s:%d: wrong id", file, line);
#endif

	if (block == NULL)
		return NULL;

	// Write every Z_Realloc call to a debug file.
	DEBFILE(va("Z_Realloc at %s:%d\n", file, line));
	rez = Z_Malloc2(size, tag, user, alignbits, file, line);

	if (size < block->realsize)
		copysize = size;
	else
		copysize = block->realsize;

	memcpy(rez, ptr, copysize);

	Z_Free2(ptr, file, line);

	// Need to set the user in case the old block had the same one, in
	// which case the Z_Free will just have NULLed it out.
	if (user)
		*((void**)user) = rez;

	if (size > copysize)
		memset((char*)rez+copysize, 0x00, size-copysize);

	return rez;
}

/** Frees all memory for a given set of tags.
  *
  * \param lowtag The lowest tag to consider.
  * \param hightag The highest tag to consider.
  */
void Z_FreeTags(int32_t lowtag, int32_t hightag)
{
	memblock_t *block, *next;
	int32_t i;
	TracyCZone(__zone, true);

	// [Rollback] Root lifecycle boundary: never free level pools/blocks while rollback arenas are armed.
	if (((PU_LEVEL >= lowtag && PU_LEVEL <= hightag)
			|| (PU_LEVEL_HOT >= lowtag && PU_LEVEL_HOT <= hightag)
			|| (PU_LEVSPEC >= lowtag && PU_LEVSPEC <= hightag))
		&& !RB_IsSpeculative()
		&& (RB_OnlineIsSpeculating() || RB_WorldSnapshotActive()))
	{
		RB_OnlineReset();
	}

	Z_CheckHeap(420);

	// First, release all pools, since they can make allocations in zones.
	if ((PU_LEVEL >= lowtag && PU_LEVEL <= hightag)
		|| (PU_LEVEL_HOT >= lowtag && PU_LEVEL_HOT <= hightag))
	{
		g_level_large_pool.release();
		g_level_med_pool.release();
		g_level_small_pool.release();
		g_level_tiny_pool.release();
	}

	{
		TracyCZoneN(__zone, "Z_Free Blocks", true);
		for (i = lowtag; i <= hightag; i++)
		{
			for (block = headlist[i].next; block != &headlist[i]; block = next)
			{
				next = block->next; // get link before freeing

				Z_Free(MEMORY(block));
			}
		}
		TracyCZoneEnd(__zone);
	}

	if (PU_LEVEL >= lowtag && PU_LEVEL <= hightag
		&& headlist[PU_LEVEL].next == &headlist[PU_LEVEL]
		&& headlist[PU_LEVEL_HOT].next == &headlist[PU_LEVEL_HOT]
		&& headlist[PU_LEVSPEC].next == &headlist[PU_LEVSPEC])
	{
		RB_LevelArenaReset();
	}
	TracyCZoneEnd(__zone);
}

/** Iterates through all memory for a given set of tags.
  *
  * \param lowtag The lowest tag to consider.
  * \param hightag The highest tag to consider.
  * \param iterfunc The iterator function.
  */
void Z_IterateTags(int32_t lowtag, int32_t hightag, dboolean (*iterfunc)(void *))
{
	memblock_t *block, *next;
	TracyCZone(__zone, true);
	int32_t i;

	if (!iterfunc)
		I_Error("Z_IterateTags: no iterator function was given");

	for (i = lowtag; i <= hightag; i++)
	{
		for (block = headlist[i].next; block != &headlist[i]; block = next)
		{
			next = block->next; // get link before possibly freeing

			void *mem = MEMORY(block);
			dboolean free = iterfunc(mem);

			if (free)
				Z_Free(mem);
		}
	}
	TracyCZoneEnd(__zone);
}

// -----------------
// Utility functions
// -----------------

// starting value of nextcleanup
#define CLEANUPCOUNT 2000

// number of function calls left before next cleanup
static int32_t nextcleanup = CLEANUPCOUNT;

/** This was in Z_Malloc, but was freeing data at
  * unsafe times. Now it is only called when it is safe
  * to cleanup memory.
  *
  * \todo Currently blocks >= PU_PURGELEVEL are freed every
  *       CLEANUPCOUNT. It might be better to keep track of
  *       the total size of all purgable memory and free it when the
  *       size exceeds some value.
  */
void Z_CheckMemCleanup(void)
{
	if (nextcleanup-- == 0)
	{
		nextcleanup = CLEANUPCOUNT;
		Z_FreeTags(PU_PURGELEVEL, NUM_PURGETAGS-1);
	}
}


/** Checks the heap, as well as the memhdr_ts, for any corruption or
  * other problems.
  * \param i Identifies from where in the code Z_CheckHeap was called.
  * \author Graue <graue@oceanbase.org>
  */
void Z_CheckHeap(int32_t i)
{
	memblock_t *block;
	uint32_t blocknumon = 0;
	int32_t j;
	void *given;
	TracyCZone(__zone, true);

	for (j = 0; j < NUM_PURGETAGS; j++)
	{
		for (block = headlist[j].next; block != &headlist[j]; block = block->next)
		{
			blocknumon++;
			given = MEMORY(block);
#ifdef ZDEBUG
			CONS_Debug(DBG_MEMORY, "block %u owned by %s:%d\n",
				blocknumon, block->ownerfile, block->ownerline);
#endif
#ifdef HAVE_VALGRIND
			if (RUNNING_ON_VALGRIND && !VALGRIND_MEMPOOL_EXISTS(block))
			{
				I_Error("Z_CheckHeap %d: block %u"
					"(owned by %s:%d)"
					" should not exist", i, blocknumon,
					block->ownerfile, block->ownerline
				);
			}
#endif
			if (block->user != NULL && *(block->user) != given)
			{
				I_Error("Z_CheckHeap %d: block %u"
					"(owned by %s:%d)"
					" doesn't have a proper user", i, blocknumon,
					block->ownerfile, block->ownerline
				);
			}
			if (block->next->prev != block)
			{
				I_Error("Z_CheckHeap %d: block %u"
					"(owned by %s:%d)"
					" lacks proper backlink", i, blocknumon,
					block->ownerfile, block->ownerline
				);
			}
			if (block->prev->next != block)
			{
				I_Error("Z_CheckHeap %d: block %u"
					"(owned by %s:%d)"
					" lacks proper forward link", i, blocknumon,
					block->ownerfile, block->ownerline
				);
			}
			if (block->id != ZONEID)
			{
				I_Error("Z_CheckHeap %d: block %u"
					"(owned by %s:%d)"
					" have the wrong ID", i, blocknumon,
					block->ownerfile, block->ownerline
				);
			}

			if (block->tag != j)
			{
				I_Error("Z_CheckHeap %d: block %u"
					"(owned by %s:%d)"
					" block is contained in the wrong headlist (got: %d expected: %d)", i, blocknumon,
					block->ownerfile, block->ownerline , block->tag, j
				);
			}
		}
	}

	TracyCZoneEnd(__zone);
}

// ------------------------
// Zone memory modification
// ------------------------

/** Changes a memory block's purge tag.
  *
  * \param ptr A pointer to allocated memory,
  *             assumed to have been allocated with Z_Malloc/Z_Calloc.
  * \param tag The new tag.
  * \sa Z_SetUser
  */
#ifdef PARANOIA
void Z_ChangeTag2(void *ptr, int32_t tag, const char *file, int32_t line)
#else
void Z_ChangeTag(void *ptr, int32_t tag)
#endif
{
	memblock_t *block;

	if (ptr == NULL)
		return;

	block = MEMBLOCK(ptr);

#ifdef PARANOIA
	if (block->id != ZONEID) I_Error("Z_ChangeTag at %s:%d: wrong id", file, line);
#endif
	I_Assert(!RB_LevelArenaOwnsPtr(block) && !RB_HotArenaOwnsPtr(block));

	if (tag >= PU_PURGELEVEL && block->user == NULL)
		I_Error("Internal memory management error: "
			"tried to make block purgable but it has no owner");

	block->prev->next = block->next;
	block->next->prev = block->prev;

	block->next = headlist[tag].next;
	block->prev = &headlist[tag];
	headlist[tag].next = block;
	block->next->prev = block;

	block->tag = tag;
}

/** Changes a memory block's user.
  *
  * \param ptr A pointer to allocated memory,
  *             assumed to have been allocated with Z_Malloc/Z_Calloc.
  * \param newuser The new user for the memory block.
  * \sa Z_ChangeTag
  */
#ifdef PARANOIA
void Z_SetUser2(void *ptr, void **newuser, const char *file, int32_t line)
#else
void Z_SetUser(void *ptr, void **newuser)
#endif
{
	memblock_t *block;

	if (ptr == NULL)
		return;

	block = MEMBLOCK(ptr);

#ifdef PARANOIA
	if (block->id != ZONEID) I_Error("Z_SetUser at %s:%d: wrong id", file, line);
#endif

	if (block->tag >= PU_PURGELEVEL && newuser == NULL)
		I_Error("Internal memory management error: "
			"tried to make block purgable but it has no owner");

	block->user = (void**)newuser;
	*newuser = ptr;
}

// -----------------
// Zone memory usage
// -----------------

/** Calculates memory usage for a given set of tags.
  *
  * \param lowtag The lowest tag to consider.
  * \param hightag The highest tag to consider.
  * \return Number of bytes currently allocated in the heap for the
  *         given tags.
  */
size_t Z_TagsUsage(int32_t lowtag, int32_t hightag)
{
	size_t cnt = 0;
	memblock_t *head; // why was this called rover before?????
	int32_t i;

	for (i = lowtag; i <= hightag; i++)
	{
		for (head = headlist[i].next; head != &headlist[i]; head = head->next)
		{
			cnt += head->size + sizeof *head;
		}
	}

	return cnt;
}

// -----------------------
// Miscellaneous functions
// -----------------------

/** The function called by the "memfree" console command.
  * Prints the memory being used by each part of the game to the console.
  */
static void Command_Memfree_f(void)
{
	uint32_t freebytes, totalbytes;

	Z_CheckHeap(-1);
	CONS_Printf("\x82%s", M_GetText("Memory Info\n"));
	CONS_Printf(M_GetText("Total heap used        : %7s KB\n"), sizeu1((Z_TotalUsage()>>10) + LUA_MemoryUsage()));
	CONS_Printf(M_GetText("Lua                    : %7s KB\n"), sizeu1(LUA_MemoryUsage())); // No longer uses z_zone memory but for consistency keep it here
	CONS_Printf(M_GetText("Static                 : %7s KB\n"), sizeu1(Z_TagUsage(PU_STATIC)>>10));
	CONS_Printf(M_GetText("Static (sound)         : %7s KB\n"), sizeu1(Z_TagUsage(PU_SOUND)>>10));
	CONS_Printf(M_GetText("Static (music)         : %7s KB\n"), sizeu1(Z_TagUsage(PU_MUSIC)>>10));
	CONS_Printf(M_GetText("Patches                : %7s KB\n"), sizeu1(Z_TagUsage(PU_PATCH)>>10));
	CONS_Printf(M_GetText("Patches (low priority) : %7s KB\n"), sizeu1(Z_TagUsage(PU_PATCH_LOWPRIORITY)>>10));
	CONS_Printf(M_GetText("Patches (rotated)      : %7s KB\n"), sizeu1(Z_TagUsage(PU_PATCH_ROTATED)>>10));
	CONS_Printf(M_GetText("Sprites                : %7s KB\n"), sizeu1(Z_TagUsage(PU_SPRITE)>>10));
	CONS_Printf(M_GetText("HUD graphics           : %7s KB\n"), sizeu1(Z_TagUsage(PU_HUDGFX)>>10));
	CONS_Printf(M_GetText("Locked cache           : %7s KB\n"), sizeu1(Z_TagUsage(PU_CACHE)>>10));
	CONS_Printf(M_GetText("Level                  : %7s KB\n"), sizeu1(Z_TagUsage(PU_LEVEL)>>10));
	CONS_Printf(M_GetText("Level (hot/dynamic)    : %7s KB\n"), sizeu1(Z_TagUsage(PU_LEVEL_HOT)>>10));
	CONS_Printf(M_GetText("Level (pooled)         : %7s KB\n"), sizeu1(Z_LevelPoolUsage()>>10));
	CONS_Printf(M_GetText("Level (render/cache)   : %7s KB\n"), sizeu1(Z_TagUsage(PU_LEVEL_RENDER)>>10));
	CONS_Printf(M_GetText("Special thinker        : %7s KB\n"), sizeu1(Z_TagUsage(PU_LEVSPEC)>>10));
	CONS_Printf(M_GetText("All purgable           : %7s KB\n"),
		sizeu1(Z_TagsUsage(PU_PURGELEVEL, NUM_PURGETAGS-1)>>10));

#ifdef HWRENDER
	if (rendermode == render_opengl)
	{
		CONS_Printf(M_GetText("Patch info headers     : %7s KB\n"), sizeu1(Z_TagUsage(PU_HWRPATCHINFO)>>10));
		CONS_Printf(M_GetText("Cached textures        : %7s KB\n"), sizeu1(Z_TagUsage(PU_HWRCACHE)>>10));
		CONS_Printf(M_GetText("Texture colormaps      : %7s KB\n"), sizeu1(Z_TagUsage(PU_HWRPATCHCOLMIPMAP)>>10));
		CONS_Printf(M_GetText("Model textures         : %7s KB\n"), sizeu1(Z_TagUsage(PU_HWRMODELTEXTURE)>>10));
		CONS_Printf(M_GetText("Plane polygons         : %7s KB\n"), sizeu1(Z_TagUsage(PU_HWRPLANE)>>10));
		CONS_Printf(M_GetText("All GPU textures       : %7d KB\n"), HWR_GetTextureUsed()>>10);
	}
#endif

	CONS_Printf("\x82%s", M_GetText("System Memory Info\n"));
	freebytes = I_GetFreeMem(&totalbytes);
	CONS_Printf(M_GetText("    Total physical memory: %7u KB\n"), totalbytes>>10);
	CONS_Printf(M_GetText("Available physical memory: %7u KB\n"), freebytes>>10);
}

/** The function called by the "memdump" console command.
  * Prints zone memory debugging information (i.e. tag, size, location in code allocated).
  * Can be all memory allocated in game, or between a set of tags (if -min/-max args used).
  */
static void Command_Memdump_f(void)
{
	memblock_t *block;
	int32_t mintag = 0, maxtag = NUM_PURGETAGS-1;
	int32_t check;
	int32_t i;

	if ((check = COM_CheckParm("-min")))
		mintag = atoi(COM_Argv(check + 1));

	if ((check = COM_CheckParm("-max")))
		maxtag = atoi(COM_Argv(check + 1));

	for (i = mintag; i <= maxtag; i++)
	{
		for (block = headlist[i].next; block != &headlist[i]; block = block->next)
		{
			const char *filename = strrchr(block->ownerfile, PATHSEP[0]);
			CONS_Printf("[%3d] %s (%s) bytes @ %s:%d tag: %d (%d)\n", block->tag, sizeu1(block->size), sizeu2(block->realsize), filename ? filename + 1 : block->ownerfile, block->ownerline, block->tag, i);
		}
	}
}

/** Creates a copy of a string.
  *
  * \param s The string to be copied.
  * \return A copy of the string, allocated in zone memory.
  */
char *Z_StrDup(const char *s)
{
	return strcpy((char*)ZZ_Alloc(strlen(s) + 1), s);
}

size_t Z_LevelPoolUsage(void)
{
	return g_level_large_pool.allocated_bytes()
	+ g_level_med_pool.allocated_bytes()
	+ g_level_small_pool.allocated_bytes()
	+ g_level_tiny_pool.allocated_bytes();
}

void* Z_LevelPoolMalloc(size_t size)
{
	void* p = nullptr;
	if (size <= kLevelTinyPoolBlockSize)
	{
		p = g_level_tiny_pool.allocate();
	}
	else if (size <= kLevelSmallPoolBlockSize)
	{
		p = g_level_small_pool.allocate();
	}
	else if (size <= kLevelMedPoolBlockSize)
	{
		p = g_level_med_pool.allocate();
	}
	else if (size <= kLevelLargePoolBlockSize)
	{
		p = g_level_large_pool.allocate();
	}

	if (p == nullptr)
	{
		p = Z_Malloc(size, PU_LEVEL_HOT, nullptr);
	}

	return p;
}

void* Z_LevelPoolCalloc(size_t size)
{
	void* p = Z_LevelPoolMalloc(size);
	memset(p, 0, size);
	return p;
}

void Z_LevelPoolFree(void* p, size_t size)
{
	if (size <= kLevelTinyPoolBlockSize)
	{
		return g_level_tiny_pool.deallocate(p);
	}
	if (size <= kLevelSmallPoolBlockSize)
	{
		return g_level_small_pool.deallocate(p);
	}
	if (size <= kLevelMedPoolBlockSize)
	{
		return g_level_med_pool.deallocate(p);
	}
	if (size <= kLevelLargePoolBlockSize)
	{
		return g_level_large_pool.deallocate(p);
	}
	return Z_Free(p);
}

void Z_RB_SaveLevelState(rb_zone_level_state_t *out)
{
	static_assert(sizeof(out->head_level) >= sizeof(memblock_t), "rb_zone_level_state_t head_level too small");
	static_assert(sizeof(out->head_level_hot) >= sizeof(memblock_t), "rb_zone_level_state_t head_level_hot too small");
	static_assert(sizeof(out->head_levspec) >= sizeof(memblock_t), "rb_zone_level_state_t head_levspec too small");

	memcpy(out->head_level, &headlist[PU_LEVEL], sizeof(memblock_t));
	memcpy(out->head_level_hot, &headlist[PU_LEVEL_HOT], sizeof(memblock_t));
	memcpy(out->head_levspec, &headlist[PU_LEVSPEC], sizeof(memblock_t));

	srb2::PoolAllocator *pools[4] = {
		&g_level_large_pool,
		&g_level_med_pool,
		&g_level_small_pool,
		&g_level_tiny_pool
	};
	for (int i = 0; i < 4; i++)
	{
		const auto st = pools[i]->save_state();
		out->pool_first_chunk[i] = st.first_chunk;
		out->pool_head[i] = st.head;
		out->pool_alloc_blocks[i] = st.allocated_blocks;
	}
}

void Z_RB_RestoreLevelState(const rb_zone_level_state_t *in)
{
	memcpy(&headlist[PU_LEVEL], in->head_level, sizeof(memblock_t));
	memcpy(&headlist[PU_LEVEL_HOT], in->head_level_hot, sizeof(memblock_t));
	memcpy(&headlist[PU_LEVSPEC], in->head_levspec, sizeof(memblock_t));

	srb2::PoolAllocator *pools[4] = {
		&g_level_large_pool,
		&g_level_med_pool,
		&g_level_small_pool,
		&g_level_tiny_pool
	};
	for (int i = 0; i < 4; i++)
	{
		srb2::PoolAllocator::SnapshotState st;
		st.first_chunk = in->pool_first_chunk[i];
		st.head = in->pool_head[i];
		st.allocated_blocks = in->pool_alloc_blocks[i];
		pools[i]->restore_state(st);
	}
}
