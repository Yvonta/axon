#include "map.h"

#include <math.h>
#include <cjson/cJSON.h>

static BOOL MAP_GETVEC3(cJSON *item, float *x, float *y, float *z)
{
  if(!item || !cJSON_IsArray(item) || cJSON_GetArraySize(item) != 3)
  {
    return FALSE;
  }
  cJSON *cx = cJSON_GetArrayItem(item, 0);
  cJSON *cy = cJSON_GetArrayItem(item, 1);
  cJSON *cz = cJSON_GetArrayItem(item, 2);
  if(!cJSON_IsNumber(cx) || !cJSON_IsNumber(cy) || !cJSON_IsNumber(cz))
  {
    return FALSE;
  }
  if(!isfinite(cx->valuedouble) || !isfinite(cy->valuedouble) || !isfinite(cz->valuedouble))
  {
    return FALSE;
  }
  *x = (float)cx->valuedouble;
  *y = (float)cy->valuedouble;
  *z = (float)cz->valuedouble;
  return TRUE;
}

static float MAP_GETFLOAT(cJSON *object, const char *name, float fallback)
{
  cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
  if(item && cJSON_IsNumber(item) && isfinite(item->valuedouble))
  {
    return (float)item->valuedouble;
  }
  return fallback;
}

static void MAP_COPYKEY(char *dst, int dstsize, cJSON *object)
{
  cJSON *item = cJSON_GetObjectItemCaseSensitive(object, "key");
  if(item && cJSON_IsString(item))
  {
    snprintf(dst, dstsize, "%s", item->valuestring);
  }
}

/* Fill the shape fields shared by rooms and zones.
   base points at the room/zone struct's shape block; rooms and
   zones declare their fields in the same order. */
static BOOL MAP_PARSESHAPE(cJSON *object, int *shape, float *minx, float *miny, float *minz,
                           float *maxx, float *maxy, float *maxz,
                           float *centerx, float *centery, float *centerz, float *radius,
                           float *points, int *pointcount)
{
  cJSON *shapeitem = cJSON_GetObjectItemCaseSensitive(object, "shape");
  if(!shapeitem || !cJSON_IsString(shapeitem))
  {
    return FALSE;
  }

  *pointcount = 0;
  if(strcmp(shapeitem->valuestring, "box") == 0)
  {
    *shape = MAP_SHAPE_BOX;
    return MAP_GETVEC3(cJSON_GetObjectItemCaseSensitive(object, "min"), minx, miny, minz) &&
           MAP_GETVEC3(cJSON_GetObjectItemCaseSensitive(object, "max"), maxx, maxy, maxz);
  }
  if(strcmp(shapeitem->valuestring, "circle") == 0)
  {
    *shape = MAP_SHAPE_CIRCLE;
    *radius = MAP_GETFLOAT(object, "radius", 0);
    if(*radius <= 0)
    {
      return FALSE;
    }
    return MAP_GETVEC3(cJSON_GetObjectItemCaseSensitive(object, "center"), centerx, centery, centerz);
  }
  if(strcmp(shapeitem->valuestring, "polygon") == 0)
  {
    *shape = MAP_SHAPE_POLYGON;
    cJSON *pts = cJSON_GetObjectItemCaseSensitive(object, "points");
    if(!pts || !cJSON_IsArray(pts))
    {
      return FALSE;
    }
    int count = cJSON_GetArraySize(pts);
    if(count < 3 || count > MAP_MAXPOINTS)
    {
      return FALSE;
    }
    float minyfound = 0;
    float maxyfound = 3;
    cJSON *ymin = cJSON_GetObjectItemCaseSensitive(object, "ymin");
    cJSON *ymax = cJSON_GetObjectItemCaseSensitive(object, "ymax");
    if(ymin && cJSON_IsNumber(ymin)) minyfound = (float)ymin->valuedouble;
    if(ymax && cJSON_IsNumber(ymax)) maxyfound = (float)ymax->valuedouble;
    for(int i = 0; i < count; i++)
    {
      cJSON *point = cJSON_GetArrayItem(pts, i);
      if(!point || !cJSON_IsArray(point) || cJSON_GetArraySize(point) < 2)
      {
        return FALSE;
      }
      cJSON *px = cJSON_GetArrayItem(point, 0);
      cJSON *pz = cJSON_GetArrayItem(point, cJSON_GetArraySize(point) - 1);
      if(!cJSON_IsNumber(px) || !cJSON_IsNumber(pz) || !isfinite(px->valuedouble) || !isfinite(pz->valuedouble))
      {
        return FALSE;
      }
      points[i * 2] = (float)px->valuedouble;
      points[i * 2 + 1] = (float)pz->valuedouble;
    }
    *pointcount = count;
    *miny = minyfound;
    *maxy = maxyfound;
    return TRUE;
  }

  return FALSE;
}

static BOOL MAP_POINTINSHAPE(int shape, float minx, float miny, float minz, float maxx, float maxy, float maxz,
                             float centerx, float centery, float centerz, float radius,
                             const float *points, int pointcount, float x, float y, float z)
{
  (void)centery;
  if(shape == MAP_SHAPE_BOX)
  {
    return x >= minx && x <= maxx && y >= miny && y <= maxy && z >= minz && z <= maxz;
  }
  if(shape == MAP_SHAPE_CIRCLE)
  {
    if(y < miny || y > maxy)
    {
      /* Circle rooms carry their Y range in min/max when the
         JSON gives it; without one, accept any height. */
      if(!(miny == 0 && maxy == 0))
      {
        return FALSE;
      }
    }
    float dx = x - centerx;
    float dz = z - centerz;
    return (dx * dx + dz * dz) <= radius * radius;
  }
  if(shape == MAP_SHAPE_POLYGON)
  {
    if(y < miny || y > maxy)
    {
      return FALSE;
    }
    /* Even-odd ray casting on the XZ footprint. */
    BOOL inside = FALSE;
    for(int i = 0, j = pointcount - 1; i < pointcount; j = i++)
    {
      float xi = points[i * 2], zi = points[i * 2 + 1];
      float xj = points[j * 2], zj = points[j * 2 + 1];
      if(((zi > z) != (zj > z)) && (x < (xj - xi) * (z - zi) / (zj - zi) + xi))
      {
        inside = !inside;
      }
    }
    return inside;
  }
  return FALSE;
}

