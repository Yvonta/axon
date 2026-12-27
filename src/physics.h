#pragma once

/*
 * physics - a participant's body in the world
 * (2026-12-26: Axon learns the blocks and a y axis).
 *
 * This is the server twin of the Subworlds client's
 * physics module (subworlds/src/physics.c, its step 8):
 * the same resolver, the same constants, ported so the
 * position Axon broadcasts agrees with the client's
 * local prediction. THE NUMBERS MUST STAY IN SYNC with
 * the client's copy - when one side changes, change the
 * other in the same step, or the two predictions drift
 * apart and participants visibly disagree about where
 * somebody stands.
 *
 * The body is an axis-aligned box, 0.6 m across and
 * 1.8 m tall, moved through a list of axis-aligned
 * collision boxes with gravity, jumping and a small
 * step-up, one tick at a time. The collision boxes are
 * the map's blocks (map.c compiles the document's
 * `objects` array into AABBs: a box block exactly, a
 * sphere or a mesh by its bounding box), always at
 * their static map positions - Axon runs no scripts,
 * so a scripted block that slides in the client (the
 * front door) stands at its map position here. That is
 * the one remaining client/server divergence, until
 * server-side scripts exist.
 *
 * The movement model is axis-separated: a step moves
 * and resolves x, then z, then y, substepped so no
 * substep travels more than PHYSICS_MAXSTEPDIST metres
 * (a thin wall cannot be tunnelled through at run speed
 * or on a slow tick). A step-up of PHYSICS_STEPHEIGHT
 * lets a participant walk up curbs and door steps
 * without jumping, but never climb a wall. After the
 * axes, a push-out pass resolves whatever still
 * overlaps - that is how a block that somehow ends up
 * inside a body (a personal-space push, a spawn inside
 * scenery) shoves the body out instead of swallowing
 * it: the body leaves along the smallest penetration,
 * and an exit that would push it under the world floor
 * is never chosen, so a block can never crush or trap
 * anyone.
 *
 * Gravity is a game-feel 24 m/s^2 (not 9.8: at walking
 * scale real gravity feels like slow motion) and the
 * jump velocity 8 m/s, which tops out at about 1.33 m -
 * onto a crate or a low roof, never over a house wall.
 * Falling is capped at 40 m/s.
 *
 * This module knows nothing about maps, sessions or
 * the wire; reality.c hands it the block list, the
 * world floor and the tick's wished displacement.
 */

#include "commons.h"

/* The body's half extent in x and z: 0.3 m, the radius
   MAP_COLLIDE has always used, so the geometry collision
   and the block collision agree on how wide a person
   is. */
#define PHYSICS_HALFEXTENT 0.3f

/* The body's height: 1.8 m. py is the feet; a client's
   camera sits at feet + 1.62 m, inside the box. */
#define PHYSICS_HEIGHT 1.8f

/* Gravity, m/s^2 - a game-feel value, see the header. */
#define PHYSICS_GRAVITY 24.0f

/* Jump start velocity, m/s: apex v^2 / 2g = 1.33 m. */
#define PHYSICS_JUMPVELOCITY 8.0f

/* Falling never gets faster than this, m/s. */
#define PHYSICS_MAXFALLSPEED 40.0f

/* The tallest ledge a walking participant steps up
   without jumping: curbs, door steps, a low crate's
   edge. */
#define PHYSICS_STEPHEIGHT 0.5f

/* No substep moves the body further than this, so a
   thin wall always gets its chance to block. */
#define PHYSICS_MAXSTEPDIST 0.1f

/* One axis-aligned collision box, world coordinates. */
typedef struct
{
  float minx, miny, minz;
  float maxx, maxy, maxz;
} PHYSICSBOX;

/* A participant's body: feet position, vertical
   velocity and whether it stands on something.
   Horizontal velocity is not kept here - Axon's
   reality owns it (acceleration-capped intent
   integration) and passes each tick's wished
   displacement in; this module decides how much of
   it the blocks allow, and everything about y. */
typedef struct
{
  float px, py, pz;   /* the feet: the body's lowest point */
  float vy;           /* vertical velocity, m/s */
  BOOL onground;      /* standing on the floor or a box top */
} PHYSICS;

/* Places the body at a spawn point, at rest. The first
   PHYSICS_STEP settles whether it stands on something:
   a spawn above the ground falls until it lands. */
void PHYSICS_INIT(PHYSICS *v, float px, float py, float pz);

/* Moves the body one tick. wishx/wishz are the wished
   horizontal displacement for this tick in metres
   (already direction x speed x dt, and already
   corrected by the geometry collision, computed by
   the caller); jump is TRUE only on the tick a jump
   intent is consumed. floory is the world's floor
   height - the ground plane under everything, which
   the body can never fall below. dt is the tick time
   in seconds; the step substeps internally, so the
   10 Hz tick is safe to pass. */
void PHYSICS_STEP(PHYSICS *v, const PHYSICSBOX *boxes, int count,
                  float floory, float wishx, float wishz,
                  BOOL jump, float dt);
