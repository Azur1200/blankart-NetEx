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
/// \file  r_skins.c
/// \brief Loading skins

#include "d_player.h"
#include "doomdef.h"
#include "console.h"
#include "g_game.h"
#include "r_local.h"
#include "st_stuff.h"
#include "w_wad.h"
#include "z_zone.h"
#include "m_misc.h"
#include "info.h" // spr2names
#include "i_video.h" // rendermode
#include "i_system.h"
#include "r_things.h"
#include "r_skins.h"
#include "p_local.h"
#include "dehacked.h" // get_number (for thok)
#include "m_cond.h"
#include "d_main.h" // MAINWAD_CHARS
#if 0
#include "k_kart.h" // K_KartResetPlayerColor
#endif
#include "qs22j.h"
#ifdef HWRENDER
#include "hardware/hw_md2.h"
#endif

#include "k_grandprix.h"

#include "discord.h"

int32_t numskins = 0;
int32_t num_multivoiceskins = 0;

skin_t **skins;
skin_t * multivoiceskins[MAXSKINS];

int32_t skinsorted[MAXSKINS];

int32_t numvehicles = 0;
vehicle_t vehicles[MAXVEHICLES];

// can either be sorted (with all vehicles included) or filtered-then-sorted
int32_t numfilteredvehicles = 0;
int32_t vehiclesorted[MAXVEHICLES];

// FIXTHIS: don't work because it must be inistilised before the config load
//#define SKINVALUES
#ifdef SKINVALUES
CV_PossibleValue_t skin_cons_t[MAXSKINS+1];
#endif

CV_PossibleValue_t Forceskin_cons_t[MAXSKINS+2];

// FIXME: Save voice data to a separate file
kartvoiceinfo_t localvoicedata[MAXSPLITSCREENPLAYERS] = {
	[0] = {.name = "default", .value = 0},
	[1] = {.name = "default", .value = 0},
	[2] = {.name = "default", .value = 0},
	[3] = {.name = "default", .value = 0}
};

//
// P_GetSkinSprite2
// For non-super players, tries each sprite2's immediate predecessor until it finds one with a number of frames or ends up at standing.
// For super players, does the same as above - but tries the super equivalent for each sprite2 before the non-super version.
//

uint8_t P_GetSkinSprite2(skin_t *skin, uint8_t spr2, player_t *player)
{
	uint8_t i = 0;

	// (void)player;

	if (player != NULL && (skin->flags & SF_COMPOSITE) && player->vehicle)
	{
		switch (R_GetVehicleKindFromClass(vehicles[player->vehicle].vehicleclass))
		{
			case VK_SADD:
				spr2 += SPR2_BSTN;
				break;
			case VK_STAND:
				spr2 += SPR2_RSTN;
				break;
			default:
				break;
		}
	}

	if (!skin)
		return 0;

	if ((playersprite_t)(spr2) >= free_spr2)
		return 0;

	while (!skin->sprites[spr2].numframes
		&& spr2 != SPR2_STIN
		&& ++i < 32) // recursion limiter
	{
		// Use the handy list, that's what it's there for!
		spr2 = spr2defaults[spr2];
	}

	if (i >= 32) // probably an infinite loop...
		return 0;

	return spr2;
}

uint8_t P_GetVehicleSprite2FromPlayer(vehicle_t *vehicle, uint8_t spr2)
{
	if ((playersprite_t)(spr2) >= free_spr2)
		return 0;
	
	//start by mapping player sprite to vehicle sprite
	spr2 = spr2playertovehicle[spr2];

	return P_GetVehicleSprite2(vehicle, spr2);
}

uint8_t P_GetVehicleSprite2(vehicle_t *vehicle, uint8_t spr2)
{
	uint8_t i = 0;

	if (!vehicle)
		return 0;

	if ((vehiclesprite_t)(spr2) >= free_sprV)
		return 0;

	while (!vehicle->sprites[spr2].numframes
		&& spr2 != SPRV_VSTN
		&& ++i < 32) // recursion limiter
	{
		spr2 = sprVdefaults[spr2];
	}

	if (i >= 32) // probably an infinite loop...
		return 0;

	return spr2;
}

uint8_t P_GetPlayerSprite2Direct(spritedef_t spritedefs[128], uint8_t spr2)
{
	uint8_t i = 0;

	if ((playersprite_t)(spr2) >= free_spr2)
		return 0;

	while (!spritedefs[spr2].numframes
		&& spr2 != SPR2_STIN
		&& ++i < 32) // recursion limiter
	{
		spr2 = spr2defaults[spr2];
	}

	if (i >= 32) // probably an infinite loop...
		return 0;

	return spr2;
}

uint8_t P_GetVehicleSprite2Direct(spritedef_t spritedefs[128], uint8_t spr2)
{
	uint8_t i = 0;

	if ((vehiclesprite_t)(spr2) >= free_sprV)
		return 0;

	while (!spritedefs[spr2].numframes
		&& spr2 != SPRV_VSTN
		&& ++i < 32) // recursion limiter
	{
		spr2 = sprVdefaults[spr2];
	}

	if (i >= 32) // probably an infinite loop...
		return 0;

	return spr2;
}

// converts the kart player frame in inframe to the equivalent sprite2 + frame
uint8_t P_KartFrameToSprite2(skin_t *skin, uint8_t inframe, uint8_t *outframe)
{
	uint8_t spr2, frame = 0;
#define F(x) case x - 'A':
	switch (inframe & FF_FRAMEMASK)
	{
	F('A') F('B')
		spr2 = SPR2_STIN;
		frame = inframe & 1;
		break;
	F('C') F('D')
		spr2 = SPR2_STIL;
		frame = inframe & 1;
		break;
	F('E') F('F')
		spr2 = SPR2_STIR;
		frame = inframe & 1;
		break;
	F('G')
		spr2 = SPR2_SLWN;
		frame = 1;
		break;
	F('H')
		spr2 = SPR2_SLWL;
		frame = 1;
		break;
	F('I')
		spr2 = SPR2_SLWR;
		frame = 1;
		break;
	F('J')
		spr2 = SPR2_FSTN;
		frame = 1;
		break;
	F('K')
		spr2 = SPR2_FSTL;
		frame = 1;
		break;
	F('L')
		spr2 = SPR2_FSTR;
		frame = 1;
		break;
	F('M') F('N')
		spr2 = SPR2_DRLN;
		frame = inframe & 1;
		break;
	F('O') F('P')
		spr2 = SPR2_DRRN;
		frame = inframe & 1;
		break;
	F('Q')
		spr2 = SPR2_SPIN;
		break;
	F('R')
		spr2 = SPR2_KART;
		break;
	F('S')
		spr2 = SPR2_SIGN;
		break;
	default:
		spr2 = SPR2_KART;
		frame = (inframe & FF_FRAMEMASK) - 18; // not 19! frame 0 is squish
		break;
	}
#undef F
	if (outframe)
		*outframe = frame;
	return P_GetSkinSprite2(skin, spr2, NULL);
}

// returns the sound flags that should be applied to a voice's sound array
static int32_t R_GetVoiceArraySoundFlags(const kartvoice_t *voice, const sfxenum_t *array)
{
	if (array == &voice->overtake || array == &voice->hitem)
		return SF_NOINTERRUPT;
	else if (array == &voice->power)
		return SF_NOINTERRUPT|SF_X8AWAYSOUND;
	else
		return SF_NOINTERRUPT|SF_X2AWAYSOUND;
}

// parses the name of a voice sound array from S_SKIN without the "Voice" prefix
// returns the length and pointer to the matching voice sound array, or 0 if nothing matched
static size_t R_ParseVoiceSoundKey(kartvoice_t *voice, const char *name, sfxenum_t **outarray)
{
	// woah! comma operator!
#define S(str, ret) if (fasticmp(name, #str)) return *outarray = voice->ret, sizeof(voice->ret)/sizeof(*voice->ret)
#define S1(str, ret) if (fasticmp(name, #str)) return *outarray = &voice->ret, 1
	S1(WIN, win);
	S1(LOSE, lose);
	S(HURT, pain);
	S(PAIN, pain);
	S(DAMAGE, pain);
	S(ATTACK, attack);
	S(BOOST, boost);
	S1(SLOW, overtake);
	S1(OVERTAKE, overtake);
	S1(PASS, overtake);
	S1(HITEM, hitem);
	S1(HITCONFIRM, hitem);
	S1(GLOAT, power);
	S1(TALK, talk);
	S1(FAST, fast);
	S1(GOOD, good);
	S1(DNF, dnf);
	S1(CSEL, select);
	S1(SELECT, select);
	S(IDLE, idle);
#undef S

	return 0;
}

static uint32_t R_ParseVehicleSoundKey(const char *name)
{
	uint32_t i = 0;
#define S(str) if (fasticmp(name, #str)) return i; else i++;
	S(ENGINE00);
	S(ENGINE01);
	S(ENGINE02);
	S(ENGINE03);
	S(ENGINE04);
	S(ENGINE05);
	S(ENGINE06);
	S(ENGINE07);
	S(ENGINE08);
	S(ENGINE09);
	S(ENGINE10);
	S(ENGINE11);
	S(ENGINE12);
	// NUMENGINESOUNDS
	S(SELECT);
#undef S

	return i;
}

