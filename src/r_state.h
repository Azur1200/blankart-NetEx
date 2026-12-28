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
/// \file  r_state.h
/// \brief Refresh/render internal state variables (global)

#ifndef __R_STATE__
#define __R_STATE__

// Need data structure definitions.
#include "d_player.h"
#include "r_data.h"
#include "doomstat.h" // MAXSPLITSCREENPLAYERS

#ifdef __cplusplus
extern "C" {
#endif

//
// Refresh internal data structures, for rendering.
//

// needed for pre rendering (fracs)
struct sprcache_t
{
	fixed_t width;
	fixed_t offset;
	fixed_t topoffset;
	fixed_t height;

	// "Dupe data" to reference to and from duplicates, mainly for patch exports.
	// High byte is the frame, low byte is the rotation
	uint16_t dupe;
};

extern sprcache_t *spritecachedinfo;

extern lighttable_t *colormaps;
extern uint8_t *encoremap;
#ifdef HASINVERT
extern uint8_t invertmap[256];
#endif

#define LIGHTLEVELS 32
#define COLORMAP_SIZE (256*LIGHTLEVELS)
#define COLORMAP_REMAPOFFSET COLORMAP_SIZE

// Boom colormaps.
extern extracolormap_t *extra_colormaps;

// for global animation
extern int32_t *texturetranslation;

// for brightmaps
extern int32_t *texturebrightmaps;

// Sprites
extern size_t numspritelumps, max_spritelumps;

//
// Lookup tables for map data.
//
#define UDMF_CURRENT_VERSION (4)
#define PATCH_CURRENT_VERSION (2)
extern dboolean udmf;
extern int32_t udmf_version, patch_version;

extern size_t numsprites;
extern spritedef_t *sprites;

extern size_t numvertexes;
extern vertex_t *vertexes;

extern size_t numsegs;
extern seg_t *segs;

extern size_t numsectors;
extern sector_t *sectors;
extern sector_t *spawnsectors;
extern size_t *sector_validcount;

extern size_t numsubsectors;
extern subsector_t *subsectors;
extern size_t *subsector_validcount;

extern size_t numnodes;
extern node_t *nodes;

extern size_t numlines;
extern line_t *lines;
extern line_t *spawnlines;
extern size_t *line_validcount;

FUNCINLINE static ATTRINLINE size_t *R_SectorValidCountPtr(sector_t *sec)
{
	if (LIKELY(sector_validcount && sectors && sec >= sectors && sec < sectors + numsectors))
		return &sector_validcount[(size_t)(sec - sectors)];
	return &sec->validcount;
}

FUNCINLINE static ATTRINLINE size_t *R_SubsectorValidCountPtr(subsector_t *ss)
{
	if (LIKELY(subsector_validcount && subsectors && ss >= subsectors && ss < subsectors + numsubsectors))
		return &subsector_validcount[(size_t)(ss - subsectors)];
	return &ss->validcount;
}

FUNCINLINE static ATTRINLINE size_t *R_LineValidCountPtr(line_t *ld)
{
	if (LIKELY(line_validcount && lines && ld >= lines && ld < lines + numlines))
		return &line_validcount[(size_t)(ld - lines)];
	return &ld->validcount;
}

#define SECTOR_VC(s)     (*R_SectorValidCountPtr(s))
#define SUBSECTOR_VC(ss) (*R_SubsectorValidCountPtr(ss))
#define LINE_VC(l)       (*R_LineValidCountPtr(l))

extern size_t numsides;
extern side_t *sides;
extern side_t *spawnsides;

//
// POV data.
//
extern fixed_t viewx, viewy, viewz;
extern angle_t viewangle, aimingangle, viewroll;
extern uint8_t viewssnum; // splitscreen view number
extern dboolean viewsky, skyVisible;
extern dboolean skyVisiblePerPlayer[MAXSPLITSCREENPLAYERS]; // saved values of skyVisible of each splitscreen player
extern sector_t *viewsector;
extern player_t *viewplayer;
extern mobj_t *r_viewmobj;

extern consvar_t cv_allowmlook;

// maximum value for maxportals cvar
#define MAXPORTALS_CAP 12
extern consvar_t cv_maxportals;

extern angle_t clipangle[MAXSPLITSCREENPLAYERS];
extern angle_t doubleclipangle[MAXSPLITSCREENPLAYERS];

extern int32_t viewangletox[MAXSPLITSCREENPLAYERS][FINEANGLES/2];
extern angle_t xtoviewangle[MAXSPLITSCREENPLAYERS][MAXVIDWIDTH+1];

extern fixed_t rw_distance;
extern angle_t rw_normalangle;

// angle to line origin
extern angle_t rw_angle1;

#ifdef __cplusplus
} // extern "C"
#endif

#endif
