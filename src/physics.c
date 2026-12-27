#include "physics.h"

#include <math.h>

/* Does the body, with its feet at (px, py, pz), overlap
   this box? Faces that only touch do not count - a body
   standing exactly on a box top must not also collide
   with it sideways. */
static BOOL PHYSICS_OVERLAPSAT(float px, float py, float pz, const PHYSICSBOX *box)
{
  return px + PHYSICS_HALFEXTENT > box->minx
      && px - PHYSICS_HALFEXTENT < box->maxx
      && py + PHYSICS_HEIGHT > box->miny
      && py < box->maxy
      && pz + PHYSICS_HALFEXTENT > box->minz
      && pz - PHYSICS_HALFEXTENT < box->maxz;
}

/* The penetration depths of the body at (px, py, pz)
   into this box, per axis; TRUE when the body overlaps
   the box on all three. Depths at or below
   PHYSICS_EPSILON are float dust from faces that only
   touch (a push in the x pass can land the body a
   hair's breadth inside the z range of the same box);
   an axis pass must not "resolve" a contact whose
   depth lives only in another axis - that is how a
   standing participant once got teleported sideways
   by a door he was barely grazing (in the client,
   where this module was first pinned). Each pass
   therefore only acts when the depths in the OTHER
   two axes are real. */
#define PHYSICS_EPSILON 0.001f

static BOOL PHYSICS_PENETRATION(float px, float py, float pz, const PHYSICSBOX *box,
                                float *penx, float *peny, float *penz)
{
  *penx = fminf(px + PHYSICS_HALFEXTENT, box->maxx)
        - fmaxf(px - PHYSICS_HALFEXTENT, box->minx);
  *peny = fminf(py + PHYSICS_HEIGHT, box->maxy)
        - fmaxf(py, box->miny);
  *penz = fminf(pz + PHYSICS_HALFEXTENT, box->maxz)
        - fmaxf(pz - PHYSICS_HALFEXTENT, box->minz);
  return *penx > 0.0f && *peny > 0.0f && *penz > 0.0f;
}

/* Is the body's spot at (px, py, pz) free of every box?
   The step-up asks this before lifting the body onto a
   ledge: the ledge is only a step when the space above
   it can hold the body. */
static BOOL PHYSICS_SPOTFREE(float px, float py, float pz,
                             const PHYSICSBOX *boxes, int count)
{
  for(int i = 0; i < count; i++)
  {
    if(PHYSICS_OVERLAPSAT(px, py, pz, &boxes[i]))
    {
      return FALSE;
    }
  }
  return TRUE;
}

void PHYSICS_INIT(PHYSICS *v, float px, float py, float pz)
{
  if(!v)
  {
    return;
  }
  v->px = px;
  v->py = py;
  v->pz = pz;
  v->vy = 0.0f;
  v->onground = FALSE;
}

/* One substep: no more than PHYSICS_MAXSTEPDIST metres
   of travel in any direction. wishx/wishz are this
   substep's share of the tick's wished displacement. */
