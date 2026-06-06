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
/// \file  info.c
/// \brief Thing frame/state LUT

// Data.
#include "info.h"
#include "doomdef.h"
#include "z_zone.h"
#include "w_wad.h"
#include "dehacked.h"
#include "d_main.h"
#include "m_menu.h"
#include "deh_tables.h"
#include "k_items.h"

// Hey, moron! If you wanna change this table, you can just change the sprite enum in info/sprites.h,
// so you don't have to copy and paste the list of sprite names back in here :^)
char sprnames[NUMSPRITES + 1][5] =
{
#define _(name, ...) #name,
#include "info/sprites.h"
#undef _
};

char spr2names[NUMPLAYERSPRITES][5] =
{
#define _(name, ...) #name,
#include "info/sprite2.h"
#undef _
};
playersprite_t free_spr2 = SPR2_FIRSTFREESLOT;

char sprVnames[NUMPLAYERSPRITES][5] =
{
#define _(name, ...) #name,
#include "info/vehiclesprite2.h"
#undef _
};
vehiclesprite_t free_sprV = SPRV_FIRSTFREESLOT;

playersprite_t spr2defaults[NUMPLAYERSPRITES] = {
	//Kart
	0, // SPR2_STIN
	SPR2_STIN, // SPR2_STIL
	SPR2_STIN, // SPR2_STIR
	SPR2_STIN, // SPR2_STGL
	SPR2_STIN, // SPR2_STGR
	SPR2_STGL, // SPR2_STLL
	SPR2_STGR, // SPR2_STLR

	SPR2_STIN, // SPR2_SLWN
	SPR2_SLWN, // SPR2_SLWL
	SPR2_SLWN, // SPR2_SLWR
	SPR2_SLWN, // SPR2_SLGL
	SPR2_SLWN, // SPR2_SLGR
	SPR2_SLGL, // SPR2_SLLL
	SPR2_SLGR, // SPR2_SLLR

	SPR2_SLWN, // SPR2_FSTN
	SPR2_FSTN, // SPR2_FSTL
	SPR2_FSTN, // SPR2_FSTR
	SPR2_FSTN, // SPR2_FSGL
	SPR2_FSTN, // SPR2_FSGR
	SPR2_FSGL, // SPR2_FSLL
	SPR2_FSGR, // SPR2_FSLR

	SPR2_FSTN, // SPR2_DRLN
	SPR2_DRLN, // SPR2_DRLO
	SPR2_DRLN, // SPR2_DRLI

	SPR2_FSTN, // SPR2_DRRN
	SPR2_DRRN, // SPR2_DRRO
	SPR2_DRRN, // SPR2_DRRI

	0, // SPR2_SPIN
	0, // SPR2_DEAD
	SPR2_DEAD, // SPR2__DNF

	//Sadd.
	SPR2_STIN, // SPR2_BSTN
	SPR2_BSTN, // SPR2_BSTL
	SPR2_BSTN, // SPR2_BSTR
	SPR2_BSTN, // SPR2_BTGL
	SPR2_BSTN, // SPR2_BTGR
	SPR2_BTGL, // SPR2_BTBL
	SPR2_BTGR, // SPR2_BTBR

	SPR2_BSTN, // SPR2_BSLN
	SPR2_BSLN, // SPR2_BSLL
	SPR2_BSLN, // SPR2_BSLR
	SPR2_BSLN, // SPR2_BSGL
	SPR2_BSLN, // SPR2_BSGR
	SPR2_BSGL, // SPR2_BSBL
	SPR2_BSGR, // SPR2_BSBR

	SPR2_BSLN, // SPR2_BFSN
	SPR2_BFSN, // SPR2_BFSL
	SPR2_BFSN, // SPR2_BFSR
	SPR2_BFSN, // SPR2_BFGL
	SPR2_BFSN, // SPR2_BFGR
	SPR2_BFGL, // SPR2_BFBL
	SPR2_BFGR, // SPR2_BFBR

	SPR2_BFSN, // SPR2_BDLN
	SPR2_BDLN, // SPR2_BDLO
	SPR2_BDLN, // SPR2_BDLI

	SPR2_BFSN, // SPR2_BDRN
	SPR2_BDRN, // SPR2_BDRO
	SPR2_BDRN, // SPR2_BDRI

	SPR2_SPIN, // SPR2_BSPN
	SPR2_DEAD, // SPR2_BDED
	SPR2_BDED, // SPR2_BDNF
	
	//Stand.
	SPR2_STIN, // SPR2_RSTN
	SPR2_RSTN, // SPR2_RSTL
	SPR2_RSTN, // SPR2_RSTR
	SPR2_RSTN, // SPR2_RTGL
	SPR2_RSTN, // SPR2_RTGR
	SPR2_RTGL, // SPR2_RTBL
	SPR2_RTGR, // SPR2_RTBR

	SPR2_RSTN, // SPR2_RSLN
	SPR2_RSLN, // SPR2_RSLL
	SPR2_RSLN, // SPR2_RSLR
	SPR2_RSLN, // SPR2_RSGL
	SPR2_RSLN, // SPR2_RSGR
	SPR2_RSGL, // SPR2_RSBL
	SPR2_RSGR, // SPR2_RSBR

	SPR2_RSLN, // SPR2_RFSN
	SPR2_RFSN, // SPR2_RFSL
	SPR2_RFSN, // SPR2_RFSR
	SPR2_RFSN, // SPR2_RFGL
	SPR2_RFSN, // SPR2_RFGR
	SPR2_RFGL, // SPR2_RFBL
	SPR2_RFGR, // SPR2_RFBR

	SPR2_RFSN, // SPR2_RDLN
	SPR2_RDLN, // SPR2_RDLO
	SPR2_RDLN, // SPR2_RDLI

	SPR2_RFSN, // SPR2_RDRN
	SPR2_RDRN, // SPR2_RDRO
	SPR2_RDRN, // SPR2_RDRI

	SPR2_SPIN, // SPR2_RSPN
	SPR2_DEAD, // SPR2_RDED
	SPR2_RDED, // SPR2_RDNF

	//Common
	0, // SPR2_SIGN
	0, // SPR2_XTRA

	SPR2_FSTN, // SPR2_PCSS
	SPR2_FSTN, // SPR2_PSEL

	0, // SPR2_KART
};

