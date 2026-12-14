// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 2020 by Jaime "Lactozilla" Passos.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  r_patchrotation.c
/// \brief Patch rotation.

#include "r_patchrotation.h"
#include "r_things.h" // FEETADJUST
#include "z_zone.h"
#include "w_wad.h"
#include "r_main.h" // R_PointToAngle
#include "k_kart.h" // K_Sliptiding
#include "p_tick.h"
#include "typedef.h"
#include "r_fps.h"
#include "k_items.h"
#include "cl_predict.h" // [Netcode] Use predicted & Lua-preserved rollangle for local kart rendering

#ifdef ROTSPRITE
fixed_t rollcosang[ROTANGLES];
fixed_t rollsinang[ROTANGLES];

angle_t R_GetPitchRollAngle(mobj_t *mobj, player_t *viewPlayer, interpmobjstate_t *interp)
{
	angle_t viewingAngle, rollOrPitch;
	angle_t sloperoll = !interp ? 0 : interp->slopepitch;
	angle_t slopepitch = !interp ? 0 : interp->sloperoll;
	fixed_t pitchMul, rollMul;
	const fixed_t obj_x = interp ? interp->x : mobj->x;
	const fixed_t obj_y = interp ? interp->y : mobj->y;
	const angle_t obj_ang = interp ? interp->angle : mobj->angle;
	const player_t *p = mobj->player ? CL_PredGetHudPlayer(mobj->player) : NULL;

	if (mobj->player)
	{
		// We are the player, use camera for air tilting.
		viewingAngle = R_PointToAnglePlayer(viewPlayer, obj_x, obj_y);
	}
	else
	{
		// For regular objects, use the camera; just not the *player's* camera.
		//... Unless you are a Nights bumber...
		if (mobj->type == MT_NIGHTSBUMPER || mobj->type == MT_NEOSPRING_PART)
			viewingAngle = obj_ang;
		else
			viewingAngle = R_PointToAngleFloat(obj_x, obj_y);
	}

	pitchMul = -FINESINE(viewingAngle >> ANGLETOFINESHIFT);
	rollMul = FINECOSINE(viewingAngle >> ANGLETOFINESHIFT);

	if (!cv_sloperoll.value || (p && (p->pogospring > 0)))
	{
		sloperoll = 0;
		slopepitch = 0;
	}

	rollOrPitch = FixedMul(interp->pitch + sloperoll, pitchMul) + FixedMul(interp->roll + slopepitch, rollMul);

	return rollOrPitch;
}

static angle_t R_PlayerSpriteRotation(const player_t *player, player_t *viewPlayer, const interpmobjstate_t *interp, dboolean fliptilt)
{
	angle_t viewingAngle = 0;
	const player_t *p = CL_PredGetHudPlayer(player);
	const dboolean playervalid = (p && p->mo && !P_MobjWasRemoved(p->mo));
	fixed_t obj_x, obj_y;
	angle_t obj_ang;

	if (!playervalid)
	{
		// I GIVE UP
		return 0;
	}

	obj_x = interp ? interp->x : p->mo->x;
	obj_y = interp ? interp->y : p->mo->y;
	obj_ang = interp ? interp->angle : p->mo->angle;

	// Hmmm yes today I will SIGSEGV for no reason yes indeed
	if (viewPlayer)
	{
		viewingAngle = R_PointToAnglePlayer(viewPlayer, obj_x, obj_y);
	}
	else
	{
		viewingAngle = R_PointToAngleFloat(obj_x, obj_y);
	}

	angle_t angleDelta = (viewingAngle - obj_ang);

	int32_t nulltilt = (K_NullDriftTiltEnabled()) ? FixedAngle(p->karttilt) : 0;
	int32_t aiztilt = (cv_sliptidetilt.value) ? p->aizdrifttilt : 0;

	dboolean nullBeforeSlip = (abs(aiztilt) < abs(nulltilt));
	int32_t liftsign = ((nullBeforeSlip) ? intsign(nulltilt) : intsign(aiztilt));

	// Sliptide tilt: Nulldrifts take priority if and ONLY if they're the larger value compared to sliptides.
	angle_t sliptideLift = max(abs(aiztilt), abs(nulltilt)) * liftsign;

	if (fliptilt)
	{
		// Vertical flip affine hack: invert the angle so it still looks right.
		sliptideLift *= -1;
	}

	angle_t rollAngle = 0;

	if (sliptideLift)
	{
		/* (from side) tilt downward if turning
		   toward camera, upward if away. */
		rollAngle +=
			FixedMul(sliptideLift, FINESINE(AbsAngle(angleDelta) >> ANGLETOFINESHIFT)) +
			FixedMul(sliptideLift, FINECOSINE(angleDelta >> ANGLETOFINESHIFT));
	}

	if (p->pogospring)
	{
		rollAngle = 0;
	}

	return rollAngle;
}

