// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 1993-1996 by id Software, Inc.
// Copyright (C) 1998-2000 by DooM Legacy Team.
// Copyright (C) 2012-2016 by Matthew "Kaito Sinclaire" Walsh.
// Copyright (C) 1999-2020 by Sonic Team Junior.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  m_random.c
/// \brief RNG for client effects and PRNG for game actions

#include "doomdef.h"
#include "doomtype.h"
#include "k_stats.h" // kartstats.totalplaytime
#include "g_demo.h" // demo struct

#include "m_random.h"
#include "m_fixed.h"

char pr_class_name[PRNUMCLASS][33] = {
	"LEGACY", // PR_LEGACY is PR_UNDEFINED; "LEGACY" is just more elegant
#define SEEDNAME(name) #name"\0",
	RNGSEEDS(SEEDNAME)
};

#undef SEEDNAME

// ---------------------------
// RNG functions (not synched)
// ---------------------------

static uint64_t m_ext_rng_state = 0;

ATTRINLINE static uint32_t FUNCINLINE __external_prng__(void)
{
  if (m_ext_rng_state == 0)
  {
    uint64_t seed = ((uint64_t)(uint32_t)rand() << 32) ^ (uint64_t)(uint32_t)rand() ^ 0x9E3779B97F4A7C15ULL;
    m_ext_rng_state = seed ? seed : 0x9E3779B97F4A7C15ULL;
  }

  // Fast lock-free xorshift64* (also cleanly snapshotted/restored by rollback)
  m_ext_rng_state ^= m_ext_rng_state >> 12;
  m_ext_rng_state ^= m_ext_rng_state << 25;
  m_ext_rng_state ^= m_ext_rng_state >> 27;
  return (uint32_t)((m_ext_rng_state * 2685821657736338717ULL) >> 32);
}

ATTRINLINE static uint32_t FUNCINLINE __external_prng_bound__(uint32_t bound)
{
  // Handle zero like it would previously.
  if (bound == 0)
  {
    (void)__external_prng__();
    return 0;
  }
  else
  {
    // Do rejection sampling to remove the modulo bias.
    uint32_t threshold = -bound % bound;
    for (;;)
    {
      uint32_t r = __external_prng__();
      if (r >= threshold)
      {
        return r % bound;
      }
    }
  }
}

/** Provides a random 32-bit number. Distribution is uniform.
 * As with all M_Random functions, not synched in netgames.
 *
 * \return A random 32-bit number.
 */
uint32_t M_Random(void)
{
  return __external_prng__();
}


/** Provides a random fixed point number. Distribution is uniform.
  * As with all M_Random functions, not synched in netgames.
  *
  * \return A random fixed point number from [0,1).
  */
fixed_t M_RandomFixed(void)
{
    return (fixed_t)(__external_prng_bound__(FRACUNIT));
}

/** Provides a random byte. Distribution is uniform.
  * As with all M_Random functions, not synched in netgames.
  *
  * \return A random integer from [0, 255].
  */
uint8_t M_RandomByte(void)
{
	return (uint8_t)(__external_prng_bound__(UINT8_MAX+1));
}

/** Provides a random integer for picking random elements from an array.
  * Distribution is uniform.
  * As with all M_Random functions, not synched in netgames.
  *
  * \param a Number of items in array.
  * \return A random integer from [0,a).
  */
uint32_t M_RandomKey(uint32_t a)
{
  return __external_prng_bound__(a);
}

/** Provides a random integer in a given range.
  * Distribution is uniform.
  * As with all M_Random functions, not synched in netgames.
  *
  * \param a Lower bound.
  * \param b Upper bound.
  * \return A random integer from [a,b].
  */
int32_t M_RandomRange(int32_t a, int32_t b)
{
  return (int32_t)(__external_prng_bound__((b - a) + 1)) + a;
}



// ------------------------
// PRNG functions (synched)
// ------------------------

#define DEFAULT_SEED (0xBADE4404)

typedef struct
{
	uint32_t seed[PRNUMCLASS]; // Holds each block's current seed.
	uint32_t init[PRNUMCLASS]; // Holds the INITIAL seed value. Used for demos, possibly other debugging
} rng_t;

static rng_t rng = {0}; // The entire PRNG state

/** Provides a random 32 bit integer.
  * This is a variant of an xorshift PRNG; state fits in a 32 bit integer structure.
  *
  * \return A random, uniformly distributed number from [0,UINT32_MAX].
  */
ATTRINLINE static uint32_t FUNCINLINE __internal_prng__(pr_class_t pr_class)
{
	pr_class_t _class = pr_class;
	if (demo.single_seed)
	{
		// Legacy demo being played; reroute the seed to our legacy monolith
		_class = PR_LEGACY;
	}

	rng.seed[_class] ^= rng.seed[_class] >> 13;
	rng.seed[_class] ^= rng.seed[_class] >> 11;
	rng.seed[_class] ^= rng.seed[_class] << 21;
	return (rng.seed[_class] * 36548569);
}

