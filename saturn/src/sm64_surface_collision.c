// Saturn copy of src/engine/surface_collision.c (build_objs.sh builds this one instead).
// Change: find_wall_collisions_from_list() rejects walls by integer bounds first (the height
// range, and the extent along the axis its inside test projects onto) before any soft-float
// work: the castle's walls took an eighth of the master SH-2. wall_one() then decides its edge
// tests in integers wherever the sign is certain (edge_sign()), and the height test from the
// truncated height. The float tests decide the rest as before, so the result is the same.
#include <PR/ultratypes.h>

#include "sm64.h"
#include "game/debug.h"
#include "game/level_update.h"
#include "game/mario.h"
#include "game/object_list_processor.h"
#include "engine/surface_collision.h"
#include "engine/surface_load.h"

/**************************************************
 *                      WALLS                     *
 **************************************************/

/**
 * Iterate through the list of walls until all walls are checked and
 * have given their wall push.
 */
// Saturn: the sign the float edge test below gets for e = (ya - y) (wb - wa) - (wa - p) (yb - ya),
// from the truncated position (yi, pi): 1 if it is surely above 0, -1 surely below, 0 if it
// cannot tell. The position is less than a unit off along each, which moves e by less than
// |wb - wa| + |yb - ya|; with every term at most 2^14, the float rounding is under 96 more
// (16 for each operand's rounding times the other, 16 for each product, 32 for the difference).
static inline s32 edge_sign(s32 ya, s32 yb, s32 wa, s32 wb, s32 yi, s32 pi) {
    const s32 a = ya - yi, dw = wb - wa, b = wa - pi, dy = yb - ya;
    s32 e, m;

    if ((u32) (a + 0x4000) >= 0x8000u || (u32) (dw + 0x4000) >= 0x8000u || (u32) (b + 0x4000) >= 0x8000u
        || (u32) (dy + 0x4000) >= 0x8000u) {
        return 0;
    }
    e = a * dw - b * dy;
    m = (dw < 0 ? -dw : dw) + (dy < 0 ? -dy : dy) + 128;
    return e > m ? 1 : (e < -m ? -1 : 0);
}