// Hacky dboolean to check if we're the rainbow S-Monitor overlay
dboolean R_IsOverlayingSMonitorPlayer(mobj_t* mobj)
{
	return ((mobj->type == MT_OVERLAY) &&
			(mobj->target) && (mobj->extravalue2) && (mobj->target->player) &&
			(mobj->target->player->smonitortimer));
}

static angle_t R_ModelRotationAngleInterp(mobj_t *mobj, player_t *viewPlayer, const interpmobjstate_t *interp, dboolean fliptilt)
{
	// [Netcode] Read predicted/Lua-preserved rollangle for the local kart so roll/tilt mods stay visible
	angle_t rollAngle = CL_PredGetRenderRollAngle(mobj);

	if (mobj->player)
	{
		rollAngle += R_PlayerSpriteRotation(mobj->player, viewPlayer, interp, fliptilt);
	}
	else if (R_IsOverlayingSMonitorPlayer(mobj))
	{
		rollAngle += R_PlayerSpriteRotation(mobj->target->player, viewPlayer, interp, fliptilt);
	}

	return rollAngle;
}

angle_t R_ModelRotationAngle(mobj_t *mobj, player_t *viewPlayer, dboolean fliptilt)
{
	return R_ModelRotationAngleInterp(mobj, viewPlayer, NULL, fliptilt);
}

angle_t R_SpriteRotationAngle(mobj_t *mobj, player_t *viewPlayer, interpmobjstate_t *interp, dboolean fliptilt)
{
	angle_t rollOrPitch;
	
	if (R_IsOverlayingSMonitorPlayer(mobj))
	{
		rollOrPitch = R_GetPitchRollAngle(mobj->target, viewPlayer, interp);
	}
	else
	{
		rollOrPitch = R_GetPitchRollAngle(mobj, viewPlayer, interp);
	}
	return (rollOrPitch + R_ModelRotationAngleInterp(mobj, viewPlayer, interp, fliptilt));
}

int32_t R_GetRollAngle(angle_t rollangle)
{
	int32_t ra = AngleFixed(rollangle)>>FRACBITS;
#if (ROTANGDIFF > 1)
	ra += (ROTANGDIFF/2);
#endif
	ra /= ROTANGDIFF;
	ra %= ROTANGLES;
	return ra;
}

#define VISROTMUL (ANG1 * ROTANGDIFF)

// Simulates "rollangle" angling
angle_t R_ConvToRollAngle(angle_t ang)
{
	return (cv_fakerollangle.value) ? ((angle_t)R_GetRollAngle(ang) * VISROTMUL) : ang;
}