static void MAP_SHAPEAABB(int shape, float minx, float minz, float maxx, float maxz,
                          float centerx, float centerz, float radius,
                          const float *points, int pointcount,
                          float *outminx, float *outminz, float *outmaxx, float *outmaxz)
{
  if(shape == MAP_SHAPE_BOX)
  {
    *outminx = minx; *outminz = minz; *outmaxx = maxx; *outmaxz = maxz;
    return;
  }
  if(shape == MAP_SHAPE_CIRCLE)
  {
    *outminx = centerx - radius; *outminz = centerz - radius;
    *outmaxx = centerx + radius; *outmaxz = centerz + radius;
    return;
  }
  float lo_x = points[0], lo_z = points[1], hi_x = points[0], hi_z = points[1];
  for(int i = 1; i < pointcount; i++)
  {
    if(points[i * 2] < lo_x) lo_x = points[i * 2];
    if(points[i * 2] > hi_x) hi_x = points[i * 2];
    if(points[i * 2 + 1] < lo_z) lo_z = points[i * 2 + 1];
    if(points[i * 2 + 1] > hi_z) hi_z = points[i * 2 + 1];
  }
  *outminx = lo_x; *outminz = lo_z; *outmaxx = hi_x; *outmaxz = hi_z;
}

static float MAP_SHAPEAREA(int shape, float minx, float minz, float maxx, float maxz, float radius,
                           const float *points, int pointcount)
{
  if(shape == MAP_SHAPE_BOX)
  {
    return (maxx - minx) * (maxz - minz);
  }
  if(shape == MAP_SHAPE_CIRCLE)
  {
    return 3.14159265f * radius * radius;
  }
  float area = 0;
  for(int i = 0, j = pointcount - 1; i < pointcount; j = i++)
  {
    area += (points[j * 2] + points[i * 2]) * (points[j * 2 + 1] - points[i * 2 + 1]);
  }
  return fabsf(area) * 0.5f;
}

MAP *MAP_CREATE()
{
  MAP *v = malloc(sizeof(MAP));
  if(!v)
  {
    return NULL;
  }
  memset(v, 0, sizeof(MAP));
  return v;
}

void MAP_DESTROY(MAP *v)
{
  if(!v)
  {
    return;
  }
  free(v->rooms);
  free(v->walls);
  free(v->doors);
  free(v->zones);
  free(v->spawns);
  free(v->blocks);
  free(v->gridroomstart);
  free(v->gridroomitems);
  free(v->gridwallstart);
  free(v->gridwallitems);
  free(v);
}

int MAP_ROOMBYKEY(MAP *v, const char *key)
{
  if(!v || !key)
  {
    return -1;
  }
  for(int i = 0; i < v->roomcount; i++)
  {
    if(strcmp(v->rooms[i].key, key) == 0)
    {
      return i;
    }
  }
  return -1;
}

/* Build one grid axis: for every cell, the items whose AABB
   touches it. Two passes (count, fill) over flat arrays. */
static BOOL MAP_BUILDGRID(MAP *v, int itemcount, const float *aabbs, int **outstart, int **outitems, int *outcount)
{
  int cells = v->gridx * v->gridz;
  int *start = malloc(sizeof(int) * (cells + 1));
  if(!start)
  {
    return FALSE;
  }
  memset(start, 0, sizeof(int) * (cells + 1));

  float width = v->boundsmaxx - v->boundsminx;
  float depth = v->boundsmaxz - v->boundsminz;

  for(int i = 0; i < itemcount; i++)
  {
    float minx = aabbs[i * 4], minz = aabbs[i * 4 + 1], maxx = aabbs[i * 4 + 2], maxz = aabbs[i * 4 + 3];
    int cx0 = (int)((minx - v->boundsminx) / width * v->gridx);
    int cx1 = (int)((maxx - v->boundsminx) / width * v->gridx);
    int cz0 = (int)((minz - v->boundsminz) / depth * v->gridz);
    int cz1 = (int)((maxz - v->boundsminz) / depth * v->gridz);
    if(cx0 < 0) cx0 = 0;
    if(cz0 < 0) cz0 = 0;
    if(cx1 >= v->gridx) cx1 = v->gridx - 1;
    if(cz1 >= v->gridz) cz1 = v->gridz - 1;
    for(int cz = cz0; cz <= cz1; cz++)
    {
      for(int cx = cx0; cx <= cx1; cx++)
      {
        start[cz * v->gridx + cx + 1]++;
      }
    }
  }
  for(int i = 0; i < cells; i++)
  {
    start[i + 1] += start[i];
  }

  int total = start[cells];
  int *items = malloc(sizeof(int) * (total > 0 ? total : 1));
  int *cursor = malloc(sizeof(int) * cells);
  if(!items || !cursor)
  {
    free(start);
    free(items);
    free(cursor);
    return FALSE;
  }
  memcpy(cursor, start, sizeof(int) * cells);

  for(int i = 0; i < itemcount; i++)
  {
    float minx = aabbs[i * 4], minz = aabbs[i * 4 + 1], maxx = aabbs[i * 4 + 2], maxz = aabbs[i * 4 + 3];
    int cx0 = (int)((minx - v->boundsminx) / width * v->gridx);
    int cx1 = (int)((maxx - v->boundsminx) / width * v->gridx);
    int cz0 = (int)((minz - v->boundsminz) / depth * v->gridz);
    int cz1 = (int)((maxz - v->boundsminz) / depth * v->gridz);
    if(cx0 < 0) cx0 = 0;
    if(cz0 < 0) cz0 = 0;
    if(cx1 >= v->gridx) cx1 = v->gridx - 1;
    if(cz1 >= v->gridz) cz1 = v->gridz - 1;
    for(int cz = cz0; cz <= cz1; cz++)
    {
      for(int cx = cx0; cx <= cx1; cx++)
      {
        items[cursor[cz * v->gridx + cx]++] = i;
      }
    }
  }
  free(cursor);

  *outstart = start;
  *outitems = items;
  *outcount = total;
  return TRUE;
}

/* One flat JSON number array of a mesh (vertices,
   normals, uvs, indices): an array whose element count
   sits between mincount and maxcount and whose every
   element is a finite number. The same acceptance the
   Subworlds client's WORLDMAP_FLOATARRAY applies, so a
   mesh one side skips is a mesh the other side skips. */
static BOOL MAP_MESHARRAYOK(cJSON *item, int mincount, int maxcount)
{
  if(!item || !cJSON_IsArray(item))
  {
    return FALSE;
  }
  int count = cJSON_GetArraySize(item);
  if(count < mincount || count > maxcount)
  {
    return FALSE;
  }
  for(int i = 0; i < count; i++)
  {
    cJSON *part = cJSON_GetArrayItem(item, i);
    if(!part || !cJSON_IsNumber(part) || !isfinite(part->valuedouble))
    {
      return FALSE;
    }
  }
  return TRUE;
}