// Saturn: one wall of find_wall_collisions_from_list() (its loop body as it was): 1 if it
// collides (and pushes the position out), 0 if not
// (depth: the slack of the test along the other axis, -1 for none)
static s32 wall_one(struct Surface *surf, struct WallCollisionData *data, f32 x, f32 y, f32 z, f32 radius,
                    s32 xi, s32 yi, s32 zi, s32 depth) {
    register f32 offset;
    register f32 px, pz;
    register f32 w1, w2, w3;
    register f32 y1, y2, y3;
    s32 sureEdges; // edge_sign() told all three edges pass


        // Saturn: out of the height range, or past the wall's extent along the axis of its
        // inside test (inside the triangle means within that range)
        if (yi < surf->lowerY - 1 || yi > surf->upperY + 1) {
            return 0;
        }
        {
            const s32 axis = (surf->flags & SURFACE_FLAG_X_PROJECTION) ? 2 : 0, p = axis == 2 ? zi : xi;
            const s32 a = surf->vertex1[axis], b = surf->vertex2[axis], c = surf->vertex3[axis];
            const s32 lo = a < b ? (a < c ? a : c) : (b < c ? b : c), hi = a > b ? (a > c ? a : c) : (b > c ? b : c);

            if (p < lo - 1 || p > hi + 1) {
                return 0;
            }
        }
        if (depth >= 0) {
            // Along the other horizontal axis: a hit lies inside the triangle seen along it,
            // and the plane's offset there is at most radius / |normal|, the normal's part on
            // that axis being at least 0.707 (walls closer to the other one are x-projected)
            const s32 axis = (surf->flags & SURFACE_FLAG_X_PROJECTION) ? 0 : 2, p = axis == 2 ? zi : xi;
            const s32 a = surf->vertex1[axis], b = surf->vertex2[axis], c = surf->vertex3[axis];
            const s32 lo = a < b ? (a < c ? a : c) : (b < c ? b : c), hi = a > b ? (a > c ? a : c) : (b > c ? b : c);

            if (p < lo - depth || p > hi + depth) {
                return 0;
            }
        }

        // Exclude a large number of walls immediately to optimize.
        // Saturn: surely inside when the truncated height is a unit inside (y is within a unit of it)
        if (yi <= surf->lowerY || yi >= surf->upperY) {
            if (y < surf->lowerY || y > surf->upperY) {
                return 0;
            }
        }

        // Saturn: the edge tests below in integers where they are sure of the sign, first: they
        // reject most walls that get this far without any float work. A float test only for an
        // edge they cannot tell; the outcome is the same, as the tests have no side effects.
        {
            union { f32 f; s32 i; } nrm;
            s32 s1, s2, s3, reject;

            if (surf->flags & SURFACE_FLAG_X_PROJECTION) {
                nrm.f = surf->normal.x;
                s1 = edge_sign(surf->vertex1[1], surf->vertex2[1], -surf->vertex1[2], -surf->vertex2[2], yi, -zi);
                s2 = edge_sign(surf->vertex2[1], surf->vertex3[1], -surf->vertex2[2], -surf->vertex3[2], yi, -zi);
                s3 = edge_sign(surf->vertex3[1], surf->vertex1[1], -surf->vertex3[2], -surf->vertex1[2], yi, -zi);
            } else {
                nrm.f = surf->normal.z;
                s1 = edge_sign(surf->vertex1[1], surf->vertex2[1], surf->vertex1[0], surf->vertex2[0], yi, xi);
                s2 = edge_sign(surf->vertex2[1], surf->vertex3[1], surf->vertex2[0], surf->vertex3[0], yi, xi);
                s3 = edge_sign(surf->vertex3[1], surf->vertex1[1], surf->vertex3[0], surf->vertex1[0], yi, xi);
            }
            // normal > 0.0f (the sign bit clear and not zero): edges reject above 0, else below
            reject = nrm.i > 0 ? 1 : -1;
            if (s1 == reject || s2 == reject || s3 == reject) {
                return 0;
            }
            sureEdges = s1 != 0 && s2 != 0 && s3 != 0;
        }

        offset = surf->normal.x * x + surf->normal.y * y + surf->normal.z * z + surf->originOffset;

        if (offset < -radius || offset > radius) {
            return 0;
        }

        px = x;
        pz = z;
        if (sureEdges) {
            goto edges_pass;
        }

        //! (Quantum Tunneling) Due to issues with the vertices walls choose and
        //  the fact they are floating point, certain floating point positions
        //  along the seam of two walls may collide with neither wall or both walls.
        if (surf->flags & SURFACE_FLAG_X_PROJECTION) {
            w1 = -surf->vertex1[2];            w2 = -surf->vertex2[2];            w3 = -surf->vertex3[2];
            y1 = surf->vertex1[1];            y2 = surf->vertex2[1];            y3 = surf->vertex3[1];

            if (surf->normal.x > 0.0f) {
                if ((y1 - y) * (w2 - w1) - (w1 - -pz) * (y2 - y1) > 0.0f) {
                    return 0;
                }
                if ((y2 - y) * (w3 - w2) - (w2 - -pz) * (y3 - y2) > 0.0f) {
                    return 0;
                }
                if ((y3 - y) * (w1 - w3) - (w3 - -pz) * (y1 - y3) > 0.0f) {
                    return 0;
                }
            } else {
                if ((y1 - y) * (w2 - w1) - (w1 - -pz) * (y2 - y1) < 0.0f) {
                    return 0;
                }
                if ((y2 - y) * (w3 - w2) - (w2 - -pz) * (y3 - y2) < 0.0f) {
                    return 0;
                }
                if ((y3 - y) * (w1 - w3) - (w3 - -pz) * (y1 - y3) < 0.0f) {
                    return 0;
                }
            }
        } else {
            w1 = surf->vertex1[0];            w2 = surf->vertex2[0];            w3 = surf->vertex3[0];
            y1 = surf->vertex1[1];            y2 = surf->vertex2[1];            y3 = surf->vertex3[1];

            if (surf->normal.z > 0.0f) {
                if ((y1 - y) * (w2 - w1) - (w1 - px) * (y2 - y1) > 0.0f) {
                    return 0;
                }
                if ((y2 - y) * (w3 - w2) - (w2 - px) * (y3 - y2) > 0.0f) {
                    return 0;
                }
                if ((y3 - y) * (w1 - w3) - (w3 - px) * (y1 - y3) > 0.0f) {
                    return 0;
                }
            } else {
                if ((y1 - y) * (w2 - w1) - (w1 - px) * (y2 - y1) < 0.0f) {
                    return 0;
                }
                if ((y2 - y) * (w3 - w2) - (w2 - px) * (y3 - y2) < 0.0f) {
                    return 0;
                }
                if ((y3 - y) * (w1 - w3) - (w3 - px) * (y1 - y3) < 0.0f) {
                    return 0;
                }
            }
        }

    edges_pass:
        // Determine if checking for the camera or not.
        if (gCheckingSurfaceCollisionsForCamera) {
            if (surf->flags & SURFACE_FLAG_NO_CAM_COLLISION) {
                return 0;
            }
        } else {
            // Ignore camera only surfaces.
            if (surf->type == SURFACE_CAMERA_BOUNDARY) {
                return 0;
            }

            // If an object can pass through a vanish cap wall, pass through.
            if (surf->type == SURFACE_VANISH_CAP_WALLS) {
                // If an object can pass through a vanish cap wall, pass through.
                if (gCurrentObject != NULL
                    && (gCurrentObject->activeFlags & ACTIVE_FLAG_MOVE_THROUGH_GRATE)) {
                    return 0;
                }

                // If Mario has a vanish cap, pass through the vanish cap wall.
                if (gCurrentObject != NULL && gCurrentObject == gMarioObject
                    && (gMarioState->flags & MARIO_VANISH_CAP)) {
                    return 0;
                }
            }
        }

        //! (Wall Overlaps) Because this doesn't update the x and z local variables,
        //  multiple walls can push mario more than is required.
        data->x += surf->normal.x * (radius - offset);
        data->z += surf->normal.z * (radius - offset);

        //! (Unreferenced Walls) Since this only returns the first four walls,
        //  this can lead to wall interaction being missed. Typically unreferenced walls
        //  come from only using one wall, however.
        if (data->numWalls < 4) {
            data->walls[data->numWalls++] = surf;
        }

        return 1;
}

static s32 find_wall_collisions_from_list(struct SurfaceNode *surfaceNode,
                                          struct WallCollisionData *data) {
    register f32 radius = data->radius;
    register f32 x = data->x;
    register f32 y = data->y + data->offsetY;
    register f32 z = data->z;
    s32 numCols = 0;
    // Saturn: the position in integers, for the bounds below (truncated: the bounds get a
    // unit of slack)
    const s32 xi = (s32) x, yi = (s32) y, zi = (s32) z;

    // Max collision radius = 200
    s32 depth;

    if (radius > 200.0f) {
        radius = 200.0f;
    }
    // radius / 0.707 at most, and a unit for the truncated position and one more for rounding
    depth = (s32) radius;
    depth += (depth >> 1) + 3;
    while (surfaceNode != NULL) {
        struct Surface *surf = surfaceNode->surface;

        surfaceNode = surfaceNode->next;
        numCols += wall_one(surf, data, x, y, z, radius, xi, yi, zi, depth);
    }
    return numCols;
}