vector2_t* R_RotateSpriteOffsetsByPitchRoll(
	mobj_t* mobj,
	dboolean vflip,
	dboolean hflip,
	dboolean affine,
	interpmobjstate_t *interp,
	vector2_t* out,
	vector2_t* rolloffs)
{
	fixed_t rotcos, rotsin, finx, finy;
	vector2_t xvec, yvec;
	(void)affine;

	// input offsets
	fixed_t xoffs, yoffs, xpiv, ypiv;

	// final offsets
	int16_t visx, visy, visz;
	int16_t vxpiv, vypiv;

	// visual rotation
	angle_t visrollang;

	// camera angle & object yaw (use interpolated/predicted pose when available)
	const fixed_t obj_x = interp ? interp->x : mobj->x;
	const fixed_t obj_y = interp ? interp->y : mobj->y;
	const angle_t obj_ang = interp ? interp->angle : mobj->angle;
	angle_t viewingAngle = R_PointToAngle(obj_x, obj_y);

	// rotate ourselves entirely by the sprite's own rotation angle
	angle_t visrot = R_SpriteRotationAngle(mobj, NULL, interp, false);

	if (vflip)
	{
		// Invert the angle for vertically flipped sprites.
		visrot = InvAngle(visrot);
	}

	// xoffs = (-cos(xoff) + sin(yoff))
	xoffs =
		FixedMul(mobj->bakeyoff, -FINECOSINE(obj_ang >> ANGLETOFINESHIFT)) +
		FixedMul(mobj->bakexoff, FINESINE(obj_ang >> ANGLETOFINESHIFT));
	xpiv =
		FixedMul(mobj->bakeypiv, -FINECOSINE(obj_ang >> ANGLETOFINESHIFT)) +
		FixedMul(mobj->bakexpiv, FINESINE(obj_ang >> ANGLETOFINESHIFT));

	// yoffs = (-sin(yoff) + cos(xoff))
	yoffs =
		FixedMul(mobj->bakeyoff, -FINESINE(obj_ang >> ANGLETOFINESHIFT)) +
		FixedMul(mobj->bakexoff, FINECOSINE(obj_ang >> ANGLETOFINESHIFT));
	ypiv =
		FixedMul(mobj->bakeypiv, -FINESINE(obj_ang >> ANGLETOFINESHIFT)) +
		FixedMul(mobj->bakexpiv, FINECOSINE(obj_ang >> ANGLETOFINESHIFT));

	visrollang = (R_GetRollAngle(visrot) * VISROTMUL) * (hflip ? -1 : 1);

	// get pitch and roll multipliers, mainly used to align the
	// viewpoint with the camera
	fixed_t pitchMul = -FINESINE(viewingAngle >> ANGLETOFINESHIFT);
	fixed_t rollMul = FINECOSINE(viewingAngle >> ANGLETOFINESHIFT);

	// get visual positions
	visz = visy = visx = 0;
	visz = (int16_t)(-(mobj->bakezoff / FRACUNIT));
	visx = (int16_t)(FixedMul((yoffs / FRACUNIT), rollMul));
	visy = (int16_t)(FixedMul((xoffs / FRACUNIT), pitchMul));

	vxpiv = (int16_t)(FixedMul((ypiv / FRACUNIT), rollMul));
	vypiv = (int16_t)(FixedMul((xpiv / FRACUNIT), pitchMul));

	// rotate by rollangle
	finx = (visx + visy);
	finy = -visz;

	rotcos = FINECOSINE(visrollang >> ANGLETOFINESHIFT);
	rotsin = FINESINE(visrollang >> ANGLETOFINESHIFT);

	xvec.x = FixedMul(finx, rotcos);
	xvec.y = FixedMul(finx, -rotsin);

	yvec.x = FixedMul(finy, rotsin);
	yvec.y = FixedMul(finy, -rotcos);

	int16_t rollx = 0, rolly = 0;
	CL_PredGetRenderRollingOffsets(mobj, &rollx, &rolly);
	rolloffs->x = (fixed_t)(FixedMul(rollx, rotcos) + FixedMul(rolly, rotsin));
	rolloffs->y = (fixed_t)(FixedMul(rollx, -rotsin) - FixedMul(rolly, -rotcos));

	// set finalized offsets
	out->x = (fixed_t)(xvec.x + yvec.x + vxpiv + vypiv);
	out->y = (fixed_t)(xvec.y - yvec.y) + (mobj->bakezpiv / FRACUNIT);

	// flip based on vflip and hflip
	// flip the view angle if we're horizontally flipped
	if (hflip)
	{
		out->x *= -1;
		rolloffs->x *= 1;
	}

	if (vflip)
	{
		out->y *= -1;
		rolloffs->y *= 1;
	}
	return out;
}