vehiclesprite_t sprVdefaults[NUMVEHICLESPRITES] = {
	0, // SPRV_VSTN
	SPRV_VSTN, // SPRV_VSTL
	SPRV_VSTN, // SPRV_VSTR

	SPRV_VSTN, // SPRV_VSLN
	SPRV_VSTL, // SPRV_VSLL
	SPRV_VSTR, // SPRV_VSLR

	SPRV_VSLN, // SPRV_VFSN
	SPRV_VSLL, // SPRV_VFSL
	SPRV_VSLR, // SPRV_VFSR

	SPRV_VFSL, // SPRV_VDLN
	SPRV_VDLN, // SPRV_VDLO
	SPRV_VDLN, // SPRV_VDLI

	SPRV_VFSR, // SPRV_VDRN
	SPRV_VDRN, // SPRV_VDRO
	SPRV_VDRN, // SPRV_VDRI

	SPRV_VSTN, // SPRV_VDMG

	0, // SPRV_VDED
	0, // SPRV_VTYR
};

vehiclesprite_t spr2playertovehicle[NUMPLAYERSPRITES] = {
	// Kart
	SPRV_VSTN, // SPR2_STIN
	SPRV_VSTL, // SPR2_STIL
	SPRV_VSTR, // SPR2_STIR
	SPRV_VSTN, // SPR2_STGL
	SPRV_VSTN, // SPR2_STGR
	SPRV_VSTN, // SPR2_STLL
	SPRV_VSTN, // SPR2_STLR

	SPRV_VSLN, // SPR2_SLWN
	SPRV_VSLL, // SPR2_SLWL
	SPRV_VSLR, // SPR2_SLWR
	SPRV_VSLN, // SPR2_SLGL
	SPRV_VSLN, // SPR2_SLGR
	SPRV_VSLN, // SPR2_SLLL
	SPRV_VSLN, // SPR2_SLLR

	SPRV_VFSN, // SPR2_FSTN
	SPRV_VFSL, // SPR2_FSTL
	SPRV_VFSR, // SPR2_FSTR
	SPRV_VFSN, // SPR2_FSGL
	SPRV_VFSN, // SPR2_FSGR
	SPRV_VFSN, // SPR2_FSLL
	SPRV_VFSN, // SPR2_FSLR

	SPRV_VDLN, // SPR2_DRLN
	SPRV_VDLO, // SPR2_DRLO
	SPRV_VDLI, // SPR2_DRLI

	SPRV_VDRN, // SPR2_DRRN
	SPRV_VDRO, // SPR2_DRRO
	SPRV_VDRI, // SPR2_DRRI

	SPRV_VSTN, // SPR2_SPIN
	0, // SPR2_DEAD
	0, // SPR2__DNF

	// Sadd.
	SPRV_VSTN, // SPR2_BSTN
	SPRV_VSTL, // SPR2_BSTL
	SPRV_VSTR, // SPR2_BSTR
	SPRV_VSTN, // SPR2_BTGL
	SPRV_VSTN, // SPR2_BTGR
	SPRV_VSTN, // SPR2_BTBL
	SPRV_VSTN, // SPR2_BTBR

	SPRV_VSLN, // SPR2_BSLN
	SPRV_VSLL, // SPR2_BSLL
	SPRV_VSLR, // SPR2_BSLR
	SPRV_VSLN, // SPR2_BSGL
	SPRV_VSLN, // SPR2_BSGR
	SPRV_VSLN, // SPR2_BSBL
	SPRV_VSLN, // SPR2_BSBR

	SPRV_VFSN, // SPR2_BFSN
	SPRV_VFSL, // SPR2_BFSL
	SPRV_VFSR, // SPR2_BFSR
	SPRV_VFSN, // SPR2_BFGL
	SPRV_VFSN, // SPR2_BFGR
	SPRV_VFSN, // SPR2_BFBL
	SPRV_VFSN, // SPR2_BFBR

	SPRV_VDLN, // SPR2_BDLN
	SPRV_VDLO, // SPR2_BDLO
	SPRV_VDLI, // SPR2_BDLI

	SPRV_VDRN, // SPR2_BDRN
	SPRV_VDRO, // SPR2_BDRO
	SPRV_VDRI, // SPR2_BDRI

	SPRV_VSTN, // SPR2_BSPN
	SPRV_VSTN, // SPR2_BDED
	SPRV_VSTN, // SPR2_BDNF
	
	// Stand
	SPRV_VSTN, // SPR2_RSTN
	SPRV_VSTL, // SPR2_RSTL
	SPRV_VSTR, // SPR2_RSTR
	SPRV_VSTN, // SPR2_RTGL
	SPRV_VSTN, // SPR2_RTGR
	SPRV_VSTN, // SPR2_RTBL
	SPRV_VSTN, // SPR2_RTBR

	SPRV_VSLN, // SPR2_RSLN
	SPRV_VSLL, // SPR2_RSLL
	SPRV_VSLR, // SPR2_RSLR
	SPRV_VSLN, // SPR2_RSGL
	SPRV_VSLN, // SPR2_RSGR
	SPRV_VSLN, // SPR2_RSBL
	SPRV_VSLN, // SPR2_RSBR

	SPRV_VFSN, // SPR2_RFSN
	SPRV_VFSL, // SPR2_RFSL
	SPRV_VFSR, // SPR2_RFSR
	SPRV_VFSN, // SPR2_RFGL
	SPRV_VFSN, // SPR2_RFGR
	SPRV_VFSN, // SPR2_RFBL
	SPRV_VFSN, // SPR2_RFBR

	SPRV_VDLN, // SPR2_RDLN
	SPRV_VDLO, // SPR2_RDLO
	SPRV_VDLI, // SPR2_RDLI

	SPRV_VDRN, // SPR2_RDRN
	SPRV_VDRO, // SPR2_RDRO
	SPRV_VDRI, // SPR2_RDRI

	SPRV_VSTN, // SPR2_RSPN
	SPRV_VSTN, // SPR2_RDED
	SPRV_VSTN, // SPR2_RDNF
};

