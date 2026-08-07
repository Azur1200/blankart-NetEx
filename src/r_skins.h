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
/// \file  r_skins.h
/// \brief Skins stuff

#ifndef __R_SKINS__
#define __R_SKINS__

#include "info.h"
#include "sounds.h"
#include "d_player.h" // skinflags
#include "r_patch.h"
#include "r_picformats.h" // spriteinfo_t
#include "r_defs.h" // spritedef_t

#ifdef __cplusplus
extern "C" {
#endif

/// Defaults
#define SKINNAMESIZE 16
#define VOICENAMESIZE 32
#define VOICEARRAYSIZE 2
#define SKINRIVALS 3
#define SKINCSSFRAMES 16
// should be all lowercase!! S_SKIN processing does a strlwr
#define DEFAULTSKIN "sonic"
#define DEFAULTSKIN2 "tails" // secondary player
#define DEFAULTSKIN3 "knuckles" // third player
#define DEFAULTSKIN4 "eggman" // fourth player

extern consvar_t cv_skinselectstyle, cv_skinselectsort;

#define MAXSKINVOICES 16 // 16 voices * 4096 skins = 65536 voices in total :^)

// Replacement for cv_voice
struct kartvoiceinfo_t
{
	char name[VOICENAMESIZE+1];
	kartvoicenum_t value;
};

extern kartvoiceinfo_t localvoicedata[MAXSPLITSCREENPLAYERS];

// Player voice struct
struct kartvoice_t
{
    UINT32 id;

	// The voice's name.
	char name[VOICENAMESIZE+1];

	// Display name, for things such as menus
	char realname[VOICENAMESIZE+1];
	
	sfxenum_t win;
    sfxenum_t lose;
    sfxenum_t pain[VOICEARRAYSIZE];
    sfxenum_t attack[VOICEARRAYSIZE];
    sfxenum_t boost[VOICEARRAYSIZE];
    sfxenum_t overtake;
    sfxenum_t hitem;
    sfxenum_t power;
    sfxenum_t talk;
    sfxenum_t fast;
    sfxenum_t good;
    sfxenum_t dnf;
    sfxenum_t select;
};

/// The skin_t struct
struct skin_t
{
	char name[SKINNAMESIZE+1]; // name of skin
	UINT32 namehash;
	UINT16 skinnum;
	UINT16 wadnum;
	skinflags_t flags;
	// treated as flags in skins
	vehicleclass_t vehicleclass;

	char realname[SKINNAMESIZE+1]; // Display name for level completion.
	char facerank[9], facewant[9], facemmap[9]; // Arbitrarily named patch lumps

	// SRB2kart
	UINT8 kartspeed;
	UINT8 kartweight;
	//

	INT32 followitem;

	// Definable color translation table
	UINT8 starttranscolor;
	UINT16 prefcolor;
	UINT16 supercolor;
	UINT16 prefoppositecolor; // if 0 use tables instead

	fixed_t highresscale; // scale of highres, default is 0.5

	char rivals[SKINRIVALS][SKINNAMESIZE+1]; // Your top 3 rivals for GP mode. Uses names so that you can reference skins that aren't added

	// Pointer to a skin's voice, providing specific sounds per-skin.
	// If an mobj_t doesn't have a voice, it defaults to this value, given a skin is in use.
	kartvoice_t voices[MAXSKINVOICES];

	kartvoicenum_t numvoices;

	UINT8 cssidleanimtimes[SKINCSSFRAMES]; // 16 animation frame delay entries for CSS animations, 0 marks the end of the loop, 255 holds the frame indefinitely
	UINT8 cssposeanimtimes[SKINCSSFRAMES];

	// Proxy value for the (now removed) soundsid array.
	// This is ONLY used in a Lua context.
	// It doesn't actually have anything and will never actually have anything.
	UINT8 soundsid[2];

	// contains super versions too
	spritedef_t sprites[NUMPLAYERSPRITES];
	spriteinfo_t sprinfo[NUMPLAYERSPRITES];
};

struct vehicle_t
{
	char name[SKINNAMESIZE+1]; // INT16 descriptive name of the vehicle
	UINT16 wadnum;
	// treated as a single value in vehicles
	vehicleclass_t vehicleclass;

	char realname[SKINNAMESIZE+1]; // Display name for level completion.
	char vehicleiconsmall[9], vehicleiconbig[9]; // Arbitrarily named patch lumps

	// Definable color translation table
	UINT8 starttranscolor;

	// vertical offset of the driver in this vehicle (positive values raise the driver)
	INT32 heightoffset;
	// determines tyre positions for VFX like kart tilt and tyre gibs
	UINT32 axlewidth, axleseparation;
	// amount of axles the vehicle has, and the amount of tyres per axle
	// eg. a standard kart configuration has two axles with two tyres each, and a bike config. has two axles with one tyre each
	// determines how tyre gibs spawn from the vehicle on death
	UINT8 axlecount, axletyrecount;

	// specific sounds per skin
	sfxenum_t enginesounds[NUMENGINESOUNDS]; // sound # in S_sfx table

	spritedef_t sprites[NUMVEHICLESPRITES];
	spriteinfo_t sprinfo[NUMVEHICLESPRITES];
};

enum facepatches {
	FACE_RANK = 0,
	FACE_WANTED,
	FACE_MINIMAP,
	NUMFACES
};

enum skinmenusortoption
{
	SKINMENUSORT_ID = 0,
	SKINMENUSORT_NAME,
	SKINMENUSORT_SPEED,
	SKINMENUSORT_WEIGHT,
	SKINMENUSORT_ACCEL,
	SKINMENUSORT_HANDLING,
	SKINMENUSORT_PREFCOLOR,
	NUMSKINMENUSORT,
};

/// Externs
extern INT32 numskins;
extern skin_t **skins;

extern INT32 num_multivoiceskins;
extern skin_t * multivoiceskins[MAXSKINS];

extern INT32 skinsorted[MAXSKINS];

extern CV_PossibleValue_t Forceskin_cons_t[];

extern INT32 numvehicles;
extern vehicle_t vehicles[MAXVEHICLES];

extern const UINT8 kart2spr2[26][2];

/// Function prototypes
void R_InitSkins(void);
void SortSkins(void);
INT32 FindSortedSkinIndex(INT32 skinnum);

void SetPlayerSkin(INT32 playernum,const char *skinname);
void SetPlayerSkinByNum(INT32 playernum,INT32 skinnum); // Tails 03-16-2002
boolean R_SkinUsable(INT32 playernum, INT32 skinnum);
UINT8 *R_GetSkinAvailabilities(void);
INT32 R_SkinAvailableEx(const char *name, boolean usehash);
#define R_SkinAvailable(name) R_SkinAvailableEx(name, true)

vehiclekind_e R_GetVehicleKindFromClass(vehicleclass_t vehicleclass);
boolean R_VehicleUsable(INT32 playernum, INT32 vehiclenum);
UINT16 R_VehicleAvailable(const char *name);
void SetPlayerVehicle(INT32 playernum, const char *vehiclename);
void SetPlayerVehicleByNum(INT32 playernum, INT32 vehiclenum);

void R_PatchSkins(UINT16 wadnum);
void R_AddSkins(UINT16 wadnum);
void R_ApplySkin(mobj_t *mo, skin_t *skin);
void R_ApplySkinOnly(mobj_t *mo, skin_t *skin);
void R_AddVehicles(UINT16 wadnum);

UINT8 P_GetSkinSprite2(skin_t *skin, UINT8 spr2, player_t *player);
UINT8 P_GetVehicleSprite2(vehicle_t *vehicle, UINT8 spr2);
UINT8 P_GetVehicleSprite2FromPlayer(vehicle_t *vehicle, UINT8 spr2);
UINT8 P_GetPlayerSprite2Direct(spritedef_t spritedefs[128], UINT8 spr2);
UINT8 P_GetVehicleSprite2Direct(spritedef_t spritedefs[128], UINT8 spr2);
UINT8 P_KartFrameToSprite2(skin_t *skin, UINT8 inframe, UINT8 *outframe);

INT32 R_FindIDForVoice(skin_t *skin, const char *voicename);
void SetPlayerVoice(INT32 playernum, const char *voicename);
void SetPlayerVoiceByNum(INT32 playernum, UINT16 voicenum);
sfxenum_t R_GetLegacySkinSound(const kartvoice_t *voice, sfxenum_t sound);

#ifdef __cplusplus
} // extern "C"
#endif

#endif //__R_SKINS__