/**
 * Formats the position and wall search for find_wall_collisions.
 */
s32 f32_find_wall_collision(f32 *xPtr, f32 *yPtr, f32 *zPtr, f32 offsetY, f32 radius) {
    struct WallCollisionData collision;
    s32 numCollisions = 0;

    collision.offsetY = offsetY;
    collision.radius = radius;

    collision.x = *xPtr;
    collision.y = *yPtr;
    collision.z = *zPtr;

    collision.numWalls = 0;

    numCollisions = find_wall_collisions(&collision);

    *xPtr = collision.x;
    *yPtr = collision.y;
    *zPtr = collision.z;

    return numCollisions;
}

/**
 * Find wall collisions and receive their push.
 */
static s32 find_static_wall_collisions(s32 cellZ, s32 cellX, struct WallCollisionData *data);
static struct Surface *find_static_floor(s32 cellZ, s32 cellX, s32 x, s32 y, s32 z, f32 *pheight);

s32 find_wall_collisions(struct WallCollisionData *colData) {
    struct SurfaceNode *node;
    s16 cellX, cellZ;
    s32 numCollisions = 0;
    TerrainData x = colData->x;
    TerrainData z = colData->z;

    colData->numWalls = 0;

    if (x <= -LEVEL_BOUNDARY_MAX || x >= LEVEL_BOUNDARY_MAX) {
        return numCollisions;
    }
    if (z <= -LEVEL_BOUNDARY_MAX || z >= LEVEL_BOUNDARY_MAX) {
        return numCollisions;
    }

    // World (level) consists of a 16x16 grid. Find where the collision is on
    // the grid (round toward -inf)
    cellX = ((x + LEVEL_BOUNDARY_MAX) / CELL_SIZE) & NUM_CELLS_INDEX;
    cellZ = ((z + LEVEL_BOUNDARY_MAX) / CELL_SIZE) & NUM_CELLS_INDEX;

    // Check for surfaces belonging to objects.
    node = gDynamicSurfacePartition[cellZ][cellX][SPATIAL_PARTITION_WALLS].next;
    numCollisions += find_wall_collisions_from_list(node, colData);

    // Check for surfaces that are a part of level geometry.
    numCollisions += find_static_wall_collisions(cellZ, cellX, colData);

    // Increment the debug tracker.
    gNumCalls.wall++;

    return numCollisions;
}

/**************************************************
 *                     CEILINGS                   *
 **************************************************/

/**
 * Iterate through the list of ceilings and find the first ceiling over a given point.
 */
static struct Surface *find_ceil_from_list(struct SurfaceNode *surfaceNode, s32 x, s32 y, s32 z, f32 *pheight) {
    register struct Surface *surf;
    register s32 x1, z1, x2, z2, x3, z3;
    struct Surface *ceil = NULL;

    ceil = NULL;

    // Stay in this loop until out of ceilings.
    while (surfaceNode != NULL) {
        surf = surfaceNode->surface;
        surfaceNode = surfaceNode->next;

        x1 = surf->vertex1[0];
        z1 = surf->vertex1[2];
        z2 = surf->vertex2[2];
        x2 = surf->vertex2[0];

        // Checking if point is in bounds of the triangle laterally.
        if ((z1 - z) * (x2 - x1) - (x1 - x) * (z2 - z1) > 0) {
            continue;
        }

        // Slight optimization by checking these later.
        x3 = surf->vertex3[0];
        z3 = surf->vertex3[2];
        if ((z2 - z) * (x3 - x2) - (x2 - x) * (z3 - z2) > 0) {
            continue;
        }
        if ((z3 - z) * (x1 - x3) - (x3 - x) * (z1 - z3) > 0) {
            continue;
        }

        // Determine if checking for the camera or not.
        if (gCheckingSurfaceCollisionsForCamera != 0) {
            if (surf->flags & SURFACE_FLAG_NO_CAM_COLLISION) {
                continue;
            }
        }
        // Ignore camera only surfaces.
        else if (surf->type == SURFACE_CAMERA_BOUNDARY) {
            continue;
        }

        {
            f32 nx = surf->normal.x;
            f32 ny = surf->normal.y;
            f32 nz = surf->normal.z;
            f32 oo = surf->originOffset;
            f32 height;

            // If a wall, ignore it. Likely a remnant, should never occur.
            if (ny == 0.0f) {
                continue;
            }

            // Find the ceil height at the specific point.
            height = -(x * nx + nz * z + oo) / ny;

            // Checks for ceiling interaction with a 78 unit buffer.
            //! (Exposed Ceilings) Because any point above a ceiling counts
            //  as interacting with a ceiling, ceilings far below can cause
            // "invisible walls" that are really just exposed ceilings.
            if (y - (height - -78.0f) > 0.0f) {
                continue;
            }

            *pheight = height;
            ceil = surf;
            break;
        }
    }

    //! (Surface Cucking) Since only the first ceil is returned and not the lowest,
    //  lower ceilings can be "cucked" by higher ceilings.
    return ceil;
}

/**
 * Find the lowest ceiling above a given position and return the height.
 */