/* Compile one `objects` entry into its collision AABB.
   Mirrors the client's WORLDMAP_PARSEBLOCK acceptance:
   a non-empty string id, a known type (box, sphere,
   mesh), a finite position; a box needs a finite size
   (full extents around the centre), a sphere a size
   array whose first number is the radius, a mesh valid
   vertices/indices (and valid normals/uvs when present)
   under the same caps - its AABB is the bounding box of
   its own vertices around the position, never the
   optional `size`. Rotation is visual only in the
   client and is ignored here exactly as the client's
   own collider builder ignores it. Returns FALSE for a
   bad entry; the caller skips it and keeps the map. */
static BOOL MAP_PARSEOBJECT(cJSON *entry, MAPBLOCK *block)
{
  if(!entry || !cJSON_IsObject(entry))
  {
    return FALSE;
  }
  cJSON *id = cJSON_GetObjectItemCaseSensitive(entry, "id");
  cJSON *type = cJSON_GetObjectItemCaseSensitive(entry, "type");
  if(!id || !cJSON_IsString(id) || !id->valuestring || !id->valuestring[0])
  {
    return FALSE;
  }
  if(!type || !cJSON_IsString(type) || !type->valuestring)
  {
    return FALSE;
  }

  float px, py, pz;
  if(!MAP_GETVEC3(cJSON_GetObjectItemCaseSensitive(entry, "position"), &px, &py, &pz))
  {
    return FALSE;
  }
  snprintf(block->id, sizeof(block->id), "%s", id->valuestring);

  if(strcmp(type->valuestring, "box") == 0)
  {
    float sx, sy, sz;
    if(!MAP_GETVEC3(cJSON_GetObjectItemCaseSensitive(entry, "size"), &sx, &sy, &sz))
    {
      return FALSE;
    }
    block->minx = px - sx * 0.5f;
    block->miny = py - sy * 0.5f;
    block->minz = pz - sz * 0.5f;
    block->maxx = px + sx * 0.5f;
    block->maxy = py + sy * 0.5f;
    block->maxz = pz + sz * 0.5f;
    return TRUE;
  }

  if(strcmp(type->valuestring, "sphere") == 0)
  {
    cJSON *size = cJSON_GetObjectItemCaseSensitive(entry, "size");
    if(!size || !cJSON_IsArray(size) || cJSON_GetArraySize(size) < 1)
    {
      return FALSE;
    }
    cJSON *first = cJSON_GetArrayItem(size, 0);
    if(!first || !cJSON_IsNumber(first) || !isfinite(first->valuedouble))
    {
      return FALSE;
    }
    float radius = (float)first->valuedouble;
    block->minx = px - radius;
    block->miny = py - radius;
    block->minz = pz - radius;
    block->maxx = px + radius;
    block->maxy = py + radius;
    block->maxz = pz + radius;
    return TRUE;
  }

  if(strcmp(type->valuestring, "mesh") == 0)
  {
    cJSON *vertices = cJSON_GetObjectItemCaseSensitive(entry, "vertices");
    if(!MAP_MESHARRAYOK(vertices, 3, MAP_MESHMAXVERTICES * 3))
    {
      return FALSE;
    }
    int floatcount = cJSON_GetArraySize(vertices);
    if(floatcount % 3 != 0)
    {
      return FALSE;
    }
    int vertexcount = floatcount / 3;

    cJSON *indices = cJSON_GetObjectItemCaseSensitive(entry, "indices");
    if(!MAP_MESHARRAYOK(indices, 3, MAP_MESHMAXINDICES))
    {
      return FALSE;
    }
    int indexcount = cJSON_GetArraySize(indices);
    if(indexcount % 3 != 0)
    {
      return FALSE;
    }
    for(int i = 0; i < indexcount; i++)
    {
      double value = cJSON_GetArrayItem(indices, i)->valuedouble;
      if(value < 0.0 || value != (double)(long long)value || value >= (double)vertexcount)
      {
        return FALSE; /* an index must name an existing vertex, exactly */
      }
    }
    cJSON *normals = cJSON_GetObjectItemCaseSensitive(entry, "normals");
    if(normals && !MAP_MESHARRAYOK(normals, vertexcount * 3, vertexcount * 3))
    {
      return FALSE;
    }
    cJSON *uvs = cJSON_GetObjectItemCaseSensitive(entry, "uvs");
    if(uvs && !MAP_MESHARRAYOK(uvs, vertexcount * 2, vertexcount * 2))
    {
      return FALSE;
    }

    float minx = 0, miny = 0, minz = 0, maxx = 0, maxy = 0, maxz = 0;
    for(int i = 0; i < vertexcount; i++)
    {
      float vx = (float)cJSON_GetArrayItem(vertices, i * 3)->valuedouble;
      float vy = (float)cJSON_GetArrayItem(vertices, i * 3 + 1)->valuedouble;
      float vz = (float)cJSON_GetArrayItem(vertices, i * 3 + 2)->valuedouble;
      if(i == 0)
      {
        minx = maxx = vx;
        miny = maxy = vy;
        minz = maxz = vz;
      }
      else
      {
        if(vx < minx) minx = vx;
        if(vx > maxx) maxx = vx;
        if(vy < miny) miny = vy;
        if(vy > maxy) maxy = vy;
        if(vz < minz) minz = vz;
        if(vz > maxz) maxz = vz;
      }
    }
    block->minx = px + minx;
    block->miny = py + miny;
    block->minz = pz + minz;
    block->maxx = px + maxx;
    block->maxy = py + maxy;
    block->maxz = pz + maxz;
    return TRUE;
  }

  return FALSE; /* a future shape neither side can place yet */
}