#undef VISROTMUL

patch_t *Patch_GetRotated(patch_t *patch, int32_t angle, dboolean flip)
{
	rotsprite_t *rotsprite = patch->rotated;
	if (angle < 1 || angle >= ROTANGLES)
		return NULL;

	if (rotsprite == NULL)
	{
		rotsprite = RotatedPatch_Create(ROTANGLES);
		patch->rotated = rotsprite;
	}

	if (flip)
		angle += rotsprite->angles;

	if (rotsprite->patches[angle] == NULL)
	{
		int32_t xpivot = 0, ypivot = 0;

		if (patch->alignflags & PATCHALIGN_USEPIVOTS)
		{
			xpivot = patch->pivot.x;
			ypivot = patch->pivot.y;
		}
		else
		{
			xpivot = patch->leftoffset;
			ypivot = patch->topoffset;
		}
		
		RotatedPatch_DoRotation(rotsprite, patch, angle, xpivot, ypivot, flip, NULL, PU_PATCH_ROTATED);
	}

	return rotsprite->patches[angle];
}

patch_t *Patch_GetRotatedSprite(
	spriteframe_t *sprite, rotsprite_t *overriderot,
	size_t frame, size_t spriteangle,
	dboolean flip, dboolean adjustfeet, dboolean offsetspivot,
	void *info, int32_t rotationangle, spriteframe_t *vehicle, int32_t compositeoffset, purgetag_e purge_tag)
{
	rotsprite_t *rotsprite;
	spriteinfo_t *sprinfo = (spriteinfo_t *)info;
	int32_t idx = rotationangle;
	uint8_t type = (adjustfeet ? 1 : 0);

	if (rotationangle < (vehicle ? 0 : 1) || rotationangle >= ROTANGLES)
		return NULL;

	if (overriderot == NULL)
		rotsprite = sprite->rotated[type][spriteangle];
	else
		rotsprite = overriderot;

	if (rotsprite == NULL)
	{
		rotsprite = RotatedPatch_Create(ROTANGLES);
		sprite->rotated[type][spriteangle] = rotsprite;
	}

	if (flip && (!vehicle))
		idx += rotsprite->angles;

	if (rotsprite->patches[idx] == NULL)
	{
		patch_t *patch;
		int32_t xpivot = 0, ypivot = 0;
		lumpnum_t lump = sprite->lumppat[spriteangle];

		if (lump == LUMPERROR)
			return NULL;

		patch = W_CachePatchNum(lump, PU_SPRITE);

		if (in_bit_array(sprinfo->available, frame))
		{
			xpivot = sprinfo->pivot[frame].x;
			ypivot = sprinfo->pivot[frame].y;
		}
		else if (in_bit_array(sprinfo->available, SPRINFO_DEFAULT_PIVOT))
		{
			xpivot = sprinfo->pivot[SPRINFO_DEFAULT_PIVOT].x;
			ypivot = sprinfo->pivot[SPRINFO_DEFAULT_PIVOT].y;
		}
		else if (offsetspivot)
		{
			xpivot = patch->leftoffset;
			ypivot = patch->topoffset;
		}
		else
		{
			xpivot = patch->width / 2;
			ypivot = patch->height / 2;
		}

		if (vehicle)
		{
			if (sprite->hasdepthmask & 1<<spriteangle && vehicle->hasdepthmask & 1<<spriteangle)
			{
				layerstuff_t depth = {};
				depth.depth = W_CachePatchNum(sprite->lumppat[spriteangle] + 1, PU_SPRITE);
				depth.vehicle = W_CachePatchNum(vehicle->lumppat[spriteangle], PU_SPRITE);
				depth.vehicledepth = W_CachePatchNum(vehicle->lumppat[spriteangle] + 1, PU_SPRITE);
				depth.flipvehicle = (vehicle->flip & 1<<spriteangle);
				depth.compositeoffset = compositeoffset;
				switch (sprinfo->vibrate)
				{
				case 1: // still
					depth.vibrate = frame & 1 ? 1 : 0;
					break;
				case 2: // kart slow
					depth.vibrate = frame & 1 ? 2 : 0;
					break;
				case 3: // kart drift L
					depth.vibrate = frame & 1 ? 3 : 0;
					break;
				case 4: // kart drift R
					depth.vibrate = frame & 1 ? 4 : 0;
					break;
				case 5: // RR slow
					depth.vibrate = frame & 1 ? 5 : 0;
					break;
				case 6: // RR drift L
					depth.vibrate = frame & 1 ? (frame & 2 ? 6 : 7) : 0;
					break;
				case 7: // RR drift R
					depth.vibrate = frame & 1 ? (frame & 2 ? 7 : 6) : 0;
					break;
				}
				RotatedPatch_DoRotation(rotsprite, patch, rotationangle, xpivot, ypivot, flip, &depth, purge_tag);
			}
			else
			{
				RotatedPatch_DoRotation(rotsprite, patch, rotationangle, xpivot, ypivot, flip, NULL, purge_tag);
			}
		}
		else
		{
			RotatedPatch_DoRotation(rotsprite, patch, rotationangle, xpivot, ypivot, flip, NULL, purge_tag);
		}

		//BP: we cannot use special tric in hardware mode because feet in ground caused by z-buffer
		if (adjustfeet)
			((patch_t *)rotsprite->patches[idx])->topoffset += FEETADJUST>>FRACBITS;

		if (sprinfo == &spriteinfo[SPR_ITEM]) // easier than funneling this into dorotation...
		{
			((patch_t *)rotsprite->patches[idx])->leftoffset += 25;
			((patch_t *)rotsprite->patches[idx])->topoffset += 50;
		}
	}

	return rotsprite->patches[idx];
}

