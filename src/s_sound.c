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
/// \file  s_sound.c
/// \brief System-independent sound and music routines

#include "doomdef.h"
#include "cl_predict.h"
#include "rb_rollback.h"
#include "doomstat.h"
#include "command.h"
#include "g_game.h"
#include "m_argv.h"
#include "m_random.h"
#include "r_main.h" // R_PointToAngle2() used to calc stereo sep.
#include "r_skins.h" // for skins
#include "i_system.h"
#include "i_sound.h"
#include "s_sound.h"
#include "w_wad.h"
#include "z_zone.h"
#include "d_main.h"
#include "d_netfil.h"
#include "r_sky.h" // skyflatnum
#include "p_local.h" // camera info
#include "m_misc.h" // for tunes command
#include "m_cond.h" // for conditionsets
#include "lua_hook.h" // MusicChange hook
#include "k_boss.h" // bossinfo
#include "byteptr.h"
#include "v_video.h"
#include "m_menu.h" // M_ChangeMenuMusic
#include "k_grandprix.h" // grandprixinfo

static dboolean S_AdjustSoundParams(const mobj_t *listener, const mobj_t *source, int32_t *vol, int32_t *sep, int32_t *pitch, sfxinfo_t *sfxinfo);

CV_PossibleValue_t soundvolume_cons_t[] = {{0, "MIN"}, {MAX_VOLUME, "MAX"}, {0, NULL}};
static void SetChannelsNum(void);
static void Command_Tunes_f(void);
static void Command_RestartAudio_f(void);

// Sound system toggles
static void GameSounds_OnChange(void);
static void GameDigiMusic_OnChange(void);

static void PlayMusicIfUnfocused_OnChange(void);
static void PlaySoundIfUnfocused_OnChange(void);

#ifdef HAVE_OPENMPT
static void ModFilter_OnChange(void);
#endif

static lumpnum_t S_GetMusicLumpNum(const char *mname);

static dboolean S_CheckQueue(void);

consvar_t cv_samplerate = CVAR_INIT ("samplerate", "22050", 0, CV_Unsigned, NULL); //Alam: For easy hacking?

// stereo reverse
consvar_t stereoreverse = CVAR_INIT ("stereoreverse", "Off", CV_SAVE, CV_OnOff, NULL);

// if true, all sounds are loaded at game startup
static consvar_t precachesound = CVAR_INIT ("precachesound", "Off", CV_SAVE, CV_OnOff, NULL);

// actual general (maximum) sound & music volume, saved into the config
consvar_t cv_soundvolume = CVAR_INIT ("soundvolume", "80", CV_SAVE, soundvolume_cons_t, NULL);
consvar_t cv_digmusicvolume = CVAR_INIT ("musicvolume", "80", CV_SAVE, soundvolume_cons_t, NULL);

// number of channels available
consvar_t cv_numChannels = CVAR_INIT ("snd_channels", "64", CV_SAVE|CV_CALL, CV_Unsigned, SetChannelsNum);

consvar_t surround = CVAR_INIT ("surround", "Off", CV_SAVE, CV_OnOff, NULL);

char musicqueue_string[9] = {0};
int64_t musicqueue_time = -1;
dboolean musicqueue_loops = false;
uint16_t musicqueue_flags = 0;

static void Captioning_OnChange(void)
{
	S_ResetCaptions();
	if (cv_closedcaptioning.value)
		S_StartSound(NULL, sfx_menu1);
}

consvar_t cv_closedcaptioning = CVAR_INIT ("closedcaptioning", "Off", CV_SAVE|CV_CALL, CV_OnOff, Captioning_OnChange);

// Sound system toggles, saved into the config
consvar_t cv_gamedigimusic = CVAR_INIT ("music", "On", CV_SAVE|CV_CALL|CV_NOINIT, CV_OnOff, GameDigiMusic_OnChange);
consvar_t cv_gamesounds = CVAR_INIT ("sounds", "On", CV_SAVE|CV_CALL|CV_NOINIT, CV_OnOff, GameSounds_OnChange);

static CV_PossibleValue_t music_resync_threshold_cons_t[] = {
	{0,    "MIN"},
	{1000, "MAX"},
	{0, NULL}
};

consvar_t cv_music_resync_threshold = CVAR_INIT ("music_resync_threshold", "100", CV_SAVE|CV_CALL, music_resync_threshold_cons_t, I_UpdateSongLagThreshold);
consvar_t cv_music_resync_powerups_only = CVAR_INIT ("music_resync_powerups_only", "No", CV_SAVE|CV_CALL, CV_YesNo, I_UpdateSongLagConditions);

enum altmusic_e
{
	ALTMUSIC_OFF = 0,
	ALTMUSIC_ON,
	ALTMUSIC_ALTSONLY
};

static CV_PossibleValue_t altmusic_cons_t[] = {
	{ALTMUSIC_OFF, "Off"},
	{ALTMUSIC_ON,   "On"},
	{ALTMUSIC_ALTSONLY, "Alts Only"},
	{0, NULL}
};

consvar_t cv_altmusic = CVAR_INIT ("alternate_music", "On", CV_SAVE, altmusic_cons_t, NULL);

// Window focus sound sytem toggles
consvar_t cv_playmusicifunfocused = CVAR_INIT ("playmusicifunfocused",  "No", CV_SAVE|CV_CALL|CV_NOINIT, CV_YesNo, PlayMusicIfUnfocused_OnChange);
consvar_t cv_playsoundifunfocused = CVAR_INIT ("playsoundifunfocused", "No", CV_SAVE, CV_YesNo, PlaySoundIfUnfocused_OnChange);
consvar_t cv_streamersafemusic = CVAR_INIT ("streamersafemusic", "No", CV_SAVE, CV_YesNo, NULL);

#ifdef HAVE_OPENMPT
openmpt_module *openmpt_mhandle = NULL;

static CV_PossibleValue_t interpolationfilter_cons_t[] = {{0, "Default"}, {1, "None"}, {2, "Linear"}, {4, "Cubic"}, {8, "Windowed sinc"}, {0, NULL}};
consvar_t cv_modfilter = CVAR_INIT ("modfilter", "0", CV_SAVE|CV_CALL, interpolationfilter_cons_t, ModFilter_OnChange);
#endif

// when to clip out sounds
// Does not fit the large outdoor areas.
// added 2-2-98 in 8 bit volume control (before (1200*0x10000))
#define S_CLIPPING_DIST (1536*0x10000)

// Distance to origin when sounds should be maxed out.
// This should relate to movement clipping resolution
// (see BLOCKMAP handling).
// Originally: (200*0x10000).
// added 2-2-98 in 8 bit volume control (before (160*0x10000))
#define S_CLOSE_DIST (160*0x10000)

// added 2-2-98 in 8 bit volume control (before remove the +4)
#define S_ATTENUATOR ((S_CLIPPING_DIST-S_CLOSE_DIST)>>(FRACBITS+4))

// Adjustable by menu.
#define NORM_VOLUME snd_MaxVolume

#define NORM_PITCH 128
#define NORM_PRIORITY 64
#define NORM_SEP 128

#define S_PITCH_PERTURB 1
#define S_STEREO_SWING (96*0x10000)

#ifdef SURROUND
#define SURROUND_SEP -128
#endif

// percent attenuation from front to back
#define S_IFRACVOL 30

// the set of channels available
static channel_t *channels = NULL;
static int32_t numofchannels = 0;

caption_t closedcaptions[NUMCAPTIONS];

void S_ResetCaptions(void)
{
	uint8_t i;
	for (i = 0; i < NUMCAPTIONS; i++)
	{
		closedcaptions[i].c = NULL;
		closedcaptions[i].s = NULL;
		closedcaptions[i].t = 0;
		closedcaptions[i].b = 0;
	}
}

//
// Internals.
//
static void S_StopChannel(int32_t cnum);

//
// S_getChannel
//
// If none available, return -1. Otherwise channel #.
//
static int32_t S_getChannel(const void *origin, sfxinfo_t *sfxinfo, efx_t *efx)
{
	// channel number to use
	int32_t cnum;

	// Find an open channel
	for (cnum = 0; cnum < numofchannels; cnum++)
	{
		if (!channels[cnum].sfxinfo)
			break;

		// Now checks if same sound is being played, rather
		// than just one sound per mobj
		else if (sfxinfo == channels[cnum].sfxinfo && (sfxinfo->flags & SF_NOMULTIPLESOUND))
		{
			return -1;
		}
		else if (sfxinfo == channels[cnum].sfxinfo && sfxinfo->singularity == true)
		{
			if (RB_OnlineIsChannelProtected(channels[cnum].rb_started_lt, channels[cnum].rb_started_spec))
				return -1;
			S_StopChannel(cnum);
			break;
		}
		else if (origin && channels[cnum].origin == origin && channels[cnum].sfxinfo == sfxinfo && efx == channels[cnum].efx)
		{
			if ((sfxinfo->flags & SF_NOINTERRUPT)
				|| RB_OnlineIsChannelProtected(channels[cnum].rb_started_lt, channels[cnum].rb_started_spec))
				return -1;
			else
				S_StopChannel(cnum);
			break;
		}
		else if (origin && channels[cnum].origin == origin
			&& channels[cnum].sfxinfo->name != sfxinfo->name
			&& (channels[cnum].sfxinfo->flags & SF_TOTALLYSINGLE) && (sfxinfo->flags & SF_TOTALLYSINGLE))
		{
			if (RB_OnlineIsChannelProtected(channels[cnum].rb_started_lt, channels[cnum].rb_started_spec))
				return -1;
			S_StopChannel(cnum);
			break;
		}
	}

	// None available
	if (cnum == numofchannels)
	{
		// Look for lower priority (skip channels protected by rollback timeline ownership)
		for (cnum = 0; cnum < numofchannels; cnum++)
		{
			if (RB_OnlineIsChannelProtected(channels[cnum].rb_started_lt, channels[cnum].rb_started_spec))
				continue;
			if (channels[cnum].sfxinfo->priority <= sfxinfo->priority)
				break;
		}

		if (cnum == numofchannels)
		{
			// No lower priority. Sorry, Charlie.
			return -1;
		}
		else
		{
			// Otherwise, kick out lower priority.
			S_StopChannel(cnum);
		}
	}

	return cnum;
}

void S_RegisterSoundStuff(void)
{
	if (dedicated)
	{
		sound_disabled = true;
		return;
	}

	I_RegisterSoundStuff();

	CV_RegisterVar(&stereoreverse);
	CV_RegisterVar(&precachesound);

	CV_RegisterVar(&surround);
	CV_RegisterVar(&cv_samplerate);
	CV_RegisterVar(&cv_playsoundifunfocused);
	CV_RegisterVar(&cv_playmusicifunfocused);
	CV_RegisterVar(&cv_streamersafemusic);
	CV_RegisterVar(&cv_altmusic);
	CV_RegisterVar(&cv_gamesounds);
	CV_RegisterVar(&cv_gamedigimusic);

	CV_RegisterVar(&cv_music_resync_threshold);
	CV_RegisterVar(&cv_music_resync_powerups_only);

#ifdef HAVE_OPENMPT
	CV_RegisterVar(&cv_modfilter);
#endif

	COM_AddCommand("tunes", Command_Tunes_f);
	COM_AddCommand("restartaudio", Command_RestartAudio_f);
}