BOOL MAP_LOADJSON(MAP *v, const char *json, long long worldid, long long version, const char *hash)
{
  if(!v || !json)
  {
    return FALSE;
  }

  cJSON *root = cJSON_Parse(json);
  if(!root)
  {
    E("map: geometry is not valid json (world %lld)", worldid);
    return FALSE;
  }

  BOOL ok = FALSE;
  MAPROOM *rooms = NULL;
  MAPWALL *walls = NULL;
  MAPDOOR *doors = NULL;
  MAPZONE *zones = NULL;
  MAPSPAWN *spawns = NULL;
  MAPBLOCK *blocks = NULL;
  int roomcount = 0, wallcount = 0, doorcount = 0, zonecount = 0, spawncount = 0, blockcount = 0;

  cJSON *format = cJSON_GetObjectItemCaseSensitive(root, "format");
  if(!format || !cJSON_IsNumber(format) || format->valueint != 1)
  {
    E("map: unknown geometry format (world %lld)", worldid);
    goto done;
  }

  cJSON *bounds = cJSON_GetObjectItemCaseSensitive(root, "bounds");
  if(!bounds)
  {
    E("map: geometry has no bounds (world %lld)", worldid);
    goto done;
  }
  if(!MAP_GETVEC3(cJSON_GetObjectItemCaseSensitive(bounds, "min"), &v->boundsminx, &v->boundsminy, &v->boundsminz) ||
     !MAP_GETVEC3(cJSON_GetObjectItemCaseSensitive(bounds, "max"), &v->boundsmaxx, &v->boundsmaxy, &v->boundsmaxz) ||
     v->boundsminx >= v->boundsmaxx || v->boundsminz >= v->boundsmaxz)
  {
    E("map: geometry bounds are invalid (world %lld)", worldid);
    goto done;
  }

  /* The world floor the physics stands participants on:
     the lowest `floors` y when the document names floors,
     else the bounds minimum y. Real maps carry one floor
     at the bounds minimum, which is also the y = 0 plane
     the Subworlds client's own physics assumes. */
  float groundy = v->boundsminy;
  cJSON *floorsjson = cJSON_GetObjectItemCaseSensitive(root, "floors");
  if(floorsjson && cJSON_IsArray(floorsjson))
  {
    cJSON *floorjson = NULL;
    cJSON_ArrayForEach(floorjson, floorsjson)
    {
      cJSON *yitem = cJSON_GetObjectItemCaseSensitive(floorjson, "y");
      if(yitem && cJSON_IsNumber(yitem) && isfinite(yitem->valuedouble)
         && (float)yitem->valuedouble < groundy)
      {
        groundy = (float)yitem->valuedouble;
      }
    }
  }

  cJSON *roomsjson = cJSON_GetObjectItemCaseSensitive(root, "rooms");
  if(roomsjson)
  {
    if(!cJSON_IsArray(roomsjson) || cJSON_GetArraySize(roomsjson) > MAP_MAXROOMS)
    {
      E("map: rooms invalid or too many (world %lld)", worldid);
      goto done;
    }
    roomcount = cJSON_GetArraySize(roomsjson);
    rooms = malloc(sizeof(MAPROOM) * (roomcount > 0 ? roomcount : 1));
    if(!rooms)
    {
      goto done;
    }
    memset(rooms, 0, sizeof(MAPROOM) * (roomcount > 0 ? roomcount : 1));
    cJSON *roomjson = NULL;
    int index = 0;
    cJSON_ArrayForEach(roomjson, roomsjson)
    {
      MAPROOM *room = &rooms[index++];
      MAP_COPYKEY(room->key, (int)sizeof(room->key), roomjson);
      cJSON *name = cJSON_GetObjectItemCaseSensitive(roomjson, "name");
      if(name && cJSON_IsString(name))
      {
        snprintf(room->name, sizeof(room->name), "%s", name->valuestring);
      }
      if(!MAP_PARSESHAPE(roomjson, &room->shape, &room->minx, &room->miny, &room->minz,
                         &room->maxx, &room->maxy, &room->maxz,
                         &room->centerx, &room->centery, &room->centerz, &room->radius,
                         room->points, &room->pointcount))
      {
        E("map: room %s has an invalid shape (world %lld)", room->key, worldid);
        goto done;
      }
      room->priority = (int)MAP_GETFLOAT(roomjson, "priority", 0);
      room->audio = MAP_AUDIO_HARD;
      cJSON *audio = cJSON_GetObjectItemCaseSensitive(roomjson, "audio");
      if(audio && cJSON_IsString(audio))
      {
        if(strcmp(audio->valuestring, "soft") == 0) room->audio = MAP_AUDIO_SOFT;
        if(strcmp(audio->valuestring, "none") == 0) room->audio = MAP_AUDIO_NONE;
      }
      room->area = MAP_SHAPEAREA(room->shape, room->minx, room->minz, room->maxx, room->maxz, room->radius, room->points, room->pointcount);
    }
  }

  cJSON *wallsjson = cJSON_GetObjectItemCaseSensitive(root, "walls");
  if(wallsjson)
  {
    if(!cJSON_IsArray(wallsjson) || cJSON_GetArraySize(wallsjson) > MAP_MAXWALLS)
    {
      E("map: walls invalid or too many (world %lld)", worldid);
      goto done;
    }
    wallcount = cJSON_GetArraySize(wallsjson);
    walls = malloc(sizeof(MAPWALL) * (wallcount > 0 ? wallcount : 1));
    if(!walls)
    {
      goto done;
    }
    memset(walls, 0, sizeof(MAPWALL) * (wallcount > 0 ? wallcount : 1));
    cJSON *walljson = NULL;
    int index = 0;
    cJSON_ArrayForEach(walljson, wallsjson)
    {
      MAPWALL *wall = &walls[index++];
      MAP_COPYKEY(wall->key, (int)sizeof(wall->key), walljson);
      wall->x1 = MAP_GETFLOAT(walljson, "x1", 0);
      wall->z1 = MAP_GETFLOAT(walljson, "z1", 0);
      wall->x2 = MAP_GETFLOAT(walljson, "x2", 0);
      wall->z2 = MAP_GETFLOAT(walljson, "z2", 0);
      wall->thickness = MAP_GETFLOAT(walljson, "thickness", 0.2f);
      wall->ymin = MAP_GETFLOAT(walljson, "ymin", v->boundsminy);
      wall->ymax = MAP_GETFLOAT(walljson, "ymax", v->boundsmaxy);
      cJSON *blocks = cJSON_GetObjectItemCaseSensitive(walljson, "blocksmovement");
      wall->blocksmovement = cJSON_IsFalse(blocks) ? FALSE : TRUE;
      blocks = cJSON_GetObjectItemCaseSensitive(walljson, "blocksaudio");
      wall->blocksaudio = cJSON_IsFalse(blocks) ? FALSE : TRUE;
    }
  }

  cJSON *doorsjson = cJSON_GetObjectItemCaseSensitive(root, "doors");
  if(doorsjson)
  {
    if(!cJSON_IsArray(doorsjson) || cJSON_GetArraySize(doorsjson) > MAP_MAXDOORS)
    {
      E("map: doors invalid or too many (world %lld)", worldid);
      goto done;
    }
    doorcount = cJSON_GetArraySize(doorsjson);
    doors = malloc(sizeof(MAPDOOR) * (doorcount > 0 ? doorcount : 1));
    if(!doors)
    {
      goto done;
    }
    memset(doors, 0, sizeof(MAPDOOR) * (doorcount > 0 ? doorcount : 1));
    /* Rooms must exist before door room keys can resolve. */
    v->rooms = rooms;
    v->roomcount = roomcount;
    cJSON *doorjson = NULL;
    int index = 0;
    cJSON_ArrayForEach(doorjson, doorsjson)
    {
      MAPDOOR *door = &doors[index++];
      MAP_COPYKEY(door->key, (int)sizeof(door->key), doorjson);
      door->rooma = -1;
      door->roomb = -1;
      cJSON *rooma = cJSON_GetObjectItemCaseSensitive(doorjson, "rooma");
      cJSON *roomb = cJSON_GetObjectItemCaseSensitive(doorjson, "roomb");
      if(rooma && cJSON_IsString(rooma)) door->rooma = MAP_ROOMBYKEY(v, rooma->valuestring);
      if(roomb && cJSON_IsString(roomb)) door->roomb = MAP_ROOMBYKEY(v, roomb->valuestring);
      door->x = MAP_GETFLOAT(doorjson, "x", 0);
      door->z = MAP_GETFLOAT(doorjson, "z", 0);
      door->width = MAP_GETFLOAT(doorjson, "width", 1);
      door->audioleak = MAP_GETFLOAT(doorjson, "audioleak", 0);
      cJSON *passable = cJSON_GetObjectItemCaseSensitive(doorjson, "passable");
      door->passable = cJSON_IsFalse(passable) ? FALSE : TRUE;
      cJSON *open = cJSON_GetObjectItemCaseSensitive(doorjson, "defaultopen");
      door->defaultopen = cJSON_IsTrue(open) ? TRUE : FALSE;
    }
    v->rooms = NULL;
    v->roomcount = 0;
  }

  cJSON *zonesjson = cJSON_GetObjectItemCaseSensitive(root, "zones");
  if(zonesjson)
  {
    if(!cJSON_IsArray(zonesjson) || cJSON_GetArraySize(zonesjson) > MAP_MAXZONES)
    {
      E("map: zones invalid or too many (world %lld)", worldid);
      goto done;
    }
    zonecount = cJSON_GetArraySize(zonesjson);
    zones = malloc(sizeof(MAPZONE) * (zonecount > 0 ? zonecount : 1));
    if(!zones)
    {
      goto done;
    }
    memset(zones, 0, sizeof(MAPZONE) * (zonecount > 0 ? zonecount : 1));
    cJSON *zonejson = NULL;
    int index = 0;
    cJSON_ArrayForEach(zonejson, zonesjson)
    {
      MAPZONE *zone = &zones[index++];
      MAP_COPYKEY(zone->key, (int)sizeof(zone->key), zonejson);
      if(!MAP_PARSESHAPE(zonejson, &zone->shape, &zone->minx, &zone->miny, &zone->minz,
                         &zone->maxx, &zone->maxy, &zone->maxz,
                         &zone->centerx, &zone->centery, &zone->centerz, &zone->radius,
                         zone->points, &zone->pointcount))
      {
        E("map: zone %s has an invalid shape (world %lld)", zone->key, worldid);
        goto done;
      }
      zone->hearingradius = MAP_GETFLOAT(zonejson, "hearingradiusm", 0);
    }
  }

  cJSON *spawnsjson = cJSON_GetObjectItemCaseSensitive(root, "spawns");
  if(spawnsjson)
  {
    if(!cJSON_IsArray(spawnsjson) || cJSON_GetArraySize(spawnsjson) > MAP_MAXSPAWNS)
    {
      E("map: spawns invalid or too many (world %lld)", worldid);
      goto done;
    }
    spawncount = cJSON_GetArraySize(spawnsjson);
    spawns = malloc(sizeof(MAPSPAWN) * (spawncount > 0 ? spawncount : 1));
    if(!spawns)
    {
      goto done;
    }
    memset(spawns, 0, sizeof(MAPSPAWN) * (spawncount > 0 ? spawncount : 1));
    cJSON *spawnjson = NULL;
    int index = 0;
    cJSON_ArrayForEach(spawnjson, spawnsjson)
    {
      MAPSPAWN *spawn = &spawns[index++];
      MAP_COPYKEY(spawn->key, (int)sizeof(spawn->key), spawnjson);
      spawn->x = MAP_GETFLOAT(spawnjson, "x", 0);
      spawn->y = MAP_GETFLOAT(spawnjson, "y", 0);
      spawn->z = MAP_GETFLOAT(spawnjson, "z", 0);
      spawn->heading = MAP_GETFLOAT(spawnjson, "heading", 0);
      snprintf(spawn->kind, sizeof(spawn->kind), "default");
      cJSON *kind = cJSON_GetObjectItemCaseSensitive(spawnjson, "kind");
      if(kind && cJSON_IsString(kind))
      {
        snprintf(spawn->kind, sizeof(spawn->kind), "%s", kind->valuestring);
      }
    }
  }

  /* The scene half: the document's `objects` array, the
     blocks the Subworlds client draws. Axon only needs
     their collision boxes. Unlike the geometry sections
     above, a bad entry never fails the load - the parse
     mirrors the client's skip-on-bad-entry rule, because
     the geometry half is authoritative here and must not
     die over a scene entry neither side can place. */
  cJSON *objectsjson = cJSON_GetObjectItemCaseSensitive(root, "objects");
  if(objectsjson)
  {
    if(!cJSON_IsArray(objectsjson))
    {
      E("map: objects is not an array, ignored (world %lld)", worldid);
    }
    else
    {
      int entries = cJSON_GetArraySize(objectsjson);
      if(entries > MAP_MAXBLOCKS)
      {
        E("map: %d objects over the %d cap, the rest is ignored (world %lld)",
          entries, MAP_MAXBLOCKS, worldid);
        entries = MAP_MAXBLOCKS;
      }
      blocks = malloc(sizeof(MAPBLOCK) * (entries > 0 ? entries : 1));
      if(!blocks)
      {
        goto done;
      }
      memset(blocks, 0, sizeof(MAPBLOCK) * (entries > 0 ? entries : 1));
      for(int i = 0; i < entries; i++)
      {
        cJSON *entry = cJSON_GetArrayItem(objectsjson, i);
        if(MAP_PARSEOBJECT(entry, &blocks[blockcount]))
        {
          blockcount++;
        }
        else
        {
          const char *idtext = "?";
          cJSON *iditem = entry ? cJSON_GetObjectItemCaseSensitive(entry, "id") : NULL;
          if(iditem && cJSON_IsString(iditem) && iditem->valuestring)
          {
            idtext = iditem->valuestring;
          }
          E("map: object '%s' skipped (unknown type or missing fields)", idtext);
        }
      }
    }
  }

  v->worldid = worldid;
  v->version = version;
  if(hash)
  {
    snprintf(v->hash, sizeof(v->hash), "%s", hash);
  }
  v->groundy = groundy;
  v->rooms = rooms;
  v->roomcount = roomcount;
  v->walls = walls;
  v->wallcount = wallcount;
  v->doors = doors;
  v->doorcount = doorcount;
  v->zones = zones;
  v->zonecount = zonecount;
  v->spawns = spawns;
  v->spawncount = spawncount;
  v->blocks = blocks;
  v->blockcount = blockcount;
  rooms = NULL;
  walls = NULL;
  doors = NULL;
  zones = NULL;
  spawns = NULL;
  blocks = NULL;

  /* Spatial grid over the XZ bounds (design 7.6: 2 m cells). */
  v->gridx = (int)((v->boundsmaxx - v->boundsminx) / MAP_CELLSIZE) + 1;
  v->gridz = (int)((v->boundsmaxz - v->boundsminz) / MAP_CELLSIZE) + 1;
  if(v->gridx < 1) v->gridx = 1;
  if(v->gridz < 1) v->gridz = 1;

  float *aabbs = malloc(sizeof(float) * 4 * (roomcount > 0 ? roomcount : 1));
  if(!aabbs)
  {
    goto done;
  }
  for(int i = 0; i < roomcount; i++)
  {
    MAPROOM *room = &v->rooms[i];
    MAP_SHAPEAABB(room->shape, room->minx, room->minz, room->maxx, room->maxz,
                  room->centerx, room->centerz, room->radius, room->points, room->pointcount,
                  &aabbs[i * 4], &aabbs[i * 4 + 1], &aabbs[i * 4 + 2], &aabbs[i * 4 + 3]);
  }
  if(!MAP_BUILDGRID(v, roomcount, aabbs, &v->gridroomstart, &v->gridroomitems, &v->gridroomcount))
  {
    free(aabbs);
    goto done;
  }
  free(aabbs);

  aabbs = malloc(sizeof(float) * 4 * (wallcount > 0 ? wallcount : 1));
  if(!aabbs)
  {
    goto done;
  }
  for(int i = 0; i < wallcount; i++)
  {
    MAPWALL *wall = &v->walls[i];
    float half = wall->thickness * 0.5f;
    aabbs[i * 4] = fminf(wall->x1, wall->x2) - half;
    aabbs[i * 4 + 1] = fminf(wall->z1, wall->z2) - half;
    aabbs[i * 4 + 2] = fmaxf(wall->x1, wall->x2) + half;
    aabbs[i * 4 + 3] = fmaxf(wall->z1, wall->z2) + half;
  }
  if(!MAP_BUILDGRID(v, wallcount, aabbs, &v->gridwallstart, &v->gridwallitems, &v->gridwallcount))
  {
    free(aabbs);
    goto done;
  }
  free(aabbs);

  ok = TRUE;

done:
  if(!ok)
  {
    free(rooms);
    free(walls);
    free(doors);
    free(zones);
    free(spawns);
    free(blocks);
    if(v->rooms && v->roomcount == 0)
    {
      v->rooms = NULL;
    }
  }
  cJSON_Delete(root);
  return ok;
}