void Patch_Rotate(patch_t *patch, int32_t angle, int32_t xpivot, int32_t ypivot, dboolean flip)
{
	if (patch->rotated == NULL)
		patch->rotated = RotatedPatch_Create(ROTANGLES);
	RotatedPatch_DoRotation(patch->rotated, patch, angle, xpivot, ypivot, flip, NULL, PU_PATCH_ROTATED);
}

rotsprite_t *RotatedPatch_Create(int32_t numangles)
{
	rotsprite_t *rotsprite = Z_Calloc(sizeof(rotsprite_t), PU_STATIC, NULL);
	rotsprite->angles = numangles;
	rotsprite->patches = Z_Calloc(rotsprite->angles * 2 * sizeof(void *), PU_STATIC, NULL);
	return rotsprite;
}

void RotatedPatch_Free(rotsprite_t *rotsprite)
{
	if (rotsprite == NULL)
	{
		// This doesn't even exist!
		return;
	}

	if (rotsprite->patches != NULL)
	{
		int32_t i = 0;
		for (i = 0; i < (rotsprite->angles * 2); i++)
		{
			if (rotsprite->patches[i])
				Patch_Free((patch_t *)(rotsprite->patches[i]));
		}
		Z_Free(rotsprite->patches);
		rotsprite->patches = NULL;
	}

	Z_Free(rotsprite);
}