static void SetChannelsNum(void)
{
	int32_t i;

	// Allocating the internal channels for mixing
	// (the maximum number of sounds rendered
	// simultaneously) within zone memory.
	if (channels)
		S_StopSounds();

	Z_Free(channels);
	channels = NULL;


	if (cv_numChannels.value == 999999999) //Alam_GBC: OH MY ROD!(ROD rimmiced with GOD!)
		CV_StealthSet(&cv_numChannels,cv_numChannels.defaultvalue);

	if (cv_numChannels.value)
		channels = (channel_t *)Z_Calloc(cv_numChannels.value * sizeof (channel_t), PU_STATIC, NULL);
	numofchannels = cv_numChannels.value;

	// Free all channels for use
	for (i = 0; i < numofchannels; i++)
	{
		channels[i].sfxinfo = 0;
		channels[i].duration = 0;
		channels[i].endtime = 0;
		channels[i].origin = NULL;
		channels[i].efxtail = 0;
		channels[i].efx = NULL;
#ifdef DUALSNDBUFFER
		channels[i].handleL = 0;
		channels[i].handleR = 0;
#else
		channels[i].handle = 0;
#endif
	}

	S_ResetCaptions();
}


// Retrieve the lump number of sfx
//
lumpnum_t S_GetSfxLumpNum(sfxinfo_t *sfx)
{
	char namebuf[9];
	lumpnum_t sfxlump;

	snprintf(namebuf, sizeof(namebuf), "ds%s", sfx->name);

	sfxlump = W_CheckNumForName(namebuf);
	if (sfxlump != LUMPERROR)
		return sfxlump;

	strlcpy(namebuf, sfx->name, sizeof namebuf);

	sfxlump = W_CheckNumForName(namebuf);
	if (sfxlump != LUMPERROR)
		return sfxlump;

	return W_GetNumForName("dsthok");
}

//
// Sound Status
//

dboolean S_SoundDisabled(void)
{
	return (
			sound_disabled ||
			( window_notinfocus && ! cv_playsoundifunfocused.value )
	);
}

// Stop all sounds, load level info, THEN start sounds.
void S_StopSounds(void)
{
	int32_t cnum;

	if (RB_IsSpeculative())
		return;

	// kill all playing sounds at start of level
	for (cnum = 0; cnum < numofchannels; cnum++)
		if (channels[cnum].sfxinfo)
			S_StopChannel(cnum);

	S_ResetCaptions();
}

void S_StopSoundByID(void *origin, sfxenum_t sfx_id)
{
	int32_t cnum;

	// [Rollback] Symmetrical speculative/confirmed stop filter (zero-delay stop, zero 1-RTT cutoff)
	if (RB_OnlineFilterStopSound(origin, (int32_t)sfx_id))
		return;

	// [Netcode] Route shadow prediction sound stops through the central dynamic sound filter
	if (P_IsPredicting())
	{
		CL_PredOnShadowStopSound(origin, sfx_id);
		return;
	}
	if (CL_PredShouldSuppressStopSound(origin, sfx_id))
		return;

	// Sounds without origin can have multiple sources, they shouldn't
	// be stopped by new sounds.
	if (!origin)
		return;

	for (cnum = 0; cnum < numofchannels; cnum++)
	{
		if (channels[cnum].sfxinfo == &S_sfx[sfx_id] && channels[cnum].origin == origin)
		{
			if (RB_OnlineIsChannelProtected(channels[cnum].rb_started_lt, channels[cnum].rb_started_spec))
				continue;
			S_StopChannel(cnum);
		}
	}
}

void S_StopSoundByNum(sfxenum_t sfxnum)
{
	int32_t cnum;

	if (RB_OnlineFilterStopSound(NULL, (int32_t)sfxnum))
		return;

	for (cnum = 0; cnum < numofchannels; cnum++)
	{
		if (channels[cnum].sfxinfo == &S_sfx[sfxnum])
		{
			if (RB_OnlineIsChannelProtected(channels[cnum].rb_started_lt, channels[cnum].rb_started_spec))
				continue;
			S_StopChannel(cnum);
		}
	}
}

void S_StartCaption(sfxenum_t sfx_id, int32_t cnum, uint16_t lifespan)
{
	uint8_t i, set, moveup, start;
	dboolean same = false;
	sfxinfo_t *sfx;

	if (!cv_closedcaptioning.value) // no captions at all
		return;

	// check for bogus sound #
	// I_Assert(sfx_id >= 0); -- allowing sfx_None; this shouldn't be allowed directly if S_StartCaption is ever exposed to Lua by itself
	I_Assert(sfx_id < NUMSFX);

	sfx = &S_sfx[sfx_id];

	if (sfx->caption[0] == '/') // no caption for this one
		return;

	start = ((closedcaptions[0].s && (closedcaptions[0].s-S_sfx == sfx_None)) ? 1 : 0);

	if (sfx_id)
	{
		for (i = start; i < (set = NUMCAPTIONS-1); i++)
		{
			same = ((sfx == closedcaptions[i].s) || (closedcaptions[i].s && fastcmp(sfx->caption, closedcaptions[i].s->caption)));
			if (same)
			{
				set = i;
				break;
			}
		}
	}
	else
	{
		set = 0;
		same = (closedcaptions[0].s == sfx);
	}

	moveup = 255;

	if (!same)
	{
		for (i = start; i < set; i++)
		{
			if (!(closedcaptions[i].c || closedcaptions[i].s) || (sfx->priority >= closedcaptions[i].s->priority))
			{
				set = i;
				if (closedcaptions[i].s && (sfx->priority >= closedcaptions[i].s->priority))
					moveup = i;
				break;
			}
		}
		for (i = NUMCAPTIONS-1; i > set; i--)
		{
			if (sfx == closedcaptions[i].s)
			{
				closedcaptions[i].c = NULL;
				closedcaptions[i].s = NULL;
				closedcaptions[i].t = 0;
				closedcaptions[i].b = 0;
			}
		}
	}

	if (moveup != 255)
	{
		for (i = moveup; i < NUMCAPTIONS-1; i++)
		{
			if (!(closedcaptions[i].c || closedcaptions[i].s))
				break;
		}
		for (; i > set; i--)
		{
			closedcaptions[i].c = closedcaptions[i-1].c;
			closedcaptions[i].s = closedcaptions[i-1].s;
			closedcaptions[i].t = closedcaptions[i-1].t;
			closedcaptions[i].b = closedcaptions[i-1].b;
		}
	}

	closedcaptions[set].c = ((cnum == -1) ? NULL : &channels[cnum]);
	closedcaptions[set].s = sfx;
	closedcaptions[set].t = lifespan;
	closedcaptions[set].b = 3; // bob
}

static int32_t S_ScaleVolumeWithSplitscreen(int32_t volume)
{
	fixed_t root = INT32_MAX;

	if (r_splitscreen == 0)
	{
		return volume;
	}

	root = FixedSqrt((r_splitscreen + 1) * (FRACUNIT/3));

	return FixedDiv(
		volume * FRACUNIT,
		root
	) / FRACUNIT;
}

void S_StartSoundAtVolumeEx(const void *origin_p, sfxenum_t sfx_id, int32_t volume, efx_t *efx)
{
	const mobj_t *origin = (const mobj_t *)origin_p;
	const sfxenum_t actual_id = sfx_id;
	const dboolean reverse = (stereoreverse.value ^ encoremode);
	const int32_t initial_volume = (origin ? S_ScaleVolumeWithSplitscreen(volume) : volume);

	sfxinfo_t *sfx;
	int32_t sep, pitch, priority, cnum;
	dboolean anyListeners = false;
	dboolean itsUs = false;
	int32_t i;

	listener_t listener[MAXSPLITSCREENPLAYERS];
	mobj_t *listenmobj[MAXSPLITSCREENPLAYERS];

	if (S_SoundDisabled() || !sound_started)
		return;

	// Don't want a sound? Okay then...
	if (sfx_id == sfx_None)
		return;

	// [Rollback] Play local/nearby speculative sounds once at zero delay; suppress replay & confirmed duplicates
	if (RB_OnlineFilterSound(origin_p, (int32_t)sfx_id))
		return;

	// [Netcode] Central dynamic sound filter: capture predicted sounds once, mute delayed server duplicates
	if (P_IsPredicting())
	{
		CL_PredOnShadowSound(origin_p, sfx_id, volume);
		return;
	}
	if (CL_PredShouldSuppressSound(origin_p, sfx_id))
		return;

	for (i = 0; i <= r_splitscreen; i++)
	{
		player_t *player = &players[displayplayers[i]];

		memset(&listener[i], 0, sizeof (listener[i]));
		listenmobj[i] = NULL;

		if (!player)
		{
			continue;
		}

		if (player->awayviewtics)
		{
			listenmobj[i] = player->awayviewmobj;
		}
		else
		{
			listenmobj[i] = player->mo;
		}

		if (origin && origin == listenmobj[i] && !camera[i].freecam)
		{
			itsUs = true;
		}
	}

	for (i = 0; i <= r_splitscreen; i++)
	{
		player_t *player = &players[displayplayers[i]];

		if (!player)
		{
			continue;
		}

		if (camera[i].chase && !player->awayviewtics)
		{
			listener[i].x = camera[i].x;
			listener[i].y = camera[i].y;
			listener[i].z = camera[i].z;
			listener[i].momx = camera[i].momx;
			listener[i].momy = camera[i].momy;
			listener[i].momz = camera[i].momz;
			listener[i].angle = camera[i].angle;
			anyListeners = true;
		}
		else if (listenmobj[i])
		{
			listener[i].x = listenmobj[i]->x;
			listener[i].y = listenmobj[i]->y;
			listener[i].z = listenmobj[i]->z;
			listener[i].momx = listenmobj[i]->momx;
			listener[i].momy = listenmobj[i]->momy;
			listener[i].momz = listenmobj[i]->momz;
			listener[i].angle = listenmobj[i]->angle;
			anyListeners = true;
		}
	}

	if (origin && anyListeners == false)
	{
		// If a mobj is trying to make a noise, and no one is around to hear it, does it make a sound?
		return;
	}

	if (origin && sfx_id >= sfx_kwin && sfx_id <= sfx_kcsel)
	{
		// legacy skinsound remapping
		kartvoice_t *cur_voice = P_GetMobjVoice(origin);
		if (cur_voice != NULL)
			sfx_id = R_GetLegacySkinSound(cur_voice, sfx_id);
	}

	// check for bogus sound #
	I_Assert(sfx_id >= 1);
	I_Assert(sfx_id < NUMSFX);

	sfx = &S_sfx[sfx_id];

	// Initialize sound parameters
	pitch = NORM_PITCH;
	priority = NORM_PRIORITY;
	sep = NORM_SEP;

	i = 0; // sensible default

	{
		// Check to see if it is audible, and if not, modify the params
		if (origin && !itsUs)
		{
			dboolean audible = false;

			if (r_splitscreen > 0)
			{
				fixed_t recdist = INT32_MAX;
				uint8_t j = 0;

				for (; j <= r_splitscreen; j++)
				{
					fixed_t thisdist = INT32_MAX;

					if (!listenmobj[j])
					{
						continue;
					}

					thisdist = P_AproxDistance(listener[j].x - origin->x, listener[j].y - origin->y);

					if (thisdist >= recdist)
					{
						continue;
					}

					recdist = thisdist;
					i = j;
				}
			}

			if (listenmobj[i])
			{
				audible = S_AdjustSoundParams(listenmobj[i], origin, &volume, &sep, &pitch, sfx);
			}

			if (!audible)
			{
				return;
			}
		}

		// This is supposed to handle the loading/caching.
		// For some odd reason, the caching is done nearly
		// each time the sound is needed?

		// cache data if necessary
		// NOTE: set sfx->data NULL sfx->lump -1 to force a reload
		if (!sfx->data)
		{
			sfx->data = I_GetSfx(sfx);

			if (!sfx->data)
			{
				CONS_Alert(CONS_WARNING,
						"Tried to load invalid sfx_%s\n",
						sfx->name);
				return;/* don't play it */
			}
		}

		// increase the usefulness
		if (sfx->usefulness++ < 0)
		{
			sfx->usefulness = -1;
		}

		// Avoid channel reverse if surround
		if (reverse
#ifdef SURROUND
			&& sep != SURROUND_SEP
#endif
			)
		{
			sep = (~sep) & 255;
		}

		// At this point it is determined that a sound can and should be played, so find a free channel to play it on
		cnum = S_getChannel(origin, sfx, efx);

		if (cnum < 0)
		{
			return; // If there's no free channels, there won't be any for anymore players either
		}

		// Handle closed caption input.
		S_StartCaption(actual_id, cnum, MAXCAPTIONTICS);

		// Now that we know we are going to play a sound, fill out this info
		channels[cnum].sfxinfo = sfx;
		channels[cnum].origin = origin;
		channels[cnum].volume = initial_volume;
		channels[cnum].rb_started_lt = leveltime;
		channels[cnum].rb_started_spec = RB_IsSpeculative();

		if (efx != NULL && efx->type != EFFECT_NONE)
		{
			channels[cnum].efx = I_CreateEFX(efx);
			channels[cnum].efxtail = I_GetEFXTail(efx);
		}
		else
		{
			channels[cnum].efx = NULL;
		}

#ifdef DUALSNDBUFFER
		I_StartSound(sfx_id, S_GetSoundVolume(sfx, volume), sep, pitch, priority, cnum, channels[cnum].efx, channels[cnum].origin, &channels[cnum].handleL, &channels[cnum].handleR);
#else
		channels[cnum].handle = I_StartSound(sfx_id, S_GetSoundVolume(sfx, volume), sep, pitch, priority, cnum, channels[cnum].efx, channels[cnum].origin);
#endif
	}
}