void P_RB_SaveRNG(uint32_t seed_out[PRNUMCLASS], uint32_t init_out[PRNUMCLASS], uint64_t *ext_out)
{
	if (seed_out)
		memcpy(seed_out, rng.seed, sizeof(rng.seed));
	if (init_out)
		memcpy(init_out, rng.init, sizeof(rng.init));
	if (ext_out)
		*ext_out = m_ext_rng_state;
}

void P_RB_RestoreRNG(const uint32_t seed_in[PRNUMCLASS], const uint32_t init_in[PRNUMCLASS], uint64_t ext_in)
{
	if (seed_in)
		memcpy(rng.seed, seed_in, sizeof(rng.seed));
	if (init_in)
		memcpy(rng.init, init_in, sizeof(rng.init));
	m_ext_rng_state = ext_in;
}

/** Provides a random number within a specified range.
 *
 * \return A random, uniformly distributed number from [0,bound].
 */
ATTRINLINE static uint32_t FUNCINLINE __internal_prng_bound__(pr_class_t pr_class, uint32_t bound)
{
	pr_class_t _class = pr_class;
	if (demo.single_seed)
	{
		// Legacy demo being played; reroute the seed to our legacy monolith
		_class = PR_LEGACY;
	}

  // Handle zero like it would previously.
  if (bound == 0)
  {
    (void)__internal_prng__(_class);
    return 0;
  }
  else
  {
    // Do rejection sampling to remove the modulo bias.
    uint32_t threshold = -bound % bound;
    uint32_t r = __internal_prng__(_class);
    uint32_t stuck = 0; // Ideally, this never happens, but if it *does*...
    for (;;)
    {
      if (r >= threshold)
      {
        return r % bound;
      }

			stuck++;

			if (stuck > 512)
			{
				// We got stuck :(
				CONS_Alert(CONS_ERROR, "__internal_prng_bound__: PRNG class %s infinitely-looped\n", pr_class_name[_class]);
				return DEFAULT_SEED;
			}
    }
  }
}

/** Provides a random fixed point number. Distribution is uniform.
  * Literally a wrapper for the internal PRNG function.
  *
  * \return A random fixed point number from [0,UINT32_MAX].
  */

