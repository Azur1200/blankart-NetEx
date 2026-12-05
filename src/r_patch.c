// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 2020 by Jaime "Lactozilla" Passos.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  r_patch.c
/// \brief Patch generation.

#include "byteptr.h"
#include "doomdef.h"
#include "d_main.h"
#include "r_patch.h"
#include "r_picformats.h"
#include "r_defs.h"
#include "z_zone.h"
#include "w_wad.h"
#include "m_misc.h"

#ifdef HWRENDER
#include "hardware/hw_glob.h"
#endif

//
// Creates a patch.
// Assumes a PU_PATCH zone memory tag and no user, but can always be set later
//

patch_t *Patch_Create(softwarepatch_t *source, size_t srcsize, void *dest)
{
	patch_t *patch = (dest == NULL) ? Z_Calloc(sizeof(patch_t), PU_PATCH, NULL) : (patch_t *)(dest);

	if (source)
	{
		int32_t col, colsize;
		size_t size = sizeof(int32_t) * LSBF_SHORT(source->width);
		size_t offs = (sizeof(int16_t) * 4) + size;

		patch->width      = LSBF_SHORT(source->width);
		patch->height     = LSBF_SHORT(source->height);
		patch->leftoffset = LSBF_SHORT(source->leftoffset);
		patch->topoffset  = LSBF_SHORT(source->topoffset);
		patch->columnofs  = Z_Calloc(size, PU_PATCH_DATA, NULL);
		patch->coloffs_size = size;

		for (col = 0; col < source->width; col++)
		{
			// This makes the column offsets relative to the column data itself,
			// instead of the entire patch data
			patch->columnofs[col] = LSBF_LONG(source->columnofs[col]) - offs;
		}

		if (!srcsize)
			I_Error("Patch_Create: no source size!");

		colsize = (int32_t)(srcsize) - (int32_t)offs;
		if (colsize <= 0)
			I_Error("Patch_Create: no column data!");

		patch->columns = Z_Calloc(colsize, PU_PATCH_DATA, NULL);
		memcpy(patch->columns, ((uint8_t *)source + LSBF_LONG(source->columnofs[0])), colsize);

		patch->colsize = colsize;
	}

	return patch;
}

//
// Frees a patch from memory.
//

static void Patch_FreeData(patch_t *patch)
{
	int32_t i;

#ifdef HWRENDER
	if (patch->hardware)
		HWR_FreeTexture(patch);
#endif

	for (i = 0; i < 4; i++)
	{
		Z_Free(patch->flats[i]);
	}

#ifdef ROTSPRITE
	if (patch->rotated)
	{
		rotsprite_t *rotsprite = patch->rotated;

		for (i = 0; i < rotsprite->angles; i++)
		{
			if (rotsprite->patches[i])
				Patch_Free(rotsprite->patches[i]);
		}

		Z_Free(rotsprite->patches);
		Z_Free(rotsprite);
	}
#endif

	Z_Free(patch->columnofs);
	Z_Free(patch->columns);
}

void Patch_Free(patch_t *patch)
{
	if (!patch || patch == missingpat)
		return;
	Patch_FreeData(patch);
	Z_Free(patch);
}

#define PATCHPATH_OVERSHOOT (256)