void S_StartSound(const void *origin, sfxenum_t sfx_id)
{
	if (S_SoundDisabled())
		return;

	// the volume is handled 8 bits
	S_StartSoundAtVolume(origin, sfx_id, 255);
}

void S_StopSound(void *origin)
{
	int32_t cnum;

	// [Netcode] Never stop all real game channels during shadow prediction
	if (P_IsPredicting())
		return;

	// [Rollback] Symmetrical stop filter (wildcard sfx_id = 0)
	if (RB_OnlineFilterStopSound(origin, 0))
		return;

	// Sounds without origin can have multiple sources, they shouldn't
	// be stopped by new sounds.
	if (!origin)
		return;

	for (cnum = 0; cnum < numofchannels; cnum++)
	{
		if (channels[cnum].sfxinfo && channels[cnum].origin == origin)
		{
			if (RB_OnlineIsChannelProtected(channels[cnum].rb_started_lt, channels[cnum].rb_started_spec))
				continue;
			S_StopChannel(cnum);
		}
	}
}

//
// Updates music & sounds
//
static int32_t actualsfxvolume; // check for change through console
static int32_t actualdigmusicvolume;

void S_UpdateSounds(void)
{
	int32_t cnum, volume, sep, pitch;
	dboolean audible = false;
	channel_t *c;
	int32_t i;

	listener_t listener[MAXSPLITSCREENPLAYERS];
	mobj_t *listenmobj[MAXSPLITSCREENPLAYERS];

	// Update sound/music volumes, if changed manually at console
	if (actualsfxvolume != cv_soundvolume.value)
		S_SetSfxVolume (cv_soundvolume.value);
	if (actualdigmusicvolume != cv_digmusicvolume.value)
		S_SetDigMusicVolume (cv_digmusicvolume.value);

	memset(listener, 0, sizeof(listener));
	memset(listenmobj, 0, sizeof(listenmobj));

	// We're done now, if we're not in a level.
	if (gamestate != GS_LEVEL)
	{
#ifndef NOMUMBLE
		// Stop Mumble cutting out. I'm sick of it.
		I_UpdateMumble(NULL, listener[0]);
#endif

		goto notinlevel;
	}

	if (dedicated || sound_disabled)
		return;

	for (i = 0; i <= r_splitscreen; i++)
	{
		player_t *player = &players[displayplayers[i]];

		if (!player)
		{
			continue;
		}

		if (player->awayviewtics)
		{
			listenmobj[i] = player->awayviewmobj;
		}
		else
		{
			listenmobj[i] = player->mo;
		}
	}

	for (i = 0; i <= r_splitscreen; i++)
	{
		player_t *player = &players[displayplayers[i]];

		if (!player)
		{
			continue;
		}

		if (camera[i].chase && !player->awayviewtics)
		{
			listener[i].x = camera[i].x;
			listener[i].y = camera[i].y;
			listener[i].z = camera[i].z;
			listener[i].angle = camera[i].angle;
		}
		else if (listenmobj[i])
		{
			listener[i].x = listenmobj[i]->x;
			listener[i].y = listenmobj[i]->y;
			listener[i].z = listenmobj[i]->z;
			listener[i].angle = listenmobj[i]->angle;
		}
	}

	// 3D Audio.
	const player_t *player = &players[displayplayers[0]];
	mobj_t *listenermobj = NULL;
	listener_t listener3d = {0};

	if ((camera[0].chase && !player->awayviewtics) || camera[0].freecam || !player->mo)
	{
		listener3d.x = camera[0].x;
		listener3d.y = camera[0].y;
		listener3d.z = camera[0].z;
		listener3d.momx = camera[0].momx;
		listener3d.momy = camera[0].momy;
		listener3d.momz = camera[0].momz;
		listener3d.angle = camera[0].angle;
	}
	else
	{
		if (player->awayviewtics)
		{
			listenermobj =  player->awayviewmobj;
		}
		else
		{
			listenermobj =  player->mo;
		}

		listener3d.x = listenermobj->x;
		listener3d.y = listenermobj->y;
		listener3d.z = listenermobj->z;
		listener3d.momx = listenermobj->momx;
		listener3d.momy = listenermobj->momy;
		listener3d.momz = listenermobj->momz;
		listener3d.angle = listenermobj->angle;
	}

	I_UpdateListener(&listener3d);

#ifndef NOMUMBLE
	I_UpdateMumble(players[consoleplayer].mo, listener[0]);
#endif

notinlevel:
	for (cnum = 0; cnum < numofchannels; cnum++)
	{
		c = &channels[cnum];

		if (c->sfxinfo == NULL)
			continue;

		// if channel is allocated but sound has stopped, free it
#ifdef DUALSNDBUFFER
		if (!I_SoundIsPlaying(c->handleL) && (!c->sfxinfo->stereo || !I_SoundIsPlaying(c->handleR)))
#else
		if (!I_SoundIsPlaying(c->handle))
#endif
		{
			c->endtime += 1;

			if (c->efx == NULL || c->endtime > c->efxtail + c->duration)
			{
				if (c->efx != NULL)
				{
					CONS_Debug(DBG_EFX, "S_UpdateSounds: endtime: %f efxtail: %f duration: %f \n", c->endtime, c->efxtail, c->duration);
				}

				S_StopChannel(cnum);
			}

			continue;
		}
		else
		{
			c->duration += 1;
			c->endtime += 1;
		}

		if (gamestate != GS_LEVEL || c->origin == NULL)
			continue;

		// check non-local sounds for distance clipping
		//  or modify their params
		volume = c->volume; // 8 bits internal volume precision
		pitch = NORM_PITCH;
		sep = NORM_SEP;
		dboolean itsUs = false;

		for (i = r_splitscreen; i >= 0; i--)
		{
			if (camera[i].freecam)
				continue;

			if (c->origin != listenmobj[i])
				continue;

			itsUs = true;
		}

		if (P_MobjWasRemoved(c->origin))
		{
			// origin was removed, stop the music
			S_StopChannel(cnum);
		}
		else if (I_3DSound() && itsUs == true)
		{
			const mobj_t *origin = c->origin;
			if (listenermobj == origin && !camera[0].freecam)
			{
				I_UpdateSoundParams(c->handleL, S_GetSoundVolume(c->sfxinfo, volume), sep, pitch, c->efx, c->origin, c->sfxinfo->stereo ? -1 : 0);

				if (c->sfxinfo->stereo)
				{
					I_UpdateSoundParams(c->handleR, S_GetSoundVolume(c->sfxinfo, volume), sep, pitch, c->efx, c->origin, 1);
				}
			}
		}
		else if (itsUs == false)
		{
			const mobj_t *origin = c->origin;

			i = 0;

			if (r_splitscreen > 0)
			{
				fixed_t recdist = INT32_MAX;
				uint8_t j = 0;

				for (; j <= r_splitscreen; j++)
				{
					fixed_t thisdist = INT32_MAX;

					if (!listenmobj[j])
					{
						continue;
					}

					thisdist = P_AproxDistance(listener[j].x - origin->x, listener[j].y - origin->y);

					if (thisdist >= recdist)
					{
						continue;
					}

					recdist = thisdist;
					i = j;
				}
			}

			if (listenmobj[i])
			{
				audible = S_AdjustSoundParams(
					listenmobj[i], c->origin,
					&volume, &sep, &pitch,
					c->sfxinfo
				);
			}

			if (audible)
			{
#ifdef DUALSNDBUFFER
				I_UpdateSoundParams(c->handleL, S_GetSoundVolume(c->sfxinfo, volume), sep, pitch, c->efx, c->origin, c->sfxinfo->stereo ? -1 : 0);

				if (c->sfxinfo->stereo)
				{
					I_UpdateSoundParams(c->handleR, S_GetSoundVolume(c->sfxinfo, volume), sep, pitch, c->efx, c->origin, 1);
				}
#else
				I_UpdateSoundParams(c->handle, S_GetSoundVolume(c->sfxinfo, volume), sep, pitch, c->efx, c->origin);
#endif
			}
			else
				S_StopChannel(cnum);
		}
	}

	I_UpdateSound();
}

