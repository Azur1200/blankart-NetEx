// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 2020 by Jaime "Lactozilla" Passos.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  r_patchrotation.h
/// \brief Patch rotation.

#ifndef __R_PATCHROTATION__
#define __R_PATCHROTATION__

#include "r_patch.h"
#include "r_picformats.h"
#include "z_zone.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
	patch_t *depth, *vehicle, *vehicledepth;
	dboolean flipvehicle;
	uint8_t vibrate;
	int32_t compositeoffset;
} layerstuff_t;

#ifdef ROTSPRITE
rotsprite_t *RotatedPatch_Create(int32_t numangles);
void RotatedPatch_Free(rotsprite_t *rotsprite);
void RotatedPatch_DoRotation(rotsprite_t *rotsprite, patch_t *patch, int32_t angle, int32_t xpivot, int32_t ypivot, dboolean flip, layerstuff_t *layers, purgetag_e purge_tag);

extern fixed_t rollcosang[ROTANGLES];
extern fixed_t rollsinang[ROTANGLES];

#ifdef __cplusplus
} // extern "C"
#endif

#endif

#endif // __R_PATCHROTATION__