static void PHYSICS_SUBSTEP(PHYSICS *v, const PHYSICSBOX *boxes, int count,
                            float floory, float wishx, float wishz,
                            BOOL jump, float dt)
{
  if(jump && v->onground)
  {
    v->vy = PHYSICS_JUMPVELOCITY;
    v->onground = FALSE;
  }

  v->vy -= PHYSICS_GRAVITY * dt;
  if(v->vy < -PHYSICS_MAXFALLSPEED)
  {
    v->vy = -PHYSICS_MAXFALLSPEED;
  }

  /* x, then z: move one axis, resolve against every
     box. A box whose top is a step (no higher than
     PHYSICS_STEPHEIGHT above the feet, with free space
     above it) lifts the body instead of blocking it;
     any other box pushes the body back to its face. */
  v->px += wishx;
  for(int pass = 0; pass < 3; pass++)
  {
    BOOL resolved = TRUE;
    for(int i = 0; i < count; i++)
    {
      const PHYSICSBOX *box = &boxes[i];
      float penx, peny, penz;
      if(!PHYSICS_PENETRATION(v->px, v->py, v->pz, box, &penx, &peny, &penz)
         || peny <= PHYSICS_EPSILON || penz <= PHYSICS_EPSILON)
      {
        continue;
      }
      if(v->onground
         && box->maxy > v->py
         && box->maxy - v->py <= PHYSICS_STEPHEIGHT + 0.001f
         && PHYSICS_SPOTFREE(v->px, box->maxy, v->pz, boxes, count))
      {
        v->py = box->maxy;
        resolved = FALSE;
        continue;
      }
      if(wishx > 0.0f)
      {
        v->px = box->minx - PHYSICS_HALFEXTENT;
      }
      else if(wishx < 0.0f)
      {
        v->px = box->maxx + PHYSICS_HALFEXTENT;
      }
      else if(v->px - box->minx < box->maxx - v->px)
      {
        v->px = box->minx - PHYSICS_HALFEXTENT;
      }
      else
      {
        v->px = box->maxx + PHYSICS_HALFEXTENT;
      }
      resolved = FALSE;
    }
    if(resolved)
    {
      break;
    }
  }

  v->pz += wishz;
  for(int pass = 0; pass < 3; pass++)
  {
    BOOL resolved = TRUE;
    for(int i = 0; i < count; i++)
    {
      const PHYSICSBOX *box = &boxes[i];
      float penx, peny, penz;
      if(!PHYSICS_PENETRATION(v->px, v->py, v->pz, box, &penx, &peny, &penz)
         || penx <= PHYSICS_EPSILON || peny <= PHYSICS_EPSILON)
      {
        continue;
      }
      if(v->onground
         && box->maxy > v->py
         && box->maxy - v->py <= PHYSICS_STEPHEIGHT + 0.001f
         && PHYSICS_SPOTFREE(v->px, box->maxy, v->pz, boxes, count))
      {
        v->py = box->maxy;
        resolved = FALSE;
        continue;
      }
      if(wishz > 0.0f)
      {
        v->pz = box->minz - PHYSICS_HALFEXTENT;
      }
      else if(wishz < 0.0f)
      {
        v->pz = box->maxz + PHYSICS_HALFEXTENT;
      }
      else if(v->pz - box->minz < box->maxz - v->pz)
      {
        v->pz = box->minz - PHYSICS_HALFEXTENT;
      }
      else
      {
        v->pz = box->maxz + PHYSICS_HALFEXTENT;
      }
      resolved = FALSE;
    }
    if(resolved)
    {
      break;
    }
  }

  /* y: gravity's axis. Landing is recognised by where
     the feet were before the move (above the box top,
     falling) so a body resting on a box re-lands on it
     every substep instead of sinking through; a rising
     body bonks its head on a box bottom the same way. */
  {
    float prevpy = v->py;
    v->py += v->vy * dt;
    v->onground = FALSE;
    if(v->py <= floory)
    {
      v->py = floory;
      if(v->vy < 0.0f)
      {
        v->vy = 0.0f;
      }
      v->onground = TRUE;
    }
    for(int i = 0; i < count; i++)
    {
      const PHYSICSBOX *box = &boxes[i];
      if(!PHYSICS_OVERLAPSAT(v->px, v->py, v->pz, box))
      {
        continue;
      }
      /* An overlap that already existed before this
         y move is a sideways intrusion (a block that
         ended up inside the body), not a landing: the
         axis passes and the push-out below own it. The
         y axis only resolves what its own move made -
         otherwise a body standing inside a block's
         footprint would read as "embedded" here and be
         shoved through the floor. */
      if(PHYSICS_OVERLAPSAT(v->px, prevpy, v->pz, box))
      {
        continue;
      }
      /* And only when the body really stands over
         the box in x/z - a graze along a corner is
         not a landing. */
      {
        float penx, peny, penz;
        if(!PHYSICS_PENETRATION(v->px, v->py, v->pz, box, &penx, &peny, &penz)
           || penx <= PHYSICS_EPSILON || penz <= PHYSICS_EPSILON)
        {
          continue;
        }
      }
      if(v->vy <= 0.0f && prevpy >= box->maxy - 0.001f)
      {
        v->py = box->maxy;
        v->vy = 0.0f;
        v->onground = TRUE;
      }
      else if(v->vy > 0.0f && prevpy + PHYSICS_HEIGHT <= box->miny + 0.001f)
      {
        v->py = box->miny - PHYSICS_HEIGHT;
        v->vy = 0.0f;
      }
      else
      {
        /* Embedded sideways during the y move -
           leave by the shorter vertical exit. */
        float up = box->maxy - v->py;
        float down = (v->py + PHYSICS_HEIGHT) - box->miny;
        if(up <= down)
        {
          v->py = box->maxy;
          if(v->vy < 0.0f)
          {
            v->vy = 0.0f;
          }
          v->onground = TRUE;
        }
        else
        {
          v->py = box->miny - PHYSICS_HEIGHT;
          if(v->vy > 0.0f)
          {
            v->vy = 0.0f;
          }
        }
      }
    }
  }

  /* Push-out: a box that still overlaps the body after
     the axes (it was placed over him, or a push from
     another system landed him in it) - he leaves along
     the smallest penetration, so he ends up beside the
     box or standing on it; an exit that would push him
     under the world floor is never chosen, so nothing
     can crush him into the ground. Two passes settle a
     corner where one push lands him in the next box. */
  for(int pass = 0; pass < 2; pass++)
  {
    BOOL resolved = TRUE;
    for(int i = 0; i < count; i++)
    {
      const PHYSICSBOX *box = &boxes[i];
      float penx, peny, penz;
      if(!PHYSICS_PENETRATION(v->px, v->py, v->pz, box, &penx, &peny, &penz))
      {
        continue;
      }
      /* The exit distances along each axis. An axis
         only competes when the depths in the other
         two are real (no dust exits), and the floor
         rule below strikes the downward exit. */
      float up = box->maxy - v->py;
      float down = (v->py + PHYSICS_HEIGHT) - box->miny;
      float east = box->maxx - (v->px - PHYSICS_HALFEXTENT);
      float west = (v->px + PHYSICS_HALFEXTENT) - box->minx;
      float south = box->maxz - (v->pz - PHYSICS_HALFEXTENT);
      float north = (v->pz + PHYSICS_HALFEXTENT) - box->minz;
      if(penx <= PHYSICS_EPSILON || penz <= PHYSICS_EPSILON)
      {
        up = 1e30f;
        down = 1e30f;
      }
      if(penx <= PHYSICS_EPSILON || peny <= PHYSICS_EPSILON)
      {
        south = 1e30f;
        north = 1e30f;
      }
      if(peny <= PHYSICS_EPSILON || penz <= PHYSICS_EPSILON)
      {
        east = 1e30f;
        west = 1e30f;
      }
      if(v->py - down < floory)
      {
        down = 1e30f;   /* never an exit through the floor */
      }
      float best = up;
      int axis = 0;       /* 0 up, 1 down, 2 +x, 3 -x, 4 +z, 5 -z */
      if(down < best) { best = down; axis = 1; }
      if(east < best) { best = east; axis = 2; }
      if(west < best) { best = west; axis = 3; }
      if(south < best) { best = south; axis = 4; }
      if(north < best) { best = north; axis = 5; }
      if(best >= 1e29f)
      {
        continue;       /* only dust contact - nothing to leave */
      }
      switch(axis)
      {
        case 0:
          v->py = box->maxy;
          if(v->vy < 0.0f)
          {
            v->vy = 0.0f;
          }
          v->onground = TRUE;
          break;
        case 1:
          v->py = box->miny - PHYSICS_HEIGHT;
          if(v->vy > 0.0f)
          {
            v->vy = 0.0f;
          }
          break;
        case 2: v->px = box->maxx + PHYSICS_HALFEXTENT; break;
        case 3: v->px = box->minx - PHYSICS_HALFEXTENT; break;
        case 4: v->pz = box->maxz + PHYSICS_HALFEXTENT; break;
        default: v->pz = box->minz - PHYSICS_HALFEXTENT; break;
      }
      resolved = FALSE;
    }
    if(resolved)
    {
      break;
    }
  }
}