f32 find_ceil(f32 posX, f32 posY, f32 posZ, struct Surface **pceil) {
    s16 cellZ, cellX;

    struct Surface *ceil, *dynamicCeil;
    struct SurfaceNode *surfaceList;

    f32 height = CELL_HEIGHT_LIMIT;
    f32 dynamicHeight = CELL_HEIGHT_LIMIT;

    //! (Parallel Universes) Because position is casted to an s16, reaching higher
    //  float locations can return ceilings despite them not existing there.
    //  (Dynamic ceilings will unload due to the range.)
    TerrainData x = (TerrainData) posX;
    TerrainData y = (TerrainData) posY;
    TerrainData z = (TerrainData) posZ;

    *pceil = NULL;

    if (x <= -LEVEL_BOUNDARY_MAX || x >= LEVEL_BOUNDARY_MAX) {
        return height;
    }
    if (z <= -LEVEL_BOUNDARY_MAX || z >= LEVEL_BOUNDARY_MAX) {
        return height;
    }

    // Each level is split into cells to limit load, find the appropriate cell.
    cellX = ((x + LEVEL_BOUNDARY_MAX) / CELL_SIZE) & NUM_CELLS_INDEX;
    cellZ = ((z + LEVEL_BOUNDARY_MAX) / CELL_SIZE) & NUM_CELLS_INDEX;

    // Check for surfaces belonging to objects.
    surfaceList = gDynamicSurfacePartition[cellZ][cellX][SPATIAL_PARTITION_CEILS].next;
    dynamicCeil = find_ceil_from_list(surfaceList, x, y, z, &dynamicHeight);

    // Check for surfaces that are a part of level geometry.
    surfaceList = gStaticSurfacePartition[cellZ][cellX][SPATIAL_PARTITION_CEILS].next;
    ceil = find_ceil_from_list(surfaceList, x, y, z, &height);

    if (dynamicHeight < height) {
        ceil = dynamicCeil;
        height = dynamicHeight;
    }

    *pceil = ceil;

    // Increment the debug tracker.
    gNumCalls.ceil++;

    return height;
}

/**************************************************
 *                     FLOORS                     *
 **************************************************/

/**
 * Find the height of the highest floor below an object.
 */
f32 unused_obj_find_floor_height(struct Object *obj) {
    struct Surface *floor;
    f32 floorHeight = find_floor(obj->oPosX, obj->oPosY, obj->oPosZ, &floor);
    return floorHeight;
}

/**
 * Basically a local variable that passes through floor geo info.
 */
struct FloorGeometry sFloorGeo;

UNUSED static u8 unused8038BE50[0x40];

/**
 * Return the floor height underneath (xPos, yPos, zPos) and populate `floorGeo`
 * with data about the floor's normal vector and origin offset. Also update
 * sFloorGeo.
 */
f32 find_floor_height_and_data(f32 xPos, f32 yPos, f32 zPos, struct FloorGeometry **floorGeo) {
    struct Surface *floor;
    f32 floorHeight = find_floor(xPos, yPos, zPos, &floor);

    *floorGeo = NULL;

    if (floor != NULL) {
        sFloorGeo.normalX = floor->normal.x;
        sFloorGeo.normalY = floor->normal.y;
        sFloorGeo.normalZ = floor->normal.z;
        sFloorGeo.originOffset = floor->originOffset;

        *floorGeo = &sFloorGeo;
    }
    return floorHeight;
}

/**
 * Iterate through the list of floors and find the first floor under a given point.
 */
// Saturn: one floor of find_floor_from_list() (its loop body as it was): 1 if it is the one,
// with its height in *pheight
static s32 floor_one(struct Surface *surf, s32 x, s32 y, s32 z, f32 *pheight) {
    register s32 x1, z1, x2, z2, x3, z3;
    f32 nx, ny, nz;
    f32 oo;
    f32 height;


        x1 = surf->vertex1[0];
        z1 = surf->vertex1[2];
        x2 = surf->vertex2[0];
        z2 = surf->vertex2[2];

        // Check that the point is within the triangle bounds.
        if ((z1 - z) * (x2 - x1) - (x1 - x) * (z2 - z1) < 0) {
            return 0;
        }

        // To slightly save on computation time, set this later.
        x3 = surf->vertex3[0];
        z3 = surf->vertex3[2];

        if ((z2 - z) * (x3 - x2) - (x2 - x) * (z3 - z2) < 0) {
            return 0;
        }
        if ((z3 - z) * (x1 - x3) - (x3 - x) * (z1 - z3) < 0) {
            return 0;
        }

        // Determine if we are checking for the camera or not.
        if (gCheckingSurfaceCollisionsForCamera != 0) {
            if (surf->flags & SURFACE_FLAG_NO_CAM_COLLISION) {
                return 0;
            }
        }
        // If we are not checking for the camera, ignore camera only floors.
        else if (surf->type == SURFACE_CAMERA_BOUNDARY) {
            return 0;
        }

        nx = surf->normal.x;
        ny = surf->normal.y;
        nz = surf->normal.z;
        oo = surf->originOffset;

        // If a wall, ignore it. Likely a remnant, should never occur.
        if (ny == 0.0f) {
            return 0;
        }

        // Find the height of the floor at a given location.
        height = -(x * nx + nz * z + oo) / ny;
        // Checks for floor interaction with a 78 unit buffer.
        if (y - (height + -78.0f) < 0.0f) {
            return 0;
        }

        *pheight = height;
        return 1;
}

