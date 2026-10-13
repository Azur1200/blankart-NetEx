// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 2020 by Jaime "Lactozilla" Passos.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  r_patch.h
/// \brief Patch generation.

#ifndef __R_PATCH__
#define __R_PATCH__

#include "r_defs.h"
#include "r_picformats.h"
#include "doomdef.h"
#include "d_player.h"
#include "typedef.h"
#include "z_zone.h"

#ifdef __cplusplus
extern "C" {
#endif

// Patch functions
patch_t *Patch_Create(softwarepatch_t *source, size_t srcsize, void *dest);
void Patch_Free(patch_t *patch);

#define Patch_FreeTag(tagnum) Patch_FreeTags(tagnum, tagnum)
void Patch_FreeTags(int32_t lowtag, int32_t hightag);

void Patch_GenerateFlat(patch_t *patch, pictureflags_t flags);

dboolean Patch_Export(patch_t *patch, const char *name, const char *subdirectory);

#ifdef HWRENDER
void *Patch_AllocateHardwarePatch(patch_t *patch);
void *Patch_CreateGL(patch_t *patch);
#endif

#ifdef ROTSPRITE
void Patch_Rotate(patch_t *patch, int32_t angle, int32_t xpivot, int32_t ypivot, dboolean flip);
patch_t *Patch_GetRotated(patch_t *patch, int32_t angle, dboolean flip);
patch_t *Patch_GetRotatedSprite(
	spriteframe_t *sprite, rotsprite_t *overriderot,
	size_t frame, size_t spriteangle,
	dboolean flip, dboolean adjustfeet, dboolean offsetspivot,
	void *info, int32_t rotationangle, spriteframe_t *vehicle, int32_t compositeoffset, purgetag_e purge_tag);

int32_t R_GetRollAngle(angle_t rollangle);
dboolean R_IsOverlayingSMonitorPlayer(mobj_t* mobj);
angle_t R_GetPitchRollAngle(mobj_t *mobj, player_t *viewPlayer, interpmobjstate_t *interp);
angle_t R_ModelRotationAngle(mobj_t *mobj, player_t *viewPlayer, dboolean fliptilt);
angle_t R_SpriteRotationAngle(mobj_t *mobj, player_t *viewPlayer, interpmobjstate_t *interp, dboolean fliptilt);
vector2_t* R_RotateSpriteOffsetsByPitchRoll(
	mobj_t* mobj,
	dboolean vflip,
	dboolean hflip,
	dboolean affine,
	interpmobjstate_t *interp, 
	vector2_t* out,
	vector2_t* rolloffs);
angle_t R_ConvToRollAngle(angle_t ang);
#endif

#ifdef __cplusplus
} // extern "C"
#endif

#endif // __R_PATCH__