void S_UpdateClosedCaptions(void)
{
	uint8_t i;
	dboolean gamestopped = (paused || P_AutoPause());

	for (i = 0; i < NUMCAPTIONS; i++) // update captions
	{
		if (!closedcaptions[i].s)
			continue;

		if (i == 0 && (closedcaptions[0].s-S_sfx == sfx_None) && gamestopped)
			continue;

		if (!(--closedcaptions[i].t))
		{
			closedcaptions[i].c = NULL;
			closedcaptions[i].s = NULL;
		}
#ifdef DUALSNDBUFFER
		else if (closedcaptions[i].c && !I_SoundIsPlaying(closedcaptions[i].c->handleL)
			&& ((closedcaptions[i].c->sfxinfo && !closedcaptions[i].c->sfxinfo->stereo)
			|| !I_SoundIsPlaying(closedcaptions[i].c->handleR)))
#else
		else if (closedcaptions[i].c && !I_SoundIsPlaying(closedcaptions[i].c->handle))
#endif
		{
			closedcaptions[i].c = NULL;
			if (closedcaptions[i].t > CAPTIONFADETICS)
				closedcaptions[i].t = CAPTIONFADETICS;
		}
	}
}

void S_SetSfxVolume(int32_t volume)
{
	actualsfxvolume = volume;

	// now hardware volume
	I_SetSfxVolume(volume);
}

void S_ClearSfx(void)
{
	size_t i;
	for (i = 1; i < NUMSFX; i++)
		I_FreeSfx(S_sfx + i);
}

static void S_StopChannel(int32_t cnum)
{
	channel_t *c = &channels[cnum];

	if (c->sfxinfo)
	{
		// stop the sound playing
#ifdef DUALSNDBUFFER
		I_StopSound(c->handleL);
		I_StopSound(c->handleR);
#else
		I_StopSound(c->handle);
#endif

		// degrade usefulness of sound data
		c->sfxinfo->usefulness--;
		c->sfxinfo = 0;
	}

	c->duration = 0;
	c->endtime = 0;
	c->origin = NULL;
	c->rb_started_lt = 0;
	c->rb_started_spec = false;
	I_DeleteEFX(c->efx);
	c->efxtail = 0;
	c->efx = NULL;
#ifdef DUALSNDBUFFER
	c->handleL = 0;
	c->handleR = 0;
#else
	c->handle = 0;
#endif
}

//
// S_CalculateSoundDistance
//
// Calculates the distance between two points for a sound.
// Clips the distance to prevent overflow.
//
fixed_t S_CalculateSoundDistance(fixed_t sx1, fixed_t sy1, fixed_t sz1, fixed_t sx2, fixed_t sy2, fixed_t sz2)
{
	fixed_t approx_dist, adx, ady;

	// calculate the distance to sound origin and clip it if necessary
	adx = abs((sx1>>FRACBITS) - (sx2>>FRACBITS));
	ady = abs((sy1>>FRACBITS) - (sy2>>FRACBITS));

	// From _GG1_ p.428. Approx. euclidian distance fast.
	// Take Z into account
	adx = adx + ady - ((adx < ady ? adx : ady)>>1);
	ady = abs((sz1>>FRACBITS) - (sz2>>FRACBITS));
	approx_dist = adx + ady - ((adx < ady ? adx : ady)>>1);

	if (approx_dist >= FRACUNIT/2)
		approx_dist = FRACUNIT/2-1;

	approx_dist <<= FRACBITS;

	return FixedDiv(approx_dist, mapobjectscale); // approx_dist
}

int32_t S_GetSoundVolume(sfxinfo_t *sfx, int32_t volume)
{
	if (sfx->volume > 0)
		return (volume * sfx->volume) / 100;

	return volume;
}

//
// Changes volume, stereo-separation, and pitch variables
// from the norm of a sound effect to be played.
// If the sound is not audible, returns a 0.
// Otherwise, modifies parameters and returns 1.
//
dboolean S_AdjustSoundParams(const mobj_t *listener, const mobj_t *source, int32_t *vol, int32_t *sep, int32_t *pitch,
	sfxinfo_t *sfxinfo)
{
	const dboolean reverse = (stereoreverse.value ^ encoremode);

	fixed_t approx_dist;

	listener_t listensource;
	int32_t i;

	(void)pitch;

	if (!listener)
		return false;

	// Init listensource with default listener
	listensource.x = listener->x;
	listensource.y = listener->y;
	listensource.z = listener->z;
	listensource.angle = listener->angle;

	for (i = 0; i <= r_splitscreen; i++)
	{
		// If listener is a chasecam player, use the camera instead
		if (listener == players[displayplayers[i]].mo && camera[i].chase)
		{
			listensource.x = camera[i].x;
			listensource.y = camera[i].y;
			listensource.z = camera[i].z;
			listensource.angle = camera[i].angle;
			break;
		}
	}

	if (sfxinfo->flags & SF_OUTSIDESOUND) // Rain special case
	{
		fixed_t x, y, yl, yh, xl, xh, newdist;

		if (R_PointInSubsectorFast(listensource.x, listensource.y)->sector->ceilingpic == skyflatnum)
			approx_dist = 0;
		else
		{
			// Essentially check in a 1024 unit radius of the player for an outdoor area.
			yl = listensource.y - 1024*FRACUNIT;
			yh = listensource.y + 1024*FRACUNIT;
			xl = listensource.x - 1024*FRACUNIT;
			xh = listensource.x + 1024*FRACUNIT;
			approx_dist = 1024*FRACUNIT;
			for (y = yl; y >= yl && y <= yh; y += FRACUNIT*64)
				for (x = xl; x >= xl && x <= xh; x += FRACUNIT*64)
				{
					if (R_PointInSubsectorFast(x, y)->sector->ceilingpic == skyflatnum)
					{
						// Found the outdoors!
						newdist = S_CalculateSoundDistance(listensource.x, listensource.y, 0, x, y, 0);
						if (newdist < approx_dist)
						{
							approx_dist = newdist;
						}
					}
				}
		}
	}
	else
	{
		approx_dist = S_CalculateSoundDistance(listensource.x, listensource.y, listensource.z,
												source->x, source->y, source->z);
	}

	// Ring loss, deaths, etc, should all be heard louder.
	if (sfxinfo->flags & SF_X8AWAYSOUND)
		approx_dist = FixedDiv(approx_dist,8*FRACUNIT);

	// Combine 8XAWAYSOUND with 4XAWAYSOUND and get.... 32XAWAYSOUND?
	if (sfxinfo->flags & SF_X4AWAYSOUND)
		approx_dist = FixedDiv(approx_dist,4*FRACUNIT);

	if (sfxinfo->flags & SF_X2AWAYSOUND)
		approx_dist = FixedDiv(approx_dist,2*FRACUNIT);

	if (approx_dist > S_CLIPPING_DIST)
		return false;

	if (source->x == listensource.x && source->y == listensource.y)
	{
		*sep = NORM_SEP;
	}
	else
	{
		// angle of source to listener
		angle_t angle = R_PointToAngle2(listensource.x, listensource.y, source->x, source->y);

		if (angle > listensource.angle)
			angle = angle - listensource.angle;
		else
			angle = angle + InvAngle(listensource.angle);

		if (reverse)
			angle = InvAngle(angle);

#ifdef SURROUND
		// Produce a surround sound for angle from 105 till 255
		if (surround.value == 1 && (angle > ANG105 && angle < ANG255 ))
			*sep = SURROUND_SEP;
		else
#endif
		{
			angle >>= ANGLETOFINESHIFT;

			// stereo separation
			*sep = 128 - (FixedMul(S_STEREO_SWING, FINESINE(angle))>>FRACBITS);
		}
	}

	// volume calculation
	/* not sure if it should be > (no =), but this matches the old behavior */
	if (approx_dist >= S_CLOSE_DIST)
	{
		// distance effect
		int32_t n = (15 * ((S_CLIPPING_DIST - approx_dist)>>FRACBITS));
		*vol = FixedMul(*vol * FRACUNIT / 255, n) / S_ATTENUATOR;
	}

	return (*vol > 0);
}

// Searches through the channels and checks if a sound is playing
// on the given origin.
int32_t S_OriginPlaying(void *origin)
{
	int32_t cnum;
	if (!origin)
		return false;

	for (cnum = 0; cnum < numofchannels; cnum++)
		if (channels[cnum].origin == origin)
			return 1;
	return 0;
}

// Searches through the channels and checks if a given id
// is playing anywhere.
int32_t S_IdPlaying(sfxenum_t id)
{
	int32_t cnum;

	for (cnum = 0; cnum < numofchannels; cnum++)
		if ((size_t)(channels[cnum].sfxinfo - S_sfx) == (size_t)id)
			return 1;
	return 0;
}

// Searches through the channels and checks for
// origin x playing sound id y.
int32_t S_SoundPlaying(void *origin, sfxenum_t id)
{
	int32_t cnum;
	const void *check_origin = origin;
	if (!check_origin)
		return 0;

	// [Netcode] During shadow prediction, resolve our shadow kart to the real audio origin (and check pending shadow starts)
	if (P_IsPredicting())
	{
		dboolean pending = false;
		check_origin = CL_PredMapSoundOrigin(check_origin, id, &pending);
		if (pending)
			return 1;
		if (!check_origin)
			return 0;
	}

	for (cnum = 0; cnum < numofchannels; cnum++)
	{
		if (channels[cnum].origin == check_origin
		 && (size_t)(channels[cnum].sfxinfo - S_sfx) == (size_t)id)
			return 1;
	}
	return 0;
}

//
// S_StartSoundName
// Starts a sound using the given name.
#define MAXNEWSOUNDS 10
static sfxenum_t newsounds[MAXNEWSOUNDS] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

void S_StartSoundName(void *mo, const char *soundname)
{
	int32_t i, soundnum = 0;
	//todo: does this work properly with mixed-case file names?
	uint32_t namehash = HASH32(soundname, 6);
	// Search existing sounds...
	for (i = sfx_None + 1; i < NUMSFX; i++)
	{
		if (!S_sfx[i].name)
			continue;

		if (S_sfx[i].namehash != namehash)
			continue;

		if (fasticmp(S_sfx[i].name, soundname))
		{
			soundnum = i;
			break;
		}
	}

	if (!soundnum)
	{
		for (i = 0; i < MAXNEWSOUNDS; i++)
		{
			if (newsounds[i] == 0)
				break;
			if (!S_IdPlaying(newsounds[i]))
			{
				S_RemoveSoundFx(newsounds[i]);
				break;
			}
		}

		if (i == MAXNEWSOUNDS)
		{
			CONS_Debug(DBG_GAMELOGIC, "Cannot load another extra sound!\n");
			return;
		}

		soundnum = S_AddSoundFx(soundname, false);
		newsounds[i] = soundnum;
	}

	S_StartSound(mo, soundnum);
}

//
// Initializes sound stuff, including volume
// Sets channels, SFX volume,
//  allocates channel buffer, sets S_sfx lookup.
//
void S_InitSfxChannels(int32_t sfxVolume)
{
	int32_t i;

	if (dedicated)
		return;

	S_SetSfxVolume(sfxVolume);

	SetChannelsNum();

	// Note that sounds have not been cached (yet).
	for (i = 1; i < NUMSFX; i++)
	{
		S_sfx[i].usefulness = -1; // for I_GetSfx()
		S_sfx[i].lumpnum = LUMPERROR;
#ifdef DUALSNDBUFFER
		S_sfx[i].stereo = false;
#endif
	}

	// precache sounds if requested by cmdline, or precachesound var true
	if (!sound_disabled && (M_CheckParm("-precachesound") || precachesound.value))
	{
		// Initialize external data (all sounds) at start, keep static.
		CONS_Printf(M_GetText("Loading sounds... "));

		for (i = 1; i < NUMSFX; i++)
			if (S_sfx[i].name)
				S_sfx[i].data = I_GetSfx(&S_sfx[i]);

		CONS_Printf(M_GetText(" pre-cached all sound data\n"));
	}
}