static struct Surface *find_floor_from_list(struct SurfaceNode *surfaceNode, s32 x, s32 y, s32 z, f32 *pheight) {
    // Iterate through the list of floors until there are no more floors.
    while (surfaceNode != NULL) {
        struct Surface *surf = surfaceNode->surface;

        surfaceNode = surfaceNode->next;
        if (floor_one(surf, x, y, z, pheight)) {
            //! (Surface Cucking) Since only the first floor is returned and not the highest,
            //  higher floors can be "cucked" by lower floors.
            return surf;
        }
    }
    return NULL;
}

// ---- Saturn: compact copies of the level's surface lists ----
// The static lists are linked nodes and surfaces in LWRAM: every surface a query steps over is
// a couple of cache misses, and the castle has a hundred-odd walls and floors per cell (wall and
// floor searches took a third of the master SH-2 there). Here each static list gets, on first
// use, an array of records in list order: the integer bounds the tests above start with, and
// the surface. Only surfaces within those bounds are read. Rebuilt when the level's terrain is
// loaded again (load_area_terrain(), wrapped below), and for a list that changed since.
#include "sat_bridge.h"

struct SurfRec {
    s16 a0, a1, b0, b1; // walls: height range, extent along the inside test's axis; floors: x, z
    u16 xproj;          // walls: SURFACE_FLAG_X_PROJECTION (the axis is z)
    s16 n[3];           // walls: the normal, times 2^14
    s32 oo;             // walls: originOffset, rounded
    struct Surface *surf;
};

struct SurfCache {
    const struct SurfaceNode *head;
    u32 gen;
    u16 count;
    const struct SurfRec *recs; // NULL: did not fit, use the list
};
static struct SurfCache sSurfCache[2][NUM_CELLS][NUM_CELLS]; // walls, floors
static u32 sSurfGen = 1, sSurfCacheUsed, sSurfCacheGen;

static inline s32 min3(s32 a, s32 b, s32 c) {
    return a < b ? (a < c ? a : c) : (b < c ? b : c);
}

static inline s32 max3(s32 a, s32 b, s32 c) {
    return a > b ? (a > c ? a : c) : (b > c ? b : c);
}

// The records for a static list (kind 0: walls, 1: floors); NULL if they do not fit
static const struct SurfCache *surf_cache(s32 kind, s32 cellZ, s32 cellX, const struct SurfaceNode *head) {
    struct SurfCache *c = &sSurfCache[kind][cellZ][cellX];
    const struct SurfaceNode *n;
    struct SurfRec *r;
    u32 count = 0, bytes;

    if (c->gen == sSurfGen && c->head == head) {
        return c;
    }
    if (sSurfCacheGen != sSurfGen) {
        sSurfCacheGen = sSurfGen;
        sSurfCacheUsed = 0;
    }
    for (n = head; n != NULL; n = n->next) {
        count++;
    }
    bytes = count * sizeof(struct SurfRec);
    c->gen = sSurfGen;
    c->head = head;
    c->count = count;
    c->recs = NULL;
    if (count > 0xFFFF || sSurfCacheUsed + bytes > SAT_SURF_CACHE_SIZE) {
        return c;
    }
    r = (struct SurfRec *) (SAT_SURF_CACHE_BASE + sSurfCacheUsed);
    sSurfCacheUsed += (bytes + 15) & ~15u;
    c->recs = r;
    for (n = head; n != NULL; n = n->next, r++) {
        struct Surface *s = n->surface;

        r->surf = s;
        if (kind == 0) {
            const s32 axis = (s->flags & SURFACE_FLAG_X_PROJECTION) ? 2 : 0;

            r->xproj = axis == 2;
            r->n[0] = (s16) (s->normal.x * 16384.0f);
            r->n[1] = (s16) (s->normal.y * 16384.0f);
            r->n[2] = (s16) (s->normal.z * 16384.0f);
            r->oo = (s32) s->originOffset;
            r->a0 = s->lowerY;
            r->a1 = s->upperY;
            r->b0 = min3(s->vertex1[axis], s->vertex2[axis], s->vertex3[axis]);
            r->b1 = max3(s->vertex1[axis], s->vertex2[axis], s->vertex3[axis]);
        } else {
            r->a0 = min3(s->vertex1[0], s->vertex2[0], s->vertex3[0]);
            r->a1 = max3(s->vertex1[0], s->vertex2[0], s->vertex3[0]);
            r->b0 = min3(s->vertex1[2], s->vertex2[2], s->vertex3[2]);
            r->b1 = max3(s->vertex1[2], s->vertex2[2], s->vertex3[2]);
        }
    }
    return c;
}

// The static walls of a cell, as find_wall_collisions_from_list()
static s32 find_static_wall_collisions(s32 cellZ, s32 cellX, struct WallCollisionData *data) {
    const struct SurfaceNode *head = gStaticSurfacePartition[cellZ][cellX][SPATIAL_PARTITION_WALLS].next;
    const struct SurfCache *c = surf_cache(0, cellZ, cellX, head);
    register f32 radius = data->radius;
    const f32 x = data->x, y = data->y + data->offsetY, z = data->z;
    const s32 xi = (s32) x, yi = (s32) y, zi = (s32) z;
    const struct SurfRec *r;
    s32 numCols = 0, k;

    if (c->recs == NULL) {
        return find_wall_collisions_from_list((struct SurfaceNode *) head, data);
    }
    if (radius > 200.0f) {
        radius = 200.0f;
    }
    const s32 reach = (s32) radius + 6;
    for (k = c->count, r = c->recs; k > 0; k--, r++) {
        // The axis is the one the wall's own test picks (z for x-projected walls)
        const s32 p = r->xproj ? zi : xi;

        if (yi < r->a0 - 1 || yi > r->a1 + 1 || p < r->b0 - 1 || p > r->b1 + 1) {
            continue;
        }
        // The distance to its plane in integers, a few units off at most (truncated position,
        // 14-bit normal, rounded offset): clearly beyond the radius, the float test says no too
        {
            const s32 off = ((r->n[0] * xi + r->n[1] * yi + r->n[2] * zi) >> 14) + r->oo;

            if (off > reach || off < -reach) {
                continue;
            }
        }
        numCols += wall_one(r->surf, data, x, y, z, radius, xi, yi, zi, -1);
    }
    return numCols;
}