sfxenum_t R_GetLegacySkinSound(const kartvoice_t *voice, sfxenum_t sound)
{
	switch (sound)
	{
		case sfx_kwin: // Win quote
			return voice->win;
		case sfx_klose: // Lose quote
			return voice->lose;
		case sfx_khurt1: // Pain
		case sfx_khurt2:
			return voice->pain[sound - sfx_khurt1];
		case sfx_kattk1: // Offense item taunt
		case sfx_kattk2:
			return voice->attack[sound - sfx_kattk1];
		case sfx_kbost1: // Boost item taunt
		case sfx_kbost2:
			return voice->boost[sound - sfx_kbost1];
		case sfx_kslow: // Overtake taunt
			return voice->overtake;
		case sfx_khitem: // Hit confirm taunt
			return voice->hitem;
		case sfx_kgloat: // Power item taunt
			return voice->power;
		case sfx_ktalk: // Talk
			if (!voice->talk)
			{
				return sfx_conver;
			}
			return voice->talk;
		case sfx_kfast: // Launched
			if (!voice->fast)
			{
				return voice->win;
			}
			return voice->boost[0];
		case sfx_kgood: // OK rank placement
			if (!voice->good)
			{
				return voice->win;
			}
			return voice->good;
		case sfx_kdnf: // Killed by DNF
			if (!voice->dnf)
			{
				return voice->lose;
			}
			return voice->dnf;
		case sfx_kcsel: // CSS select
			if (!voice->select)
			{
				return voice->overtake;
			}
			return voice->select;
		case sfx_kidle1:
		case sfx_kidle2:
			if (!(voice->idle[0] || voice->idle[1]))
			{
				return sfx_None;
			}
			return voice->idle[sound - sfx_kidle1];
		default:
			return sfx_thok;
	}
}

static void Sk_SetDefaultValue(skin_t *skin)
{
	//
	// set default skin values
	//
	memset(skin, 0, sizeof (skin_t));
	snprintf(skin->name,
		sizeof skin->name, "skin %u", (uint32_t)(skin->skinnum));
	skin->name[sizeof skin->name - 1] = '\0';
	skin->wadnum = INT16_MAX;

	skin->flags = 0;

	strcpy(skin->realname, "Someone");
	strncpy(skin->facerank, "MISSING", 9);
	strncpy(skin->facewant, "MISSING", 9);
	strncpy(skin->facemmap, "MISSING", 9);
	skin->starttranscolor = 96;
	skin->prefcolor = SKINCOLOR_GREEN;
	skin->supercolor = SKINCOLOR_SUPER1;
	skin->prefoppositecolor = 0; // use tables

	skin->kartspeed = 5;
	skin->kartweight = 5;

	skin->followitem = 0;

	skin->highresscale = FRACUNIT;
}

static void R_IHateThatHedgehog(uint16_t wadnum);

//
// Initialize the basic skins
//
void R_InitSkins(void)
{
	size_t i;

	// doesn't seem right but it's what the original did
	memset(skinsorted, 0, sizeof(skinsorted));
	// no default skin.
	numskins = 0;

	ResetVehiclesList();

	for (i = 0; i < numwadfiles; i++)
	{
		if (i == MAINWAD_CHARS)
			R_IHateThatHedgehog((uint16_t)i);
		R_AddSkins((uint16_t)i);
		R_AddVehicles((uint16_t)i);
		if (!wadfiles[i]->compatmode)
			R_PatchSkins((uint16_t)i);
		R_LoadSpriteInfoLumps(i, wadfiles[i]->numlumps);

#ifdef HAVE_DISCORDRPC
		if (i < NUMMAINWADS)
			g_discord_skins = numskins;
#endif
	}
	ST_ReloadSkinFaceGraphics();
}

uint8_t *R_GetSkinAvailabilities(void)
{
	uint8_t i, shif, byte;
	int32_t skinid;
	static uint8_t responsebuffer[MAXAVAILABILITY];

	memset(&responsebuffer, 0, sizeof(responsebuffer));

	for (i = 0; i < MAXUNLOCKABLES; i++)
	{
		if (unlockables[i].type != SECRET_SKIN)
			continue;

		if (unlockables[i].unlocked != true)
			continue;

		skinid = M_UnlockableSkinNum(&unlockables[i]);

		if (skinid < 0 || skinid >= MAXSKINUNAVAILABLE)
			continue;

		shif = (skinid % 8);
		byte = (skinid / 8);

		responsebuffer[byte] |= (1 << shif);
	}

	return responsebuffer;
}

//
// From callmore's skin select
// Sort function(s) for sorting skins
//
static int CompareSkinVehicleIds(const void *a, const void *b)
{
	const int32_t val_a = *((const int32_t *)a);
	const int32_t val_b = *((const int32_t *)b);
	if (val_a > val_b)
			return 1;
	else if (val_a < val_b)
		return -1;
	else
		return 0;
}

static int CompareSkinNames(const void *a, const void *b)
{
	const skin_t *in1 = skins[*(const int32_t *)a];
	const skin_t *in2 = skins[*(const int32_t *)b];
	return strcmp(in1->realname, in2->realname);
}

static int CompareSkinSpeeds(const void *a, const void *b)
{
	const skin_t *in1 = skins[*(const int32_t *)a];
	const skin_t *in2 = skins[*(const int32_t *)b];
	int32_t temp = 0;
	// check speed
	if (in1->kartspeed < in2->kartspeed)
		return -1;
	else if (in2->kartspeed < in1->kartspeed)
		return 1;
	// then check weight
	if (in1->kartweight < in2->kartweight)
		return -1;
	else if (in2->kartweight < in1->kartweight)
		return 1;
	// then check name
	if ((temp = strcmp(in1->realname, in2->realname)))
		return temp;
	// sort by internal name
	return strcmp(in1->name, in2->name);
}

static int CompareSkinWeights(const void *a, const void *b)
{
	const skin_t *in1 = skins[*(const int32_t *)a];
	const skin_t *in2 = skins[*(const int32_t *)b];
	int32_t temp = 0;
	// check weight
	if (in1->kartweight < in2->kartweight)
		return -1;
	else if (in2->kartweight < in1->kartweight)
		return 1;
	// then check speed
	if (in1->kartspeed < in2->kartspeed)
		return -1;
	else if (in2->kartspeed < in1->kartspeed)
		return 1;

	// then check name (this sets temp while comparing, not check temp against compare)
	if ((temp = strcmp(in1->realname, in2->realname)))
		return temp;
	// sort by internal name
	return strcmp(in1->name, in2->name);
}

static int CompareSkinAccels(const void *a, const void *b)
{
	return CompareSkinSpeeds(b, a);
}

static int CompareSkinHandlings(const void *a, const void *b)
{
	return CompareSkinWeights(b, a);
}

static int CompareSkinColours(const void *a, const void *b)
{
	const skin_t *in1 = skins[*(const int32_t *)a];
	const skin_t *in2 = skins[*(const int32_t *)b];
	int32_t temp = 0;

	// check prefcolor
	if (in1->prefcolor < in2->prefcolor)
		return -1;
	else if (in2->prefcolor < in1->prefcolor)
		return 1;
	// then check name
	if ((temp = strcmp(in1->realname, in2->realname)))
		return temp;
	// sort by internal name
	return strcmp(in1->name, in2->name);
}

void SortSkins(void)
{
	int (*_sortingFunc)(const void *, const void *);
	switch (cv_skinselectsort.value)
	{
		case SKINMENUSORT_NAME:
			_sortingFunc = CompareSkinNames;
			break;
		case SKINMENUSORT_SPEED:
			_sortingFunc = CompareSkinSpeeds;
			break;
		case SKINMENUSORT_WEIGHT:
			_sortingFunc = CompareSkinWeights;
			break;
		case SKINMENUSORT_ACCEL:
			_sortingFunc = CompareSkinAccels;
			break;
		case SKINMENUSORT_HANDLING:
			_sortingFunc = CompareSkinHandlings;
			break;
		case SKINMENUSORT_PREFCOLOR:
			_sortingFunc = CompareSkinColours;
			break;
		default:
			_sortingFunc = CompareSkinVehicleIds;
			break;
	}
	qs22j(skinsorted, numskins, sizeof(int32_t), _sortingFunc);
}

int32_t FindSortedSkinIndex(int32_t skinnum)
{
	for (int32_t i = 0; i < numskins; i++)
	{
		if (skinsorted[i] == skinnum) return i;
	}
	return 0;
}

// returns true if available in circumstances, otherwise nope
// warning don't use with an invalid skinnum other than -1 which always returns true
dboolean R_SkinUsable(int32_t playernum, int32_t skinnum)
{
	dboolean needsunlocked = false;
	dboolean useplayerstruct = (Playing() && playernum != -1);
	uint8_t i;
	int32_t skinid;

	if (skinnum == -1)
	{
		// Simplifies things elsewhere, since there's already plenty of checks for less-than-0...
		return true;
	}

	if (modeattacking)
	{
		// If you have someone else's run, you should be able to take a look
		return true;
	}

	if (K_CanChangeRules(true) && (cv_forceskin.value == skinnum))
	{
		// Being forced to play as this character by the server
		return true;
	}

	if (metalrecording)
	{
		// Recording a Metal Sonic race
		const int32_t metalskin = R_SkinAvailable("metalsonic");
		return (skinnum == metalskin);
	}

	if (skinnum >= MAXSKINUNAVAILABLE)
	{
		// Keeping our packet size nice and sane in the wake of MAXSKINS increase, as suggested by toaster
		return true;
	}

	// Determine if this character is supposed to be unlockable or not
	for (i = 0; i < MAXUNLOCKABLES; i++)
	{
		if (unlockables[i].type != SECRET_SKIN)
			continue;

		skinid = M_UnlockableSkinNum(&unlockables[i]);

		if (skinid != skinnum)
			continue;

		// i is now the unlockable index, we can use this later
		needsunlocked = true;
		break;
	}

	if (needsunlocked == false)
	{
		// Didn't trip anything, so we can use this character.
		return true;
	}

	// Ok, you can use this character IF you have it unlocked.
	if (useplayerstruct)
	{
		// Use the netgame synchronized unlocks.
		uint8_t shif = (skinnum % 8);
		uint8_t byte = (skinnum / 8);
		return !!(players[playernum].availabilities[byte] & (1 << shif));
	}

	// Use the unlockables table directly
	return (dboolean)(unlockables[i].unlocked);
}