static void RotatedPatch_CalculateDimensions(
	int32_t width, int32_t height,
	fixed_t ca, fixed_t sa,
	int32_t *newwidth, int32_t *newheight)
{
	fixed_t fixedwidth = (width * FRACUNIT);
	fixed_t fixedheight = (height * FRACUNIT);

	fixed_t w1 = abs(FixedMul(fixedwidth, ca) - FixedMul(fixedheight, sa));
	fixed_t w2 = abs(FixedMul(-fixedwidth, ca) - FixedMul(fixedheight, sa));
	fixed_t h1 = abs(FixedMul(fixedwidth, sa) + FixedMul(fixedheight, ca));
	fixed_t h2 = abs(FixedMul(-fixedwidth, sa) + FixedMul(fixedheight, ca));

	w1 = FixedInt(FixedCeil(w1 + (FRACUNIT/2)));
	w2 = FixedInt(FixedCeil(w2 + (FRACUNIT/2)));
	h1 = FixedInt(FixedCeil(h1 + (FRACUNIT/2)));
	h2 = FixedInt(FixedCeil(h2 + (FRACUNIT/2)));

	*newwidth = max(width, max(w1, w2));
	*newheight = max(height, max(h1, h2));
}

// Debug: draws a blue bounding box around rotated/composited sprites
// #define DRAWROTSPRITEBOUNDINGBOX

static void RotatedPatch_AllocImgBuf(uint16_t **buf, size_t size, size_t *capacity)
{
	if (!*buf)
	{
		*buf = Z_Malloc(*capacity, PU_STATIC, NULL);
	}

	size_t allocsize = size * sizeof(uint16_t);

	// make sure our buffer always fits with what we need
	if (allocsize > *capacity)
	{
		while (*capacity < allocsize)
			*capacity *= 2;

		Z_Free(*buf);
		*buf = Z_Malloc(*capacity, PU_STATIC, NULL);
	}

	//CONS_Printf("RotatedPatch_AllocBuf: Allocated %.2f KB\n", *capacity / 1024.0);
}

