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
/// \file  m_misc.h
/// \brief Commonly used routines
///        Default config file, PCX screenshots, file i/o

#ifndef __M_MISC__
#define __M_MISC__

#include "doomtype.h"
#include "tables.h"

#include "d_event.h" // Screenshot responder
#include "command.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	MM_OFF = 0,
	MM_APNG,
	MM_GIF,
	MM_SCREENSHOT,
	MM_AVRECORDER,
} moviemode_t;
extern moviemode_t moviemode;

extern consvar_t cv_screenshot_option, cv_screenshot_folder, cv_screenshot_colorprofile;
extern consvar_t cv_lossless_recorder;
extern consvar_t cv_zlib_memory, cv_zlib_level, cv_zlib_strategy, cv_zlib_window_bits;
extern consvar_t cv_zlib_memorya, cv_zlib_levela, cv_zlib_strategya, cv_zlib_window_bitsa;
extern consvar_t cv_apng_delay, cv_apng_downscale;

void M_StartMovie(moviemode_t mode);
void M_SaveFrame(void);
void M_StopMovie(void);

// the file where game vars and settings are saved
#define CONFIGFILENAME "blanconfig.cfg"

// The file where we'll save the last IPs we joined
#define IPLOGFILE "blansavedips.txt"
#define IPLOGFILESEP ";"
#define NUMLOGIP 128
#define MAX_LOGIP 255

// Array where we'll store addresses to display for last servers joined
// {address, servame}
extern char joinedIPlist[NUMLOGIP][3][MAX_LOGIP];

// Keep the address we're joining in mind until we've finished joining.
// Since we don't wanna add an IP address we aren't even sure worked out.
extern char joinedIP[MAX_LOGIP];
// Attempting to rejoin a server from the rejoin menu

void M_InitJoinedIPArray(void);
void M_AddToJoinedIPs(char *address, char *date, char *servname);
dboolean M_RemoveJoinedIP(uint8_t index);
void M_SaveJoinedIPs(void);
void M_LoadJoinedIPs(void);

dboolean FIL_WriteFile(char const *name, const void *source, size_t length);
size_t FIL_ReadFileTag(char const *name, uint8_t **buffer, int32_t tag);
#define FIL_ReadFile(n, b) FIL_ReadFileTag(n, b, PU_STATIC)

dboolean FIL_ConvertTextFileToBinary(const char *textfilename, const char *binfilename);

dboolean FIL_FileExists(const char *name);
dboolean FIL_WriteFileOK(char const *name);
dboolean FIL_ReadFileOK(char const *name);
dboolean FIL_FileOK(char const *name);
dboolean FIL_CopyFile(const char *src, const char *dst);

void FIL_DefaultExtension (char *path, const char *extension);
void FIL_ForceExtension(char *path, const char *extension);
dboolean FIL_CheckExtension(const char *in);

#ifdef HAVE_PNG
dboolean M_SavePNG(const char *filename, void *data, int width, int height, const uint8_t *palette);
#endif

extern dboolean takescreenshot;
void M_ScreenShot(void);
void M_DoScreenShot(void);
dboolean M_ScreenshotResponder(event_t *ev);

void M_MinimapGenerate(void);

void Command_SaveConfig_f(void);
void Command_LoadConfig_f(void);
void Command_ChangeConfig_f(void);

void M_FirstLoadConfig(void);
// save game config: cvars, aliases..
void M_SaveConfig(const char *filename);

int32_t axtoi(const char *hexStg);

const char *GetRevisionString(void);

// Vector/matrix math
typedef fixed_t TVector[4];
typedef fixed_t TMatrix[4][4];

TVector *VectorMatrixMultiply(TVector v, TMatrix m);
TMatrix *RotateXMatrix(angle_t rad);
#if 0
TMatrix *RotateYMatrix(angle_t rad);
#endif
TMatrix *RotateZMatrix(angle_t rad);

// s1 = s2+s3+s1 (1024 lenghtmax)
void strcatbf(char *s1, const char *s2, const char *s3);

const char *M_FileError(FILE *handle);

int     M_PathParts      (const char *path);
dboolean M_IsPathAbsolute (const char *path);
void    M_MkdirEach      (const char *path, int start, int mode);
void    M_MkdirEachUntil (const char *path, int start, int end, int mode);

/* Return offset to the first word in a string. */
/* E.g. cursor += M_JumpWord(line + cursor); */
int M_JumpWord (const char *s);

/* Return index of the last word behind offset bytes in a string. */
/* E.g. cursor = M_JumpWordReverse(line, cursor); */
int M_JumpWordReverse (const char *line, int offset);

/*
Return dot and then the fractional part of a float, without
trailing zeros, or "" if the fractional part is zero.
*/
const char * M_Ftrim (double);

// counting bits, for weapon ammo code, usually
FUNCMATH uint8_t M_CountBits(uint32_t num, uint8_t size);

// Hashes some message using FNV-1a
uint32_t FNV1a_QuickCaseHash(const char *message, size_t size);

uint32_t FNV1a_HashLowercaseString(const char *message);

dboolean M_IsStringEmpty(const char *s);

int M_RoundUp(double number);

char *GetPrettyRRID(const unsigned char *bin, dboolean brief);

#include "w_wad.h"
extern char configfile[MAX_WADPATH];

#ifdef __cplusplus
} // extern "C"
#endif

#endif