static void MAP_CELLRANGE(MAP *v, float x, float z, int *cx, int *cz)
{
  float width = v->boundsmaxx - v->boundsminx;
  float depth = v->boundsmaxz - v->boundsminz;
  int cellx = (int)((x - v->boundsminx) / width * v->gridx);
  int cellz = (int)((z - v->boundsminz) / depth * v->gridz);
  if(cellx < 0) cellx = 0;
  if(cellz < 0) cellz = 0;
  if(cellx >= v->gridx) cellx = v->gridx - 1;
  if(cellz >= v->gridz) cellz = v->gridz - 1;
  *cx = cellx;
  *cz = cellz;
}

int MAP_ROOMAT(MAP *v, float x, float y, float z)
{
  if(!v || v->roomcount == 0)
  {
    return -1;
  }

  int cx, cz;
  MAP_CELLRANGE(v, x, z, &cx, &cz);
  int cell = cz * v->gridx + cx;

  int best = -1;
  for(int i = v->gridroomstart[cell]; i < v->gridroomstart[cell + 1]; i++)
  {
    MAPROOM *room = &v->rooms[v->gridroomitems[i]];
    if(!MAP_POINTINSHAPE(room->shape, room->minx, room->miny, room->minz, room->maxx, room->maxy, room->maxz,
                         room->centerx, room->centery, room->centerz, room->radius,
                         room->points, room->pointcount, x, y, z))
    {
      continue;
    }
    if(best < 0 ||
       room->priority > v->rooms[best].priority ||
       (room->priority == v->rooms[best].priority && room->area < v->rooms[best].area))
    {
      best = v->gridroomitems[i];
    }
  }
  return best;
}