void RotatedPatch_DoRotation(rotsprite_t *rotsprite, patch_t *patch, int32_t angle, int32_t xpivot, int32_t ypivot, dboolean flip, layerstuff_t *layers, purgetag_e purge_tag)
{
	patch_t *rotated;
	static uint16_t *rawdst = NULL, *rawconv = NULL;
	uint16_t *rawout;
	size_t size;
	static size_t dst_capacity = (1024 * 1024), conv_capacity = (1024 * 1024); // 1 MB should be enough for most cases
	pictureflags_t bflip = (flip) ? PICFLAGS_XFLIP : 0;
	pictureflags_t layerflip = ((layers != NULL) && layers->flipvehicle) ? PICFLAGS_XFLIP : 0;

	int32_t width = patch->width;
	int32_t height = patch->height;
	int32_t leftoffset = patch->leftoffset;
	int32_t newwidth, newheight;

	fixed_t ca = rollcosang[angle];
	fixed_t sa = rollsinang[angle];
	fixed_t xcenter, ycenter;
	int32_t idx = angle;
	int32_t x, y;
	int32_t sx, sy;
	int32_t dx, dy;
	int32_t ox, oy;
	int32_t minx, miny, maxx, maxy;
	int32_t layerofsx = 0, layerofsy = 0;

	// Don't cache angle = 0
	if (angle < ((layers != NULL) ? 0 : 1) || angle >= ROTANGLES)
		return;

	if (flip && ((layers == NULL)))
	{
		idx += rotsprite->angles;
		xpivot = width - xpivot;
		leftoffset = width - leftoffset;
	}

	if (rotsprite->patches[idx])
		return;

	if (layers != NULL)
	{
		if (patch->leftoffset != layers->depth->leftoffset || patch->topoffset != layers->depth->topoffset)
			I_Error("Skin patch offsets do not match depth mask offsets!");
		if (layers->vehicle->leftoffset != layers->vehicledepth->leftoffset || layers->vehicle->topoffset != layers->vehicledepth->topoffset)
			I_Error("Vehicle patch offsets do not match depth mask offsets!");

		// All vehicle rotations should be handled through affines; you are doing something
		// VERY WRONG if they aren't.
		// The "rotation angle" is reinterpreted to be used for strictly vehicle types!
		ca = FRACUNIT;
		sa = 0;

		width = max(width, layers->vehicle->width);
		height = max(height, layers->vehicle->height) + abs(layers->compositeoffset);

		switch (layers->vibrate)
		{
			case 1:
			case 2:
				ypivot -= 1;
				height += 1;
				break;
			case 3:
				xpivot += 2;
				width += 2;
				break;
			case 4:
				xpivot -= 2;
				width += 2;
				break;
			case 5:
				ypivot -= 3;
				height += 3;
				break;
			case 6:
				xpivot += 6;
				width += 6;
				break;
			case 7:
				xpivot -= 6;
				width += 6;
				break;
			default:
				break;
		}

		// correct the vehicle's patch offsets
		layerofsy += layers->vehicle->topoffset - patch->topoffset;
		if (layerflip)
		{
			layerofsx = (layers->vehicle->width - layers->vehicle->leftoffset) - (patch->width - patch->leftoffset);
		}
		else
		{
			layerofsx = layers->vehicle->leftoffset - patch->leftoffset;
		}
		width += abs(layerofsx)*2;
		xpivot -= layerofsx;

		newwidth = width;
		newheight = height;
		xcenter = (xpivot * FRACUNIT);
		ycenter = (ypivot * FRACUNIT) - (layers->compositeoffset * FRACUNIT) - ((ypivot - height/2)*FRACUNIT);
	}
	else
	{
		// Find the dimensions of the rotated patch.
		RotatedPatch_CalculateDimensions(width, height, ca, sa, &newwidth, &newheight);
		xcenter = (xpivot * FRACUNIT);
		ycenter = (ypivot * FRACUNIT);
		if (xpivot != width / 2 || ypivot != height / 2)
		{
			newwidth *= 2;
			newheight *= 2;
		}
	}

	minx = newwidth;
	miny = newheight;
	maxx = 0;
	maxy = 0;

	// Draw the rotated sprite to a temporary buffer.
	size = (newwidth * newheight);
	if (!size)
		size = (width * height);

	RotatedPatch_AllocImgBuf(&rawdst, size, &dst_capacity);

	for (size_t i = 0; i < size; i++)
		rawdst[i] = 0x0000;

	for (dy = 0; dy < newheight; dy++)
	{
		for (dx = 0; dx < newwidth; dx++)
		{
#ifdef DRAWROTSPRITEBOUNDINGBOX
			if (dx == 0 || dx == newwidth-1 || dy == 0 || dy == newheight-1)
			{
				rawdst[(dy * newwidth) + dx] = 0xFF00 | 99;
				continue;
			}
#endif

			// i don't even care anymore, please just let me not dupe all these sprite frames in the PK3
			if (layers != NULL) 
			{
				sx = ((dx - (newwidth / 2)) * FRACUNIT) + xcenter;
				sy = ((dy - (newheight / 2)) * FRACUNIT) + ycenter;

				sx >>= FRACBITS;
				sy >>= FRACBITS;

				switch (layers->vibrate)
				{
				case 1:
					if ((sx & 1) == (sy & 1) && (Picture_GetPatchPixel(patch, PICFMT_PATCH, sx, sy+1 + layers->compositeoffset, bflip) != NULL
											|| Picture_GetPatchPixel(layers->vehicle, PICFMT_PATCH, sx + layerofsx, sy+1 + layerofsy, layerflip) != NULL))
						sy += 1;
					break;
				case 2:
					sy += 1;
					break;
				case 3:
					sx -= 2;
					break;
				case 4:
					sx += 2;
					break;
				case 5:
					if ((sx & 1) == (sy & 1))
						sy += 3;
					break;
				case 6:
					sx -= 6;
					if (sy & 1 && (Picture_GetPatchPixel(patch, PICFMT_PATCH, sx+6, sy + layers->compositeoffset, bflip) != NULL
								|| Picture_GetPatchPixel(layers->vehicle, PICFMT_PATCH, sx+6 + layerofsx, sy + layerofsy, layerflip) != NULL))
						sx += 3;
					break;
				case 7:
					sx += 6;
					if (sy & 1 && (Picture_GetPatchPixel(patch, PICFMT_PATCH, sx-6, sy + layers->compositeoffset, bflip) != NULL
								|| Picture_GetPatchPixel(layers->vehicle, PICFMT_PATCH, sx-6 + layerofsx, sy + layerofsy, layerflip) != NULL))
						sx -= 3;
					break;
				}
			}
			else
			{
				x = (dx - (newwidth / 2)) * FRACUNIT;
				y = (dy - (newheight / 2)) * FRACUNIT;
				sx = FixedMul(x, ca) + FixedMul(y, sa) + xcenter;
				sy = -FixedMul(x, sa) + FixedMul(y, ca) + ycenter;

				sx >>= FRACBITS;
				sy >>= FRACBITS;
			}

			if ((layers != NULL) || (sx >= 0 && sy >= 0 && sx < width && sy < height))
			{
				uint8_t *input;
				if (layers != NULL)
				{
					input = Picture_GetPatchPixel(patch, PICFMT_PATCH, sx, sy + layers->compositeoffset, bflip);
					uint8_t *inputd = Picture_GetPatchPixel(layers->depth, PICFMT_PATCH, sx, sy + layers->compositeoffset, bflip);
					uint8_t *inputv = Picture_GetPatchPixel(layers->vehicle, PICFMT_PATCH, sx + layerofsx, sy + layerofsy, layerflip);
					uint8_t *inputvd = Picture_GetPatchPixel(layers->vehicledepth, PICFMT_PATCH, sx + layerofsx, sy + layerofsy, layerflip);

					if (input != NULL && inputv != NULL && inputd != NULL && inputvd != NULL)
						rawdst[(dy * newwidth) + dx] = 0xFF00 | (*inputd >= *inputvd ? *input : *inputv);
					else if (input != NULL)
						rawdst[(dy * newwidth) + dx] = 0xFF00 | *input;
					else if (inputv != NULL)
						rawdst[(dy * newwidth) + dx] = 0xFF00 | *inputv;
					else
						continue;
				}
				else
				{
					input = Picture_GetPatchPixel(patch, PICFMT_PATCH, sx, sy, bflip);
					if (input != NULL)
						rawdst[(dy * newwidth) + dx] = 0xFF00 | *input;
					else
						continue;
				}

				if (dx < minx)
					minx = dx;
				if (dy < miny)
					miny = dy;
				if (dx > maxx)
					maxx = dx;
				if (dy > maxy)
					maxy = dy;
			}
		}
	}

	ox = (newwidth / 2) + (leftoffset - xpivot);
	oy = (newheight / 2) + (patch->topoffset - ypivot);
	width = (maxx - minx);
	height = (maxy - miny);

	if ((unsigned)(width * height) > size)
	{
		uint16_t *src, *dest;

		size = (width * height);

		RotatedPatch_AllocImgBuf(&rawconv, size, &conv_capacity);
		memset(rawconv, 0, conv_capacity * sizeof(uint16_t));

		src = &rawdst[(miny * newwidth) + minx];
		dest = rawconv;
		dy = height;

		while (dy--)
		{
			memcpy(dest, src, width * sizeof(uint16_t));
			dest += width;
			src += newwidth;
		}

		ox -= minx;
		oy -= miny;

		rawout = rawconv;
	}
	else
	{
		width = newwidth;
		height = newheight;

		rawout = rawdst;
	}

	// make patch
	rotated = (patch_t *)Picture_Convert(PICFMT_FLAT16, rawout, PICFMT_PATCH, 0, NULL, width, height, 0, 0, 0);

	Z_ChangeTag(rotated, purge_tag);
	Z_SetUser(rotated, (void **)(&rotsprite->patches[idx]));

	if (layers != NULL)
	{
		oy += layers->compositeoffset + (ypivot - height/2);
	}

	rotated->leftoffset = ox;
	rotated->topoffset = oy;
}
#endif