// The static floors of a cell, as find_floor_from_list()
static struct Surface *find_static_floor(s32 cellZ, s32 cellX, s32 x, s32 y, s32 z, f32 *pheight) {
    const struct SurfaceNode *head = gStaticSurfacePartition[cellZ][cellX][SPATIAL_PARTITION_FLOORS].next;
    const struct SurfCache *c = surf_cache(1, cellZ, cellX, head);
    const struct SurfRec *r;
    s32 k;

    if (c->recs == NULL) {
        return find_floor_from_list((struct SurfaceNode *) head, x, y, z, pheight);
    }
    for (k = c->count, r = c->recs; k > 0; k--, r++) {
        // Inside the triangle (edges included) means inside its bounding box
        if (x < r->a0 || x > r->a1 || z < r->b0 || z > r->b1) {
            continue;
        }
        if (floor_one(r->surf, x, y, z, pheight)) {
            return r->surf;
        }
    }
    return NULL;
}

// A new level or area: every list is rebuilt from scratch
void __real_load_area_terrain(s16 index, TerrainData *data, RoomData *surfaceRooms, s16 *macroObjects);
extern s16 gCurrLevelNum;
void sat_sfx_level(int level); // sat_audio.c

void __wrap_load_area_terrain(s16 index, TerrainData *data, RoomData *surfaceRooms, s16 *macroObjects) {
    sSurfGen++;
    __real_load_area_terrain(index, data, surfaceRooms, macroObjects);
    sSurfGen++;
    // A level's area comes in, the screen black: its sound effects with it (only a new level's
    // pack reads the CD)
    sat_sfx_level(gCurrLevelNum);
}

/**
 * Find the height of the highest floor below a point.
 */
f32 find_floor_height(f32 x, f32 y, f32 z) {
    struct Surface *floor;

    f32 floorHeight = find_floor(x, y, z, &floor);

    return floorHeight;
}

/**
 * Find the highest dynamic floor under a given position. Perhaps originally static
 * and dynamic floors were checked separately.
 */
f32 unused_find_dynamic_floor(f32 xPos, f32 yPos, f32 zPos, struct Surface **pfloor) {
    struct SurfaceNode *surfaceList;
    struct Surface *floor;
    f32 floorHeight = FLOOR_LOWER_LIMIT;

    // Would normally cause PUs, but dynamic floors unload at that range.
    TerrainData x = (TerrainData) xPos;
    TerrainData y = (TerrainData) yPos;
    TerrainData z = (TerrainData) zPos;

    // Each level is split into cells to limit load, find the appropriate cell.
    s16 cellX = ((x + LEVEL_BOUNDARY_MAX) / CELL_SIZE) & NUM_CELLS_INDEX;
    s16 cellZ = ((z + LEVEL_BOUNDARY_MAX) / CELL_SIZE) & NUM_CELLS_INDEX;

    surfaceList = gDynamicSurfacePartition[cellZ][cellX][SPATIAL_PARTITION_FLOORS].next;
    floor = find_floor_from_list(surfaceList, x, y, z, &floorHeight);

    *pfloor = floor;

    return floorHeight;
}

/**
 * Find the highest floor under a given position and return the height.
 */
f32 find_floor(f32 xPos, f32 yPos, f32 zPos, struct Surface **pfloor) {
    s16 cellZ, cellX;

    struct Surface *floor, *dynamicFloor;
    struct SurfaceNode *surfaceList;

    f32 height = FLOOR_LOWER_LIMIT;
    f32 dynamicHeight = FLOOR_LOWER_LIMIT;

    //! (Parallel Universes) Because position is casted to an s16, reaching higher
    //  float locations can return floors despite them not existing there.
    //  (Dynamic floors will unload due to the range.)
    TerrainData x = (TerrainData) xPos;
    TerrainData y = (TerrainData) yPos;
    TerrainData z = (TerrainData) zPos;

    *pfloor = NULL;

    if (x <= -LEVEL_BOUNDARY_MAX || x >= LEVEL_BOUNDARY_MAX) {
        return height;
    }
    if (z <= -LEVEL_BOUNDARY_MAX || z >= LEVEL_BOUNDARY_MAX) {
        return height;
    }

    // Each level is split into cells to limit load, find the appropriate cell.
    cellX = ((x + LEVEL_BOUNDARY_MAX) / CELL_SIZE) & NUM_CELLS_INDEX;
    cellZ = ((z + LEVEL_BOUNDARY_MAX) / CELL_SIZE) & NUM_CELLS_INDEX;

    // Check for surfaces belonging to objects.
    surfaceList = gDynamicSurfacePartition[cellZ][cellX][SPATIAL_PARTITION_FLOORS].next;
    dynamicFloor = find_floor_from_list(surfaceList, x, y, z, &dynamicHeight);

    // Check for surfaces that are a part of level geometry.
    surfaceList = gStaticSurfacePartition[cellZ][cellX][SPATIAL_PARTITION_FLOORS].next;
    floor = find_static_floor(cellZ, cellX, x, y, z, &height);

    // To prevent the Merry-Go-Round room from loading when Mario passes above the hole that leads
    // there, SURFACE_INTANGIBLE is used. This prevent the wrong room from loading, but can also allow
    // Mario to pass through.
    if (!gFindFloorIncludeSurfaceIntangible) {
        //! (BBH Crash) Most NULL checking is done by checking the height of the floor returned
        //  instead of checking directly for a NULL floor. If this check returns a NULL floor
        //  (happens when there is no floor under the SURFACE_INTANGIBLE floor) but returns the height
        //  of the SURFACE_INTANGIBLE floor instead of the typical -11000 returned for a NULL floor.
        if (floor != NULL && floor->type == SURFACE_INTANGIBLE) {
            floor = find_floor_from_list(surfaceList, x, (s32)(height - 200.0f), z, &height);
        }
    } else {
        // To prevent accidentally leaving the floor tangible, stop checking for it.
        gFindFloorIncludeSurfaceIntangible = FALSE;
    }

    // If a floor was missed, increment the debug counter.
    if (floor == NULL) {
        gNumFindFloorMisses++;
    }

    if (dynamicHeight > height) {
        floor = dynamicFloor;
        height = dynamicHeight;
    }

    *pfloor = floor;

    // Increment the debug tracker.
    gNumCalls.floor++;

    return height;
}

