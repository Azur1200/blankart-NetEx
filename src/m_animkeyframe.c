// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 2026 by "minenice".
// Copyright (C) 2026 Blankart Team.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  m_animkeyframe.h
/// \brief Keyframe animation.

#include "doomdef.h"
#include "m_animkeyframe.h"

// note: the one time a linked list might make sense(?)
// would suck for authoring though

// assumes the list of keyframes is sorted already (please make sure yall sort your keys)
int32_t M_GetPrevKeyFrameIndexForTime(animkeyframe_t keyframelist[], int32_t listcount, tic_t frame)
{
	// why
	if (listcount == 0) return -1;

	for (int32_t i = listcount - 1; i >= 0; i--)
	{
		if (frame >= (keyframelist[i].time)) return i;
	}

	// we are before the first keyframe
	return 0;
}

int32_t M_GetNextKeyFrameIndexForTime(int32_t listcount, int32_t prev)
{
    // why
    if (prev == -1) return -1;

    // we're gonna go beyond the list, just give the same keyframe
    if (++prev >= listcount) return listcount-1;

    // we already incremented here
    return prev;
}

// eases between two keyframes
fixed_t M_GetKeyFrameValue(animkeyframe_t *prevkeyframe, animkeyframe_t *nextkeyframe, tic_t frame, fixed_t fracframe)
{
	uint32_t keyduration = (nextkeyframe->time - prevkeyframe->time);
	fixed_t frackeyduration = keyduration<<FRACBITS;

	fixed_t prevvalue = prevkeyframe->value;
	fixed_t nextvalue = nextkeyframe->value;

	fixed_t frameprog = 0, fracprog = 0;
	
	if (frame < prevkeyframe->time && fracframe < FRACUNIT) return prevvalue;
	if (frame >= nextkeyframe->time) return nextvalue;
	if (keyduration == 0) return nextvalue;
	
	frameprog = FixedDiv(frame - prevkeyframe->time, keyduration);
	fracprog = FixedDiv(fracframe, frackeyduration);
	
	if (prevkeyframe->keyeasing == nextkeyframe->keyeasing)
	{
		// don't bother blending
		return easing_funclist[prevkeyframe->keyeasing](frameprog + fracprog, prevvalue, nextvalue);
	}
	else
	{
		fixed_t weightedprev = easing_funclist[prevkeyframe->keyeasing](frameprog + fracprog, prevvalue, nextvalue);
		fixed_t weightednext = easing_funclist[nextkeyframe->keyeasing](frameprog + fracprog, prevvalue, nextvalue);
		return Easing_Linear(frameprog + fracprog, weightedprev, weightednext);
	}
}

// eases between all keyframes in an "animation"
fixed_t M_GetAnimatedKeyFrameValue(animkeyframe_t keyframelist[], int32_t listcount, tic_t frame, fixed_t fracframe)
{
    if (frame >= (keyframelist[listcount - 1].time)) 
        return keyframelist[listcount - 1].value;

    int32_t prev = M_GetPrevKeyFrameIndexForTime(keyframelist, listcount, frame);
    int32_t next = M_GetNextKeyFrameIndexForTime(listcount, prev);

    if (UNLIKELY(prev == -1 || next == -1))
    {
        return 0;
    }
    else if (UNLIKELY(prev == next)) // this should be covered by the first condition here
    {
        return keyframelist[next].value;
    }

    return M_GetKeyFrameValue(&keyframelist[prev], &keyframelist[next], frame, fracframe);
}