/// ------------------------
/// Music
/// ------------------------

static char      music_name[7]; // up to 6-character name
static void      *music_data;
static uint16_t    music_flags;
static dboolean   music_looping;
static consvar_t *music_refade_cv;
static int       music_usage;

static char      queue_name[7];
static uint16_t    queue_flags;
static dboolean   queue_looping;
static uint32_t    queue_position;
static uint32_t    queue_fadeinms;

static tic_t     pause_starttic;

/// ------------------------
/// Music Definitions
/// ------------------------

musicdef_t *musicdefstart = NULL;
struct cursongcredit cursongcredit; // Currently displayed song credit info
char *g_realsongcredit;
int musicdef_volume;

//
// S_FindMusicDef
//
// Find music def by 6 char name
//
musicdef_t *S_FindMusicDef(const char *name, uint8_t *i)
{
	uint32_t hash;
	musicdef_t *def;

	if (!name || !name[0])
		return NULL;

	hash = FNV1a_QuickCaseHash (name, 6);

	for (def = musicdefstart; def; def = def->next)
	{
		for (*i = 0; *i < def->numtracks; (*i)++)
		{
			if (hash != def->hash[*i])
				continue;

			if (!fasticmp(def->name[*i], name))
				continue;

			return def;
		}
	}

	*i = 0;
	return NULL;
}

static dboolean
MusicDefError
(
		alerttype_t  level,
		const char * description,
		const char * field,
		lumpnum_t    lumpnum,
		int          line
){
	const wadfile_t  * wad  =    wadfiles[WADFILENUM (lumpnum)];
	const lumpinfo_t * lump = &wad->lumpinfo[LUMPNUM (lumpnum)];

	CONS_Alert(level,
			va("%%s|%%s: %s (line %%d)\n", description),
			wad->filename,
			lump->fullname,
			field,
			line
	);

	return false;
}

static dboolean
ReadMusicDefFields
(
		lumpnum_t     lumpnum,
		int           line,
		char       *  stoken,
		musicdef_t ** defp
){
	musicdef_t *def;

	char *value;
	char *textline;

	if (fasticmp(stoken, "lump"))
	{
		value = strtok(NULL, " ,");
		if (!value)
		{
			return MusicDefError(CONS_WARNING,
					"Field '%'s is missing name.",
					stoken, lumpnum, line);
		}
		else
		{
			uint8_t i = 0;

			def = S_FindMusicDef(value, &i);

			// Nothing found, add to the end.
			if (!def)
			{
				def = Z_Calloc(sizeof (musicdef_t), PU_STATIC, NULL);

				do {
					if (i >= MAXDEFTRACKS)
						break;
					STRBUFCPY(def->name[i], value);
					strlwr(def->name[i]);
					def->hash[i] = FNV1a_QuickCaseHash (def->name[i], 6);
					i++;
				} while ((value = strtok(NULL," ,")) != NULL);

				if (value != NULL)
				{
					return MusicDefError(CONS_ERROR,
							"Extra tracks for field '%s' beyond 3 discarded.", // MAXDEFTRACKS
							stoken, lumpnum, line);
				}

				def->numtracks = i;
				def->volume = MAX_VOLUME;
				def->legacy = true;

				def->next = musicdefstart;
				musicdefstart = def;
			}

			(*defp) = def;
		}
	}
	else
	{
		value = strtok(NULL, "");

		if (value)
		{
			// Find the equals sign.
			value = strchr(value, '=');
		}

		if (!value)
		{
			return MusicDefError(CONS_WARNING,
					"Field '%s' is missing value.",
					stoken, lumpnum, line);
		}
		else
		{
			def = (*defp);

			if (!def)
			{
				return MusicDefError(CONS_ERROR,
						"No music definition before field '%s'.",
						stoken, lumpnum, line);
			}

			// Skip the equals sign.
			value++;

			// Now skip funny whitespace.
			value += strspn(value, "\t ");

			textline = value;

			if (fasticmp(stoken, "title"))
			{
				Z_Free(def->title);
				def->title = Z_StrDup(textline);
				def->legacy = false;
			}
			else if (fasticmp(stoken, "author"))
			{
				Z_Free(def->author);
				def->author = Z_StrDup(textline);
				def->legacy = false;
			}
			else if (fasticmp(stoken, "source"))
			{
				Z_Free(def->source);
				def->source = Z_StrDup(textline);
			}
			else if (fasticmp(stoken, "originalcomposers"))
			{
				Z_Free(def->composers);
				def->composers = Z_StrDup(textline);
				def->legacy = false;
			}
			else if (fasticmp(stoken, "volume"))
			{
				def->volume = atoi(textline);
				def->legacy = false;
			}
			else if (fasticmp(stoken, "contentidunsafe"))
			{
				textline[0] = toupper(textline[0]);
				def->contentidunsafe = (textline[0] == 'Y' || textline[0] == 'T' || textline[0] == '1');
				def->legacy = false;
			}
			else if (fasticmp(stoken, "usage"))
			{
				Z_Free(def->usage);
				def->usage = Z_StrDup(textline);
			}
			else
			{
				MusicDefError(CONS_WARNING,
						"Unknown field '%s'.",
						stoken, lumpnum, line);
			}
		}
	}

	return true;
}

static char* replacechar(char* str, char find, char replace)
{
	char *current_pos = strchr(str,find);
    while (current_pos) {
        *current_pos = replace;
        current_pos = strchr(current_pos,find);
    }
    return str;
}

static void S_LoadMusicDefLump(lumpnum_t lumpnum)
{
	char *lump;
	char *musdeftext;
	size_t size;

	char *lf;
	char *stoken;

	size_t nlf;
	size_t ncr;

	musicdef_t *def = NULL;
	int line = 1; // for better error msgs

	lump = W_CacheLumpNum(lumpnum, PU_CACHE);
	size = W_LumpLength(lumpnum);

	// Null-terminated MUSICDEF lump.
	musdeftext = malloc(size+1);
	if (!musdeftext)
		I_Error("S_LoadMusicDefs: No more free memory for the parser\n");
	memcpy(musdeftext, lump, size);
	musdeftext[size] = '\0';

	// Find music def
	stoken = musdeftext;
	for (;;)
	{
		lf = strpbrk(stoken, "\r\n");
		if (lf)
		{
			if (*lf == '\n')
				nlf = 1;
			else
				nlf = 0;
			*lf++ = '\0';/* now we can delimit to here */
		}

		stoken = strtok(stoken, " ");
		if (stoken)
		{
			if (! ReadMusicDefFields(lumpnum, line, stoken, &def))
				break;
		}

		if (lf)
		{
			do
			{
				line += nlf;
				ncr = strspn(lf, "\r");/* skip CR */
				lf += ncr;
				nlf = strspn(lf, "\n");
				lf += nlf;
			}
			while (nlf || ncr) ;

			stoken = lf;/* now the next nonempty line */
		}
		else
			break;/* EOF */
	}

	musicdef_t *df;
	// Replace all _ with spaces on legacy musicdefs
	for (df = musicdefstart; df; df = df->next)
	{
		if (df->legacy && df->source)
		{
			df->source = replacechar(df->source, '_', ' ');
			df->title = Z_StrDup(df->source);
			memset(df->source, 0, strlen(df->source));
			df->source = NULL;
		}

		if (df->legacy && df->usage)
		{
			df->usage = replacechar(df->usage, '_', ' ');
		}
	}

	free(musdeftext);
}

void S_LoadMusicDefs(uint16_t wad)
{
	const lumpnum_t wadnum = wad << 16;

	uint16_t lump = 0;

	while (( lump = W_CheckNumForNamePwad("MUSICDEF", wad, lump) ) != INT16_MAX)
	{
		S_LoadMusicDefLump(wadnum | lump);

		lump++;
	}
}

//
// S_InitMusicDefs
//
// Simply load music defs in all wads.
//
void S_InitMusicDefs(void)
{
	uint16_t i;

	char *tempname;
	for (i = 0; i < numwadfiles; i++)
	{
		nameonly(tempname = va("%s", wadfiles[i]->filename));
		if (wadfiles[i]->filename && fasticmp(tempname, MUSICNAME))
		{
			// Awful hack but what can you do?
			continue;
		}

		S_LoadMusicDefs(i);
	}
}

//
// S_LoadMusicCredit
//
// Load the current song's credit into memory
//
void S_LoadMusicCredit(void)
{
	uint8_t i = 0;
	musicdef_t *def = S_FindMusicDef(music_name, &i);

	char credittext[128+1] = "";
	char *work = NULL;
	size_t len = 128, worklen;
	int32_t widthused = (3*BASEVIDWIDTH/4) - 7, workwidth;

	S_UnloadMusicCredit();

	if (!def) // No definitions
		return;

	if (!def->title)
		return;

	if (def->contentidunsafe && cv_streamersafemusic.value)
		return;

	work = va("\x1F %s", def->title);
	worklen = strlen(work);
	if (worklen <= len)
	{
		strncat(credittext, work, len);
		len -= worklen;

		if (def->numtracks > 1)
		{
			work = va(" (%c)", i+'A');
			worklen = strlen(work);
			if (worklen <= len)
			{
				strncat(credittext, work, len);
				len -= worklen;
			}
		}

		widthused -= V_ThinStringWidth(credittext, 0);

#define MUSICCREDITAPPEND(field, force)\
		if (field)\
		{\
			work = va(" - %s", field);\
			worklen = strlen(work);\
			if (worklen <= len)\
			{\
				workwidth = V_ThinStringWidth(work, 0);\
				if (force || widthused >= workwidth)\
				{\
					strncat(credittext, work, len);\
					len -= worklen;\
					widthused -= workwidth;\
				}\
			}\
		}

		MUSICCREDITAPPEND(def->author, false);
		MUSICCREDITAPPEND(def->source, true);

#undef MUSICCREDITAPPEND
	}

	if (credittext[0] == '\0')
		return;

	g_realsongcredit = Z_StrDup(credittext);
}

void S_UnloadMusicCredit(void)
{
	Z_Free(g_realsongcredit);
	g_realsongcredit = NULL;
}

//
// S_ShowMusicCredit
//
// Display current song's credit on screen
//
void S_ShowMusicCredit(fixed_t yoffset, uint16_t animtime, int32_t snapflags)
{
	if (!cv_songcredits.value || demo.rewinding || RB_IsSpeculative())
		return;

	if (!g_realsongcredit)
	{
		// Like showing a blank credit.
		S_StopMusicCredit();
		return;
	}

	Z_Free(cursongcredit.text);
	cursongcredit.text = Z_StrDup(g_realsongcredit);
	cursongcredit.anim = animtime; // 5*TICRATE
	cursongcredit.x = cursongcredit.old_x = 0;
	cursongcredit.y = yoffset;
	cursongcredit.snapflags = snapflags;
	cursongcredit.trans = NUMTRANSMAPS;
}