// Doesn't work with g++, needs actionf_p1 (don't modify this comment)
state_t states[NUMSTATES] = {0};
UINT16 numstates;

mobjinfo_t mobjinfo[NUMMOBJTYPES] = {0};
UINT16 nummobjtypes;

skincolor_t skincolors[MAXSKINCOLORS] = {0};

#if NUMSPRITEFREESLOTS > 9999 //tempname numbering actually starts at SPR_FIRSTFREESLOT, so the limit is actually 9999 + SPR_FIRSTFREESLOT-1, but the preprocessor doesn't understand enums, so its left at 9999 for safety
#error "Update P_PatchInfoTables, you big dumb head"
#endif

static const char *hardcodemobjs =
#define _(name, ...) #name "\0"
#include "info/mobjs.h"
#undef _
;

static const char *hardcodestates =
#define _(name, ...) #name "\0"
#include "info/states.h"
#undef _
;

static const char *hardcodeskincolors =
#define _(name, ...) #name "\0"
#include "info/skincolors.h"
#undef _
;

static const char *hardcodemenus =
#define _(name, ...) #name "\0"
#include "info/menus.h"
#undef _
;

static const char *hardcodeitems =
#define _(name, ...) #name "\0"
#include "info/kartitems.h"
#undef _
;

void P_ResetData(INT32 flags)
{
	INT32 i;
	UINT16 lumpnum;
	boolean init = numwadfiles == 0;
	const char *name;

	// sprnames
	if (flags & 1)
	{
		memset(used_spr,0,sizeof(UINT8) * ((NUMSPRITEFREESLOTS / 8) + 1));

		// vanilla sprnames are immutable
		for (i = SPR_FIRSTFREESLOT; i <= SPR_LASTFREESLOT; i++)
		{
			char *tempname = sprnames[i];
			tempname[0] = (char)('0' + (char)((i-SPR_FIRSTFREESLOT+1)/1000));
			tempname[1] = (char)('0' + (char)(((i-SPR_FIRSTFREESLOT+1)/100)%10));
			tempname[2] = (char)('0' + (char)(((i-SPR_FIRSTFREESLOT+1)/10)%10));
			tempname[3] = (char)('0' + (char)((i-SPR_FIRSTFREESLOT+1)%10));
			tempname[4] = '\0';
		}
		sprnames[i][0] = '\0'; // i == NUMSPRITES
	}

	// states
	if (flags & 2)
	{
		if (!init)
			memset(states, 0, sizeof(states));

		numstates = S_FIRSTFREESLOT;

		if (statenames)
			Z_Free(statenames);
		statenames = strbuf_alloc();
		name = hardcodestates;
		for (i = 0; i < S_FIRSTFREESLOT; i++, name += strlen(name)+1)
			DEH_Link(name, &states[i].info, &statenames);

		if (!init)
		{
			lumpnum = W_CheckNumForLongNamePwad("states", MAINWAD_MAIN, 0);
			DEH_LoadDehackedLumpPwad(MAINWAD_MAIN, lumpnum, true);
		}
	}

	// mobjinfo
	if (flags & 4)
	{
		if (!init)
			memset(mobjinfo, 0, sizeof(mobjinfo));

		nummobjtypes = MT_FIRSTFREESLOT;

		if (mobjnames)
			Z_Free(mobjnames);
		mobjnames = strbuf_alloc();
		name = hardcodemobjs;
		for (i = 0; i < MT_FIRSTFREESLOT; i++, name += strlen(name)+1)
			DEH_Link(name, &mobjinfo[i].info, &mobjnames);

		for (i = MT_FIRSTFREESLOT; i <= MT_LASTFREESLOT; i++)
			mobjinfo[i].doomednum = -1;

		if (!init)
		{
			lumpnum = W_CheckNumForLongNamePwad("mobjs", MAINWAD_MAIN, 0);
			DEH_LoadDehackedLumpPwad(MAINWAD_MAIN, lumpnum, true);
		}
	}

	// skincolors
	if (flags & 8)
	{
		if (!init)
			memset(skincolors, 0, sizeof(skincolors));

		numskincolors = SKINCOLOR_FIRSTFREESLOT;

		if (skincolornames)
			Z_Free(skincolornames);
		skincolornames = strbuf_alloc();
		name = hardcodeskincolors;
		for (i = 0; i < SKINCOLOR_FIRSTFREESLOT; i++, name += strlen(name)+1)
			DEH_Link(name, &skincolors[i].info, &skincolornames);

		for (i = SKINCOLOR_FIRSTFREESLOT; i <= SKINCOLOR_LASTFREESLOT; i++)
		{
			skincolors[i].accessible = false;
			skincolors[i].name[0] = '\0';
		}

		if (!init)
		{
			lumpnum = W_CheckNumForLongNamePwad("skincolors", MAINWAD_MAIN, 0);
			DEH_LoadDehackedLumpPwad(MAINWAD_MAIN, lumpnum, true);
		}
	}

	// menudefs (TODO: actually reset this with resetdata?)
	if (init)
	{
		memset(menudefs, 0, sizeof(menudefs));
		M_InitMenuPresTables();
		for (i = 0; i < MAXMENUTYPES; i++)
			menudefs[i].drawroutine = MD_DrawGenericMenu;

		nummenutypes = MN_FIRSTFREESLOT;

		if (menunames)
			Z_Free(menunames);
		menunames = strbuf_alloc();
		name = hardcodemenus;
		for (i = 0; i < MN_FIRSTFREESLOT; i++, name += strlen(name)+1)
			DEH_Link(name, &menudefs[i].info, &menunames);
	}

	// kartitems
	if (init)
	{
		memset(kartitems, 0, sizeof(kartitems));

		numkartitems = KITEM_FIRSTFREESLOT;

		if (kartitemnames)
			Z_Free(kartitemnames);
		kartitemnames = strbuf_alloc();
		name = hardcodeitems;
		for (i = 0; i < KITEM_FIRSTFREESLOT; i++, name += strlen(name)+1)
		{
			DEH_Link(name, &kartitems[i].info, &kartitemnames);
			K_RegisterItem(i);
		}
	}
}