#ifndef DEBUGRANDOM
uint32_t P_Random(pr_class_t pr_class)
{
#else
uint32_t P_RandomD(const char *rfile, int32_t rline, pr_class_t pr_class)
{
	CONS_Printf("P_Random(%u) at: %sp %d\n", pr_class, rfile, rline);
#endif
	return __internal_prng__(pr_class);
}

/** Provides a random fixed point number. Distribution is uniform.
  *
  * \return A random fixed point number from [0,1).
  */

#ifndef DEBUGRANDOM
fixed_t P_RandomFixed(pr_class_t pr_class)
{
#else
fixed_t P_RandomFixedD(const char *rfile, int32_t rline, pr_class_t pr_class)
{
	CONS_Printf("P_RandomFixed(%u) at: %sp %d\n", pr_class, rfile, rline);
#endif
  return (fixed_t)(__internal_prng_bound__(pr_class, FRACUNIT));
}

/** Provides a random byte. Distribution is uniform.
  * If you're curious, (&0xFF00) >> 8 gives the same result
  * as a fixed point multiplication by 256.
  *
  * \return Random integer from [0,255].
  * \sa __internal_prng__
  */
#ifndef DEBUGRANDOM
uint8_t P_RandomByte(pr_class_t pr_class)
{
#else
uint8_t P_RandomByteD(const char *rfile, int32_t rline, pr_class_t pr_class)
{
	CONS_Printf("P_RandomByte(%u) at: %sp %d\n", pr_class, rfile, rline);
#endif
	return (uint8_t)(__internal_prng_bound__(pr_class, UINT8_MAX+1));
}

/** Provides a random integer for picking random elements from an array.
  * Distribution is uniform.
  * NOTE: Maximum range is 65536.
  *
  * \param a Number of items in array.
  * \return A random integer from [0,a].
  * \sa __internal_prng__
  */
#ifndef DEBUGRANDOM
int32_t P_RandomKey(pr_class_t pr_class, int32_t a)
{
#else
int32_t P_RandomKeyD(const char *rfile, int32_t rline, pr_class_t pr_class, int32_t a)
{
	CONS_Printf("P_RandomKey(%u) at: %sp %d\n", pr_class, rfile, rline);
#endif
  return __internal_prng_bound__(pr_class, a);
}

/** Provides a random integer in a given range.
  * Distribution is uniform.
  * NOTE: Maximum range is 65536.
  *
  * \param a Lower bound.
  * \param b Upper bound.
  * \return A random integer from [a,b].
  * \sa __internal_prng__
  */
#ifndef DEBUGRANDOM
int32_t P_RandomRange(pr_class_t pr_class, int32_t a, int32_t b)
{
#else
int32_t P_RandomRangeD(const char *rfile, int32_t rline, pr_class_t pr_class, int32_t a, int32_t b)
{
	CONS_Printf("P_RandomRange(%u) at: %sp %d\n", pr_class, rfile, rline);
#endif
  return (int32_t)(__internal_prng_bound__(pr_class, (b - a) + 1)) + a;
}



// ----------------------
// PRNG seeds & debugging
// ----------------------

/** Peeks to see what the next result from the PRNG will be.
  * Used for debugging.
  *
  * \return A 'random' number from [0,UINT32_MAX]
  * \sa __internal_prng__
  */
uint32_t P_RandomPeek(pr_class_t pr_class)
{
	uint32_t r = rng.seed[pr_class];
	uint32_t ret = __internal_prng__(pr_class);
	rng.seed[pr_class] = r;
	return ret;
}

/** Gets the current random seed.  Used by netgame savegames.
  *
  * \return Current random seed.
  * \sa P_SetRandSeed
  */
#ifndef DEBUGRANDOM
uint32_t P_GetRandSeed(pr_class_t pr_class)
{
#else
uint32_t P_GetRandSeedD(const char *rfile, int32_t rline, pr_class_t pr_class)
{
	CONS_Printf("P_GetRandSeed(%u) at: %sp %d\n", pr_class, rfile, rline);
#endif
	return rng.seed[pr_class];
}

/** Gets the initial random seed.  Used by demos.
  *
  * \return Initial random seed.
  * \sa P_SetRandSeed
  */
#ifndef DEBUGRANDOM
uint32_t P_GetInitSeed(pr_class_t pr_class)
{
#else
uint32_t P_GetInitSeedD(const char *rfile, int32_t rline, pr_class_t pr_class)
{
	CONS_Printf("P_GetInitSeed(%u) at: %sp %d\n", pr_class, rfile, rline);
#endif
	return rng.init[pr_class];
}

/** Sets the random seed.
  * Used at the beginning of a game.
  *
  * \param pr_class RNG class to adjust.
  * \param seed New random seed.
  * \sa P_GetRandSeed
  */
#ifndef DEBUGRANDOM
void P_SetRandSeed(pr_class_t pr_class, uint32_t seed)
{
#else
void P_SetRandSeedD(const char *rfile, int32_t rline, pr_class_t pr_class, uint32_t seed)
{
	CONS_Printf("P_SetRandSeed(%u) at: %sp %d\n", pr_class, rfile, rline);
#endif
	// xorshift requires a nonzero seed
	// this should never happen, but just in case it DOES, we check
	if (!seed) seed = DEFAULT_SEED;
	rng.seed[pr_class] = rng.init[pr_class] = seed;
}

/** Sets both the initial seed and the current seed.
  * Used for netgame sync.
  *
  * \param pr_class RNG class to adjust.
  * \param init Sent initial seed.
  * \param seed Sent current seed.
  * \sa P_SetRandSeed
  */
#ifndef DEBUGRANDOM
void P_SetRandSeedNet(pr_class_t pr_class, uint32_t init, uint32_t seed)
{
#else
void P_SetRandSeedNetD(const char *rfile, int32_t rline, pr_class_t pr_class, uint32_t init, uint32_t seed)
{
	CONS_Printf("P_SetRandSeedNet(%u) at: %sp %d\n", pr_class, rfile, rline);
#endif
	if (!init) init = DEFAULT_SEED;
	rng.init[pr_class] = init;

	if (!seed) seed = DEFAULT_SEED;
	rng.seed[pr_class] = seed;
}

/** Initializes random seeds for all classes.
  * Used at the beginning of a game.
  *
  * \param rindex New random index.
  * \sa P_SetRandSeed
  */
void P_ClearRandom(uint32_t seed)
{
	size_t i;

	if (!seed) seed = DEFAULT_SEED;

	for (i = 0; i < PRNUMCLASS; i++)
	{
		P_SetRandSeed(i, seed);

		// Different XOR from __internal_prng__
		// so that it's not as predictable.
		seed ^= seed >> 13;
		seed ^= seed << 25;
		seed ^= seed >> 11;
	}
}

/** Gets a randomized seed for setting the random seed.
  *
  * \sa P_GetRandSeed
  */
uint32_t M_RandomizedSeed(void)
{
	return ((kartstats.totalplaytime & 0xFFFF) << 16)|M_RandomFixed();
}