// returns the skin number if the skin name is found (loaded from pwad)
// warning return -1 if not found
int32_t R_SkinAvailableEx(const char *name, dboolean usehash)
{
	int32_t i;

	if (name == NULL)
		return -1;

	uint32_t hash = usehash == false ? 0 : HASH32(name, strlen(name));

	for (i = 0; i < numskins; i++)
	{
		if (usehash && skins[i]->namehash != hash)
			continue;

		if (fasticmp(skins[i]->name,name))
			return i;
	}
	return -1;
}

// Gets the player to the first usuable skin in the game.
// (If your mod locked them all, then you kinda stupid)
static int32_t GetPlayerDefaultSkin(int32_t playernum)
{
	int32_t i;

	for (i = 0; i < numskins; i++)
	{
		if (R_SkinUsable(playernum, i))
		{
			return i;
		}
	}

	I_Error("All characters are locked!");
	return 0;
}

//
// Sort function(s) for sorting vehicles
//
static int CompareVehicleNames(const void *a, const void *b)
{
	const vehicle_t *in1 = &vehicles[*(const int32_t *)a];
	const vehicle_t *in2 = &vehicles[*(const int32_t *)b];
	return strcmp(in1->realname, in2->realname);
}

static int CompareVehicleClasses(const void *a, const void *b)
{
	const vehicle_t *in1 = &vehicles[*(const int32_t *)a];
	const vehicle_t *in2 = &vehicles[*(const int32_t *)b];
	const vehiclekind_e class1 = R_GetVehicleKindFromClass(in1->vehicleclass);
	const vehiclekind_e class2 = R_GetVehicleKindFromClass(in2->vehicleclass);
	int32_t temp = 0;
	
	if (class1 > class2)
		return 1;
	if (class1 < class2)
		return -1;

	// then check name
	if ((temp = strcmp(in1->realname, in2->realname)))
		return temp;
	// sort by internal name
	return strcmp(in1->name, in2->name);
}

void ResetVehiclesList(void)
{
	numfilteredvehicles = numvehicles;
	memset(vehiclesorted, 0, sizeof(vehiclesorted));
	for (int i = 0; i < numvehicles; i++)
	{
		vehiclesorted[i] = i;
	}
}

void FilterVehiclesForSkin(int32_t skinnum)
{
	if (skinnum < 0 || skinnum > numskins)
	{
		ResetVehiclesList();
		return;
	}
	
	if (!(skins[skinnum]->flags & SF_COMPOSITE))
	{
		ResetVehiclesList();
		return;
	}

	skin_t *skin = skins[skinnum];
	numfilteredvehicles = 0;
	memset(vehiclesorted, 0, sizeof(vehiclesorted));
	for (int i = 0; i < numvehicles; i++)
	{
		vehicle_t *vehicle = &vehicles[i];
		if ((skin->vehicleclass & vehicle->vehicleclass))
		{
			vehiclesorted[numfilteredvehicles] = vehicle->vehiclenum;
			numfilteredvehicles++;
		}
	}
}

void SortVehicles(void)
{
	int (*_sortingFunc)(const void *, const void *);
	switch (cv_vehicleselectsort.value)
	{
		case VECHMENUSORT_NAME:
			_sortingFunc = CompareVehicleNames;
			break;
		case VECHMENUSORT_CLASS:
			_sortingFunc = CompareVehicleClasses;
			break;
		default:
			_sortingFunc = CompareSkinVehicleIds;
			break;
	}
	qs22j(vehiclesorted, numfilteredvehicles, sizeof(int32_t), _sortingFunc);
}

int32_t FindSortedVehicleIndex(int32_t vehiclenum)
{
	for (int32_t i = 0; i < numfilteredvehicles; i++)
	{
		if (vehiclesorted[i] == vehiclenum) return i;
	}
	return 0;
}

int32_t R_PlayerDefaultVehicle(int32_t playernum)
{
	int32_t i;

	for (i = 0; i < numvehicles; i++)
	{
		if (R_VehicleUsable(playernum, i, players[playernum].skin))
		{
			return i;
		}
	}

	return 0;
}

// only allow vehicles that the player skin can fit in
dboolean R_VehicleUsable(int32_t playernum, int32_t vehiclenum, int32_t skinnum)
{
	if (playernum < 0 || skinnum < 0)
		return true;
	skin_t *skin = skins[skinnum];
	vehicle_t *vehicle = &vehicles[vehiclenum];

	return (skin->vehicleclass & vehicle->vehicleclass);
}

uint16_t R_VehicleAvailable(const char *name)
{
	int32_t i;

	for (i = 0; i < numvehicles; i++)
	{
		// search in the skin list
		if (fasticmp(vehicles[i].name, name))
			return i;
	}
	return UINT16_MAX;
}

// network code calls this when a 'skin change' is received
void SetPlayerSkin(int32_t playernum, const char *skinname)
{
	int32_t i = R_SkinAvailable(skinname);
	player_t *player = &players[playernum];

	if ((i != -1) && R_SkinUsable(playernum, i))
	{
		SetPlayerSkinByNum(playernum, i);
		return;
	}

	if (P_IsLocalPlayer(player))
		CONS_Alert(CONS_WARNING, M_GetText("Skin '%s' not found.\n"), skinname);
	else if(server || IsPlayerAdmin(consoleplayer))
		CONS_Alert(CONS_WARNING, M_GetText("Player %d (%s) skin '%s' not found\n"), playernum, player_names[playernum], skinname);

	SetPlayerSkinByNum(playernum, GetPlayerDefaultSkin(playernum));
}

// Same as SetPlayerSkin, but uses the skin #.
// network code calls this when a 'skin change' is received
void SetPlayerSkinByNum(int32_t playernum, int32_t skinnum)
{
	player_t *player = &players[playernum];
	skin_t *skin = skins[skinnum];
	//uint16_t newcolor = 0;
	//uint8_t i;

	if (skinnum >= 0 && skinnum < numskins && R_SkinUsable(playernum, skinnum)) // Make sure it exists!
	{
		player->skin = skinnum;

		player->charflags = (uint32_t)skin->flags;

		player->followitem = skin->followitem;

		if (player->kartspeedrestat != 0 || player->kartweightrestat != 0)
		{
			player->kartspeed = player->kartspeedrestat;
			player->kartweight = player->kartweightrestat;
		}
		else
		{
			player->kartspeed = skin->kartspeed;
			player->kartweight = skin->kartweight;
		}

#if 0
		if (!(cht_debug || devparm) && !(netgame || multiplayer || demo.playback))
		{
			for (i = 0; i <= r_splitscreen; i++)
			{
				if (playernum == g_localplayers[i])
				{
					CV_StealthSetValue(&cv_playercolor[i], skin->prefcolor);
				}
			}

			player->skincolor = newcolor = skin->prefcolor;
			K_KartResetPlayerColor(player);
		}
#endif

		if (player->followmobj)
		{
			P_RemoveMobj(player->followmobj);
			P_SetTarget(&player->followmobj, NULL);
		}

		if (player->mo)
		{
			R_ApplySkin(player->mo, skin);

			P_SetScale(player->mo, player->mo->scale);
			P_SetPlayerMobjState(player->mo, player->mo->state-states); // Prevent visual errors when switching between skins with differing number of frames
		}

		// for replays: We have changed our skin mid-game; let the game know so it can do the same in the replay!
		demo_extradata[playernum] |= DXD_SKIN;

#ifdef HAVE_DISCORDRPC
		if (player - players == consoleplayer)
			DRPC_UpdatePresence();
#endif

		return;
	}

	if (P_IsLocalPlayer(player))
		CONS_Alert(CONS_WARNING, M_GetText("Requested skin %d not found\n"), skinnum);
	else if(server || IsPlayerAdmin(consoleplayer))
		CONS_Alert(CONS_WARNING, "Player %d (%s) skin %d not found\n", playernum, player_names[playernum], skinnum);

	SetPlayerSkinByNum(playernum, GetPlayerDefaultSkin(playernum)); // not found, put in the default skin
}

// Gets the corresponding voice ID for a given voice's name.
// Returns MAXSKINVOICES if nothing is found.
int32_t R_FindIDForVoice(skin_t *skin, const char* voicename)
{
	int32_t i;

	if (skin == NULL || voicename == NULL)
		return MAXSKINVOICES;

	// Scan through our allocated skin voices for the wanted voice.

	// First pass: Check the actual name.
	for (i = 0; i < skin->numvoices; i++)
	{
		if (strnicmp(voicename, skin->voices[i].name, VOICENAMESIZE) == 0)
		{
			// Found a voice.
			return i;
		}
	}

	// Second pass: check the display name.
	for (i = 0; i < skin->numvoices; i++)
	{
		// Whatever. Go, my code duplication!
		if (strnicmp(voicename, skin->voices[i].realname, VOICENAMESIZE) == 0)
		{
			// Found a voice.
			return i;
		}
	}

	// Couldn't find a voice.
	return MAXSKINVOICES;
}