void S_ChangeMusicCreditSettings(int32_t yoffset, int32_t snapflags)
{
	if (cursongcredit.text != NULL)
	{
		cursongcredit.y = yoffset;
		cursongcredit.snapflags = snapflags;
	}
}

//
// S_StopMusicCredit
//
// Clear the currently displaying song credit on the screen
//
void S_StopMusicCredit(void)
{
	S_UnloadMusicCredit();
	Z_Free(cursongcredit.text);
	memset(&cursongcredit,0,sizeof(struct cursongcredit));
}

musicdef_t **soundtestdefs = NULL;
int32_t numsoundtestdefs = 0;

//
// S_PrepareSoundTest
//
// Prepare sound test. What am I, your butler?
//
dboolean S_PrepareSoundTest(void)
{
	musicdef_t *def;
	int32_t pos = numsoundtestdefs = 0;

	for (def = musicdefstart; def; def = def->next)
	{
		numsoundtestdefs++;
	}

	if (!numsoundtestdefs)
		return false;

	if (soundtestdefs)
		Z_Free(soundtestdefs);

	if (!(soundtestdefs = Z_Malloc(numsoundtestdefs*sizeof(musicdef_t *), PU_STATIC, NULL)))
		I_Error("S_PrepareSoundTest(): could not allocate soundtestdefs.");

	for (def = musicdefstart; def; def = def->next)
	{
		soundtestdefs[pos++] = def;
	}

	return true;
}

/// ------------------------
/// Music Status
/// ------------------------

dboolean S_DigMusicDisabled(void)
{
	return digital_disabled;
}

dboolean S_MusicDisabled(void)
{
	return digital_disabled;
}

dboolean S_MusicPlaying(void)
{
	return I_SongPlaying();
}

dboolean S_MusicPaused(void)
{
	return I_SongPaused();
}

dboolean S_MusicStopped(void)
{
	return I_SongStopped();
}

dboolean S_MusicNotInFocus(void)
{
	return (
			( window_notinfocus && ! cv_playmusicifunfocused.value )
	);
}

musictype_t S_MusicType(void)
{
	return I_SongType();
}

const char *S_MusicTypeName(musictype_t mustype)
{
	const char *TypeString = "Unknown";
	musictype_t MusicType = mustype;

	switch (MusicType)
	{
		case MU_GME:
			TypeString = "Game Music Emu";
			break;
		case MU_MOD_EX:
			TypeString = "OpenMPT";
			break;
		case MU_MOD:
			TypeString = "MOD";
			break;
		case MU_MID:
			TypeString = "Native MIDI";
			break;
		case MU_MID_EX:
			TypeString = "Software MIDI";
			break;
		case MU_WAV:
			TypeString = "Wave Audio";
			break;
		case MU_OPUS:
			TypeString = "Opus";
			break;
		case MU_OGG:
			TypeString = "Vorbis";
			break;
		case MU_MP3:
			TypeString = "MPEG";
			break;
		case MU_FLAC:
			TypeString = "FLAC";
			break;
		default:
			break;
	}

	return TypeString;
}

const char *S_MusicName(void)
{
	return music_name;
}

dboolean S_MusicInfo(char *mname, uint16_t *mflags, dboolean *looping)
{
	if (!I_SongPlaying())
		return false;

	strncpy(mname, music_name, 7);
	mname[6] = 0;
	*mflags = music_flags;
	*looping = music_looping;

	return (dboolean)mname[0];
}

dboolean S_MusicExists(const char *mname)
{
	return W_CheckNumForName(va("O_%s", mname)) != LUMPERROR;
}

/// ------------------------
/// Music Effects
/// ------------------------

dboolean S_SpeedMusic(float speed)
{
	return I_SetSongSpeed(speed);
}

/// ------------------------
/// Music Seeking
/// ------------------------

uint32_t S_GetMusicLength(void)
{
	return I_GetSongLength();
}

dboolean S_SetMusicLoopPoint(uint32_t looppoint)
{
	return I_SetSongLoopPoint(looppoint);
}

uint32_t S_GetMusicLoopPoint(void)
{
	return I_GetSongLoopPoint();
}

dboolean S_SetMusicPosition(uint32_t position)
{
	return I_SetSongPosition(position);
}

uint32_t S_GetMusicPosition(void)
{
	return I_GetSongPosition();
}

/// ------------------------
/// Music Stacking (Jingles)
/// In this section: mazmazz doesn't know how to do dynamic arrays or struct pointers!
/// ------------------------

char music_stack_nextmusname[7];
dboolean music_stack_noposition = false;
uint32_t music_stack_fadeout = 0;
uint32_t music_stack_fadein = 0;
static musicstack_t *music_stacks = NULL;
static musicstack_t *last_music_stack = NULL;

void S_SetStackAdjustmentStart(void)
{
	if (!pause_starttic)
		pause_starttic = gametic;
}

void S_AdjustMusicStackTics(void)
{
	if (RB_IsSpeculative())
		return;
	if (pause_starttic)
	{
		musicstack_t *mst;
		for (mst = music_stacks; mst; mst = mst->next)
			mst->tic += gametic - pause_starttic;
		pause_starttic = 0;
	}
}

static void S_ResetMusicStack(void)
{
	musicstack_t *mst, *mst_next;
	for (mst = music_stacks; mst; mst = mst_next)
	{
		mst_next = mst->next;
		Z_Free(mst);
	}
	music_stacks = last_music_stack = NULL;
}

static void S_RemoveMusicStackEntry(musicstack_t *entry)
{
	musicstack_t *mst;
	for (mst = music_stacks; mst; mst = mst->next)
	{
		if (mst == entry)
		{
			// Remove ourselves from the chain and link
			// prev and next together

			if (mst->prev)
				mst->prev->next = mst->next;
			else
				music_stacks = mst->next;

			if (mst->next)
				mst->next->prev = mst->prev;
			else
				last_music_stack = mst->prev;

			break;
		}
	}
	Z_Free(entry);
}

static void S_RemoveMusicStackEntryByStatus(uint16_t status)
{
	musicstack_t *mst, *mst_next;

	if (!status)
		return;

	for (mst = music_stacks; mst; mst = mst_next)
	{
		mst_next = mst->next;
		if (mst->status == status)
			S_RemoveMusicStackEntry(mst);
	}
}

static void S_AddMusicStackEntry(const char *mname, uint16_t mflags, dboolean looping, uint32_t position, uint16_t status)
{
	musicstack_t *mst, *new_mst;

	// if the first entry is empty, force master onto it
	if (!music_stacks)
	{
		music_stacks = Z_Calloc(sizeof (*mst), PU_MUSIC, NULL);
		strncpy(music_stacks->musname, (status == JT_MASTER ? mname : (S_CheckQueue() ? queue_name : mapmusname)), 7);
		music_stacks->musflags = (status == JT_MASTER ? mflags : (S_CheckQueue() ? queue_flags : mapmusflags));
		music_stacks->looping = (status == JT_MASTER ? looping : (S_CheckQueue() ? queue_looping : true));
		music_stacks->position = (status == JT_MASTER ? position : (S_CheckQueue() ? queue_position : S_GetMusicPosition()));
		music_stacks->tic = gametic;
		music_stacks->status = JT_MASTER;
		music_stacks->mlumpnum = S_GetMusicLumpNum(music_stacks->musname);
		music_stacks->noposition = S_CheckQueue();

		if (status == JT_MASTER)
			return; // we just added the user's entry here
	}

	// look for an empty slot to park ourselves
	for (mst = music_stacks; mst->next; mst = mst->next);

	// create our new entry
	new_mst = Z_Calloc(sizeof (*new_mst), PU_MUSIC, NULL);
	strncpy(new_mst->musname, mname, 7);
	new_mst->musname[6] = 0;
	new_mst->musflags = mflags;
	new_mst->looping = looping;
	new_mst->position = position;
	new_mst->tic = gametic;
	new_mst->status = status;
	new_mst->mlumpnum = S_GetMusicLumpNum(new_mst->musname);
	new_mst->noposition = false;

	mst->next = new_mst;
	new_mst->prev = mst;
	new_mst->next = NULL;
	last_music_stack = new_mst;
}

static musicstack_t *S_GetMusicStackEntry(uint16_t status, dboolean fromfirst, int16_t startindex)
{
	musicstack_t *mst, *start_mst = NULL, *mst_next;

	// if the first entry is empty, force master onto it
	// fixes a memory corruption bug
	if (!music_stacks && status != JT_MASTER)
		S_AddMusicStackEntry(mapmusname, mapmusflags, true, S_GetMusicPosition(), JT_MASTER);

	if (startindex >= 0)
	{
		int16_t i = 0;
		for (mst = music_stacks; mst && i <= startindex; mst = mst->next, i++)
			start_mst = mst;
	}
	else
		start_mst = (fromfirst ? music_stacks : last_music_stack);

	for (mst = start_mst; mst; mst = mst_next)
	{
		mst_next = (fromfirst ? mst->next : mst->prev);

		if (!status || mst->status == status)
		{
			if (P_EvaluateMusicStatus(mst->status, mst->musname))
			{
				if (!S_MusicExists(mst->musname)) // paranoia
					S_RemoveMusicStackEntry(mst); // then continue
				else
					return mst;
			}
			else
				S_RemoveMusicStackEntry(mst); // then continue
		}
	}

	return NULL;
}

void S_RetainMusic(const char *mname, uint16_t mflags, dboolean looping, uint32_t position, uint16_t status)
{
	musicstack_t *mst;

	if (!status) // we use this as a null indicator, don't push
	{
		CONS_Alert(CONS_ERROR, "Music stack entry must have a nonzero status.\n");
		return;
	}
	else if (status == JT_MASTER) // enforce only one JT_MASTER
	{
		for (mst = music_stacks; mst; mst = mst->next)
		{
			if (mst->status == JT_MASTER)
			{
				CONS_Alert(CONS_ERROR, "Music stack can only have one JT_MASTER entry.\n");
				return;
			}
		}
	}
	else // remove any existing status
		S_RemoveMusicStackEntryByStatus(status);

	S_AddMusicStackEntry(mname, mflags, looping, position, status);
}

