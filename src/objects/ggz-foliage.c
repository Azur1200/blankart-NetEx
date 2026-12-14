// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 2026 by BlanKart Team
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  ggz-foliage.c
/// \brief Green Grove Foliage

#include "../doomdef.h"
#include "../k_kart.h"
#include "../p_local.h"
#include "../p_setup.h"
#include "../p_spec.h"
#include "../r_main.h"
#include "../k_objects.h"

skincolornum_t flower_colors[] = {SKINCOLOR_BLUE, SKINCOLOR_RED, SKINCOLOR_BLOSSOM, SKINCOLOR_PURPLE, SKINCOLOR_PASTEL, SKINCOLOR_EMERALD};
#define NUMFLOWERCOLORS 6

void OBJ_GreenGroveFoliage_Spawn(mobj_t *foliage)
{
	P_SetScale(foliage, foliage->scale*4);
	foliage->destscale = foliage->scale;
}

void OBJ_GreenGroveFlower_Spawn(mobj_t *flower)
{
	angle_t useangle = flower->angle - ANGLE_90;
	fixed_t flower_rescale = 2 * FRACUNIT;
	fixed_t offset_scale = FixedMul(flower_rescale, flower->scale);
	vector3_t offsets = K_GetAngledOffset(flower->angle, offset_scale, 2 * FRACUNIT, 0);
	mobj_t *stem = P_SpawnMobjFromMobj(flower, 0, 0, 0, MT_OVERLAY);
	mobj_t *head = P_SpawnMobjFromMobj(flower, 0, 0, 0, MT_OVERLAY);

	stem->threshold = (OV_DONTCOPYANGLE|OV_DONT3DOFFSET);
	head->threshold = (OV_DONTCOPYANGLE|OV_DONT3DOFFSET);

	stem->movefactor = flower_rescale;

	int32_t colorseed = P_RandomKey(PR_DECORATION, NUMFLOWERCOLORS);
	flower->color = flower_colors[max(0, min(NUMFLOWERCOLORS - 1, colorseed + 1))];

	stem->angle = useangle;
	head->angle = stem->angle;

	P_SetTarget(&stem->target, flower);
	P_SetTarget(&flower->tracer, stem);
	P_SetTarget(&stem->hnext, head);
	P_SetMobjState(stem, S_GREENGROVEFLOWERSTEM);

	P_SetTarget(&head->target, stem);
	P_SetMobjState(head, S_GREENGROVEFLOWERHEAD);

	head->color = flower->color;
	head->sprxoff = offsets.x;
	head->spryoff = offsets.y;
	head->sprzoff = offsets.z;
}
