// BLANKART
//-----------------------------------------------------------------------------
// Copyright (C) 2026 by BlanKart Team
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  turret.c
/// \brief Green Grove Turret and Green Grove Bullet

#include "../k_kart.h"
#include "../p_local.h"
#include "../p_setup.h"
#include "../p_spec.h"
#include "../r_main.h"
#include "../k_objects.h"

#define turretcharge_sfx sfx_s3ka4
#define turretfire_sfx sfx_s3k5e
#define GENERICTURRETTIME (4*TICRATE/5)
#define TURRET_YAWSECS (16 * FRACUNIT / 60)
#define TURRET_YAWTIME  FixedMul(TICRATE, TURRET_YAWSECS)
#define TURRET_YAWDELTA ANGLE_45 / TURRET_YAWTIME
#define TURRET_CHARGETIME (17 * TICRATE / 10)
#define TURRET_FIRESPEED (80 * FRACUNIT / 3)
#define BULLET_SHOTOFFSET (12 * FRACUNIT)
#define BULLET_SHOTLATERAL (56 * FRACUNIT)
#define TURRET_DEFAULTCOLOR SKINCOLOR_PINETREE

#define TURRETSTATE_CHARGE 1
#define TURRETSTATE_FIRE 2
#define TURRETSTATE_TURN 3

#define turret_charge(turret) turret->extravalue1
#define turret_state(turret) turret->extravalue2
#define turret_angle(turret) turret->extravalue3

void OBJ_GreenGroveTurretSpawn(mobj_t *turret)
{
	if ((turret->args[0] & 1) == 1)
	{
		// Turret will turn counterclockwise
		turret->movefactor = -1;
	}

	if (turret->args[1])
	{
		// Sets the turret's delay after shooting
		turret->threshold = turret->args[1];
	}

	if (turret->args[2])
	{
		// Sets the turret's color
		turret->color = turret->args[2] % numskincolors;
	}

	// Spawn an overlay for the glow
	mobj_t *turret_glow = P_SpawnMobj(turret->x, turret->y, turret->z, MT_THOK);
	turret_glow->fuse = -1;
	turret_glow->tics = -1;
	P_SetMobjState(turret_glow, S_INVISIBLE);
	P_SetTarget(&turret_glow->target, turret);

	// Link the glow back to the turret
	P_SetTarget(&turret->tracer, turret_glow);

	turret_glow->angle = turret->angle;
	turret_glow->dispoffset = turret->dispoffset + 1;
	turret_glow->scale = turret->scale;

	turret->threshold = GENERICTURRETTIME;
	turret_charge(turret) = turret->threshold;

	// Turn clockwise
	turret_state(turret) = TURRETSTATE_TURN;
	turret->movefactor = 1;

	// Turret changes direction at 90 degrees
	turret->cusval = ANGLE_45;

	turret->color = TURRET_DEFAULTCOLOR;
	turret_glow->color = turret->color;
}

void OBJ_GreenGroveTurret(mobj_t *turret)
{
	if (turret_state(turret))
	{
		if (turret_state(turret) == TURRETSTATE_TURN)
		{
			if (turret_angle(turret) < ANGLE_45)
			{
				int32_t lastturn = turret_angle(turret);

				turret_angle(turret) = min(ANGLE_45, turret_angle(turret) + TURRET_YAWDELTA);

				int32_t turn_delta = turret_angle(turret) - lastturn;

				turret->angle += (turn_delta * turret->movefactor);
				turret->cusval += turn_delta;
			}
			else
			{
				// Change turret state
				turret_state(turret) = TURRETSTATE_CHARGE;
				turret_charge(turret) = TURRET_CHARGETIME;
				turret_angle(turret) = 0;
				S_StartSound(turret, turretcharge_sfx);

				// Spawn charging bullet
				mobj_t *bullet = P_SpawnMobjFromMobj(turret, 0, 0, 0, MT_GREENGROVEBULLET);

				if (bullet && !P_MobjWasRemoved(bullet))
				{
					P_SetTarget(&bullet->target, turret);
					P_SetTarget(&turret->target, bullet);

					bullet->dispoffset = 2;

					P_SetMobjState(bullet, S_GREENGROVETURRETCHARGE);
					bullet->angle = turret->angle;

					bullet->flags |= MF_NOCLIPTHING;
					bullet->color = turret->color;

					if (turret->tracer && !P_MobjWasRemoved(turret->tracer))
					{
						// Make glow visible
						P_SetMobjState(turret->tracer, S_GREENGROVETURRETGLOW);
					}
				}
			}
		}
		else if (turret_state(turret) == TURRETSTATE_CHARGE)
		{
			turret_charge(turret) = ApproachINT32(turret_charge(turret), 0, 1, 1);

			if (turret_charge(turret) == 0)
			{
				turret_charge(turret) = turret->threshold;
				turret_state(turret) = TURRETSTATE_FIRE;

				// Actually fire off the bullet
				if (turret->target)
				{
					fixed_t shotspeed = FixedMul(FixedMul(K_GetKartGameSpeedScalar(gamespeed), TURRET_FIRESPEED), turret->scale);

					vector3_t offsets = K_GetAngledOffset(turret->angle, turret->scale * P_MobjFlip(turret), BULLET_SHOTLATERAL, BULLET_SHOTOFFSET);
					fixed_t zpos = turret->z + offsets.z;

					P_SetOrigin(turret->target, turret->x + offsets.x, turret->y + offsets.y, zpos);

					P_InstaThrust(turret->target, turret->angle, shotspeed);
					turret->target->angle = turret->angle;
					P_SetMobjState(turret->target, S_GREENGROVEBULLET);

					turret->target->flags &= ~MF_NOCLIPTHING;

					turret->target->fuse = (2 * TICRATE);

					// Bullet's on its own, now
					P_SetTarget(&turret->target, NULL);

					S_StopSoundByID(turret, turretcharge_sfx);
					S_StartSound(turret, turretfire_sfx);
				}

				if (turret->tracer && !P_MobjWasRemoved(turret->tracer))
				{
					// Hide the glow
					P_SetMobjState(turret->tracer, S_INVISIBLE);
				}
			}
		}
		else if (turret_state(turret) == TURRETSTATE_FIRE)
		{
			turret_charge(turret) = ApproachINT32(turret_charge(turret), 0, 1, 1);

			if (turret_charge(turret) == 0)
			{
				turret_charge(turret) = turret->threshold;
				turret_state(turret) = TURRETSTATE_TURN;

				if (turret->cusval >= ANGLE_90)
				{
					// Turn the other way
					turret->movefactor *= -1;
					turret->cusval = 0;
				}
			}
		}
	}

	if (turret->tracer && !P_MobjWasRemoved(turret->tracer))
	{
		turret->tracer->angle = turret->angle;
		turret->tracer->dispoffset = turret->dispoffset + 1;
		turret->tracer->scale = turret->scale;
	}
}

void OBJ_GreenGroveBulletThinker(mobj_t *bullet)
{
	if (bullet->flags & MF_NOCLIPTHING)
	{
		// Intangible, so don't do squat
		return;
	}

	if (!P_CheckMove(bullet, bullet->x + bullet->momx, bullet->y + bullet->momy, true, NULL))
	{
		// Wall is blocking our move; go bye-bye
		P_RemoveMobj(bullet);
	}
}

dboolean OBJ_GreenGroveBulletCollide(mobj_t *bullet, mobj_t *toucher)
{
	if (toucher->player == NULL)
	{
		return false;
	}

	P_DamageMobj(toucher, bullet, NULL, 1, DMG_NORMAL);
	P_RemoveMobj(bullet);

	return true;
}