// network code calls this when a 'voice change' is received
void SetPlayerVoice(int32_t playernum, const char *voicename)
{
	int32_t voxid = R_FindIDForVoice(skins[players[playernum].skin], voicename);

	if (voxid == MAXSKINVOICES)
	{
		// Couldn't find a voice. Default to the skin's default.
		voxid = 0;
	}

	SetPlayerVoiceByNum(playernum, voxid);
}

// network code calls this when a 'voice change' is received
void SetPlayerVoiceByNum(int32_t playernum, uint16_t voicenum)
{
	player_t* player = &players[playernum];

	if (player->voice_id == voicenum)
	{
		// Same ID? Seems suspicious...

		if (P_MobjWasRemoved(player->mo))
			return; // Unfortunately, we have no object, so we'll assume it's a dupe...

		if (!player->mo->voice)
			return; // We somehow have no voice either!

		// Check the actual voice structs to be absolutely sure.
		if (player->mo->voice == &skins[player->skin]->voices[voicenum])
		{
			// Hey... this voice is the same as before!
			return;
		}
	}

	player->voice_id = voicenum;

	if (!P_MobjWasRemoved(player->mo))
		player->mo->voice = &skins[player->skin]->voices[voicenum];

	// Tell the demo that we've updated our voice_id as well.
	demo_extradata[playernum] |= DXD_SKIN;
}

/**	\brief	Applies the skin and its default voice.

	\param	mo		(mobj_t) the given object the skin and voice are being assigned to
	\param	skin	(skin_t) the skin to attach to the object. The voice is sourced from this skin
*/
void R_ApplySkin(mobj_t *mo, skin_t *skin)
{
	mo->skin = skin;
	mo->voice = &((skin_t *)mo->skin)->voices[0];
}

/**	\brief	Applies only the skin.

	\param	mo		(mobj_t) the given object the skin is being assigned to
	\param	skin	(skin_t) the skin to attach to the object
*/
void R_ApplySkinOnly(mobj_t *mo, skin_t *skin)
{
	mo->skin = skin;
}

void SetPlayerVehicle(int32_t playernum, const char *vehiclename)
{
	uint16_t i = R_VehicleAvailable(vehiclename);
	player_t *player = &players[playernum];

	if (!(skins[player->skin]->flags & SF_COMPOSITE))
	{
		SetPlayerVehicleByNum(playernum, 0);
		return;
	}

	if ((i != UINT16_MAX) && R_VehicleUsable(playernum, i, player->skin))
	{
		SetPlayerVehicleByNum(playernum, i);
		return;
	}

	if (i != UINT16_MAX)
	{
		if (P_IsLocalPlayer(player))
			CONS_Alert(CONS_WARNING, M_GetText("Vehicle '%s' is not supported by your skin.\n"), vehiclename);
		else if (server || IsPlayerAdmin(consoleplayer))
			CONS_Alert(CONS_WARNING, M_GetText("Player %d (%s) vehicle '%s' can't be used by their skin\n"), playernum, player_names[playernum], vehiclename);
	}
	else
	{
		if (P_IsLocalPlayer(player))
			CONS_Alert(CONS_WARNING, M_GetText("Vehicle '%s' not found.\n"), vehiclename);
		else if (server || IsPlayerAdmin(consoleplayer))
			CONS_Alert(CONS_WARNING, M_GetText("Player %d (%s) vehicle '%s' not found\n"), playernum, player_names[playernum], vehiclename);
	}

	SetPlayerVehicleByNum(playernum, R_PlayerDefaultVehicle(playernum));
}

void SetPlayerVehicleByNum(int32_t playernum, int32_t vehiclenum)
{
	player_t *player = &players[playernum];
	vehicle_t *vehicle = &vehicles[vehiclenum];

	if (numvehicles == 0)
		I_Error("No vehicles loaded!?");

	if ((!(skins[player->skin]->flags & SF_COMPOSITE) || vehiclenum == 0) || (vehiclenum >= 0 && vehiclenum < numvehicles && R_VehicleUsable(playernum, vehiclenum, player->skin))) // Make sure it exists!
	{
		player->vehicle = vehiclenum;

		if (player->mo)
		{
			R_ApplyVehicle(player->mo, vehicle);

			P_SetScale(player->mo, player->mo->scale);
			P_SetPlayerMobjState(player->mo, player->mo->state-states); // Prevent visual errors when switching between skins with differing number of frames
		}

		// for replays: We have changed our skin mid-game; let the game know so it can do the same in the replay!
		demo_extradata[playernum] |= DXD_SKIN;

		return;
	}

	if (P_IsLocalPlayer(player))
		CONS_Alert(CONS_WARNING, M_GetText("Requested vehicle %d not found\n"), vehiclenum);
	else if (server || IsPlayerAdmin(consoleplayer))
		CONS_Alert(CONS_WARNING, "Player %d (%s) vehicle %d not found\n", playernum, player_names[playernum], vehiclenum);

	SetPlayerVehicleByNum(playernum, R_PlayerDefaultVehicle(playernum)); // not found, put in the default vehicle
}

/**	\brief	Applies the vehicle.

	\param	mo		(mobj_t) the given object the vehicle is being assigned to
	\param	vehicle	(skin_t) the vehicle to set to the object
*/
void R_ApplyVehicle(mobj_t *mo, vehicle_t *vehicle)
{
	mo->vehicle = vehicle;
}

//
// Add skins from a pwad, each skin preceded by 'S_SKIN' marker
//

// Does the same is in w_wad, but check only for
// the first 6 characters (this is so we can have S_SKIN1, S_SKIN2..
// for wad editors that don't like multiple resources of the same name)
//
static uint16_t W_CheckForSkinMarkerInPwad(uint16_t wadid, uint16_t startlump)
{
	uint16_t i;
	const char *S_SKIN = "S_SKIN";
	lumpinfo_t *lump_p;

	// scan forward, start at <startlump>
	if (startlump < wadfiles[wadid]->numlumps)
	{
		lump_p = wadfiles[wadid]->lumpinfo + startlump;
		for (i = startlump; i < wadfiles[wadid]->numlumps; i++, lump_p++)
			if (memcmp(lump_p->name,S_SKIN,6)==0)
				return i;
	}
	return INT16_MAX; // not found
}

// turn _ into spaces and . into katana dot
#define SYMBOLCONVERT(name) for (value = name; *value; value++)\
	{\
		if (*value == '_') *value = ' ';\
	}

//
// Patch skins from a pwad, each skin preceded by 'P_SKIN' marker
//

// Does the same is in w_wad, but check only for
// the first 6 characters (this is so we can have P_SKIN1, P_SKIN2..
// for wad editors that don't like multiple resources of the same name)
//
static uint16_t W_CheckForPatchSkinMarkerInPwad(uint16_t wadid, uint16_t startlump)
{
	uint16_t i;
	const char *P_SKIN = "P_SKIN";
	lumpinfo_t *lump_p;

	// scan forward, start at <startlump>
	if (startlump < wadfiles[wadid]->numlumps)
	{
		lump_p = wadfiles[wadid]->lumpinfo + startlump;
		for (i = startlump; i < wadfiles[wadid]->numlumps; i++, lump_p++)
			if (memcmp(lump_p->name,P_SKIN,6)==0)
				return i;
	}
	return INT16_MAX; // not found
}

static uint16_t W_CheckForVehicleMarkerInPwad(uint16_t wadid, uint16_t startlump)
{
	uint16_t i;
	const char *S_SKIN = "S_KART";
	lumpinfo_t *lump_p;

	// scan forward, start at <startlump>
	if (startlump < wadfiles[wadid]->numlumps)
	{
		lump_p = wadfiles[wadid]->lumpinfo + startlump;
		for (i = startlump; i < wadfiles[wadid]->numlumps; i++, lump_p++)
			if (memcmp(lump_p->name,S_SKIN,6)==0)
				return i;
	}
	return INT16_MAX; // not found
}

#define NUMKARTFRAMES 19
#define S(f, s) { f - 'A', SPR2_##s },
const uint8_t kart2spr2[26][2] = {
	S('A', STIN)
	S('B', STIN)
	S('C', STIL)
	S('D', STIL)
	S('E', STIR)
	S('F', STIR)
	S('J', SLWN)
	S('G', SLWN)
	S('K', SLWL)
	S('H', SLWL)
	S('L', SLWR)
	S('I', SLWR)
	S('A', FSTN)
	S('J', FSTN)
	S('C', FSTL)
	S('K', FSTL)
	S('E', FSTR)
	S('L', FSTR)
	S('M', DRLN)
	S('N', DRLN)
	S('O', DRRN)
	S('P', DRRN)
	S('Q', SPIN)
	S('Q', DEAD)
	S('R', KART)
	S('S', SIGN)
};
#undef S