int MAP_ZONEAT(MAP *v, float x, float y, float z)
{
  if(!v)
  {
    return -1;
  }
  for(int i = 0; i < v->zonecount; i++)
  {
    MAPZONE *zone = &v->zones[i];
    if(MAP_POINTINSHAPE(zone->shape, zone->minx, zone->miny, zone->minz, zone->maxx, zone->maxy, zone->maxz,
                        zone->centerx, zone->centery, zone->centerz, zone->radius,
                        zone->points, zone->pointcount, x, y, z))
    {
      return i;
    }
  }
  return -1;
}

static float MAP_SEGMENTDISTANCE(float px, float pz, float x1, float z1, float x2, float z2, float *outx, float *outz)
{
  float dx = x2 - x1;
  float dz = z2 - z1;
  float len2 = dx * dx + dz * dz;
  float t = 0;
  if(len2 > 0)
  {
    t = ((px - x1) * dx + (pz - z1) * dz) / len2;
    if(t < 0) t = 0;
    if(t > 1) t = 1;
  }
  float closestx = x1 + t * dx;
  float closestz = z1 + t * dz;
  if(outx) *outx = closestx;
  if(outz) *outz = closestz;
  float ddx = px - closestx;
  float ddz = pz - closestz;
  return sqrtf(ddx * ddx + ddz * ddz);
}