dboolean S_RecallMusic(uint16_t status, dboolean fromfirst)
{
	uint32_t newpos = 0;
	dboolean mapmuschanged = false;
	musicstack_t *result;
	musicstack_t *entry = Z_Calloc(sizeof (*result), PU_MUSIC, NULL);

	if (status)
		result = S_GetMusicStackEntry(status, fromfirst, -1);
	else
		result = S_GetMusicStackEntry(JT_NONE, false, -1);

	if (result && !S_MusicExists(result->musname))
	{
		Z_Free(entry);
		return false; // music doesn't exist, so don't do anything
	}

	// make a copy of result, since we make modifications to our copy
	if (result)
	{
		*entry = *result;
		strncpy(entry->musname, result->musname, 7);
	}

	// no result, just grab mapmusname
	if (!result || !entry->musname[0] || ((status == JT_MASTER || (music_stacks ? !music_stacks->status : false)) && !entry->status))
	{
		strncpy(entry->musname, mapmusname, 7);
		entry->musflags = mapmusflags;
		entry->looping = true;
		entry->position = mapmusposition;
		entry->tic = gametic;
		entry->status = JT_MASTER;
		entry->mlumpnum = S_GetMusicLumpNum(entry->musname);
		entry->noposition = false; // don't set this until we do the mapmuschanged check, below. Else, this breaks some resumes.
	}

	if (entry->status == JT_MASTER)
	{
		mapmuschanged = strnicmp(entry->musname, mapmusname, 7);
		if (mapmuschanged)
		{
			strncpy(entry->musname, mapmusname, 7);
			entry->musflags = mapmusflags;
			entry->looping = true;
			entry->position = mapmusposition;
			entry->tic = gametic;
			entry->status = JT_MASTER;
			entry->mlumpnum = S_GetMusicLumpNum(entry->musname);
			entry->noposition = true;
		}
		S_ResetMusicStack();
	}
	else if (!entry->status)
	{
		Z_Free(entry);
		return false;
	}

	if (strncmp(entry->musname, S_MusicName(), 7)) // don't restart music if we're already playing it
	{
		if (music_stack_fadeout)
			S_ChangeMusicEx(entry->musname, entry->musflags, entry->looping, 0, music_stack_fadeout, 0);
		else
		{
			S_ChangeMusicEx(entry->musname, entry->musflags, entry->looping, 0, 0, music_stack_fadein);

			if (!entry->noposition && !music_stack_noposition) // HACK: Global dboolean to toggle position resuming, e.g., de-superize
			{
				uint32_t poslapse = 0;

				// To prevent the game from jumping past the end of the music, we need
				// to check if we can get the song's length. Otherwise, if the lapsed resume time goes
				// over a LOOPPOINT, mixer_sound.c will be unable to calculate the new resume position.
				if (S_GetMusicLength())
					poslapse = (uint32_t)((float)(gametic - entry->tic)/(float)TICRATE*(float)MUSICRATE);

				newpos = entry->position + poslapse;
			}

			// If the newly recalled music lumpnum does not match the lumpnum that we stored in stack,
			// then discard the new position. That way, we will not recall an invalid position
			// when the music is replaced or digital/MIDI is toggled.
			if (newpos > 0 && S_MusicPlaying() && S_GetMusicLumpNum(entry->musname) == entry->mlumpnum)
				S_SetMusicPosition(newpos);
			else
			{
				S_StopFadingMusic();
				S_SetInternalMusicVolume(100);
			}
		}
		music_stack_noposition = false;
		music_stack_fadeout = 0;
		music_stack_fadein = JINGLEPOSTFADE;
	}

	Z_Free(entry);
	return true;
}

/// ------------------------
/// Music Playback
/// ------------------------

static lumpnum_t S_GetMusicLumpNum(const char *mname)
{
	if (S_MusicExists(mname))
		return W_GetNumForName(va("o_%s", mname));
	else
		return LUMPERROR;
}

static dboolean S_LoadMusic(const char *mname)
{
	lumpnum_t mlumpnum;
	void *mdata;

	if (S_MusicDisabled())
		return false;

	mlumpnum = S_GetMusicLumpNum(mname);

	if (mlumpnum == LUMPERROR)
	{
		CONS_Alert(CONS_ERROR, "Music %.6s could not be loaded: lump not found!\n", mname);
		return false;
	}

	// load & register it
	mdata = W_CacheLumpNum(mlumpnum, PU_MUSIC);

	if (I_LoadSong(mdata, W_LumpLength(mlumpnum)))
	{
		strncpy(music_name, mname, 7);
		music_name[6] = 0;
		music_data = mdata;
		return true;
	}
	else
	{
		CONS_Alert(CONS_ERROR, "Music %.6s could not be loaded: engine failure!\n", mname);
		return false;
	}
}

static void S_UnloadMusic(void)
{
	I_UnloadSong();

#ifndef HAVE_SDL //SDL uses RWOPS
	Z_ChangeTag(music_data, PU_CACHE);
#endif
	music_data = NULL;

	music_name[0] = 0;
	music_flags = 0;
	music_looping = false;

	music_refade_cv = 0;
	music_usage = 0;
}

/* Don't Play content id unsafe music pls */
static dboolean S_CheckMusicIsSafe(void)
{
	if (cv_streamersafemusic.value)
	{
		uint8_t i = 0;
		musicdef_t *def = S_FindMusicDef(music_name, &i);

		if (def)
		{
			if (def->contentidunsafe == true)
			{
				return false;
			}
		}
	}

	return true;
}

static dboolean S_PlayMusic(dboolean looping, uint32_t fadeinms)
{
	if (S_MusicDisabled())
		return false;

	if (!S_CheckMusicIsSafe())
		return false;

	I_UpdateSongLagConditions();

	if ((!fadeinms && !I_PlaySong(looping)) ||
		(fadeinms && !I_FadeInPlaySong(fadeinms, looping)))
	{
		CONS_Alert(CONS_ERROR, "Music %.6s could not be played: engine failure!\n", music_name);
		S_UnloadMusic();
		return false;
	}

#if 0
	/* set loop point from MUSICDEF */
	for (def = musicdefstart; def; def = def->next)
	{
		if (strcasecmp(def->name, music_name) == 0)
		{
			if (def->loop_ms)
				S_SetMusicLoopPoint(def->loop_ms);
			break;
		}
	}
#endif

	S_InitMusicVolume(); // switch between digi and sequence volume

	if (S_MusicNotInFocus())
		I_SetMusicVolume(0);

	S_LoadMusicCredit();

	return true;
}

static void S_QueueMusic(const char *mmusic, uint16_t mflags, dboolean looping, uint32_t position, uint32_t fadeinms)
{
	strncpy(queue_name, mmusic, 7);
	queue_flags = mflags;
	queue_looping = looping;
	queue_position = position;
	queue_fadeinms = fadeinms;
}

static dboolean S_CheckQueue(void)
{
	return queue_name[0];
}

static void S_ClearQueue(void)
{
	queue_name[0] = queue_flags = queue_looping = queue_position = queue_fadeinms = 0;
}

static void S_ChangeMusicToQueue(void)
{
	S_ChangeMusicEx(queue_name, queue_flags, queue_looping, queue_position, 0, queue_fadeinms);
	S_ClearQueue();
}

void S_ChangeMusicEx(const char *mmusic, uint16_t mflags, dboolean looping, uint32_t position, uint32_t prefadems, uint32_t fadeinms)
{
	char newmusic[7];

	struct MusicChange hook_param = {
		newmusic,
		&mflags,
		&looping,
		&position,
		&prefadems,
		&fadeinms
	};

	if (S_MusicDisabled()
		|| RB_IsSpeculative()
		|| demo.rewinding // Don't mess with music while rewinding!
		|| demo.title) // SRB2Kart: Demos don't interrupt title screen music
		return;

	strncpy(newmusic, mmusic, 7);

	if (LUA_HookMusicChange(music_name, &hook_param))
		return;

	newmusic[6] = 0;

 	// No Music (empty string)
	if (newmusic[0] == 0)
 	{
		if (prefadems)
			I_FadeSong(0, prefadems, &S_StopMusic);
		else
			S_StopMusic();
		return;
	}

	if (prefadems) // queue music change for after fade // allow even if the music is the same
		// && S_MusicPlaying() // Let the delay happen even if we're not playing music
	{
		CONS_Debug(DBG_DETAILED, "Now fading out song %s\n", music_name);
		S_QueueMusic(newmusic, mflags, looping, position, fadeinms);
		I_FadeSong(0, prefadems, S_ChangeMusicToQueue);
		return;
	}
	else if (strnicmp(music_name, newmusic, 6) || (mflags & MUSIC_FORCERESET))
 	{
		CONS_Debug(DBG_DETAILED, "Now playing song %s\n", newmusic);

		S_StopMusic();

		if (!S_LoadMusic(newmusic))
			return;

		music_flags = mflags;
		music_looping = looping;

		musicdef_volume = MAX_VOLUME;

		{
			uint8_t i = 0;
			musicdef_t *def = S_FindMusicDef(music_name, &i);

			if (def)
			{
				musicdef_volume = def->volume;
			}
		}

		if (!S_PlayMusic(looping, fadeinms))
			return;

		if (position)
			I_SetSongPosition(position);

		I_SetSongTrack(mflags & MUSIC_TRACKMASK);
	}
	else if (fadeinms) // let fades happen with same music
	{
		I_SetSongPosition(position);
		I_FadeSong(100, fadeinms, NULL);
 	}
	else // reset volume to 100 with same music
	{
		I_StopFadingSong();
		I_FadeSong(100, 500, NULL);
	}
}

void S_SetMusicQueue(const char *mmusic, dboolean looping, tic_t time)
{
	if (RB_IsSpeculative())
		return;
	memset(musicqueue_string, 0, sizeof(musicqueue_string));
	uint8_t musstrlen = min(7, (uint8_t)(strlen(mmusic) + 1));
	snprintf(musicqueue_string, musstrlen, "%s", mmusic);

	musicqueue_loops = looping;
	musicqueue_time = (int64_t)(time);
}

void S_ClearMusicQueue(void)
{
	if (RB_IsSpeculative())
		return;
	memset(musicqueue_string, 0, sizeof(musicqueue_string));
	musicqueue_flags = 0;
	musicqueue_loops = false;
	musicqueue_time = -1;
}

void S_TickMusicQueue(void)
{
	if (RB_IsSpeculative())
		return;
	if (musicqueue_time > 0)
	{
		musicqueue_time--;

		if (musicqueue_time == 0)
		{
			S_ChangeMusicInternal(musicqueue_string, musicqueue_loops);

			S_ClearMusicQueue();
		}
	}
}

void S_ChangeMusicSpecial (const char *mmusic)
{
	if (cv_resetspecialmusic.value)
		S_ChangeMusic(mmusic, MUSIC_FORCERESET, true);
	else
		S_ChangeMusicInternal(mmusic, true);
}

void S_StopMusic(void)
{
	dboolean safe = S_CheckMusicIsSafe();
	if (!I_SongPlaying()
		|| RB_IsSpeculative()
		|| demo.rewinding // Don't mess with music while rewinding!
		|| demo.title) // SRB2Kart: Demos don't interrupt title screen music
		return;

	if (strcasecmp(music_name, mapmusname) == 0)
		mapmusresume = S_GetMusicPosition();

	if (I_SongPaused() && safe == true)
		I_ResumeSong();

	S_SpeedMusic(1.0f);
	I_StopSong();
	S_UnloadMusic(); // for now, stopping also means you unload the song
	S_StopMusicCredit();

	if (cv_closedcaptioning.value)
	{
		if (closedcaptions[0].s-S_sfx == sfx_None)
		{
			if (gamestate != wipegamestate)
			{
				closedcaptions[0].c = NULL;
				closedcaptions[0].s = NULL;
				closedcaptions[0].t = 0;
				closedcaptions[0].b = 0;
			}
			else
				closedcaptions[0].t = CAPTIONFADETICS;
		}
	}
}

//
// Stop and resume music, during game PAUSE.
//
void S_PauseAudio(void)
{
	if (I_SongPlaying() && !I_SongPaused())
		I_PauseSong();

	S_SetStackAdjustmentStart();
}