// Exports a patch as a .lmp file, for usage in editors like SLADE
dboolean Patch_Export(patch_t *patch, const char *name, const char *subdirectory)
{
	char patchesdir[512] = {0};

	strcpy(patchesdir, srb2home);
	strcat(patchesdir, PATHSEP "gfxexport" PATHSEP);

	size_t partbuffer = 2;

	size_t numparts = M_PathParts(patchesdir) - partbuffer;

	if (subdirectory != NULL)
	{
		snprintf(patchesdir, sizeof(patchesdir), "%s" PATHSEP "%s" PATHSEP "%s" PATHSEP, srb2home, "gfxexport", subdirectory);
		patchesdir[sizeof(patchesdir) - 1] = '\0';

		size_t numparts2 = M_PathParts(patchesdir) - 2;

		partbuffer += (numparts2 - numparts);
	}

	M_MkdirEach(patchesdir, M_PathParts(patchesdir) - partbuffer, 0755);

	char outputpath[MAX_WADPATH + PATCHPATH_OVERSHOOT] = {0};

	snprintf(outputpath, sizeof(outputpath), "%s%s.lmp", patchesdir, name);
    outputpath[sizeof(outputpath) - 1] = '\0';

	// Make a collection of raw memory we can write to
	size_t exportpatch_size = SOFTWAREPATCH_HEADER_SIZE + patch->coloffs_size + patch->colsize;

	uint8_t *export = Z_Malloc(exportpatch_size, PU_STATIC, NULL);

	if (!export)
	{
		CONS_Alert(CONS_ERROR, M_GetText("Couldn't export patch \"%s\"; necessary memory couldn't be allocated\n"), name);
	}

	// Zero-init the export-patch
	memset(export, 0, exportpatch_size);

	uint8_t *export_write = export;

	size_t i = 0;

	// Write the header
	WRITEUINT16(export_write, LSBF_SHORT(patch->width));
	WRITEUINT16(export_write, LSBF_SHORT(patch->height));
	WRITEUINT16(export_write, LSBF_SHORT(patch->leftoffset));
	WRITEUINT16(export_write, LSBF_SHORT(patch->topoffset));

	size_t offs = SOFTWAREPATCH_HEADER_SIZE + patch->coloffs_size;

	// Write column offsets
	for (i = 0; i < (size_t)patch->width; i++)
	{
		// Need to realign the offset data... again
		WRITEUINT32(export_write, LSBF_LONG(patch->columnofs[i] + offs));
	}

	// Write columns
	for (i = 0; i < patch->colsize; i++)
	{
		// Need to realign the offset data... again
		WRITEUINT8(export_write, patch->columns[i]);
	}

    if (!FIL_WriteFile(outputpath, export, exportpatch_size))
    {
        CONS_Alert(CONS_ERROR, M_GetText("Couldn't export patch \"%s\"; unable to write to file\n"), name);
		Z_Free(export);
        return false;
    }

	Z_Free(export);

	return true;
}

#undef PATCHPATH_OVERSHOOT

//
// Frees patches with a tag range.
//

static dboolean Patch_FreeTagsCallback(void *mem)
{
	patch_t *patch = (patch_t *)mem;
	Patch_FreeData(patch);
	return true;
}

void Patch_FreeTags(int32_t lowtag, int32_t hightag)
{
	Z_IterateTags(lowtag, hightag, Patch_FreeTagsCallback);
}

void Patch_GenerateFlat(patch_t *patch, pictureflags_t flags)
{
	uint8_t flip = (flags & (PICFLAGS_XFLIP | PICFLAGS_YFLIP));
	if (patch->flats[flip] == NULL)
		patch->flats[flip] = Picture_Convert(PICFMT_PATCH, patch, PICFMT_FLAT16, 0, NULL, 0, 0, 0, 0, flags);
}

#ifdef HWRENDER
//
// Allocates a hardware patch.
//

void *Patch_AllocateHardwarePatch(patch_t *patch)
{
	if (!patch->hardware)
	{
		GLPatch_t *grPatch = Z_Calloc(sizeof(GLPatch_t), PU_HWRPATCHINFO, &patch->hardware);
		grPatch->mipmap = Z_Calloc(sizeof(GLMipmap_t), PU_HWRPATCHINFO, &grPatch->mipmap);
	}
	return (void *)(patch->hardware);
}

//
// Creates a hardware patch.
//

void *Patch_CreateGL(patch_t *patch)
{
	GLPatch_t *grPatch = (GLPatch_t *)Patch_AllocateHardwarePatch(patch);
	if (!grPatch->mipmap->data) // Run HWR_MakePatch in all cases, to recalculate some things
		HWR_MakePatch(patch, grPatch, grPatch->mipmap, false);
	return grPatch;
}
#endif // HWRENDER