void MAP_COLLIDE(MAP *v, float fromx, float fromz, float tox, float toz, float radius, float *outx, float *outz)
{
  float x = tox;
  float z = toz;
  (void)fromx;
  (void)fromz;

  if(!v)
  {
    *outx = x;
    *outz = z;
    return;
  }

  /* Bounds clamp, keeping the participant radius inside. */
  if(x < v->boundsminx + radius) x = v->boundsminx + radius;
  if(x > v->boundsmaxx - radius) x = v->boundsmaxx - radius;
  if(z < v->boundsminz + radius) z = v->boundsminz + radius;
  if(z > v->boundsmaxz - radius) z = v->boundsmaxz - radius;

  /* Walls: push the circle out of every nearby wall segment.
     Pushing out along the shortest axis is what makes the
     participant slide along the wall instead of sticking. */
  int cx, cz;
  MAP_CELLRANGE(v, x, z, &cx, &cz);
  int cell = cz * v->gridx + cx;
  for(int i = v->gridwallstart[cell]; i < v->gridwallstart[cell + 1]; i++)
  {
    MAPWALL *wall = &v->walls[v->gridwallitems[i]];
    if(!wall->blocksmovement)
    {
      continue;
    }
    float need = radius + wall->thickness * 0.5f;
    float closestx, closestz;
    float distance = MAP_SEGMENTDISTANCE(x, z, wall->x1, wall->z1, wall->x2, wall->z2, &closestx, &closestz);
    if(distance < need)
    {
      if(distance > 0.0001f)
      {
        float push = (need - distance) / distance;
        x += (x - closestx) * push;
        z += (z - closestz) * push;
      }
      else
      {
        /* Exactly on the segment: push along its normal. */
        float dx = wall->x2 - wall->x1;
        float dz = wall->z2 - wall->z1;
        float len = sqrtf(dx * dx + dz * dz);
        if(len > 0)
        {
          x += (-dz / len) * need;
          z += (dx / len) * need;
        }
      }
    }
  }

  /* A door opening lets a participant through its wall: when
     the corrected position is inside a passable, open door's
     width on a wall line, the push-out is undone by re-testing
     the uncorrected point against that door gap. Simple v1:
     doors in this map sit in gaps between wall segments, so
     no extra work is needed here; the collision above only
     ever sees the segments that exist. */

  if(x < v->boundsminx + radius) x = v->boundsminx + radius;
  if(x > v->boundsmaxx - radius) x = v->boundsmaxx - radius;
  if(z < v->boundsminz + radius) z = v->boundsminz + radius;
  if(z > v->boundsmaxz - radius) z = v->boundsmaxz - radius;

  *outx = x;
  *outz = z;
}

BOOL MAP_SPAWN(MAP *v, const char *kind, float *x, float *y, float *z, float *heading)
{
  if(!v || v->spawncount == 0)
  {
    return FALSE;
  }

  MAPSPAWN *found = NULL;
  if(kind)
  {
    for(int i = 0; i < v->spawncount; i++)
    {
      if(strcmp(v->spawns[i].kind, kind) == 0)
      {
        found = &v->spawns[i];
        break;
      }
    }
  }
  if(!found)
  {
    for(int i = 0; i < v->spawncount; i++)
    {
      if(strcmp(v->spawns[i].kind, "default") == 0)
      {
        found = &v->spawns[i];
        break;
      }
    }
  }
  if(!found)
  {
    found = &v->spawns[0];
  }

  *x = found->x;
  *y = found->y;
  *z = found->z;
  *heading = found->heading;
  return TRUE;
}

BOOL MAP_AUDIOCONNECT(MAP *v, int rooma, int roomb)
{
  if(rooma == roomb)
  {
    return TRUE;
  }
  if(!v)
  {
    return FALSE;
  }

  /* Different rooms (or room vs outdoors): only an open door
     with audio leak between exactly these two spaces passes
     audio in v1 (design 7.3: doors binary in v1). */
  for(int i = 0; i < v->doorcount; i++)
  {
    MAPDOOR *door = &v->doors[i];
    if(!door->defaultopen || door->audioleak <= 0)
    {
      continue;
    }
    if((door->rooma == rooma && door->roomb == roomb) ||
       (door->rooma == roomb && door->roomb == rooma))
    {
      return TRUE;
    }
  }
  return FALSE;
}

/* ------------------------------------------------------------------ */
/* Canonical geometry hash (mirrors the Yvonta API's canonical  */
/* form byte for byte: sorted keys, %lld for integral numbers,  */
/* %.10g otherwise, minimal string escaping).                   */
/* ------------------------------------------------------------------ */

typedef struct
{
  uint32_t state[8];
  uint64_t bitlen;
  uint8_t data[64];
  uint32_t datalen;
} MAPSHA256;