void S_ResumeAudio(void)
{
	if (S_MusicNotInFocus())
		return;

	if (!S_CheckMusicIsSafe())
		return;

	if (I_SongPlaying() && I_SongPaused())
		I_ResumeSong();

	S_AdjustMusicStackTics();
}

void S_SetMusicVolume(int32_t digvolume)
{
	if (digvolume < 0)
		digvolume = cv_digmusicvolume.value;

	actualdigmusicvolume = digvolume;
	I_SetMusicVolume(digvolume);
}

void
S_SetRestoreMusicFadeInCvar (consvar_t *cv)
{
	music_refade_cv = cv;
}

int
S_GetRestoreMusicFadeIn (void)
{
	if (music_refade_cv)
		return music_refade_cv->value;
	else
		return 0;
}

void
S_SetMusicUsage (int type)
{
	music_usage = type;
	I_UpdateSongLagConditions();
}

int
S_MusicUsage (void)
{
	return music_usage;
}

/// ------------------------
/// Music Fading
/// ------------------------

void S_SetInternalMusicVolume(int32_t volume)
{
	I_SetInternalMusicVolume(min(max(volume, 0), 100));
}

void S_StopFadingMusic(void)
{
	I_StopFadingSong();
}

dboolean S_FadeMusicFromVolume(uint8_t target_volume, int16_t source_volume, uint32_t ms)
{
	if (source_volume < 0)
		return I_FadeSong(target_volume, ms, NULL);
	else
		return I_FadeSongFromVolume(target_volume, source_volume, ms, NULL);
}

dboolean S_FadeOutStopMusic(uint32_t ms)
{
	return I_FadeSong(0, ms, &S_StopMusic);
}

/// ------------------------
/// Init & Others
/// ------------------------

//
// Per level startup code.
// Kills playing sounds at start of level,
//  determines music if any, changes music.
//
void S_InitLevelMusic(dboolean fromnetsave)
{
	mapheader_t* mapheader = mapheaderinfo[gamemap - 1];
	int16_t usemusrng = 0;
	int16_t altmusonlysize = 0;

	dboolean validencore = (encoremode && (mapheader->encoremusname_size > 0));

	uint8_t truesize = validencore ? mapheader->encoremusname_size : mapheader->musname_size;

	if (mapmusflags & MUSIC_RELOADRESET)
	{

		if (truesize > 1)
		{
			altmusonlysize = max(0, truesize - 1);
		}

		if (!fromnetsave)
		{
			if (demo.playback)
			{
				if (truesize > 1)
				{
					P_RandomFixed(PR_MUSICSELECT);
				}
				// mapmusrng has already been set by the demo; just make sure it's valid
				if (mapmusrng >= truesize)
				{
					mapmusrng = 0;
				}
			}
			else
			{

				if (truesize > 1)
				{
					mapmusrng = P_RandomKey(PR_MUSICSELECT, truesize);
				}
				else
					mapmusrng = 0;
			}
		}

		usemusrng = mapmusrng;

		// In Lunatic Mode GPs, force alternate music on to make them special (sort of).
		const dboolean inlunaticgp = ((grandprixinfo.gp == true) && (grandprixinfo.lunaticmode == true));

		if ((cv_altmusic.value == ALTMUSIC_OFF) && (!inlunaticgp))
		{
			// No alt music, unless we're in a Lunatic Mode GP.
			usemusrng = 0;
		}
		else if (altmusonlysize > 0)
		{
			if ((cv_altmusic.value == ALTMUSIC_ALTSONLY) || (inlunaticgp))
			{
				// If we only want to hear alt. music, or we're in a Lunatic Mode GP, use only alt tracks, should they exist.
				if (altmusonlysize == 1)
				{
					// There's only one alt song.
					usemusrng = altmusonlysize;
				}
				else
				{
					usemusrng = (usemusrng % altmusonlysize) + 1;
				}
			}
		}

		char musicname[7];

		snprintf(musicname, sizeof(musicname), "%s",(validencore ? mapheader->encoremusname : mapheader->musname)[usemusrng]);

		strncpy(mapmusname, musicname, 7);

		mapmusname[6] = 0;
		mapmusflags = (mapheader->mustrack & MUSIC_TRACKMASK);
		mapmusposition = mapheader->muspos;
		mapmusresume = 0;
	}

	S_StopMusic(); // Starting ambience should always be restarted, if playing.
	S_ClearMusicQueue();

	S_ChangeMusicEx(((grandprixinfo.gp == true
	) ? "gpstrt" : (encoremode ? "estart" : "kstart")), 0, false, mapmusposition, 0, 0);

	S_ResetMusicStack();
	music_stack_noposition = false;
	music_stack_fadeout = 0;
	music_stack_fadein = JINGLEPOSTFADE;
}

static inline void PrintMusicDefField(const char *label, const char *field)
{
	if (field)
	{
		CONS_Printf("%s%s\n", label, field);
	}
}

static void PrintSongAuthors(const musicdef_t *def, uint8_t i)
{
	if (def->numtracks > 1)
	{
		PrintMusicDefField("Title:  ", va("%s (%c)", def->title, i+'A'));
	}
	else
	{
		PrintMusicDefField("Title:  ", def->title);
	}
	PrintMusicDefField("Author: ", def->author);

	CONS_Printf("\n");

	PrintMusicDefField("Original Source:    ", def->source);
	PrintMusicDefField("Original Composers: ", def->composers);
}

// TODO: fix this function, needs better support for map names
static void Command_Tunes_f(void)
{
	const char *tunearg;
	uint16_t track = 0;
	uint32_t position = 0;
	const size_t argc = COM_Argc();

	if (argc < 2) //tunes slot ...
	{
		CONS_Printf("tunes <name/num> [track] [speed] [position] / <-show> / <-default> / <-none>:\n");
		CONS_Printf(M_GetText("Play an arbitrary music lump. If a map number is used, 'MAP##M' is played.\n"));
		CONS_Printf(M_GetText("If the format supports multiple songs, you can specify which one to play.\n\n"));
		CONS_Printf(M_GetText("* With \"-show\", shows the currently playing tune and track.\n"));
		CONS_Printf(M_GetText("* With \"-default\", returns to the default music for the map.\n"));
		CONS_Printf(M_GetText("* With \"-none\", any music playing will be stopped.\n"));
		return;
	}

	tunearg = COM_Argv(1);
	track = 0;

	if (!strcasecmp(tunearg, "-show"))
	{
		uint8_t i = 0;
		const musicdef_t *def = S_FindMusicDef(music_name, &i);

		CONS_Printf(M_GetText("The current tune is: %s [track %d]\n"),
			music_name, (music_flags & MUSIC_TRACKMASK));

		if (def != NULL)
		{
			PrintSongAuthors(def, i);
		}
		return;
	}
	if (!strcasecmp(tunearg, "-showdefault"))
	{
		uint8_t i = 0;
		const musicdef_t *def = S_FindMusicDef(mapmusname, &i);

		CONS_Printf(M_GetText("The current tune is: %s [track %d]\n"),
			mapmusname, (mapmusflags & MUSIC_TRACKMASK));

		if (def != NULL)
		{
			PrintSongAuthors(def, i);
		}
		return;
	}
	if (!strcasecmp(tunearg, "-none"))
	{
		S_StopMusic();
		return;
	}
	else if (!strcasecmp(tunearg, "-default"))
	{
		tunearg = mapheaderinfo[gamemap-1]->musname[0];
		track = mapheaderinfo[gamemap-1]->mustrack;
	}

	if (strlen(tunearg) > 6) // This is automatic -- just show the error just in case
		CONS_Alert(CONS_NOTICE, M_GetText("Music name too long - truncated to six characters.\n"));

	if (argc > 2)
		track = (uint16_t)atoi(COM_Argv(2))-1;

	strncpy(mapmusname, tunearg, 7);

	if (argc > 4)
		position = (uint32_t)atoi(COM_Argv(4));

	mapmusname[6] = 0;
	mapmusflags = (track & MUSIC_TRACKMASK);
	mapmusposition = position;
	mapmusresume = 0;

	S_ChangeMusicEx(mapmusname, mapmusflags, true, mapmusposition, 0, 0);

	if (argc > 3)
	{
		float speed = (float)atof(COM_Argv(3));
		if (speed > 0.0f)
			S_SpeedMusic(speed);
	}
}

static void Command_RestartAudio_f(void)
{
	if (dedicated)  // No point in doing anything if game is a dedicated server.
		return;

	S_StopMusic();
	S_StopSounds();
	S_ClearSfx();
	S_DeleteGlobalEFX();
	I_ShutdownMusic();
	I_ShutdownSound();
	I_StartupSound();
	I_InitMusic();

// These must be called or no sound and music until manually set.

	I_SetSfxVolume(cv_soundvolume.value);
	S_SetMusicVolume(cv_digmusicvolume.value);

	S_StartSound(NULL, sfx_strpst);

	if (Playing()) // Gotta make sure the player is in a level
	{
		S_CreateGlobalEFX(mapheaderinfo[gamemap-1]->globalEFX);
		P_RestoreMusic(&players[consoleplayer]);
	}
	else
		M_ChangeMenuMusic();
}

void GameSounds_OnChange(void)
{
	if (M_CheckParm("-nosound") || M_CheckParm("-noaudio"))
		return;

	if (sound_disabled)
	{
		sound_disabled = false;
		I_StartupSound(); // will return early if initialised
		S_InitSfxChannels(cv_soundvolume.value);
		S_StartSound(NULL, sfx_strpst);
	}
	else
	{
		sound_disabled = true;
		S_StopSounds();
	}
}

void GameDigiMusic_OnChange(void)
{
	if (M_CheckParm("-nomusic") || M_CheckParm("-noaudio"))
		return;
	else if (M_CheckParm("-nodigmusic"))
		return;

	if (digital_disabled)
	{
		digital_disabled = false;
		I_StartupSound(); // will return early if initialised
		I_InitMusic();

		if (Playing())
		{
			P_RestoreMusic(&players[consoleplayer]);
		}
		else if (S_MusicExists("_title"))
		{
			S_ChangeMusicInternal("_title", looptitle);
		}
	}
	else
	{
		digital_disabled = true;
		S_StopMusic();
	}
}

static void PlayMusicIfUnfocused_OnChange(void)
{
	if (window_notinfocus)
	{
		if (cv_playmusicifunfocused.value)
			I_SetMusicVolume(0);
		else
			S_InitMusicVolume();
	}
}

static void PlaySoundIfUnfocused_OnChange(void)
{
	if (!cv_gamesounds.value)
		return;

	if (window_notinfocus && cv_playsoundifunfocused.value)
		S_StopSounds();
}

#ifdef HAVE_OPENMPT
void ModFilter_OnChange(void)
{
	if (openmpt_mhandle)
		openmpt_module_set_render_param(openmpt_mhandle, OPENMPT_MODULE_RENDER_INTERPOLATIONFILTER_LENGTH, cv_modfilter.value);
}
#endif

void S_InitEFXArray(efx_t *efx)
{
	I_InitEFXArray(efx);
}

void S_CreateGlobalEFX(efx_t *efx)
{
	I_CreateGlobalEFX(efx);
}

void S_DeleteGlobalEFX(void)
{
	I_DeleteGlobalEFX();
}