static void R_LoadSkinSprites(uint16_t wadnum, uint16_t *lump, uint16_t *lastlump, skin_t *skin)
{
	uint16_t newlastlump;
	uint8_t sprite2;

	*lump += 1; // start after S_SKIN
	*lastlump = W_CheckNumForNamePwad("S_END",wadnum,*lump); // stop at S_END
	*lastlump = min(*lastlump, wadfiles[wadnum]->numlumps); // or end of WAD

	// old wadding practices die hard -- stop at S_SKIN (or P_SKIN) or S_START if they come before S_END.
	newlastlump = W_FindNextEmptyInPwad(wadnum,*lump);
	if (newlastlump < *lastlump) *lastlump = newlastlump;
	newlastlump = W_CheckForSkinMarkerInPwad(wadnum,*lump);
	if (newlastlump < *lastlump) *lastlump = newlastlump;
	newlastlump = W_CheckForPatchSkinMarkerInPwad(wadnum,*lump);
	if (newlastlump < *lastlump) *lastlump = newlastlump;
	newlastlump = W_CheckNumForNamePwad("S_START",wadnum,*lump);
	if (newlastlump < *lastlump) *lastlump = newlastlump;

	/*// ...and let's handle super, too
	newlastlump = W_CheckNumForNamePwad("S_SUPER",wadnum,*lump);
	if (newlastlump < *lastlump)
	{
		newlastlump++;
		// load all sprite sets we are aware of... for super!
		for (sprite2 = 0; sprite2 < free_spr2; sprite2++)
			R_AddSingleSpriteDef(spr2names[sprite2], &skin->sprites[FF_SPR2SUPER|sprite2], wadnum, newlastlump, *lastlump);

		newlastlump--;
		*lastlump = newlastlump; // okay, make the normal sprite set loading end there
	}*/

	dboolean oldsonic = fastcmp(skin->name, "oldsonic") && wadnum == MAINWAD_MAIN;

	if (!wadfiles[wadnum]->compatmode && !oldsonic)
	{
		// load all sprite sets we are aware of... for normal stuff.
		for (sprite2 = 0; sprite2 < free_spr2; sprite2++)
			R_AddSingleSpriteDef(spr2names[sprite2], &skin->sprites[sprite2], wadnum, *lump, *lastlump);
	}
	else
	{
		// okay, now we have to get fancy...
		// first, just dump all the frames in a temporary def
		size_t i;
		spritedef_t *sd, tmp = oldsonic ? sprites[SPR_PLAY] : (spritedef_t){0};
		spriteframe_t *sf;
		if (!oldsonic)
		{
			const char *sprname = W_CheckNameForNumPwad(wadnum, *lump);
			for (newlastlump = *lump; newlastlump < *lastlump; newlastlump++)
				if (memcmp(W_CheckNameForNumPwad(wadnum, newlastlump), sprname, 4))
					break;
			*lastlump = newlastlump;
			R_AddSingleSpriteDef(sprname, &tmp, wadnum, *lump, *lastlump);
		}

		if (tmp.numframes < NUMKARTFRAMES)
			I_Error("R_LoadSkinSprites: too few frames for kart skin");

		// now shuffle them around to fit the new SPR2 system
		// iterate over kart2spr2, then add any excess frames to SPR2_KART
#define SPR2COUNT sizeof(kart2spr2)/sizeof(*kart2spr2)
		for (i = 0; i < SPR2COUNT - NUMKARTFRAMES + tmp.numframes; i++)
		{
			dboolean excess = i >= SPR2COUNT;
			sf = &tmp.spriteframes[excess ? i - SPR2COUNT + NUMKARTFRAMES : kart2spr2[i][0]];
			sd = &skin->sprites[excess ? SPR2_KART : kart2spr2[i][1]];
			sd->spriteframes = Z_Realloc(sd->spriteframes, sizeof(*sd->spriteframes) * (sd->numframes+1), PU_STATIC, NULL);
			sd->spriteframes[sd->numframes++] = *sf;
		}
		if (!oldsonic)
			Z_Free(tmp.spriteframes);
#undef SPR2COUNT

		if (!(skin->flags & SF_NOCOMPATROTATE))
		{
			// now we have to rotate the drift frames. i hate this.
			sd = &skin->sprites[SPR2_DRRN];
			for (i = 0; i < sd->numframes; i++)
			{
				sf = &sd->spriteframes[i];
				if (sf->rotate != SRF_3D)
					continue;
				lumpnum_t lastpat = sf->lumppat[7];
				size_t lastid = sf->lumpid[7];
				for (int r = 7; r >= 1; r--)
				{
					sf->lumppat[r] = sf->lumppat[r-1];
					sf->lumpid[r] = sf->lumpid[r-1];
				}
				sf->lumppat[0] = lastpat;
				sf->lumpid[0] = lastid;
				sf->flip = (sf->flip & 0xff00) | ((sf->flip & 0x80) >> 7) | ((sf->flip & 0x7f) << 1);
			}
			sd = &skin->sprites[SPR2_DRLN];
			for (i = 0; i < sd->numframes; i++)
			{
				sf = &sd->spriteframes[i];
				if (sf->rotate != SRF_3D)
					continue;
				lumpnum_t firstpat = sf->lumppat[0];
				size_t firstid = sf->lumpid[0];
				for (int r = 0; r < 8; r++)
				{
					sf->lumppat[r] = sf->lumppat[r+1];
					sf->lumpid[r] = sf->lumpid[r+1];
				}
				sf->lumppat[7] = firstpat;
				sf->lumpid[7] = firstid;
				sf->flip = (sf->flip & 0xff00) | ((sf->flip & 0x01) << 7) | ((sf->flip & 0xfe) >> 1);
			}
		}

		R_AddKartFaces(skin);

		skin->flags |= SF_OLDDEATH;
	}

	if (skin->sprites[0].numframes == 0)
		I_Error("R_LoadSkinSprites: no frames found for sprite SPR2_%s\n", spr2names[0]);

	if (skin->flags & SF_COMPOSITE)
		R_GenerateCompositePlayerSprites(skin->sprites);
}
#undef NUMKARTFRAMES

static void R_LoadVehicleSprites(uint16_t wadnum, uint16_t *lump, uint16_t *lastlump, vehicle_t *vehicle)
{
	uint16_t newlastlump;
	uint8_t spriteV;

	*lump += 1; // start after S_SKIN
	*lastlump = W_CheckNumForNamePwad("S_END",wadnum,*lump); // stop at S_END

	// old wadding practices die hard -- stop at S_SKIN (or P_SKIN) or S_START if they come before S_END.
	newlastlump = W_FindNextEmptyInPwad(wadnum,*lump);
	if (newlastlump < *lastlump) *lastlump = newlastlump;
	newlastlump = W_CheckForVehicleMarkerInPwad(wadnum,*lump);
	if (newlastlump < *lastlump) *lastlump = newlastlump;
	//newlastlump = W_CheckForPatchSkinMarkerInPwad(wadnum,*lump);
	//if (newlastlump < *lastlump) *lastlump = newlastlump;
	newlastlump = W_CheckNumForNamePwad("S_START",wadnum,*lump);
	if (newlastlump < *lastlump) *lastlump = newlastlump;

	// load all sprite sets we are aware of... for normal stuff.
	for (spriteV = 0; spriteV < free_sprV; spriteV++)
		R_AddSingleSpriteDef(sprVnames[spriteV], &vehicle->sprites[spriteV], wadnum, *lump, *lastlump);

	if (vehicle->sprites[0].numframes == 0)
		return;//I_Error("R_LoadVehicleSprites: no frames found for sprite SPRV_%s\n", sprVnames[0]);

	R_GenerateVehicleSprites(vehicle->sprites);
}

static void R_IHateThatHedgehog(uint16_t wadnum)
{
	skin_t *skin;;

	skins = Z_Realloc(skins, sizeof(skin_t*) * (numskins + 1), PU_STATIC, NULL);
	skin = skins[numskins] = Z_Calloc(sizeof(skin_t), PU_STATIC, NULL);
	Sk_SetDefaultValue(skin);
	skin->skinnum = numskins;
	skin->wadnum = wadnum;
	strcpy(skin->name, "oldsonic");
	skin->namehash = HASH32(skin->name, strlen(skin->name));

	Forceskin_cons_t[1].value = 0;
	Forceskin_cons_t[1].strvalue = skin->name;

#ifdef HWRENDER
	if (rendermode == render_opengl)
		HWR_AddPlayerModel(0);
#endif
	numskins++;
}

static kartvoice_t *allocvoice;

static int32_t R_AddSkinToMultiVoiceArray(skin_t * skin)
{
	if (num_multivoiceskins < 1)
	{
		// Nobody's home, add ourselves to the array
		multivoiceskins[0] = skin;
	}
	else
	{
		// Comb through all the skins in the multivoice array to make sure we're not adding a dupe
		if (num_multivoiceskins < 2)
		{
			// Only one skin in here, just check if we match
			if (skin == multivoiceskins[0])
			{
				// Dupe
				return num_multivoiceskins;
			}

			multivoiceskins[1] = skin;
		}
		else
		{
			int32_t i = 0;

			for (i = 0; i < num_multivoiceskins; i++)
			{
				if (skin == multivoiceskins[i])
				{
					// Dupe, don't bother
					return num_multivoiceskins;
				}
			}

			multivoiceskins[num_multivoiceskins] = skin;
		}
	}

	return num_multivoiceskins++;
}