static const uint32_t MAP_SHA256K[64] = {
   0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
   0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
   0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
   0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
   0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
   0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
   0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
   0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define MAP_ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void MAP_SHA256TRANSFORM(MAPSHA256 *ctx, const uint8_t data[])
{
  uint32_t a, b, c, d, e, f, g, h, t1, t2, m[64];
  for(int i = 0, j = 0; i < 16; i++, j += 4)
  {
    m[i] = ((uint32_t)data[j] << 24) | ((uint32_t)data[j + 1] << 16) | ((uint32_t)data[j + 2] << 8) | ((uint32_t)data[j + 3]);
  }
  for(int i = 16; i < 64; i++)
  {
    uint32_t s0 = MAP_ROTR(m[i - 15], 7) ^ MAP_ROTR(m[i - 15], 18) ^ (m[i - 15] >> 3);
    uint32_t s1 = MAP_ROTR(m[i - 2], 17) ^ MAP_ROTR(m[i - 2], 19) ^ (m[i - 2] >> 10);
    m[i] = m[i - 16] + s0 + m[i - 7] + s1;
  }
  a = ctx->state[0]; b = ctx->state[1]; c = ctx->state[2]; d = ctx->state[3];
  e = ctx->state[4]; f = ctx->state[5]; g = ctx->state[6]; h = ctx->state[7];
  for(int i = 0; i < 64; i++)
  {
    uint32_t s1 = MAP_ROTR(e, 6) ^ MAP_ROTR(e, 11) ^ MAP_ROTR(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    t1 = h + s1 + ch + MAP_SHA256K[i] + m[i];
    uint32_t s0 = MAP_ROTR(a, 2) ^ MAP_ROTR(a, 13) ^ MAP_ROTR(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    t2 = s0 + maj;
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
  ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void MAP_SHA256INIT(MAPSHA256 *ctx)
{
  ctx->datalen = 0;
  ctx->bitlen = 0;
  ctx->state[0] = 0x6a09e667; ctx->state[1] = 0xbb67ae85; ctx->state[2] = 0x3c6ef372; ctx->state[3] = 0xa54ff53a;
  ctx->state[4] = 0x510e527f; ctx->state[5] = 0x9b05688c; ctx->state[6] = 0x1f83d9ab; ctx->state[7] = 0x5be0cd19;
}

static void MAP_SHA256UPDATE(MAPSHA256 *ctx, const uint8_t data[], size_t len)
{
  for(size_t i = 0; i < len; i++)
  {
    ctx->data[ctx->datalen] = data[i];
    ctx->datalen++;
    if(ctx->datalen == 64)
    {
      MAP_SHA256TRANSFORM(ctx, ctx->data);
      ctx->bitlen += 512;
      ctx->datalen = 0;
    }
  }
}

static void MAP_SHA256FINAL(MAPSHA256 *ctx, uint8_t hash[])
{
  uint32_t i = ctx->datalen;
  if(ctx->datalen < 56)
  {
    ctx->data[i++] = 0x80;
    while(i < 56)
    {
      ctx->data[i++] = 0x00;
    }
  }
  else
  {
    ctx->data[i++] = 0x80;
    while(i < 64)
    {
      ctx->data[i++] = 0x00;
    }
    MAP_SHA256TRANSFORM(ctx, ctx->data);
    memset(ctx->data, 0, 56);
  }
  ctx->bitlen += ctx->datalen * 8;
  ctx->data[63] = (uint8_t)(ctx->bitlen);
  ctx->data[62] = (uint8_t)(ctx->bitlen >> 8);
  ctx->data[61] = (uint8_t)(ctx->bitlen >> 16);
  ctx->data[60] = (uint8_t)(ctx->bitlen >> 24);
  ctx->data[59] = (uint8_t)(ctx->bitlen >> 32);
  ctx->data[58] = (uint8_t)(ctx->bitlen >> 40);
  ctx->data[57] = (uint8_t)(ctx->bitlen >> 48);
  ctx->data[56] = (uint8_t)(ctx->bitlen >> 56);
  MAP_SHA256TRANSFORM(ctx, ctx->data);
  for(i = 0; i < 4; i++)
  {
    for(uint32_t j = 0; j < 8; j++)
    {
      hash[i + (j * 4)] = (uint8_t)((ctx->state[j] >> (24 - i * 8)) & 0x000000ff);
    }
  }
}

typedef struct
{
  char *text;
  size_t length;
  size_t capacity;
} MAPTEXTBUF;

static void MAP_BUFADD(MAPTEXTBUF *buf, const char *text)
{
  size_t add = strlen(text);
  if(buf->length + add + 1 > buf->capacity)
  {
    size_t capacity = buf->capacity ? buf->capacity : 256;
    while(buf->length + add + 1 > capacity) capacity *= 2;
    buf->text = (char *)realloc(buf->text, capacity);
    buf->capacity = capacity;
  }
  memcpy(buf->text + buf->length, text, add + 1);
  buf->length += add;
}

static void MAP_BUFADDESCAPED(MAPTEXTBUF *buf, const char *text)
{
  MAP_BUFADD(buf, "\"");
  for(const unsigned char *p = (const unsigned char *)text; *p; p++)
  {
    char tmp[8];
    switch(*p)
    {
      case '\"': MAP_BUFADD(buf, "\\\""); break;
      case '\\': MAP_BUFADD(buf, "\\\\"); break;
      case '\n': MAP_BUFADD(buf, "\\n"); break;
      case '\r': MAP_BUFADD(buf, "\\r"); break;
      case '\t': MAP_BUFADD(buf, "\\t"); break;
      default:
        if(*p < 0x20)
        {
          snprintf(tmp, sizeof(tmp), "\\u%04x", *p);
          MAP_BUFADD(buf, tmp);
        }
        else
        {
          tmp[0] = (char)*p;
          tmp[1] = '\0';
          MAP_BUFADD(buf, tmp);
        }
        break;
    }
  }
  MAP_BUFADD(buf, "\"");
}

static int MAP_KEYCOMPARE(const void *a, const void *b)
{
  return strcmp(*(const char **)a, *(const char **)b);
}

static void MAP_CANONICALWRITE(MAPTEXTBUF *buf, cJSON *item)
{
  if(!item)
  {
    MAP_BUFADD(buf, "null");
    return;
  }
  if(cJSON_IsNull(item))
  {
    MAP_BUFADD(buf, "null");
  }
  else if(cJSON_IsBool(item))
  {
    MAP_BUFADD(buf, cJSON_IsTrue(item) ? "true" : "false");
  }
  else if(cJSON_IsNumber(item))
  {
    char number[40];
    double value = item->valuedouble;
    if(value == (double)(long long)value && fabs(value) < 9.0e15)
    {
      snprintf(number, sizeof(number), "%lld", (long long)value);
    }
    else
    {
      snprintf(number, sizeof(number), "%.10g", value);
    }
    MAP_BUFADD(buf, number);
  }
  else if(cJSON_IsString(item))
  {
    MAP_BUFADDESCAPED(buf, item->valuestring ? item->valuestring : "");
  }
  else if(cJSON_IsArray(item))
  {
    MAP_BUFADD(buf, "[");
    int first = 1;
    cJSON *child = NULL;
    cJSON_ArrayForEach(child, item)
    {
      if(!first) MAP_BUFADD(buf, ",");
      first = 0;
      MAP_CANONICALWRITE(buf, child);
    }
    MAP_BUFADD(buf, "]");
  }
  else if(cJSON_IsObject(item))
  {
    int count = 0;
    cJSON *child = NULL;
    cJSON_ArrayForEach(child, item) count++;
    const char **keys = (const char **)malloc(sizeof(const char *) * (size_t)(count > 0 ? count : 1));
    int i = 0;
    cJSON_ArrayForEach(child, item) keys[i++] = child->string;
    qsort(keys, (size_t)count, sizeof(const char *), MAP_KEYCOMPARE);
    MAP_BUFADD(buf, "{");
    for(int k = 0; k < count; k++)
    {
      if(k > 0) MAP_BUFADD(buf, ",");
      MAP_BUFADDESCAPED(buf, keys[k]);
      MAP_BUFADD(buf, ":");
      MAP_CANONICALWRITE(buf, cJSON_GetObjectItemCaseSensitive(item, keys[k]));
    }
    MAP_BUFADD(buf, "}");
    free(keys);
  }
}

BOOL MAP_GEOMETRYHASH(const char *json, char *outhex, int outhexsize)
{
  if(!json || outhexsize < 65)
  {
    return FALSE;
  }

  cJSON *root = cJSON_Parse(json);
  if(!root)
  {
    return FALSE;
  }

  MAPTEXTBUF buf;
  memset(&buf, 0, sizeof(buf));
  MAP_CANONICALWRITE(&buf, root);
  cJSON_Delete(root);
  if(!buf.text)
  {
    return FALSE;
  }

  MAPSHA256 ctx;
  MAP_SHA256INIT(&ctx);
  MAP_SHA256UPDATE(&ctx, (const uint8_t *)buf.text, buf.length);
  uint8_t digest[32];
  MAP_SHA256FINAL(&ctx, digest);
  free(buf.text);

  static const char hexdigits[] = "0123456789abcdef";
  for(int i = 0; i < 32; i++)
  {
    outhex[i * 2] = hexdigits[digest[i] >> 4];
    outhex[i * 2 + 1] = hexdigits[digest[i] & 15];
  }
  outhex[64] = '\0';
  return TRUE;
}
