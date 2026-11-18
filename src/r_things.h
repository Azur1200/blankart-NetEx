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
/// \file  r_things.h
/// \brief Rendering of moving objects, sprites

#ifndef __R_THINGS__
#define __R_THINGS__

#include "r_plane.h"
#include "r_patch.h"
#include "r_picformats.h"
#include "r_portal.h"
#include "r_defs.h"
#include "r_skins.h"

#ifdef __cplusplus
extern "C" {
#endif

// --------------
// SPRITE LOADING
// --------------

#define FEETADJUST (4<<FRACBITS) // R_AddSingleSpriteDef

void R_AddKartFaces(skin_t *skin);
void R_AddKartItemSprites(kartitem_t *item, dboolean alt);
void R_GenerateCompositePlayerSprites(spritedef_t spritedefs[128]);
void R_GenerateVehicleSprites(spritedef_t spritedefs[128]);
dboolean R_AddSingleSpriteDef(const char *sprname, spritedef_t *spritedef, uint16_t wadnum, uint16_t startlump, uint16_t endlump);

//faB: find sprites in wadfile, replace existing, add new ones
//     (only sprites from namelist are added or replaced)
void R_AddSpriteDefs(uint16_t wadnum);

#ifdef ROTSPRITE
void R_BakeAndExportRotatedSprite(mobj_t *thing, size_t rot, spriterotateflags_t rotateflags, uint16_t hasdupe);
#endif

// ---------------------
// MASKED COLUMN DRAWING
// ---------------------

// vars for R_DrawMaskedColumn
extern int16_t *mfloorclip;
extern int16_t *mceilingclip;
extern fixed_t spryscale;
extern fixed_t sprtopscreen;
extern fixed_t sprbotscreen;
extern fixed_t windowtop;
extern fixed_t windowbottom;
extern int32_t lengthcol;

void R_DrawMaskedColumn(drawcolumndata_t* dc, column_t *column, column_t *brightmap, int32_t baseclip);
void R_DrawFlippedMaskedColumn(drawcolumndata_t* dc, column_t *column, column_t *brightmap, int32_t baseclip);

// ----------------
// SPRITE RENDERING
// ----------------

// Constant arrays used for psprite clipping
//  and initializing clipping.
extern int16_t negonearray[MAXVIDWIDTH];
extern int16_t screenheightarray[MAXVIDWIDTH];

fixed_t R_GetShadowZ(mobj_t *thing, pslope_t **shadowslope);
fixed_t R_GetSpriteDirectionalLighting(angle_t angle);

//SoM: 6/5/2000: Light sprites correctly!
void R_AddSprites(sector_t *sec, int32_t lightlevel);
void R_AddPrecipitationSprites(void);
void R_InitSprites(void);
void R_ClearSprites(void);

uint8_t R_GetBoundingBoxColor(mobj_t *thing);
dboolean R_ThingBoundingBoxVisible(mobj_t *thing);

dboolean R_ThingVisible (mobj_t *thing);
dboolean R_ThingRendersOnTop (mobj_t *thing);

dboolean R_ThingWithinDist (mobj_t *thing,
		fixed_t        draw_dist);

fixed_t R_GetThingFade(mobj_t *thing);

dboolean R_PrecipThingVisible (precipmobj_t *precipthing);

dboolean R_ThingHorizontallyFlipped (mobj_t *thing);
dboolean R_ThingVerticallyFlipped (mobj_t *thing);

dboolean R_ThingIsPaperSprite (mobj_t *thing);
dboolean R_ThingIsFloorSprite (mobj_t *thing);


dboolean R_ThingIsFullBright (mobj_t *thing);
dboolean R_ThingIsSemiBright (mobj_t *thing);
dboolean R_ThingIsFullDark (mobj_t *thing);

dboolean R_ThingIsAffineSprite (mobj_t *thing);
dboolean R_AffinePreScale (mobj_t *thing);
void R_GetPivotVectorFromSpriteInfo(vector2_t* out,
				    vector2_t* defaultpiv,
				    spriteinfo_t* sprinfo,
				    size_t frame);

dboolean R_ThingIsFlashing(mobj_t *thing);

dboolean R_ThingIsUsingBakedOffsets(mobj_t *thing);

FUNCINLINE static ATTRINLINE int32_t R_ThingLightLevel(mobj_t* thing)
{
	return (int32_t)thing->lightlevel;
}

// --------------
// MASKED DRAWING
// --------------
/** Used to count the amount of masked elements
 * per portal to later group them in separate
 * drawnode lists.
 */
struct maskcount_t
{
	size_t drawsegs[2];
	size_t vissprites[2];
	fixed_t viewx, viewy, viewz; /**< View z stored at the time of the BSP traversal for the view/portal. Masked sorting/drawing needs it. */
	sector_t* viewsector;
};

void R_DrawMasked(maskcount_t* masks, int32_t nummasks);

// ----------
// VISSPRITES
// ----------

// number of sprite lumps for spritewidth,offset,topoffset lookup tables
// Fab: this is a hack : should allocate the lookup tables per sprite
#if __SIZEOF_POINTER__ < 8
#define MAXVISSPRITES 2048 // added 2-2-98 was 128
#else
#define MAXVISSPRITES 4096 // only for 64bit
#endif

#define VISSPRITECHUNKBITS 6	// 2^6 = 64 sprites per chunk
#define VISSPRITESPERCHUNK (1 << VISSPRITECHUNKBITS)
#define VISSPRITEINDEXMASK (VISSPRITESPERCHUNK - 1)

typedef enum
{
	// actual cuts
	SC_NONE       = 0,
	SC_TOP        = 1,
	SC_BOTTOM     = 1<<1,
	// other flags
	SC_PRECIP     = 1<<2,
	SC_LINKDRAW   = 1<<3,
	SC_FULLBRIGHT = 1<<4,
	SC_FULLDARK   = 1<<5,
	SC_VFLIP      = 1<<6,
	SC_ISSCALED   = 1<<7,
	SC_ISROTATED  = 1<<8,
	SC_SHADOW     = 1<<9,
	SC_SHEAR      = 1<<10,
	SC_SPLAT      = 1<<11,
	// srb2kart
	SC_SEMIBRIGHT = 1<<12,
	SC_BBOX       = 1<<13,
	SC_CULL       = 1<<14,
	SC_AFFINE     = 1<<15,
	// masks
	SC_CUTMASK    = SC_TOP|SC_BOTTOM,
	SC_FLAGMASK   = ~SC_CUTMASK
} spritecut_e;

// A vissprite_t is a thing that will be drawn during a refresh,
// i.e. a sprite object that is partly visible.
struct vissprite_t
{
	// Doubly linked list.
	vissprite_t *prev;
	vissprite_t *next;

	// Bonus linkdraw pointer.
	vissprite_t *linkdraw;

	mobj_t *mobj; // for easy access

	int32_t x1, x2;

	fixed_t gx, gy; // for line side calculation
	fixed_t gz, gzt; // global bottom/top for silhouette clipping and sorting with 3D floors
	fixed_t pz, pzt; // physical bottom/top

	fixed_t startfrac; // horizontal position of x1
	fixed_t xscale, scale; // projected horizontal and vertical scales
	fixed_t ypush_scale; // Scale for downwards Y movement. Likely only relevant for affines.
	fixed_t thingscale; // the object's scale
	fixed_t sortscale; // sortscale only differs from scale for paper sprites and floor sprites
	fixed_t sortsplat; // the sortscale from behind the floor sprite
	fixed_t linkscale; // the sortscale for MF2_LINKDRAW sprites
	fixed_t scalestep; // only for paper sprites, 0 otherwise
	fixed_t paperoffset, paperdistance; // for paper sprites, offset/dist relative to the angle
	fixed_t xiscale; // negative if flipped

	angle_t centerangle; // for paper sprites / splats

	// for floor sprites
	struct {
		fixed_t x, y, z; // the viewpoint's current position
		angle_t angle; // the viewpoint's current angle
	} viewpoint;

	struct {
		fixed_t tan; // The amount to shear the sprite vertically per row
		int32_t offset; // The center of the shearing location offset from x1
	} shear;

	struct {
		vector2_t scaling; // Affine scaling
		vector2_t distscale; // X/Y scale based on camera distance
		vector2_t offset; // Per-pixel offset
		f_vector2_t mosaic; // Truncates how columndrawers "move" across the screen
		angle_t rollangle; // Affine rotation angle
		affine_t transform; // The actual affine transformation.
		affine_bounding_t bounds; // The "bounding box" (draw area) of the affine sprite.
		fixed_t base_yscale; // (For papersprites) The base vertical scale before any further warping
	} affine;

	fixed_t texturemid;
	patch_t *patch;
	patch_t *bright;

	lighttable_t *colormap; // for color translation and shadow draw
	                        // maxbright frames as well

	uint8_t *transmap; // which translucency table to use

	int32_t mobjflags;

	int32_t heightsec; // height sector for underwater/fake ceiling support

	extracolormap_t *extra_colormap; // global colormaps

	fixed_t thingheight; // The actual height of the thing (for 3D floors)

	sector_t *sector; // The sector containing the thing.

	// Precalculated top and bottom screen coords for the sprite.
	int16_t sz, szt;

	spritecut_e cut;
	uint32_t renderflags;
	uint8_t rotateflags;

	fixed_t spritexscale, spriteyscale;
	fixed_t spritexoffset, spriteyoffset;

	fixed_t shadowscale;
	uint8_t color; // palette index

	int16_t clipbot[MAXVIDWIDTH], cliptop[MAXVIDWIDTH];

	int32_t dispoffset; // copy of info->dispoffset, affects ordering but not drawing

	fixed_t floorclip; // Cut off your tires in tall grass
};

extern uint32_t visspritecount;

void R_ClipSprites(drawseg_t* dsstart, portal_t* portal);
void R_ClipVisSprite(vissprite_t *spr, int32_t x1, int32_t x2, portal_t* portal);

void R_DrawThingBoundingBox(vissprite_t *spr);

uint8_t *R_GetSpriteTranslation(vissprite_t *vis);

// ----------
// DRAW NODES
// ----------

// A drawnode is something that points to a 3D floor, 3D side, or masked
// middle texture. This is used for sorting with sprites.
struct drawnode_t
{
	visplane_t *plane;
	drawseg_t *seg;
	drawseg_t *thickseg;
	ffloor_t *ffloor;
	vissprite_t *sprite;

	drawnode_t *next;
	drawnode_t *prev;
};

void R_InitDrawNodes(void);

// -----------------------
// SPRITE FRAME CHARACTERS
// -----------------------

// Functions to go from sprite character ID to frame number
// for 2.1 compatibility this still uses the old 'A' + frame code
// The use of symbols tends to be painful for wad editors though
// So the future version of this tries to avoid using symbols
// as much as possible while also defining all 64 slots in a sane manner
// 2.1:    [[ ABCDEFGHIJKLMNOPQRSTUVWXYZ[\]^_`abcdefghijklmnopqrstuvwxyz{|}~   ]]
// Future: [[ ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789abcdefghijklmnopqrstuvwxyz!@ ]]
FUNCMATH FUNCINLINE static ATTRINLINE char R_Frame2Char(uint8_t frame, dboolean compat)
{
	if (compat)
		return 'A' + frame;

	if (frame < 26) return 'A' + frame;
	if (frame < 36) return '0' + (frame - 26);
	if (frame < 62) return 'a' + (frame - 36);
	if (frame == 62) return '!';
	if (frame == 63) return '@';
	return '\xFF';
}

FUNCMATH FUNCINLINE static ATTRINLINE uint8_t R_Char2Frame(char cn, dboolean compat)
{
	if (compat)
		return (cn == '+' ? '\\' : cn) - 'A'; // PK3 can't use backslash, so use + instead

	if (cn >= 'A' && cn <= 'Z') return (cn - 'A');
	if (cn >= '0' && cn <= '9') return (cn - '0') + 26;
	if (cn >= 'a' && cn <= 'z') return (cn - 'a') + 36;
	if (cn == '!') return 62;
	if (cn == '@') return 63;
	return 255;
}

// "Left" and "Right" character symbols for additional rotation functionality
#define ROT_L 17
#define ROT_R 18

FUNCMATH FUNCINLINE static ATTRINLINE char R_Rotation2Char(uint8_t rot)
{
	if (rot <=     9) return '0' + rot;
	if (rot <=    16) return 'A' + (rot - 10);
	if (rot == ROT_L) return 'L';
	if (rot == ROT_R) return 'R';
	return '\xFF';
}

FUNCMATH FUNCINLINE static ATTRINLINE uint8_t R_Char2Rotation(char cn)
{
	if (cn >= '0' && cn <= '9') return (cn - '0');
	if (cn >= 'A' && cn <= 'G') return (cn - 'A') + 10;
	if (cn == 'L') return ROT_L;
	if (cn == 'R') return ROT_R;
	return 255;
}

#ifdef __cplusplus
} // extern "C"
#endif

#endif //__R_THINGS__