//
// Allocates a voice onto the dehacked list, and iterates the provided output pointer
// (should it exist).
//
static int32_t R_AllocKartVoice(skin_t *skin, const char* name)
{
	int32_t vox_id = R_FindIDForVoice(skin, name);
	if (vox_id != MAXSKINVOICES)
		return vox_id; // already allocated

	if (skin->numvoices == MAXSKINVOICES - 1)
		I_Error("Skin %s: ran out of free voice slots!", skin->name);

	kartvoice_t *voice = &skin->voices[skin->numvoices];
	strlcpy(voice->name, name, sizeof(voice->name));
	strlwr(voice->name);

	voice->id = skin->numvoices;

	voice->win = sfx_thok;
	voice->lose = sfx_thok;
	voice->pain[0] = voice->pain[1] = sfx_thok;
	voice->attack[0] = voice->attack[1] = sfx_thok;
	voice->boost[0] = voice->boost[1] = sfx_thok;
	voice->overtake = sfx_thok;
	voice->hitem = sfx_thok;
	voice->power = sfx_thok;
	
	voice->talk = sfx_None;
	voice->fast = sfx_None;
	voice->good = sfx_None;
	voice->dnf = sfx_None;
	voice->select = sfx_None;
	voice->idle[0] = voice->idle[1] = sfx_None;

	CONS_Printf("Voice '%s' allocated for skin '%s'.\n", voice->name, skin->name);

	skin->numvoices++;

	if (skin->numvoices > 1)
		R_AddSkinToMultiVoiceArray(skin);

	return max(0, skin->numvoices - 1);
}

// check for MD3 files embedded in the WAD
static void R_LoadSkinModel(skin_t *skin, uint16_t wadnum, uint16_t *lump)
{
#ifndef HWRENDER
	(void)skin;
	(void)wadnum;
	(void)lump;
#else
	if (*lump >= wadfiles[wadnum]->numlumps)
		return;

	md2_t *md2 = &md2_playermodels[skin->skinnum];
	lumpinfo_t *lump_p = wadfiles[wadnum]->lumpinfo + *lump;

	// TODO: real sloppy huh...
	lump_p++;
	if (fastcmp(lump_p->name, "MD3"))
	{
		*lump += 1;
		md2->lumpnum = (wadnum << 16) | *lump;
		md2->modeltype = wadfiles[wadnum]->compatmode ? MODELTYPE_OLDPLAYER : MODELTYPE_PLAYER;
		UnloadModel(md2->model);
		md2->model = NULL;
		if (*lump + 1 >= wadfiles[wadnum]->numlumps)
			return;
	}
	else
		return;

	lump_p++;
	if (fastcmp(lump_p->name, "TEXTURE"))
	{
		*lump += 1;
		md2->texlumpnum = (wadnum << 16) | *lump;
		Patch_Free(md2->grpatch);
		md2->grpatch = NULL;
		if (*lump + 1 >= wadfiles[wadnum]->numlumps)
			return;
	}
	else
		return;

	lump_p++;
	if (fastcmp(lump_p->name, "BLEND"))
	{
		*lump += 1;
		md2->blendlumpnum = (wadnum << 16) | *lump;
		Patch_Free(md2->blendgrpatch);
		md2->blendgrpatch = NULL;
		if (*lump + 1 >= wadfiles[wadnum]->numlumps)
			return;
	}
	else
		return;
#endif
}