void PHYSICS_STEP(PHYSICS *v, const PHYSICSBOX *boxes, int count,
                  float floory, float wishx, float wishz,
                  BOOL jump, float dt)
{
  if(!v || dt <= 0.0f)
  {
    return;
  }
  if(count < 0)
  {
    count = 0;
  }
  if(!boxes)
  {
    count = 0;
  }

  /* Substep on the furthest this step could travel -
     wish, or the fall speed over the whole tick - so
     a thin wall always blocks, even at run speed on a
     slow tick. The cap keeps a pathological tick (a
     minute-long hitch) from spinning here. */
  float travel = fabsf(wishx);
  if(fabsf(wishz) > travel)
  {
    travel = fabsf(wishz);
  }
  float fall = fabsf(v->vy) * dt;
  if(fall > travel)
  {
    travel = fall;
  }
  int steps = (int)ceilf(travel / PHYSICS_MAXSTEPDIST);
  if(steps < 1)
  {
    steps = 1;
  }
  if(steps > 512)
  {
    steps = 512;
  }
  float subdt = dt / (float)steps;
  float subwishx = wishx / (float)steps;
  float subwishz = wishz / (float)steps;
  for(int i = 0; i < steps; i++)
  {
    PHYSICS_SUBSTEP(v, boxes, count, floory, subwishx, subwishz,
                    jump && i == 0, subdt);
  }
}