/**************************************************
 *               ENVIRONMENTAL BOXES              *
 **************************************************/

/**
 * Finds the height of water at a given location.
 */
f32 find_water_level(f32 x, f32 z) {
    s32 i;
    s32 numRegions;
    TerrainData val;
    f32 loX, hiX, loZ, hiZ;
    f32 waterLevel = FLOOR_LOWER_LIMIT;
    TerrainData *p = gEnvironmentRegions;

    if (p != NULL) {
        numRegions = *p++;

        for (i = 0; i < numRegions; i++) {
            val = *p++;
            loX = *p++;
            loZ = *p++;
            hiX = *p++;
            hiZ = *p++;

            // If the location is within a water box and it is a water box.
            // Water is less than 50 val only, while above is gas and such.
            if (loX < x && x < hiX && loZ < z && z < hiZ && val < 50) {
                // Set the water height. Since this breaks, only return the first height.
                waterLevel = *p;
                break;
            }
            p++;
        }
    }

    return waterLevel;
}

/**
 * Finds the height of the poison gas (used only in HMC) at a given location.
 */
f32 find_poison_gas_level(f32 x, f32 z) {
    s32 i;
    s32 numRegions;
    UNUSED u8 filler[4];
    TerrainData val;
    f32 loX, hiX, loZ, hiZ;
    f32 gasLevel = FLOOR_LOWER_LIMIT;
    TerrainData *p = gEnvironmentRegions;

    if (p != NULL) {
        numRegions = *p++;

        for (i = 0; i < numRegions; i++) {
            val = *p;

            if (val >= 50) {
                loX = p[1];
                loZ = p[2];
                hiX = p[3];
                hiZ = p[4];

                // If the location is within a gas's box and it is a gas box.
                // Gas has a value of 50, 60, etc.
                if (loX < x && x < hiX && loZ < z && z < hiZ && val % 10 == 0) {
                    // Set the gas height. Since this breaks, only return the first height.
                    gasLevel = p[5];
                    break;
                }
            }

            p += 6;
        }
    }

    return gasLevel;
}

/**************************************************
 *                      DEBUG                     *
 **************************************************/

/**
 * Finds the length of a surface list for debug purposes.
 */
static s32 surface_list_length(struct SurfaceNode *list) {
    s32 count = 0;

    while (list != NULL) {
        list = list->next;
        count++;
    }

    return count;
}

/**
 * Print the area,number of walls, how many times they were called,
 * and some allocation information.
 */
void debug_surface_list_info(f32 xPos, f32 zPos) {
    struct SurfaceNode *list;
    s32 numFloors = 0;
    s32 numWalls = 0;
    s32 numCeils = 0;

    s32 cellX = (xPos + LEVEL_BOUNDARY_MAX) / CELL_SIZE;
    s32 cellZ = (zPos + LEVEL_BOUNDARY_MAX) / CELL_SIZE;

    list = gStaticSurfacePartition[cellZ & NUM_CELLS_INDEX][cellX & NUM_CELLS_INDEX][SPATIAL_PARTITION_FLOORS].next;
    numFloors += surface_list_length(list);

    list = gDynamicSurfacePartition[cellZ & NUM_CELLS_INDEX][cellX & NUM_CELLS_INDEX][SPATIAL_PARTITION_FLOORS].next;
    numFloors += surface_list_length(list);

    list = gStaticSurfacePartition[cellZ & NUM_CELLS_INDEX][cellX & NUM_CELLS_INDEX][SPATIAL_PARTITION_WALLS].next;
    numWalls += surface_list_length(list);

    list = gDynamicSurfacePartition[cellZ & NUM_CELLS_INDEX][cellX & NUM_CELLS_INDEX][SPATIAL_PARTITION_WALLS].next;
    numWalls += surface_list_length(list);

    list = gStaticSurfacePartition[cellZ & NUM_CELLS_INDEX][cellX & NUM_CELLS_INDEX][SPATIAL_PARTITION_CEILS].next;
    numCeils += surface_list_length(list);

    list = gDynamicSurfacePartition[cellZ & NUM_CELLS_INDEX][cellX & NUM_CELLS_INDEX][SPATIAL_PARTITION_CEILS].next;
    numCeils += surface_list_length(list);

    print_debug_top_down_mapinfo("area   %x", cellZ * NUM_CELLS + cellX);

    // Names represent ground, walls, and roofs as found in SMS.
    print_debug_top_down_mapinfo("dg %d", numFloors);
    print_debug_top_down_mapinfo("dw %d", numWalls);
    print_debug_top_down_mapinfo("dr %d", numCeils);

    set_text_array_x_y(80, -3);

    print_debug_top_down_mapinfo("%d", gNumCalls.floor);
    print_debug_top_down_mapinfo("%d", gNumCalls.wall);
    print_debug_top_down_mapinfo("%d", gNumCalls.ceil);

    set_text_array_x_y(-80, 0);

    // listal- List Allocated?, statbg- Static Background?, movebg- Moving Background?
    print_debug_top_down_mapinfo("listal %d", gSurfaceNodesAllocated);
    print_debug_top_down_mapinfo("statbg %d", gNumStaticSurfaces);
    print_debug_top_down_mapinfo("movebg %d", gSurfacesAllocated - gNumStaticSurfaces);

    gNumCalls.floor = 0;
    gNumCalls.ceil = 0;
    gNumCalls.wall = 0;
}