// returns whether found appropriate property
static dboolean R_ProcessPatchableFields(skin_t *skin, char *stoken, char *value)
{
	dboolean compat = wadfiles[skin->wadnum]->compatmode;

	if (fasticmp(stoken, "rivals"))
	{
		size_t len = strlen(value);
		size_t i;
		char rivalname[SKINNAMESIZE+1] = {0};
		uint8_t pos = 0;
		uint8_t numrivals = 0;

		// Can't use strtok, because the above function's already using it.
		// Using it causes it to upset the saved pointer,
		// corrupting the reading for the rest of the file.

		// So instead we get to crawl through the value, character by character,
		// and write it down as we go, until we hit a comma or the end of the string.
		// Yaaay.

		for (i = 0; i <= len; i++)
		{
			if (numrivals >= SKINRIVALS)
			{
				break;
			}

			if (value[i] == ',' || i == len)
			{
				if (pos == 0)
					continue;

				STRBUFCPY(skin->rivals[numrivals], rivalname);
				strlwr(skin->rivals[numrivals]);
				numrivals++;

				if (i == len)
					break;

				for (; pos > 0; pos--)
				{
					rivalname[pos] = '\0';
				}

				continue;
			}

			if (pos > SKINNAMESIZE)
			{
				CONS_Alert(CONS_ERROR, "Rival names for skin %s are too long.\n", skin->name);
				break;
			}

			rivalname[pos] = value[i];
			pos++;
		}
	}

#define PROCESSANIM(field) \
else if (fasticmp(stoken, #field)) \
{ \
	size_t len = strlen(value); \
	size_t i; \
	char buf[4] = {0}; \
	uint8_t pos = 0; \
	uint8_t numframes = 0; \
	for (i = 0; i <= len; i++) \
	{ \
		if (numframes >= SKINCSSFRAMES) \
		{ \
			break; \
		} \
		if (value[i] == ',' || i == len) \
		{ \
			if (pos == 0) \
				continue; \
				\
			skin->field[numframes] = atoi(buf); \
			numframes++; \
			if (i == len) \
				break; \
			for (; pos > 0; pos--) \
			{ \
				buf[pos] = '\0'; \
			} \
			continue; \
		} \
		if (pos > 3) \
		{ \
			CONS_Alert(CONS_ERROR, "Error parsing CSS idle animation timing for %s\n", skin->name); \
			break; \
		} \
		buf[pos] = value[i]; \
		pos++; \
	} \
}
	PROCESSANIM(cssidleanimtimes)
	PROCESSANIM(cssposeanimtimes)
#undef PROCESSANIM

	// custom translation table
	else if (fasticmp(stoken, "startcolor"))
		skin->starttranscolor = compat ? R_GetPaletteRemap(atoi(value)) : atoi(value);

#define FULLPROCESS(field) else if (fasticmp(stoken, #field)) skin->field = get_number(value);
	// character type identification
	FULLPROCESS(flags)
	FULLPROCESS(followitem)
	FULLPROCESS(vehicleclass)
#undef FULLPROCESS

#define GETSKINCOLOR(field) else if (fasticmp(stoken, #field)) \
{ \
	uint16_t color = R_GetColorByName(value); \
	skin->field = (color ? color : SKINCOLOR_GREEN); \
}
	GETSKINCOLOR(prefcolor)
	GETSKINCOLOR(prefoppositecolor)
#undef GETSKINCOLOR
	else if (fasticmp(stoken, "supercolor"))
	{
		uint16_t color = R_GetSuperColorByName(value);
		skin->supercolor = (color ? color : SKINCOLOR_SUPER1);
	}

#define GETFLOAT(field) else if (fasticmp(stoken, #field)) skin->field = FLOAT_TO_FIXED(atof(value));
	GETFLOAT(highresscale)
#undef GETFLOAT

#define GETKARTSTAT(field) \
	else if (fasticmp(stoken, #field)) \
	{ \
		skin->field = atoi(value); \
		if (skin->field < 1) skin->field = 1; \
		if (skin->field > 9) skin->field = 9; \
	}
	GETKARTSTAT(kartspeed)
	GETKARTSTAT(kartweight)
#undef GETKARTSTAT


#define GETFLAG(field) else if (fasticmp(stoken, #field)) { \
	strupr(value); \
	if (atoi(value) || value[0] == 'T' || value[0] == 'Y') \
		skin->flags |= (SF_##field); \
	else \
		skin->flags &= ~(SF_##field); \
}
	// parameters for individual character flags
	// these are uppercase so they can be concatenated with SF_
	// 1, true, yes are all valid values
	GETFLAG(MACHINE)
	GETFLAG(OLDDEATH)
	GETFLAG(NOCOMPATROTATE)
	GETFLAG(COMPOSITE)
#undef GETFLAG

#define GETPATCH(field) else if (compat && fasticmp(stoken, #field)) strncpy(skin->field, value, 8);
	GETPATCH(facerank)
	GETPATCH(facewant)
	GETPATCH(facemmap)
#undef GETPATCH

	else if (fasticmp(stoken, "voicename"))
	{
		// Change the current voice.
		allocvoice = &skin->voices[R_AllocKartVoice(skin, value)];
	}
	else if (fasticmp(stoken, "voicerealname"))
	{
		if (allocvoice == NULL)
			I_Error("Skin %s: cannot set voice realname without a voice selected", skin->name);

		// Set the "realname" field for the current voice.
		STRBUFCPY(allocvoice->realname, value);
		SYMBOLCONVERT(allocvoice->realname);
	}
	else if (!strnicmp(stoken, "voice", 5))
	{
		// (that one gif of patrick drooling where his mouth is his entire face)
		size_t len = strlen(value);
		size_t i;
		char voicename[VOICENAMESIZE] = "";
		uint8_t pos = 0;
		uint8_t numvoices = 0;

		if (allocvoice == NULL)
			I_Error("Skin %s: cannot set voice sounds without a voice selected", skin->name);

		sfxenum_t *voicearray;
		size_t voicearraylen = R_ParseVoiceSoundKey(allocvoice, stoken+5, &voicearray);
		if (voicearraylen == 0)
			return false;

		for (i = 0; i <= len; i++)
		{
			if (value[i] == ',' || i == len)
			{
				// Automatically allocate any defined voice sounds.
				// Freeslotted voice clips won't ever belong to a skin.
				sfxenum_t j;
				const char *sfxname = voicename;
				if (toupper(voicename[0]) == 'D' && toupper(voicename[1]) == 'S')
					sfxname += 2;

				j = S_AddSoundFx(sfxname, true);
				if (j == sfx_None)
					I_Error("Skin %s: out of skin sound slots", skin->name);
				S_sfx[j].flags = R_GetVoiceArraySoundFlags(allocvoice, voicearray);

				voicearray[numvoices++] = j;
				if (numvoices >= voicearraylen && i != len)
					I_Error("Skin %s: voice array %s exceeds max length of %zu", skin->name, stoken, voicearraylen);

				memset(voicename, 0, sizeof (voicename));
				pos = 0;

				continue;
			}

			voicename[pos] = value[i];
			pos++;
		}
	}
	else // let's check if it's a legacy skinsound, otherwise error out
	{
		sfxenum_t i;
		for (i = sfx_kwin; i <= sfx_kidle2; i++)
			if (fasticmp(stoken+2, S_sfx[i].name))
				break;
		if (i > sfx_kidle2)
			return false;

		if (allocvoice == NULL)
		{
			allocvoice = &skin->voices[R_AllocKartVoice(skin, "default")];
			strcpy(allocvoice->realname, "Default");
		}
		else if (!fastcmp(allocvoice->name, "default"))
		{
			// an incentive to read the wiki page
			I_Error("Skin %s: cannot use legacy skinsounds to define voices", skin->name);
		}

		static const char *tonewname[] = {
			"WIN",
			"LOSE",
			"PAIN",
			"PAIN",
			"ATTACK",
			"ATTACK",
			"BOOST",
			"BOOST",
			"SLOW",
			"HITEM",
			"GLOAT",
			"TALK",
			"FAST",
			"GOOD",
			"DNF",
			"SELECT",
			"IDLE",
			"IDLE",
		};

		sfxenum_t *voicearray;
		size_t len = R_ParseVoiceSoundKey(allocvoice, tonewname[i - sfx_kwin], &voicearray);
		if (len == 0)
			return false;

		// grab the flags now before messing with the pointer
		int32_t flags = R_GetVoiceArraySoundFlags(allocvoice, voicearray);

		if (i == sfx_khurt2 || i == sfx_kattk2 || i == sfx_kbost2 || i == sfx_kidle2)
			voicearray++;

		*voicearray = S_AddSoundFx(value+2, true);
		if (*voicearray != sfx_None)
			S_sfx[*voicearray].flags = flags;
	}
	return true;
}

//
// Find skin sprites, sounds & optional status bar face, & add them
//
void R_AddSkins(uint16_t wadnum)
{
	uint16_t lump, lastlump = 0;
	char *buf;
	char *buf2;
	char *stoken;
	char *value;
	size_t size;
	skin_t *skin;
	dboolean realname;
	dboolean iscompatskin = false;

	//
	// search for all skin markers in pwad
	//

	while ((lump = W_CheckForSkinMarkerInPwad(wadnum, lastlump)) != INT16_MAX)
	{
		// advance by default
		lastlump = lump + 1;

		if (numskins >= MAXSKINS)
		{
			CONS_Debug(DBG_RENDER, "ignored skin (%d skins maximum)\n", MAXSKINS);
			continue; // so we know how many skins couldn't be added
		}
		buf = W_CacheLumpNumPwad(wadnum, lump, PU_CACHE);
		size = W_LumpLengthPwad(wadnum, lump);

		// for strtok
		buf2 = malloc(size+1);
		if (!buf2)
			I_Error("R_AddSkins: No more free memory\n");
		memcpy(buf2,buf,size);
		buf2[size] = '\0';

		// set defaults
		skins = Z_Realloc(skins, sizeof(skin_t*) * (numskins + 1), PU_STATIC, NULL);
		skin = skins[numskins] = Z_Calloc(sizeof(skin_t), PU_STATIC, NULL);
		allocvoice = NULL;
		Sk_SetDefaultValue(skin);
		skin->skinnum = numskins;
		skin->wadnum = wadnum;
		realname = false;

		// parse
		stoken = strtok (buf2, "\r\n= ");
		while (stoken)
		{
			if ((stoken[0] == '/' && stoken[1] == '/')
				|| (stoken[0] == '#'))// skip comments
			{
				strtok(NULL, "\r\n"); // skip end of line
				stoken = strtok(NULL, "\r\n= ");
				continue; // find the real next token
			}

			value = strtok(NULL, "\r\n= ");

			if (!value)
				I_Error("R_AddSkins: syntax error in S_SKIN lump# %d(%s) in WAD %s\n", lump, W_CheckNameForNumPwad(wadnum,lump), wadfiles[wadnum]->filename);

			// Some of these can't go in R_ProcessPatchableFields because they have side effects for future lines.
			// Others can't go in there because we don't want them to be patchable.
			if (fasticmp(stoken, "name"))
			{
				int32_t skinnum = R_SkinAvailable(value);
				strlwr(value);
				if (skinnum == -1)
				{
					STRBUFCPY(skin->name, value);
					skin->namehash = HASH32(skin->name, strlen(skin->name));
				}
				// the skin name must uniquely identify a single skin
				// if the name is already used I make the name 'namex'
				// using the default skin name's number set above
				else
				{
					const size_t stringspace =
						strlen(value) + sizeof (numskins) + 1;
					char *value2 = Z_Malloc(stringspace, PU_STATIC, NULL);
					snprintf(value2, stringspace,
						"%s%d", value, numskins);
					value2[stringspace - 1] = '\0';
					if (R_SkinAvailable(value2) == -1)
					{
						// I'm lazy so if NEW name is already used I leave the 'skin x'
						// default skin name set in Sk_SetDefaultValue
						STRBUFCPY(skin->name, value2);
						skin->namehash = HASH32(skin->name, strlen(skin->name));
					}
					Z_Free(value2);
				}

				// copy to hudname and fullname as a default.
				if (!realname)
				{
					STRBUFCPY(skin->realname, skin->name);
					SYMBOLCONVERT(skin->realname);
				}
			}
			else if (fasticmp(stoken, "realname"))
			{ // Display name (eg. "Knuckles")
				realname = true;
				STRBUFCPY(skin->realname, value);
				SYMBOLCONVERT(skin->realname)
			}
			else if (!R_ProcessPatchableFields(skin, stoken, value))
				CONS_Alert(CONS_WARNING, "R_AddSkins: Unknown keyword '%s' in S_SKIN lump #%d (WAD %s)\n", stoken, lump, wadfiles[wadnum]->filename);

			stoken = strtok(NULL, "\r\n= ");
		}
		free(buf2);

		if (skin->numvoices == 0)
			I_Error("Skin %s has no voices!", skin->name);

		R_LoadSkinModel(skin, wadnum, &lump);

		// Add sprites
		R_LoadSkinSprites(wadnum, &lump, &lastlump, skin);
		//ST_LoadFaceGraphics(numskins); -- nah let's do this elsewhere

		//R_FlushTranslationColormapCache();

		iscompatskin = wadfiles[skin->wadnum]->compatmode;

		CONS_Printf(M_GetText("Added skin '%s' %s\n"), skin->name, iscompatskin ? "in compatibility mode" : "");

		// Update the forceskin possiblevalues
		Forceskin_cons_t[numskins+1].value = numskins;
		Forceskin_cons_t[numskins+1].strvalue = skins[numskins]->name;

#ifdef HWRENDER
		if (rendermode == render_opengl)
			HWR_AddPlayerModel(numskins);
#endif

		skinsorted[numskins] = numskins;
		numskins++;
	}
	SortSkins();
	return;
}

//
// Patch skin sprites
//
void R_PatchSkins(uint16_t wadnum)
{
	uint16_t lump, lastlump = 0;
	char *buf;
	char *buf2;
	char *stoken;
	char *value;
	size_t size;
	skin_t *skin;
	dboolean noskincomplain, realname;

	//
	// search for all skin patch markers in pwad
	//

	while ((lump = W_CheckForPatchSkinMarkerInPwad(wadnum, lastlump)) != INT16_MAX)
	{
		int32_t skinnum = 0;

		// advance by default
		lastlump = lump + 1;

		buf = W_CacheLumpNumPwad(wadnum, lump, PU_CACHE);
		size = W_LumpLengthPwad(wadnum, lump);

		// for strtok
		buf2 = malloc(size+1);
		if (!buf2)
			I_Error("R_PatchSkins: No more free memory\n");
		memcpy(buf2,buf,size);
		buf2[size] = '\0';

		skin = NULL;
		allocvoice = NULL;
		noskincomplain = realname = false;

		/*
		Parse. Has more phases than the parser in R_AddSkins because it needs to have the patching name first (no default skin name is acceptible for patching, unlike skin creation)
		*/

		stoken = strtok(buf2, "\r\n= ");
		while (stoken)
		{
			if ((stoken[0] == '/' && stoken[1] == '/')
				|| (stoken[0] == '#'))// skip comments
			{
				strtok(NULL, "\r\n"); // skip end of line
				stoken = strtok(NULL, "\r\n= ");
				continue; // find the real next token
			}

			value = strtok(NULL, "\r\n= ");

			if (!value)
				I_Error("R_PatchSkins: syntax error in P_SKIN lump# %d(%s) in WAD %s\n", lump, W_CheckNameForNumPwad(wadnum,lump), wadfiles[wadnum]->filename);

			if (!skin) // Get the name!
			{
				if (fasticmp(stoken, "name"))
				{
					strlwr(value);
					skinnum = R_SkinAvailable(value);
					if (skinnum != -1)
					{
						skin = skins[skinnum];
					}
					else
					{
						CONS_Alert(CONS_WARNING, "R_PatchSkins: unknown skin name in P_SKIN lump# %d(%s) in WAD %s\n", lump, W_CheckNameForNumPwad(wadnum,lump), wadfiles[wadnum]->filename);
						noskincomplain = true;
					}
				}
			}
			else // Get the properties!
			{
				// Some of these can't go in R_ProcessPatchableFields because they have side effects for future lines.
				if (fasticmp(stoken, "realname"))
				{ // Display name (eg. "Knuckles")
					realname = true;
					STRBUFCPY(skin->realname, value);
					SYMBOLCONVERT(skin->realname)
				}
				else if (fasticmp(stoken, "rivals"))
				{
					size_t len = strlen(value);
					size_t i;
					char rivalname[SKINNAMESIZE] = "";
					uint8_t pos = 0;
					uint8_t numrivals = 0;

					// Can't use strtok, because this function's already using it.
					// Using it causes it to upset the saved pointer,
					// corrupting the reading for the rest of the file.

					// So instead we get to crawl through the value, character by character,
					// and write it down as we go, until we hit a comma or the end of the string.
					// Yaaay.

					for (i = 0; i <= len; i++)
					{
						if (numrivals >= SKINRIVALS)
						{
							break;
						}

						if (value[i] == ',' || i == len)
						{
							STRBUFCPY(skin->rivals[numrivals], rivalname);
							strlwr(skin->rivals[numrivals]);
							numrivals++;

							memset(rivalname, 0, sizeof (rivalname));
							pos = 0;

							continue;
						}

						rivalname[pos] = value[i];
						pos++;
					}
				}
				else if (!R_ProcessPatchableFields(skin, stoken, value))
					CONS_Alert(CONS_WARNING, "R_PatchSkins: Unknown keyword '%s' in P_SKIN lump #%d (WAD %s)\n", stoken, lump, wadfiles[wadnum]->filename);
			}

			if (!skin)
				break;

			stoken = strtok(NULL, "\r\n= ");
		}
		free(buf2);

		if (!skin) // Didn't include a name parameter? What a waste.
		{
			if (!noskincomplain)
				CONS_Alert(CONS_WARNING, "R_PatchSkins: no skin name given in P_SKIN lump #%d (WAD %s)\n", lump, wadfiles[wadnum]->filename);
			continue;
		}

		R_LoadSkinModel(skin, wadnum, &lump);

		// Patch sprites
		R_LoadSkinSprites(wadnum, &lump, &lastlump, skin);
		//ST_LoadFaceGraphics(skinnum); -- nah let's do this elsewhere

		//R_FlushTranslationColormapCache();

		CONS_Printf(M_GetText("Patched skin '%s'\n"), skin->name);
	}
	return;
}

//
// Find skin sprites, sounds & optional status bar face, & add them
//
void R_AddVehicles(uint16_t wadnum)
{
	uint16_t lump, lastlump = 0;
	char *buf;
	char *buf2;
	char *stoken;
	char *value;
	size_t size;
	vehicle_t *vehicle;
	dboolean realname;
	uint32_t soundindex;

	//
	// search for all vehicle markers in pwad
	//

	while ((lump = W_CheckForVehicleMarkerInPwad(wadnum, lastlump)) != INT16_MAX)
	{
		// advance by default
		lastlump = lump + 1;

		if (numvehicles >= MAXVEHICLES)
		{
			CONS_Debug(DBG_RENDER, "ignored vehicle (%d vehicles maximum)\n", MAXSKINS);
			continue; // so we know how many vehicles couldn't be added
		}
		buf = W_CacheLumpNumPwad(wadnum, lump, PU_CACHE);
		size = W_LumpLengthPwad(wadnum, lump);

		// for strtok
		buf2 = malloc(size+1);
		if (!buf2)
			I_Error("R_AddVehicles: No more free memory\n");
		memcpy(buf2,buf,size);
		buf2[size] = '\0';

		// set defaults
		vehicle = &vehicles[numvehicles];
		memset(vehicle, 0, sizeof(*vehicle));
		// TODO Sk_SetDefaultValue
		vehicle->vehiclenum = numvehicles;
		vehicle->wadnum = wadnum;
		vehicle->axlewidth = 26;
		vehicle->axleseparation = 33;
		vehicle->axlecount = 2;
		vehicle->axletyrecount = 2;
		realname = false;
		// parse
		stoken = strtok (buf2, "\r\n= ");
		while (stoken)
		{
			if ((stoken[0] == '/' && stoken[1] == '/')
				|| (stoken[0] == '#'))// skip comments
			{
				stoken = strtok(NULL, "\r\n"); // skip end of line
				goto next_token;              // find the real next token
			}

			value = strtok(NULL, "\r\n= ");

			if (!value)
				I_Error("R_AddVehicles: syntax error in S_KART lump# %d(%s) in WAD %s\n", lump, W_CheckNameForNumPwad(wadnum,lump), wadfiles[wadnum]->filename);

			// Some of these can't go in R_ProcessPatchableFields because they have side effects for future lines.
			// Others can't go in there because we don't want them to be patchable.
			if (!stricmp(stoken, "name"))
			{
				int32_t vehiclenum = R_SkinAvailable(value);
				strlwr(value);
				if (vehiclenum == -1)
				{
					STRBUFCPY(vehicle->name, value);
					vehicle->namehash = HASH32(vehicle->name, strlen(vehicle->name));
				}
				// the vehicle name must uniquely identify a single vehicle
				// if the name is already used I make the name 'namex'
				// using the default vehicle name's number set above
				else
				{
					const size_t stringspace =
						strlen(value) + sizeof (numvehicles) + 1;
					char *value2 = Z_Malloc(stringspace, PU_STATIC, NULL);
					snprintf(value2, stringspace,
						"%s%d", value, numvehicles);
					value2[stringspace - 1] = '\0';
					if (R_SkinAvailable(value2) == -1)
					{
						STRBUFCPY(vehicle->name, value2);
						vehicle->namehash = HASH32(vehicle->name, strlen(vehicle->name));
					}
					Z_Free(value2);
				}

				// copy to hudname and fullname as a default.
				if (!realname)
				{
					STRBUFCPY(vehicle->realname, vehicle->name);
					SYMBOLCONVERT(vehicle->realname);
				}
			}
			else if (!stricmp(stoken, "realname"))
			{ // Display name
				realname = true;
				STRBUFCPY(vehicle->realname, value);
				SYMBOLCONVERT(vehicle->realname)
			}
			else if (!stricmp(stoken, "vehicleclass"))
			{
				//todo: make this use the constant enum directly(?)
				static const char *vcname[] = {
					"VC_KART_SMALL",
					"VC_KART_MEDIUM",
					"VC_KART_LARGE",
					"VC_SADD_SMALL",
					"VC_SADD_MEDIUM",
					"VC_SADD_LARGE",
					"VC_STAND",
				};

				for (int i = 0; i < 7; i++)
				{
					if (fasticmp(vcname[i], value)) {
						vehicle->vehicleclass = 1<<i;
						break;
					}
				}
			}
			else if (!stricmp(stoken, "heightoffset"))
			{
				vehicle->heightoffset = atoi(value);
			}
			else if (!stricmp(stoken, "axlewidth"))
			{
				vehicle->axlewidth = max(atoi(value), 1);
			}
			else if (!stricmp(stoken, "axleseparation"))
			{
				vehicle->axleseparation = max(atoi(value), 1);
			}
			else if (!stricmp(stoken, "axlecount"))
			{
				vehicle->axlecount = max(atoi(value), 1);
			}
			else if (!stricmp(stoken, "axletyrecount"))
			{
				vehicle->axletyrecount = max(atoi(value), 1);
			}
			//else if (!R_ProcessPatchableFields(vehicle, stoken, value))
				//CONS_Debug(DBG_SETUP, "R_AddVehicles: Unknown keyword '%s' in S_SKIN lump #%d (WAD %s)\n", stoken, lump, wadfiles[wadnum]->filename);
			else
			{
				soundindex = R_ParseVehicleSoundKey(stoken);
				if (soundindex < NUMENGINESOUNDS)
				{
					vehicle->enginesounds[soundindex] = S_AddSoundFx(value+2, false);
					if (vehicle->enginesounds[soundindex] != sfx_None)
					{
						S_sfx[vehicle->enginesounds[soundindex]].priority = 48;
						S_sfx[vehicle->enginesounds[soundindex]].flags = 65;
					}
				}
				else if (soundindex == NUMENGINESOUNDS)
				{
					vehicle->selectsound = S_AddSoundFx(value+2, false);
					if (vehicle->selectsound != sfx_None)
					{
						S_sfx[vehicle->selectsound].priority = 48;
						S_sfx[vehicle->selectsound].flags = 65;
					}

				}
			}

next_token:
			stoken = strtok(NULL, "\r\n= ");
		}
		free(buf2);

		// Add sprites
		R_LoadVehicleSprites(wadnum, &lump, &lastlump, vehicle);
		//ST_LoadFaceGraphics(numvehicles); -- nah let's do this elsewhere

		CONS_Printf(M_GetText("Added vehicle '%s'\n"), vehicle->name);

#ifdef HWRENDER
		//if (rendermode == render_opengl)
			//HWR_AddPlayerModel(numskins);
#endif

		// vehiclesorted[numvehicles] = numvehicles;
		numvehicles++;
	}
	// SortVehicles();
	return;
}

#undef SYMBOLCONVERT

vehiclekind_e R_GetVehicleKindFromClass(vehicleclass_t vehicleclass)
{
	if (vehicleclass & VC_SADD_MASK)
	{
		return VK_SADD;
	}
	else if (vehicleclass & VC_STAND_MASK)
	{
		return VK_STAND;
	}
	return VK_KART;
}