/**
 * An unused function that finds and interacts with any type of surface.
 * Perhaps an original implementation of surfaces before they were more specialized.
 */
s32 unused_resolve_floor_or_ceil_collisions(s32 checkCeil, f32 *px, f32 *py, f32 *pz, f32 radius,
                                            struct Surface **psurface, f32 *surfaceHeight) {
    f32 nx, ny, nz, oo;
    f32 x = *px;
    f32 y = *py;
    f32 z = *pz;
    f32 offset, distance;

    *psurface = NULL;

    if (checkCeil) {
        *surfaceHeight = find_ceil(x, y, z, psurface);
    } else {
        *surfaceHeight = find_floor(x, y, z, psurface);
    }

    if (*psurface == NULL) {
        return -1;
    }

    nx = (*psurface)->normal.x;
    ny = (*psurface)->normal.y;
    nz = (*psurface)->normal.z;
    oo = (*psurface)->originOffset;

    offset = nx * x + ny * y + nz * z + oo;
    distance = offset >= 0 ? offset : -offset;

    // Interesting surface interaction that should be surf type independent.
    if (distance < radius) {
        *px += nx * (radius - offset);
        *py += ny * (radius - offset);
        *pz += nz * (radius - offset);

        return 1;
    }

    return 0;
}

// ---- Saturn: load_object_collision_model() for objects far from Mario ----
// An object that does not keep its distance to Mario (signs, posts: thirteen of them in
// Bob-omb Battlefield) had load_object_collision_model() work it out every frame, in soft-float
// (some thirty calls), only to compare it with its collision and drawing distances. Here the
// distance comes from the positions in integers: when it is clearly beyond the collision
// distance and clearly on one side of the drawing distance, the original's decisions are known
// (no surfaces, the drawing flag as it would set it). Anything closer goes the original way.
#include "object_fields.h"
#include "engine/graph_node.h"

void __real_load_object_collision_model(void);

#include "sat_fbits.h"

// 1 if d >= t for sure, -1 if d < t for sure, 0 if too close to tell (d: the distance whose
// square is d2; truncated positions put it within 4 units of the float one, whose own rounding
// is far less)
#define DIST_SLACK 8
static inline s32 dist_side(s64 d2, s32 t) {
    const s64 hi = (s64) (t + DIST_SLACK) * (t + DIST_SLACK), lo = (s64) (t - DIST_SLACK) * (t - DIST_SLACK);

    if (d2 >= hi) {
        return 1;
    }
    if (t > DIST_SLACK && d2 < lo) {
        return -1;
    }
    return 0;
}

void sat_load_object_collision_model(void) {
    struct Object *const o = gCurrentObject;
    const struct Object *const m = gMarioObject;
    const s32 cbits = fbits(o->oCollisionDistance);
    s32 dbits = fbits(o->oDrawingDistance), p[6], i, ct, dt, drawSide;
    s64 d2 = 0;

    // Only objects without a distance of their own (the original computes it then: 19000.0f
    // is the value it starts with), and distances >= 0 that are whole numbers' worth of range
    if (fbits(o->oDistanceToMario) != 0x46947000 || m == NULL || cbits < 0 || dbits < 0) {
        __real_load_object_collision_model();
        return;
    }
    for (i = 0; i < 3; i++) {
        if (!ftrunc(o->rawData.asF32[O_POS_INDEX + i], &p[i]) || !ftrunc(m->rawData.asF32[O_POS_INDEX + i], &p[3 + i])) {
            __real_load_object_collision_model();
            return;
        }
        d2 += (s64) (p[i] - p[3 + i]) * (p[i] - p[3 + i]);
    }
    // As the original: a collision distance beyond 4000 is the drawing distance too
    if (cbits > 0x457A0000) { // 4000.0f
        o->oDrawingDistance = o->oCollisionDistance;
        dbits = cbits;
    }
    if (!ftrunc(o->oCollisionDistance, &ct) || !ftrunc(o->oDrawingDistance, &dt) || ct > 0xFFFF || dt > 0xFFFF) {
        __real_load_object_collision_model();
        return;
    }
    (void) dbits;
    drawSide = dist_side(d2, dt);
    if (dist_side(d2, ct) <= 0 || drawSide == 0) {
        __real_load_object_collision_model(); // near: the original, exactly
        return;
    }
    // Beyond the collision distance: no surfaces. The drawing flag as the original sets it.
    if (drawSide < 0) {
        o->header.gfx.node.flags |= GRAPH_RENDER_ACTIVE;
    } else {
        o->header.gfx.node.flags &= ~GRAPH_RENDER_ACTIVE;
    }
}
