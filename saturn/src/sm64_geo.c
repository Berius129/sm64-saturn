// Saturn copy of src/game/rendering_graph_node.c (which build_objs.sh leaves out), with
// frame-rate changes marked "Saturn:":
// - geo_process_object() decides whether an object is in view from its position alone, before
//   building its matrix (the in-view test only reads the matrix's translation, which is that
//   position seen from the camera): objects out of view no longer cost a rotation, a matrix
//   product and a scale.
// - mtxf_scale_vec3f() is skipped for a scale of 1.
// - Only Mario's shadow is drawn.
#include <PR/ultratypes.h>

#include "game/area.h"
#include "engine/math_util.h"
#include "game/game_init.h"
#include "gfx_dimensions.h"
#include "game/main.h"
#include "game/memory.h"
#include "game/print.h"
#include "game/rendering_graph_node.h"
#include "game/shadow.h"
#include "sat_fbits.h"
#include "sm64.h"

/**
 * This file contains the code that processes the scene graph for rendering.
 * The scene graph is responsible for drawing everything except the HUD / text boxes.
 * First the root of the scene graph is processed when geo_process_root
 * is called from level_script.c. The rest of the tree is traversed recursively
 * using the function geo_process_node_and_siblings, which switches over all
 * geo node types and calls a specialized function accordingly.
 * The types are defined in engine/graph_node.h
 *
 * The scene graph typically looks like:
 * - Root (viewport)
 *  - Master list
 *   - Ortho projection
 *    - Background (skybox)
 *  - Master list
 *   - Perspective
 *    - Camera
 *     - <area-specific display lists>
 *     - Object parent
 *      - <group with 240 object nodes>
 *  - Master list
 *   - Script node (Cannon overlay)
 *
 */

s16 gMatStackIndex;
Mat4 gMatStack[32];
Mtx *gMatStackFixed[32];

/**
 * Animation nodes have state in global variables, so this struct captures
 * the animation state so a 'context switch' can be made when rendering the
 * held object.
 */
struct GeoAnimState {
    /*0x00*/ u8 type;
    /*0x01*/ u8 enabled;
    /*0x02*/ s16 frame;
    /*0x04*/ f32 translationMultiplier;
    /*0x08*/ u16 *attribute;
    /*0x0C*/ s16 *data;
};

// For some reason, this is a GeoAnimState struct, but the current state consists
// of separate global variables. It won't match EU otherwise.
struct GeoAnimState gGeoTempState;

u8 gCurrAnimType;
u8 gCurrAnimEnabled;
s16 gCurrAnimFrame;
f32 gCurrAnimTranslationMultiplier;
u16 *gCurrAnimAttribute;
s16 *gCurrAnimData;

struct AllocOnlyPool *gDisplayListHeap;

struct RenderModeContainer {
    u32 modes[8];
};

/* Rendermode settings for cycle 1 for all 8 layers. */
struct RenderModeContainer renderModeTable_1Cycle[2] = { { {
    G_RM_OPA_SURF,
    G_RM_AA_OPA_SURF,
    G_RM_AA_OPA_SURF,
    G_RM_AA_OPA_SURF,
    G_RM_AA_TEX_EDGE,
    G_RM_AA_XLU_SURF,
    G_RM_AA_XLU_SURF,
    G_RM_AA_XLU_SURF,
    } },
    { {
    /* z-buffered */
    G_RM_ZB_OPA_SURF,
    G_RM_AA_ZB_OPA_SURF,
    G_RM_AA_ZB_OPA_DECAL,
    G_RM_AA_ZB_OPA_INTER,
    G_RM_AA_ZB_TEX_EDGE,
    G_RM_AA_ZB_XLU_SURF,
    G_RM_AA_ZB_XLU_DECAL,
    G_RM_AA_ZB_XLU_INTER,
    } } };

/* Rendermode settings for cycle 2 for all 8 layers. */
struct RenderModeContainer renderModeTable_2Cycle[2] = { { {
    G_RM_OPA_SURF2,
    G_RM_AA_OPA_SURF2,
    G_RM_AA_OPA_SURF2,
    G_RM_AA_OPA_SURF2,
    G_RM_AA_TEX_EDGE2,
    G_RM_AA_XLU_SURF2,
    G_RM_AA_XLU_SURF2,
    G_RM_AA_XLU_SURF2,
    } },
    { {
    /* z-buffered */
    G_RM_ZB_OPA_SURF2,
    G_RM_AA_ZB_OPA_SURF2,
    G_RM_AA_ZB_OPA_DECAL2,
    G_RM_AA_ZB_OPA_INTER2,
    G_RM_AA_ZB_TEX_EDGE2,
    G_RM_AA_ZB_XLU_SURF2,
    G_RM_AA_ZB_XLU_DECAL2,
    G_RM_AA_ZB_XLU_INTER2,
    } } };

struct GraphNodeRoot *gCurGraphNodeRoot = NULL;
struct GraphNodeMasterList *gCurGraphNodeMasterList = NULL;
struct GraphNodePerspective *gCurGraphNodeCamFrustum = NULL;
struct GraphNodeCamera *gCurGraphNodeCamera = NULL;
struct GraphNodeObject *gCurGraphNodeObject = NULL;
struct GraphNodeHeldObject *gCurGraphNodeHeldObject = NULL;
u16 gAreaUpdateCounter = 0;

#ifdef F3DEX_GBI_2
LookAt lookAt;
#endif

/**
 * Process a master list node.
 */
static void geo_process_master_list_sub(struct GraphNodeMasterList *node) {
    struct DisplayListNode *currList;
    s32 i;
    s32 enableZBuffer = (node->node.flags & GRAPH_RENDER_Z_BUFFER) != 0;
    struct RenderModeContainer *modeList = &renderModeTable_1Cycle[enableZBuffer];
    struct RenderModeContainer *mode2List = &renderModeTable_2Cycle[enableZBuffer];

    // @bug This is where the LookAt values should be calculated but aren't.
    // As a result, environment mapping is broken on Fast3DEX2 without the
    // changes below.
#ifdef F3DEX_GBI_2
    Mtx lMtx;
    guLookAtReflect(&lMtx, &lookAt, 0, 0, 0, /* eye */ 0, 0, 1, /* at */ 1, 0, 0 /* up */);
#endif

    if (enableZBuffer != 0) {
        gDPPipeSync(gDisplayListHead++);
        gSPSetGeometryMode(gDisplayListHead++, G_ZBUFFER);
    }

    for (i = 0; i < GFX_NUM_MASTER_LISTS; i++) {
        if ((currList = node->listHeads[i]) != NULL) {
            gDPSetRenderMode(gDisplayListHead++, modeList->modes[i], mode2List->modes[i]);
            while (currList != NULL) {
                gSPMatrix(gDisplayListHead++, VIRTUAL_TO_PHYSICAL(currList->transform),
                          G_MTX_MODELVIEW | G_MTX_LOAD | G_MTX_NOPUSH);
                gSPDisplayList(gDisplayListHead++, currList->displayList);
                currList = currList->next;
            }
        }
    }
    if (enableZBuffer != 0) {
        gDPPipeSync(gDisplayListHead++);
        gSPClearGeometryMode(gDisplayListHead++, G_ZBUFFER);
    }
}

/**
 * Appends the display list to one of the master lists based on the layer
 * parameter. Look at the RenderModeContainer struct to see the corresponding
 * render modes of layers.
 */
static void geo_append_display_list(void *displayList, s16 layer) {

#ifdef F3DEX_GBI_2
    gSPLookAt(gDisplayListHead++, &lookAt);
#endif
    if (gCurGraphNodeMasterList != 0) {
        struct DisplayListNode *listNode =
            alloc_only_pool_alloc(gDisplayListHeap, sizeof(struct DisplayListNode));

        listNode->transform = gMatStackFixed[gMatStackIndex];
        listNode->displayList = displayList;
        listNode->next = 0;
        if (gCurGraphNodeMasterList->listHeads[layer] == 0) {
            gCurGraphNodeMasterList->listHeads[layer] = listNode;
        } else {
            gCurGraphNodeMasterList->listTails[layer]->next = listNode;
        }
        gCurGraphNodeMasterList->listTails[layer] = listNode;
    }
}

/**
 * Process the master list node.
 */
static void geo_process_master_list(struct GraphNodeMasterList *node) {
    s32 i;
    UNUSED u8 filler[4];

    if (gCurGraphNodeMasterList == NULL && node->node.children != NULL) {
        gCurGraphNodeMasterList = node;
        for (i = 0; i < GFX_NUM_MASTER_LISTS; i++) {
            node->listHeads[i] = NULL;
        }
        geo_process_node_and_siblings(node->node.children);
        geo_process_master_list_sub(node);
        gCurGraphNodeMasterList = NULL;
    }
}

/**
 * Process an orthographic projection node.
 */
static void geo_process_ortho_projection(struct GraphNodeOrthoProjection *node) {
    if (node->node.children != NULL) {
        Mtx *mtx = alloc_display_list(sizeof(*mtx));
        f32 left = (gCurGraphNodeRoot->x - gCurGraphNodeRoot->width) / 2.0f * node->scale;
        f32 right = (gCurGraphNodeRoot->x + gCurGraphNodeRoot->width) / 2.0f * node->scale;
        f32 top = (gCurGraphNodeRoot->y - gCurGraphNodeRoot->height) / 2.0f * node->scale;
        f32 bottom = (gCurGraphNodeRoot->y + gCurGraphNodeRoot->height) / 2.0f * node->scale;

        guOrtho(mtx, left, right, bottom, top, -2.0f, 2.0f, 1.0f);
        gSPPerspNormalize(gDisplayListHead++, 0xFFFF);
        gSPMatrix(gDisplayListHead++, VIRTUAL_TO_PHYSICAL(mtx), G_MTX_PROJECTION | G_MTX_LOAD | G_MTX_NOPUSH);

        geo_process_node_and_siblings(node->node.children);
    }
}

/**
 * Process a perspective projection node.
 */
static void geo_process_perspective(struct GraphNodePerspective *node) {
    if (node->fnNode.func != NULL) {
        node->fnNode.func(GEO_CONTEXT_RENDER, &node->fnNode.node, gMatStack[gMatStackIndex]);
    }
    if (node->fnNode.node.children != NULL) {
        u16 perspNorm;
        Mtx *mtx = alloc_display_list(sizeof(*mtx));

#ifdef VERSION_EU
        f32 aspect = ((f32) gCurGraphNodeRoot->width / (f32) gCurGraphNodeRoot->height) * 1.1f;
#else
        f32 aspect = (f32) gCurGraphNodeRoot->width / (f32) gCurGraphNodeRoot->height;
#endif

        guPerspective(mtx, &perspNorm, node->fov, aspect, node->near, node->far, 1.0f);
        gSPPerspNormalize(gDisplayListHead++, perspNorm);

        gSPMatrix(gDisplayListHead++, VIRTUAL_TO_PHYSICAL(mtx), G_MTX_PROJECTION | G_MTX_LOAD | G_MTX_NOPUSH);

        gCurGraphNodeCamFrustum = node;
        geo_process_node_and_siblings(node->fnNode.node.children);
        gCurGraphNodeCamFrustum = NULL;
    }
}

/**
 * Process a level of detail node. From the current transformation matrix,
 * the perpendicular distance to the camera is extracted and the children
 * of this node are only processed if that distance is within the render
 * range of this node.
 */
static void geo_process_level_of_detail(struct GraphNodeLevelOfDetail *node) {
#ifdef GBI_FLOATS
    Mtx *mtx = gMatStackFixed[gMatStackIndex];
    s16 distanceFromCam = (s32) -mtx->m[3][2]; // z-component of the translation column
#else
    // The fixed point Mtx type is defined as 16 longs, but it's actually 16
    // shorts for the integer parts followed by 16 shorts for the fraction parts
    Mtx *mtx = gMatStackFixed[gMatStackIndex];
    s16 distanceFromCam = -GET_HIGH_S16_OF_32(mtx->m[1][3]); // z-component of the translation column
#endif

    if (node->minDistance <= distanceFromCam && distanceFromCam < node->maxDistance) {
        if (node->node.children != 0) {
            geo_process_node_and_siblings(node->node.children);
        }
    }
}

/**
 * Process a switch case node. The node's selection function is called
 * if it is 0, and among the node's children, only the selected child is
 * processed next.
 */
static void geo_process_switch(struct GraphNodeSwitchCase *node) {
    struct GraphNode *selectedChild = node->fnNode.node.children;
    s32 i;

    if (node->fnNode.func != NULL) {
        node->fnNode.func(GEO_CONTEXT_RENDER, &node->fnNode.node, gMatStack[gMatStackIndex]);
    }
    for (i = 0; selectedChild != NULL && node->selectedCase > i; i++) {
        selectedChild = selectedChild->next;
    }
    if (selectedChild != NULL) {
        geo_process_node_and_siblings(selectedChild);
    }
}

/**
 * Process a camera node.
 */
static void geo_process_camera(struct GraphNodeCamera *node) {
    Mat4 cameraTransform;
    Mtx *rollMtx = alloc_display_list(sizeof(*rollMtx));
    Mtx *mtx = alloc_display_list(sizeof(*mtx));

    if (node->fnNode.func != NULL) {
        node->fnNode.func(GEO_CONTEXT_RENDER, &node->fnNode.node, gMatStack[gMatStackIndex]);
    }
    mtxf_rotate_xy(rollMtx, node->rollScreen);

    gSPMatrix(gDisplayListHead++, VIRTUAL_TO_PHYSICAL(rollMtx), G_MTX_PROJECTION | G_MTX_MUL | G_MTX_NOPUSH);

    mtxf_lookat(cameraTransform, node->pos, node->focus, node->roll);
    mtxf_mul(gMatStack[gMatStackIndex + 1], cameraTransform, gMatStack[gMatStackIndex]);
    gMatStackIndex++;
    mtxf_to_mtx(mtx, gMatStack[gMatStackIndex]);
    gMatStackFixed[gMatStackIndex] = mtx;
    if (node->fnNode.node.children != 0) {
        gCurGraphNodeCamera = node;
        node->matrixPtr = &gMatStack[gMatStackIndex];
        geo_process_node_and_siblings(node->fnNode.node.children);
        gCurGraphNodeCamera = NULL;
    }
    gMatStackIndex--;
}

/**
 * Process a translation / rotation node. A transformation matrix based
 * on the node's translation and rotation is created and pushed on both
 * the float and fixed point matrix stacks.
 * For the rest it acts as a normal display list node.
 */
static void geo_process_translation_rotation(struct GraphNodeTranslationRotation *node) {
    Mat4 mtxf;
    Vec3f translation;
    Mtx *mtx = alloc_display_list(sizeof(*mtx));

    vec3s_to_vec3f(translation, node->translation);
    mtxf_rotate_zxy_and_translate(mtxf, translation, node->rotation);
    mtxf_mul(gMatStack[gMatStackIndex + 1], mtxf, gMatStack[gMatStackIndex]);
    gMatStackIndex++;
    mtxf_to_mtx(mtx, gMatStack[gMatStackIndex]);
    gMatStackFixed[gMatStackIndex] = mtx;
    if (node->displayList != NULL) {
        geo_append_display_list(node->displayList, node->node.flags >> 8);
    }
    if (node->node.children != NULL) {
        geo_process_node_and_siblings(node->node.children);
    }
    gMatStackIndex--;
}

/**
 * Process a translation node. A transformation matrix based on the node's
 * translation is created and pushed on both the float and fixed point matrix stacks.
 * For the rest it acts as a normal display list node.
 */
static void geo_process_translation(struct GraphNodeTranslation *node) {
    Mat4 mtxf;
    Vec3f translation;
    Mtx *mtx = alloc_display_list(sizeof(*mtx));

    vec3s_to_vec3f(translation, node->translation);
    mtxf_rotate_zxy_and_translate(mtxf, translation, gVec3sZero);
    mtxf_mul(gMatStack[gMatStackIndex + 1], mtxf, gMatStack[gMatStackIndex]);
    gMatStackIndex++;
    mtxf_to_mtx(mtx, gMatStack[gMatStackIndex]);
    gMatStackFixed[gMatStackIndex] = mtx;
    if (node->displayList != NULL) {
        geo_append_display_list(node->displayList, node->node.flags >> 8);
    }
    if (node->node.children != NULL) {
        geo_process_node_and_siblings(node->node.children);
    }
    gMatStackIndex--;
}

/**
 * Process a rotation node. A transformation matrix based on the node's
 * rotation is created and pushed on both the float and fixed point matrix stacks.
 * For the rest it acts as a normal display list node.
 */
static void geo_process_rotation(struct GraphNodeRotation *node) {
    Mat4 mtxf;
    Mtx *mtx = alloc_display_list(sizeof(*mtx));

    mtxf_rotate_zxy_and_translate(mtxf, gVec3fZero, node->rotation);
    mtxf_mul(gMatStack[gMatStackIndex + 1], mtxf, gMatStack[gMatStackIndex]);
    gMatStackIndex++;
    mtxf_to_mtx(mtx, gMatStack[gMatStackIndex]);
    gMatStackFixed[gMatStackIndex] = mtx;
    if (node->displayList != NULL) {
        geo_append_display_list(node->displayList, node->node.flags >> 8);
    }
    if (node->node.children != NULL) {
        geo_process_node_and_siblings(node->node.children);
    }
    gMatStackIndex--;
}

/**
 * Process a scaling node. A transformation matrix based on the node's
 * scale is created and pushed on both the float and fixed point matrix stacks.
 * For the rest it acts as a normal display list node.
 */
static void geo_process_scale(struct GraphNodeScale *node) {
    UNUSED Mat4 transform;
    Vec3f scaleVec;
    Mtx *mtx = alloc_display_list(sizeof(*mtx));

    vec3f_set(scaleVec, node->scale, node->scale, node->scale);
    mtxf_scale_vec3f(gMatStack[gMatStackIndex + 1], gMatStack[gMatStackIndex], scaleVec);
    gMatStackIndex++;
    mtxf_to_mtx(mtx, gMatStack[gMatStackIndex]);
    gMatStackFixed[gMatStackIndex] = mtx;
    if (node->displayList != NULL) {
        geo_append_display_list(node->displayList, node->node.flags >> 8);
    }
    if (node->node.children != NULL) {
        geo_process_node_and_siblings(node->node.children);
    }
    gMatStackIndex--;
}

/**
 * Process a billboard node. A transformation matrix is created that makes its
 * children face the camera, and it is pushed on the floating point and fixed
 * point matrix stacks.
 * For the rest it acts as a normal display list node.
 */
static void geo_process_billboard(struct GraphNodeBillboard *node) {
    Vec3f translation;
    Mtx *mtx = alloc_display_list(sizeof(*mtx));

    gMatStackIndex++;
    vec3s_to_vec3f(translation, node->translation);
    mtxf_billboard(gMatStack[gMatStackIndex], gMatStack[gMatStackIndex - 1], translation,
                   gCurGraphNodeCamera->roll);
    if (gCurGraphNodeHeldObject != NULL) {
        mtxf_scale_vec3f(gMatStack[gMatStackIndex], gMatStack[gMatStackIndex],
                         gCurGraphNodeHeldObject->objNode->header.gfx.scale);
    } else if (gCurGraphNodeObject != NULL) {
        mtxf_scale_vec3f(gMatStack[gMatStackIndex], gMatStack[gMatStackIndex],
                         gCurGraphNodeObject->scale);
    }

    mtxf_to_mtx(mtx, gMatStack[gMatStackIndex]);
    gMatStackFixed[gMatStackIndex] = mtx;

    if (node->displayList != NULL) {
        geo_append_display_list(node->displayList, node->node.flags >> 8);
    }

    if (node->node.children != NULL) {
        geo_process_node_and_siblings(node->node.children);
    }

    gMatStackIndex--;
}

/**
 * Process a display list node. It draws a display list without first pushing
 * a transformation on the stack, so all transformations are inherited from the
 * parent node. It processes its children if it has them.
 */
static void geo_process_display_list(struct GraphNodeDisplayList *node) {
    if (node->displayList != NULL) {
        geo_append_display_list(node->displayList, node->node.flags >> 8);
    }
    if (node->node.children != NULL) {
        geo_process_node_and_siblings(node->node.children);
    }
}

/**
 * Process a generated list. Instead of storing a pointer to a display list,
 * the list is generated on the fly by a function.
 */
static void geo_process_generated_list(struct GraphNodeGenerated *node) {
    if (node->fnNode.func != NULL) {
        Gfx *list = node->fnNode.func(GEO_CONTEXT_RENDER, &node->fnNode.node,
                                     (struct AllocOnlyPool *) gMatStack[gMatStackIndex]);

        if (list != NULL) {
            geo_append_display_list((void *) VIRTUAL_TO_PHYSICAL(list), node->fnNode.node.flags >> 8);
        }
    }
    if (node->fnNode.node.children != NULL) {
        geo_process_node_and_siblings(node->fnNode.node.children);
    }
}

/**
 * Process a background node. Tries to retrieve a background display list from
 * the function of the node. If that function is null or returns null, a black
 * rectangle is drawn instead.
 */
static void geo_process_background(struct GraphNodeBackground *node) {
    Gfx *list = NULL;

    if (node->fnNode.func != NULL) {
        list = node->fnNode.func(GEO_CONTEXT_RENDER, &node->fnNode.node,
                                 (struct AllocOnlyPool *) gMatStack[gMatStackIndex]);
    }
    if (list != NULL) {
        geo_append_display_list((void *) VIRTUAL_TO_PHYSICAL(list), node->fnNode.node.flags >> 8);
    } else if (gCurGraphNodeMasterList != NULL) {
#ifndef F3DEX_GBI_2E
        Gfx *gfxStart = alloc_display_list(sizeof(Gfx) * 7);
#else
        Gfx *gfxStart = alloc_display_list(sizeof(Gfx) * 8);
#endif
        Gfx *gfx = gfxStart;

        gDPPipeSync(gfx++);
        gDPSetCycleType(gfx++, G_CYC_FILL);
        gDPSetFillColor(gfx++, node->background);
        gDPFillRectangle(gfx++, GFX_DIMENSIONS_RECT_FROM_LEFT_EDGE(0), BORDER_HEIGHT,
        GFX_DIMENSIONS_RECT_FROM_RIGHT_EDGE(0) - 1, SCREEN_HEIGHT - BORDER_HEIGHT - 1);
        gDPPipeSync(gfx++);
        gDPSetCycleType(gfx++, G_CYC_1CYCLE);
        gSPEndDisplayList(gfx++);

        geo_append_display_list((void *) VIRTUAL_TO_PHYSICAL(gfxStart), 0);
    }
    if (node->fnNode.node.children != NULL) {
        geo_process_node_and_siblings(node->fnNode.node.children);
    }
}

/**
 * Render an animated part. The current animation state is not part of the node
 * but set in global variables. If an animated part is skipped, everything afterwards desyncs.
 */
// ---- Animated parts in fixed point (compromise for frame rate) ----
// A model's bones chain one matrix product each, and the float version (soft-float rotation,
// mtxf_mul, float to fixed for the display list) took most of geo_process for Mario. Here
// the rotation, the product and the display list matrix are fixed point: 3x3 parts as 8.24,
// translations as 16.16. gMatStack still gets the float result for whatever reads it (hands,
// held objects, shadows), and a bone's fixed matrix is kept for its children: it is still
// theirs as long as the float matrix at that level is the one written with it.
typedef union {
    f32 f;
    u32 u;
} GeoBits;

static const u32 sGeoPow2[32] = {
    1u << 0,  1u << 1,  1u << 2,  1u << 3,  1u << 4,  1u << 5,  1u << 6,  1u << 7,
    1u << 8,  1u << 9,  1u << 10, 1u << 11, 1u << 12, 1u << 13, 1u << 14, 1u << 15,
    1u << 16, 1u << 17, 1u << 18, 1u << 19, 1u << 20, 1u << 21, 1u << 22, 1u << 23,
    1u << 24, 1u << 25, 1u << 26, 1u << 27, 1u << 28, 1u << 29, 1u << 30, 1u << 31,
};

// Float to fixed point with `frac` fraction bits, toward zero; FALSE if it does not fit
static s32 geo_fix(f32 f, s32 frac, s32 *out) {
    GeoBits b;
    s32 e;
    u32 m;

    b.f = f;
    e = (s32) ((b.u >> 23) & 0xFF) - 150 + frac;
    if (e < -23) {
        *out = 0;
        return TRUE;
    }
    if (e > 7) {
        return FALSE;
    }
    m = (b.u & 0x7FFFFF) | 0x800000;
    m = e >= 0 ? m * sGeoPow2[e] : (u32) (((u64) m * sGeoPow2[32 + e]) >> 32);
    *out = (b.u & 0x80000000) ? -(s32) m : (s32) m;
    return TRUE;
}

static s32 geo_clz(u32 x) {
    s32 n = 0;

    if (!(x & 0xFFFF0000u)) { n += 16; x <<= 16; }
    if (!(x & 0xFF000000u)) { n += 8; x <<= 8; }
    if (!(x & 0xF0000000u)) { n += 4; x <<= 4; }
    if (!(x & 0xC0000000u)) { n += 2; x <<= 2; }
    if (!(x & 0x80000000u)) { n += 1; }
    return n;
}

// Fixed point with `frac` fraction bits to float, rounded to nearest
static f32 geo_float(s32 v, s32 frac) {
    GeoBits b;
    u32 sign = 0, u, top;
    s32 lz;

    if (v == 0) {
        return 0.0f;
    }
    if (v < 0) {
        sign = 0x80000000;
        u = -(u32) v;
    } else {
        u = (u32) v;
    }
    lz = geo_clz(u);
    top = u * sGeoPow2[lz];
    top = (top >> 8) + ((top >> 7) & 1);
    b.u = sign | ((((u32) (127 + 31 - lz - frac - 1)) << 23) + top);
    return b.f;
}

// A 64-bit value >> 24 as 32 bits, from its halves: the SH-2 shifts logically by 8 and 16 in
// one instruction, while an arithmetic shift by 24 is a library call
static inline s32 geo_shr24(s64 v) {
    return (s32) (((u32) (v >> 32) << 8) | ((u32) v >> 24));
}

// x >> 8, arithmetic, likewise
static inline s32 geo_sar8(s32 x) {
    return (s32) (((u32) x >> 8) | (x < 0 ? 0xFF000000u : 0));
}

// (a * b) >> 24, the product of two 8.24 (or a 16.16 and an 8.24)
static inline s32 geo_mul24(s32 a, s32 b) {
    return geo_shr24((s64) a * b);
}

struct GeoFix {
    s32 m[3][3]; // 8.24
    s32 t[3];    // 16.16
    u32 sig[4];  // the float matrix it goes with: [0][0] and the translation, as bits
};
static struct GeoFix sGeoFix[32];

static void geo_fix_sign(struct GeoFix *g, Mat4 f) {
    const u32 *u = (const u32 *) f;

    g->sig[0] = u[0];
    g->sig[1] = u[12];
    g->sig[2] = u[13];
    g->sig[3] = u[14];
}

static s32 geo_fix_matches(const struct GeoFix *g, Mat4 f) {
    const u32 *u = (const u32 *) f;

    return g->sig[0] == u[0] && g->sig[1] == u[12] && g->sig[2] == u[13] && g->sig[3] == u[14];
}

// The fixed matrix for gMatStack[index]: the kept one, or converted; FALSE if it does not fit
static s32 geo_fix_get(s32 index, struct GeoFix **out) {
    struct GeoFix *g = &sGeoFix[index];
    s32 i, j;

    if (!geo_fix_matches(g, gMatStack[index])) {
        for (i = 0; i < 3; i++) {
            for (j = 0; j < 3; j++) {
                if (!geo_fix(gMatStack[index][i][j], 24, &g->m[i][j])) {
                    g->sig[0] = ~((const u32 *) gMatStack[index])[0]; // not kept
                    return FALSE;
                }
            }
            if (!geo_fix(gMatStack[index][3][i], 16, &g->t[i])) {
                g->sig[0] = ~((const u32 *) gMatStack[index])[0];
                return FALSE;
            }
        }
        geo_fix_sign(g, gMatStack[index]);
    }
    *out = g;
    return TRUE;
}

static s32 geo_fix_translate(const struct GeoFix *p, const s32 *t, struct GeoFix *c);

// c = (r, t) * p: the 3x3 parts and the translation; FALSE if a result does not fit
static s32 geo_fix_product(const struct GeoFix *p, s32 r[3][3], const s32 *t, struct GeoFix *c) {
    s32 i, j;

    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            const s64 v = (s64) r[i][0] * p->m[0][j] + (s64) r[i][1] * p->m[1][j] + (s64) r[i][2] * p->m[2][j];
            const s32 hi = (s32) (v >> 32);

            // >> 24 must fit 32 bits: the top 32 + 8 bits all copies of the sign
            if (hi >= (1 << 23) || hi < -(1 << 23)) {
                return FALSE;
            }
            c->m[i][j] = geo_shr24(v);
        }
    }
    return geo_fix_translate(p, t, c);
}

// c's translation = t * p (t in 16.16): FALSE if it does not fit
static s32 geo_fix_translate(const struct GeoFix *p, const s32 *t, struct GeoFix *c) {
    s32 j;

    for (j = 0; j < 3; j++) {
        const s64 v = (s64) t[0] * p->m[0][j] + (s64) t[1] * p->m[1][j] + (s64) t[2] * p->m[2][j];
        const s32 hi = (s32) (v >> 32);

        if (hi >= (1 << 22) || hi < -(1 << 22) || p->t[j] >= (1 << 30) || p->t[j] < -(1 << 30)) {
            return FALSE;
        }
        // Both within 2^30: no overflow
        c->t[j] = geo_shr24(v) + p->t[j];
    }
    return TRUE;
}

// gMatStack[index] from c, which is kept for it. Only what the signature reads ([0][0] and the
// translation, which objects read too) goes back to float now: the bones under it work from c,
// and the rest waits for something that reads the floats (geo_sync()).
static u8 sGeoPartial[32];

static void geo_fix_store(s32 index, struct GeoFix *c) {
    f32(*dst)[4] = gMatStack[index];

    dst[0][0] = geo_float(c->m[0][0], 24);
    dst[3][0] = geo_float(c->t[0], 16);
    dst[3][1] = geo_float(c->t[1], 16);
    dst[3][2] = geo_float(c->t[2], 16);
    geo_fix_sign(c, dst);
    sGeoPartial[index] = TRUE;
}

// The rest of gMatStack[index], if geo_fix_store() left it out and nothing replaced the matrix
// since (its signature still matches)
static void geo_sync(s32 index) {
    if (sGeoPartial[index]) {
        const struct GeoFix *c = &sGeoFix[index];
        f32(*dst)[4] = gMatStack[index];
        s32 i;

        sGeoPartial[index] = FALSE;
        if (!geo_fix_matches(c, dst)) {
            return;
        }
        for (i = 0; i < 3; i++) {
            if (i != 0) {
                dst[i][0] = geo_float(c->m[i][0], 24);
            }
            dst[i][1] = geo_float(c->m[i][1], 24);
            dst[i][2] = geo_float(c->m[i][2], 24);
            dst[i][3] = 0.0f;
        }
        dst[3][3] = 1.0f;
    }
}

// Every matrix on the stack (a held object reads its holder's, further down)
static void geo_sync_all(void) {
    s32 i;

    for (i = 0; i <= gMatStackIndex + 1 && i < 32; i++) {
        geo_sync(i);
    }
}

// The display list matrix (guMtxF2L's layout: integer halves, then fraction halves, row by row)
static void geo_fix_mtx(const struct GeoFix *c, Mtx *mtx) {
    s32 *m1 = &mtx->m[0][0], *m2 = &mtx->m[2][0];
    s32 i, k;

    for (i = 0; i < 4; i++) {
        for (k = 0; k < 2; k++) {
            s32 a, b;

            if (i < 3) {
                a = k == 0 ? geo_sar8(c->m[i][0]) : geo_sar8(c->m[i][2]);
                b = k == 0 ? geo_sar8(c->m[i][1]) : 0;
            } else {
                a = k == 0 ? c->t[0] : c->t[2];
                b = k == 0 ? c->t[1] : 0x10000;
            }
            m1[i * 2 + k] = (a & 0xFFFF0000) | ((u32) b >> 16);
            m2[i * 2 + k] = ((u32) a << 16) | (b & 0xFFFF);
        }
    }
}

// mtxf_to_mtx() of gMatStack[index], from its fixed matrix when it is kept
static void geo_to_mtx(s32 index, Mtx *mtx) {
    if (geo_fix_matches(&sGeoFix[index], gMatStack[index])) {
        geo_fix_mtx(&sGeoFix[index], mtx);
    } else {
        mtxf_to_mtx(mtx, gMatStack[index]);
    }
}

// Rows scaled, as mtxf_scale_vec3f(): FALSE if a scale does not fit
static s32 geo_fix_scale(struct GeoFix *c, Vec3f scale) {
    s32 i, j;

    for (i = 0; i < 3; i++) {
        s32 k;

        if (((const u32 *) scale)[i] == 0x3F800000) { // 1.0f, without a soft-float compare
            continue;
        }
        if (!geo_fix(scale[i], 24, &k)) {
            return FALSE;
        }
        for (j = 0; j < 3; j++) {
            c->m[i][j] = geo_mul24(c->m[i][j], k);
        }
    }
    return TRUE;
}

// gMatStack[index + 1] = mtxf_rotate_xyz_and_translate(translation, rotation) * gMatStack[index],
// and its display list matrix in *mtx; FALSE if it cannot be done in fixed point
// The translation is itrans (whole units) if not NULL, else translation.
static s32 geo_bone_fix(s32 index, Vec3f translation, const s16 *itrans, Vec3s rotation, Mtx *mtx) {
    struct GeoFix *p, *c = &sGeoFix[index + 1];
    s32 sx, cx, sy, cy, sz, cz, r[3][3], t[3];

    if (!geo_fix_get(index, &p)) {
        return FALSE;
    }
    if (itrans != NULL) {
        t[0] = (s32) itrans[0] << 16;
        t[1] = (s32) itrans[1] << 16;
        t[2] = (s32) itrans[2] << 16;
    } else if (!geo_fix(translation[0], 16, &t[0]) || !geo_fix(translation[1], 16, &t[1])
               || !geo_fix(translation[2], 16, &t[2])) {
        return FALSE;
    }
    // The table values are within [-1, 1]: they always fit
    geo_fix(sins(rotation[0]), 24, &sx);
    geo_fix(coss(rotation[0]), 24, &cx);
    geo_fix(sins(rotation[1]), 24, &sy);
    geo_fix(coss(rotation[1]), 24, &cy);
    geo_fix(sins(rotation[2]), 24, &sz);
    geo_fix(coss(rotation[2]), 24, &cz);
    // As mtxf_rotate_xyz_and_translate()
    {
        const s32 sxsy = geo_mul24(sx, sy), cxsy = geo_mul24(cx, sy);

        r[0][0] = geo_mul24(cy, cz);
        r[0][1] = geo_mul24(cy, sz);
        r[0][2] = -sy;
        r[1][0] = geo_mul24(sxsy, cz) - geo_mul24(cx, sz);
        r[1][1] = geo_mul24(sxsy, sz) + geo_mul24(cx, cz);
        r[1][2] = geo_mul24(sx, cy);
        r[2][0] = geo_mul24(cxsy, cz) + geo_mul24(sx, sz);
        r[2][1] = geo_mul24(cxsy, sz) - geo_mul24(sx, cz);
        r[2][2] = geo_mul24(cx, cy);
    }
    if (!geo_fix_product(p, r, t, c)) {
        return FALSE;
    }
    geo_fix_store(index + 1, c);
    geo_fix_mtx(c, mtx);
    return TRUE;
}

// geo_process_object()'s matrix for an object without a throw matrix, in fixed point:
// gMatStack[index + 1] = mtxf_rotate_zxy_and_translate() * gMatStack[index], or the billboard,
// then the scale. FALSE if it cannot be done that way.
static s32 geo_object_fix(s32 index, struct Object *node) {
    struct GeoFix *p, *c = &sGeoFix[index + 1];
    s32 t[3];

    if (!geo_fix_get(index, &p) || !geo_fix(node->header.gfx.pos[0], 16, &t[0])
        || !geo_fix(node->header.gfx.pos[1], 16, &t[1]) || !geo_fix(node->header.gfx.pos[2], 16, &t[2])) {
        return FALSE;
    }
    if (node->header.gfx.node.flags & GRAPH_RENDER_BILLBOARD) {
        // As mtxf_billboard(): facing the camera, turned by its roll
        const s16 roll = gCurGraphNodeCamera->roll;
        s32 cr, sr;

        geo_fix(coss(roll), 24, &cr);
        geo_fix(sins(roll), 24, &sr);
        c->m[0][0] = cr;
        c->m[0][1] = sr;
        c->m[0][2] = 0;
        c->m[1][0] = -sr;
        c->m[1][1] = cr;
        c->m[1][2] = 0;
        c->m[2][0] = 0;
        c->m[2][1] = 0;
        c->m[2][2] = 1 << 24;
        if (!geo_fix_translate(p, t, c)) {
            return FALSE;
        }
    } else {
        const s16 *a = node->header.gfx.angle;
        s32 sx, cx, sy, cy, sz, cz, r[3][3];

        geo_fix(sins(a[0]), 24, &sx);
        geo_fix(coss(a[0]), 24, &cx);
        geo_fix(sins(a[1]), 24, &sy);
        geo_fix(coss(a[1]), 24, &cy);
        geo_fix(sins(a[2]), 24, &sz);
        geo_fix(coss(a[2]), 24, &cz);
        // As mtxf_rotate_zxy_and_translate()
        {
            const s32 sxsy = geo_mul24(sx, sy), sxcy = geo_mul24(sx, cy);

            r[0][0] = geo_mul24(cy, cz) + geo_mul24(sxsy, sz);
            r[1][0] = -geo_mul24(cy, sz) + geo_mul24(sxsy, cz);
            r[2][0] = geo_mul24(cx, sy);
            r[0][1] = geo_mul24(cx, sz);
            r[1][1] = geo_mul24(cx, cz);
            r[2][1] = -sx;
            r[0][2] = -geo_mul24(sy, cz) + geo_mul24(sxcy, sz);
            r[1][2] = geo_mul24(sy, sz) + geo_mul24(sxcy, cz);
            r[2][2] = geo_mul24(cx, cy);
        }
        if (!geo_fix_product(p, r, t, c)) {
            return FALSE;
        }
    }
    if (!geo_fix_scale(c, node->header.gfx.scale)) {
        return FALSE;
    }
    geo_fix_store(index + 1, c);
    return TRUE;
}

static void geo_process_animated_part(struct GraphNodeAnimatedPart *node) {
    Mat4 matrix;
    Vec3s rotation;
    Vec3f translation;
    Mtx *matrixPtr = alloc_display_list(sizeof(*matrixPtr));
    // Most bones only rotate: their translation stays the node's, in whole units, and needs no
    // float math (each conversion and addition is a soft-float call)
    const s32 intTrans = gCurrAnimType != ANIM_TYPE_TRANSLATION && gCurrAnimType != ANIM_TYPE_LATERAL_TRANSLATION
                         && gCurrAnimType != ANIM_TYPE_VERTICAL_TRANSLATION;

    vec3s_copy(rotation, gVec3sZero);
    if (!intTrans) {
        vec3f_set(translation, node->translation[0], node->translation[1], node->translation[2]);
    }
    if (gCurrAnimType == ANIM_TYPE_TRANSLATION) {
        translation[0] += gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)]
                          * gCurrAnimTranslationMultiplier;
        translation[1] += gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)]
                          * gCurrAnimTranslationMultiplier;
        translation[2] += gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)]
                          * gCurrAnimTranslationMultiplier;
        gCurrAnimType = ANIM_TYPE_ROTATION;
    } else {
        if (gCurrAnimType == ANIM_TYPE_LATERAL_TRANSLATION) {
            translation[0] +=
                gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)]
                * gCurrAnimTranslationMultiplier;
            gCurrAnimAttribute += 2;
            translation[2] +=
                gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)]
                * gCurrAnimTranslationMultiplier;
            gCurrAnimType = ANIM_TYPE_ROTATION;
        } else {
            if (gCurrAnimType == ANIM_TYPE_VERTICAL_TRANSLATION) {
                gCurrAnimAttribute += 2;
                translation[1] +=
                    gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)]
                    * gCurrAnimTranslationMultiplier;
                gCurrAnimAttribute += 2;
                gCurrAnimType = ANIM_TYPE_ROTATION;
            } else if (gCurrAnimType == ANIM_TYPE_NO_TRANSLATION) {
                gCurrAnimAttribute += 6;
                gCurrAnimType = ANIM_TYPE_ROTATION;
            }
        }
    }

    if (gCurrAnimType == ANIM_TYPE_ROTATION) {
        rotation[0] = gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)];
        rotation[1] = gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)];
        rotation[2] = gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)];
    }
    if (geo_bone_fix(gMatStackIndex, translation, intTrans ? node->translation : NULL, rotation, matrixPtr)) {
        gMatStackIndex++;
    } else {
        if (intTrans) {
            vec3f_set(translation, node->translation[0], node->translation[1], node->translation[2]);
        }
        geo_sync(gMatStackIndex);
        mtxf_rotate_xyz_and_translate(matrix, translation, rotation);
        mtxf_mul(gMatStack[gMatStackIndex + 1], matrix, gMatStack[gMatStackIndex]);
        gMatStackIndex++;
        mtxf_to_mtx(matrixPtr, gMatStack[gMatStackIndex]);
    }
    gMatStackFixed[gMatStackIndex] = matrixPtr;
    if (node->displayList != NULL) {
        geo_append_display_list(node->displayList, node->node.flags >> 8);
    }
    if (node->node.children != NULL) {
        geo_process_node_and_siblings(node->node.children);
    }
    gMatStackIndex--;
}

/**
 * Initialize the animation-related global variables for the currently drawn
 * object's animation.
 */
void geo_set_animation_globals(struct AnimInfo *node, s32 hasAnimation) {
    struct Animation *anim = node->curAnim;

    if (hasAnimation) {
        node->animFrame = geo_update_animation_frame(node, &node->animFrameAccelAssist);
    }
    node->animTimer = gAreaUpdateCounter;
    if (anim->flags & ANIM_FLAG_HOR_TRANS) {
        gCurrAnimType = ANIM_TYPE_VERTICAL_TRANSLATION;
    } else if (anim->flags & ANIM_FLAG_VERT_TRANS) {
        gCurrAnimType = ANIM_TYPE_LATERAL_TRANSLATION;
    } else if (anim->flags & ANIM_FLAG_6) {
        gCurrAnimType = ANIM_TYPE_NO_TRANSLATION;
    } else {
        gCurrAnimType = ANIM_TYPE_TRANSLATION;
    }

    gCurrAnimFrame = node->animFrame;
    gCurrAnimEnabled = (anim->flags & ANIM_FLAG_5) == 0;
    gCurrAnimAttribute = segmented_to_virtual((void *) anim->index);
    gCurrAnimData = segmented_to_virtual((void *) anim->values);

    if (anim->animYTransDivisor == 0) {
        gCurrAnimTranslationMultiplier = 1.0f;
    } else {
        gCurrAnimTranslationMultiplier = (f32) node->animYTrans / (f32) anim->animYTransDivisor;
    }
}

/**
 * Process a shadow node. Renders a shadow under an object offset by the
 * translation of the first animated component and rotated according to
 * the floor below it.
 */
static void geo_process_shadow(struct GraphNodeShadow *node) {
    Gfx *shadowList;
    Mat4 mtxf;
    Vec3f shadowPos;
    Vec3f animOffset;
    f32 objScale;
    f32 shadowScale;
    f32 sinAng;
    f32 cosAng;
    struct GraphNode *geo;
    Mtx *mtx;
    s32 layer;

    // Saturn: only Mario keeps his shadow (each one cost ~2.5 ms of floor queries and float math)
    if (gCurGraphNodeCamera != NULL && gCurGraphNodeObject != NULL && node->shadowType == SHADOW_CIRCLE_PLAYER) {
        if (gCurGraphNodeHeldObject != NULL) {
            get_pos_from_transform_mtx(shadowPos, gMatStack[gMatStackIndex],
                                       *gCurGraphNodeCamera->matrixPtr);
            shadowScale = node->shadowScale;
        } else {
            vec3f_copy(shadowPos, gCurGraphNodeObject->pos);
            shadowScale = node->shadowScale * gCurGraphNodeObject->scale[0];
        }

        objScale = 1.0f;
        if (gCurrAnimEnabled) {
            if (gCurrAnimType == ANIM_TYPE_TRANSLATION
                || gCurrAnimType == ANIM_TYPE_LATERAL_TRANSLATION) {
                geo = node->node.children;
                if (geo != NULL && geo->type == GRAPH_NODE_TYPE_SCALE) {
                    objScale = ((struct GraphNodeScale *) geo)->scale;
                }
                animOffset[0] =
                    gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)]
                    * gCurrAnimTranslationMultiplier * objScale;
                animOffset[1] = 0.0f;
                gCurrAnimAttribute += 2;
                animOffset[2] =
                    gCurrAnimData[retrieve_animation_index(gCurrAnimFrame, &gCurrAnimAttribute)]
                    * gCurrAnimTranslationMultiplier * objScale;
                gCurrAnimAttribute -= 6;

                // simple matrix rotation so the shadow offset rotates along with the object
                sinAng = sins(gCurGraphNodeObject->angle[1]);
                cosAng = coss(gCurGraphNodeObject->angle[1]);

                shadowPos[0] += animOffset[0] * cosAng + animOffset[2] * sinAng;
                shadowPos[2] += -animOffset[0] * sinAng + animOffset[2] * cosAng;
            }
        }

        layer = 6;
        // Saturn: compromise for frame rate, the shadow is worked out every other frame (floor
        // queries and float math, ~1 ms). In between, the last one is drawn again where Mario is
        // now, at the height it had: its vertices are relative to its position. Worked out anew
        // whenever the last frame's is missing (a warp, a pause).
        {
            static struct {
                u32 frame;    // gGlobalTimer when worked out
                s32 drawn;    // a list (create_shadow_below_xyz() may give none)
                s32 layer;
                f32 y;
                Gfx dl[5];    // as create_shadow_below_xyz() makes it: its G_VTX points into v
                Vtx v[9];
            } sKeep;

            if ((gGlobalTimer & 1) && sKeep.frame == gGlobalTimer - 1) {
                shadowList = NULL;
                if (sKeep.drawn) {
                    Gfx *dl = alloc_display_list(sizeof(sKeep.dl));
                    Vtx *v = alloc_display_list(sizeof(sKeep.v));
                    s32 k;

                    if (dl != NULL && v != NULL) {
                        bcopy(sKeep.dl, dl, sizeof(sKeep.dl));
                        bcopy(sKeep.v, v, sizeof(sKeep.v));
                        for (k = 0; k < 5; k++) {
                            if ((u8) (dl[k].words.w0 >> 24) == (u8) G_VTX) {
                                dl[k].words.w1 = (uintptr_t) v;
                            }
                        }
                        shadowList = dl;
                        shadowPos[1] = sKeep.y;
                        layer = sKeep.layer;
                    }
                }
            } else {
                shadowList = create_shadow_below_xyz(shadowPos[0], shadowPos[1], shadowPos[2], shadowScale,
                                                     node->shadowSolidity, node->shadowType);
                if (gShadowAboveWaterOrLava == TRUE) {
                    layer = 4;
                } else if (gMarioOnIceOrCarpet == 1) {
                    layer = 5;
                }
                sKeep.frame = gGlobalTimer;
                sKeep.drawn = FALSE;
                if (shadowList != NULL) {
                    s32 k;

                    bcopy(shadowList, sKeep.dl, sizeof(sKeep.dl));
                    for (k = 0; k < 5; k++) {
                        if ((u8) (sKeep.dl[k].words.w0 >> 24) == (u8) G_VTX) {
                            // 4 or 9 vertices: 9 copied (past 4, whatever follows in the pool)
                            bcopy((const void *) (uintptr_t) sKeep.dl[k].words.w1, sKeep.v, sizeof(sKeep.v));
                            sKeep.drawn = TRUE;
                        }
                    }
                    sKeep.y = shadowPos[1];
                    sKeep.layer = layer;
                }
            }
        }
        if (shadowList != NULL) {
            mtx = alloc_display_list(sizeof(*mtx));
            gMatStackIndex++;
            mtxf_translate(mtxf, shadowPos);
            mtxf_mul(gMatStack[gMatStackIndex], mtxf, *gCurGraphNodeCamera->matrixPtr);
            mtxf_to_mtx(mtx, gMatStack[gMatStackIndex]);
            gMatStackFixed[gMatStackIndex] = mtx;
            geo_append_display_list((void *) VIRTUAL_TO_PHYSICAL(shadowList), layer);
            gMatStackIndex--;
        }
    }

    if (node->node.children != NULL) {
        geo_process_node_and_siblings(node->node.children);
    }
}

/**
 * Check whether an object is in view to determine whether it should be drawn.
 * This is known as frustum culling.
 * It checks whether the object is far away, very close / behind the camera,
 * or horizontally out of view. It does not check whether it is vertically
 * out of view. It assumes a sphere of 300 units around the object's position
 * unless the object has a culling radius node that specifies otherwise.
 *
 * The matrix parameter should be the top of the matrix stack, which is the
 * object's transformation matrix times the camera 'look-at' matrix. The math
 * is counter-intuitive, but it checks column 3 (translation vector) of this
 * matrix to determine where the origin (0,0,0) in object space will be once
 * transformed to camera space (x+ = right, y+ = up, z = 'coming out the screen').
 * In 3D graphics, you typically model the world as being moved in front of a
 * static camera instead of a moving camera through a static world, which in
 * this case simplifies calculations. Note that the perspective matrix is not
 * on the matrix stack, so there are still calculations with the fov to compute
 * the slope of the lines of the frustum.
 *
 *        z-
 *
 *  \     |     /
 *   \    |    /
 *    \   |   /
 *     \  |  /
 *      \ | /
 *       \|/
 *        C       x+
 *
 * Since (0,0,0) is unaffected by rotation, columns 0, 1 and 2 are ignored.
 */
static s32 obj_is_in_view(struct GraphNodeObject *node, Mat4 matrix) {
    s16 cullingRadius;
    s16 halfFov; // half of the fov in in-game angle units instead of degrees
    struct GraphNode *geo;
    f32 hScreenEdge;

    if (node->node.flags & GRAPH_RENDER_INVISIBLE) {
        return FALSE;
    }

    geo = node->sharedChild;

    // ! @bug The aspect ratio is not accounted for. When the fov value is 45,
    // the horizontal effective fov is actually 60 degrees, so you can see objects
    // visibly pop in or out at the edge of the screen.
    // Saturn: tan(halfFov) once per field of view, not per object (two soft-float divisions)
    {
        static f32 sFov = -1.0f, sTan;

        if (gCurGraphNodeCamFrustum->fov != sFov) {
            sFov = gCurGraphNodeCamFrustum->fov;
            halfFov = (sFov / 2.0f + 1.0f) * 32768.0f / 180.0f + 0.5f;
            sTan = sins(halfFov) / coss(halfFov);
        }
        hScreenEdge = -matrix[3][2] * sTan;
    }
    // -matrix[3][2] is the depth, which gets multiplied by tan(halfFov) to get
    // the amount of units between the center of the screen and the horizontal edge
    // given the distance from the object to the camera.

#ifdef WIDESCREEN
    // This multiplication should really be performed on 4:3 as well,
    // but the issue will be more apparent on widescreen.
    hScreenEdge *= GFX_DIMENSIONS_ASPECT_RATIO;
#endif

    if (geo != NULL && geo->type == GRAPH_NODE_TYPE_CULLING_RADIUS) {
        cullingRadius =
            (f32)((struct GraphNodeCullingRadius *) geo)->cullingRadius; //! Why is there a f32 cast?
    } else {
        cullingRadius = 300;
    }

    // Don't render if the object is close to or behind the camera
    if (matrix[3][2] > -100.0f + cullingRadius) {
        return FALSE;
    }

    //! This makes the HOLP not update when the camera is far away, and it
    //  makes PU travel safe when the camera is locked on the main map.
    //  If Mario were rendered with a depth over 65536 it would cause overflow
    //  when converting the transformation matrix to a fixed point matrix.
    if (matrix[3][2] < -20000.0f - cullingRadius) {
        return FALSE;
    }

    // Check whether the object is horizontally in view
    if (matrix[3][0] > hScreenEdge + cullingRadius) {
        return FALSE;
    }
    if (matrix[3][0] < -hScreenEdge - cullingRadius) {
        return FALSE;
    }
    return TRUE;
}

// Saturn: obj_is_in_view() on the object's position seen from the parent matrix (which is the
// translation of the matrix geo_process_object() would build), in integers: the parent matrix
// as 16.16 once per frame and stack level, the screen edge's slope once per field of view.
// Only says "out" with a margin to spare; anything else takes the original path and test.
#define CULL_MARGIN 8
static s32 sCullMtx[4][3];
static u32 sCullKey[3];
static s32 sCullIndex = -1;
static u32 sCullFovBits;
static s32 sCullSlope; // tan(half the fov), 16.16

// A float's bits as an integer (truncated, as a (s32) cast) if within +-30000: FALSE if not.
// Integer work only: the soft-float compares and conversion cost more than the rest of the test.
static inline s32 f32_bits_to_int30000(f32 f, s32 *out) {
    if ((fbits(f) & 0x7FFFFFFF) > 0x46EA6000) { // 30000.0f (NaN too)
        return FALSE;
    }
    return ftrunc(f, out);
}

// obj_is_in_view()'s answer known from obj_surely_out_of_view() (in with a margin to spare),
// for the object geo_process_object() is on
static s32 sCullSurelyIn;

static s32 obj_surely_out_of_view(struct GraphNodeObject *node) {
    Mat4 *const parent = &gMatStack[gMatStackIndex];
    struct GraphNode *geo = node->sharedChild;
    union { f32 f; u32 u; } k0, k1, k2, fov;
    s32 p[3], t[3], j, r, edge;

    if (node->node.flags & GRAPH_RENDER_INVISIBLE) {
        return TRUE;
    }
    k0.f = (*parent)[3][0];
    k1.f = (*parent)[3][1];
    k2.f = (*parent)[3][2];
    if (sCullIndex != gMatStackIndex || sCullKey[0] != k0.u || sCullKey[1] != k1.u || sCullKey[2] != k2.u) {
        s32 i;

        for (i = 0; i < 4; i++) {
            for (j = 0; j < 3; j++) {
                sCullMtx[i][j] = (s32) ((*parent)[i][j] * 65536.0f);
            }
        }
        sCullIndex = gMatStackIndex;
        sCullKey[0] = k0.u;
        sCullKey[1] = k1.u;
        sCullKey[2] = k2.u;
    }
    fov.f = gCurGraphNodeCamFrustum->fov;
    if (fov.u != sCullFovBits || sCullSlope == 0) {
        const s16 halfFov = (gCurGraphNodeCamFrustum->fov / 2.0f + 1.0f) * 32768.0f / 180.0f + 0.5f;

        sCullSlope = (s32) (sins(halfFov) / coss(halfFov) * 65536.0f);
        sCullFovBits = fov.u;
    }
    sCullSurelyIn = FALSE;
    for (j = 0; j < 3; j++) {
        if (!f32_bits_to_int30000(node->pos[j], &p[j])) {
            return FALSE; // let the original sort it out
        }
    }
    for (j = 0; j < 3; j++) {
        const s64 sum = (s64) p[0] * sCullMtx[0][j] + (s64) p[1] * sCullMtx[1][j] + (s64) p[2] * sCullMtx[2][j];

        t[j] = (s32) (sum >> 16) + (sCullMtx[3][j] >> 16);
    }
    r = (geo != NULL && geo->type == GRAPH_NODE_TYPE_CULLING_RADIUS)
            ? ((struct GraphNodeCullingRadius *) geo)->cullingRadius
            : 300;
    r += CULL_MARGIN;
    if (t[2] > -100 + r || t[2] < -20000 - r) {
        return TRUE;
    }
    edge = (s32) (((s64) -t[2] * sCullSlope) >> 16);
    if (t[0] > edge + r || t[0] < -edge - r) {
        return TRUE;
    }
    // In by twice the margin all round: obj_is_in_view() would say so
    r -= 3 * CULL_MARGIN;
    sCullSurelyIn = t[2] < -100 + r && t[2] > -20000 - r && t[0] < edge + r && t[0] > -edge - r;
    return FALSE;
}

/**
 * Process an object node.
 */
static void geo_process_object(struct Object *node) {
    Mat4 mtxf;
    s32 hasAnimation = (node->header.gfx.node.flags & GRAPH_RENDER_HAS_ANIMATION) != 0;

    if (node->header.gfx.areaIndex == gCurGraphNodeRoot->areaIndex) {
        // Saturn: out of view, from the position alone (see obj_surely_out_of_view()); what the
        // original does for such an object besides is kept
        s32 surelyIn = FALSE;

        if (node->header.gfx.throwMatrix == NULL) {
            const s32 out = obj_surely_out_of_view(&node->header.gfx);

            surelyIn = sCullSurelyIn;
            sCullSurelyIn = FALSE;
            if (out) {
            if (node->header.gfx.animInfo.curAnim != NULL) {
                geo_set_animation_globals(&node->header.gfx.animInfo, hasAnimation);
            }
            gCurrAnimType = ANIM_TYPE_NONE;
            return;
            }
        }
        // Saturn: in fixed point when it fits (see geo_object_fix()), else as the original
        if (node->header.gfx.throwMatrix != NULL || !geo_object_fix(gMatStackIndex, node)) {
            if (node->header.gfx.throwMatrix != NULL) {
                mtxf_mul(gMatStack[gMatStackIndex + 1], *node->header.gfx.throwMatrix,
                         gMatStack[gMatStackIndex]);
            } else if (node->header.gfx.node.flags & GRAPH_RENDER_BILLBOARD) {
                mtxf_billboard(gMatStack[gMatStackIndex + 1], gMatStack[gMatStackIndex],
                               node->header.gfx.pos, gCurGraphNodeCamera->roll);
            } else {
                mtxf_rotate_zxy_and_translate(mtxf, node->header.gfx.pos, node->header.gfx.angle);
                mtxf_mul(gMatStack[gMatStackIndex + 1], mtxf, gMatStack[gMatStackIndex]);
            }

            // Saturn: a scale of 1 changes nothing (the bits of 1.0f: no soft-float compare)
            const u32 *const sc = (const u32 *) node->header.gfx.scale;

            if ((sc[0] ^ 0x3F800000) | (sc[1] ^ 0x3F800000) | (sc[2] ^ 0x3F800000)) {
                mtxf_scale_vec3f(gMatStack[gMatStackIndex + 1], gMatStack[gMatStackIndex + 1],
                                 node->header.gfx.scale);
            }
        }
        node->header.gfx.throwMatrix = &gMatStack[++gMatStackIndex];
        node->header.gfx.cameraToObject[0] = gMatStack[gMatStackIndex][3][0];
        node->header.gfx.cameraToObject[1] = gMatStack[gMatStackIndex][3][1];
        node->header.gfx.cameraToObject[2] = gMatStack[gMatStackIndex][3][2];

        // FIXME: correct types
        if (node->header.gfx.animInfo.curAnim != NULL) {
            geo_set_animation_globals(&node->header.gfx.animInfo, hasAnimation);
        }
        if (surelyIn || obj_is_in_view(&node->header.gfx, gMatStack[gMatStackIndex])) {
            Mtx *mtx = alloc_display_list(sizeof(*mtx));

            geo_to_mtx(gMatStackIndex, mtx);
            gMatStackFixed[gMatStackIndex] = mtx;
            if (node->header.gfx.sharedChild != NULL) {
                gCurGraphNodeObject = (struct GraphNodeObject *) node;
                node->header.gfx.sharedChild->parent = &node->header.gfx.node;
                geo_process_node_and_siblings(node->header.gfx.sharedChild);
                node->header.gfx.sharedChild->parent = NULL;
                gCurGraphNodeObject = NULL;
            }
            if (node->header.gfx.node.children != NULL) {
                geo_process_node_and_siblings(node->header.gfx.node.children);
            }
        }

        gMatStackIndex--;
        gCurrAnimType = ANIM_TYPE_NONE;
        node->header.gfx.throwMatrix = NULL;
    }
}

/**
 * Process an object parent node. Temporarily assigns itself as the parent of
 * the subtree rooted at 'sharedChild' and processes the subtree, after which the
 * actual children are be processed. (in practice they are null though)
 */
static void geo_process_object_parent(struct GraphNodeObjectParent *node) {
    if (node->sharedChild != NULL) {
        node->sharedChild->parent = (struct GraphNode *) node;
        geo_process_node_and_siblings(node->sharedChild);
        node->sharedChild->parent = NULL;
    }
    if (node->node.children != NULL) {
        geo_process_node_and_siblings(node->node.children);
    }
}

/**
 * Process a held object node.
 */
void geo_process_held_object(struct GraphNodeHeldObject *node) {
    Mat4 mat;
    Vec3f translation;
    Mtx *mtx = alloc_display_list(sizeof(*mtx));

#ifdef F3DEX_GBI_2
    gSPLookAt(gDisplayListHead++, &lookAt);
#endif

    if (node->fnNode.func != NULL) {
        node->fnNode.func(GEO_CONTEXT_RENDER, &node->fnNode.node, gMatStack[gMatStackIndex]);
    }
    if (node->objNode != NULL && node->objNode->header.gfx.sharedChild != NULL) {
        s32 hasAnimation = (node->objNode->header.gfx.node.flags & GRAPH_RENDER_HAS_ANIMATION) != 0;

        translation[0] = node->translation[0] / 4.0f;
        translation[1] = node->translation[1] / 4.0f;
        translation[2] = node->translation[2] / 4.0f;

        mtxf_translate(mat, translation);
        mtxf_copy(gMatStack[gMatStackIndex + 1], *gCurGraphNodeObject->throwMatrix);
        gMatStack[gMatStackIndex + 1][3][0] = gMatStack[gMatStackIndex][3][0];
        gMatStack[gMatStackIndex + 1][3][1] = gMatStack[gMatStackIndex][3][1];
        gMatStack[gMatStackIndex + 1][3][2] = gMatStack[gMatStackIndex][3][2];
        mtxf_mul(gMatStack[gMatStackIndex + 1], mat, gMatStack[gMatStackIndex + 1]);
        mtxf_scale_vec3f(gMatStack[gMatStackIndex + 1], gMatStack[gMatStackIndex + 1],
                         node->objNode->header.gfx.scale);
        if (node->fnNode.func != NULL) {
            node->fnNode.func(GEO_CONTEXT_HELD_OBJ, &node->fnNode.node,
                              (struct AllocOnlyPool *) gMatStack[gMatStackIndex + 1]);
        }
        gMatStackIndex++;
        mtxf_to_mtx(mtx, gMatStack[gMatStackIndex]);
        gMatStackFixed[gMatStackIndex] = mtx;
        gGeoTempState.type = gCurrAnimType;
        gGeoTempState.enabled = gCurrAnimEnabled;
        gGeoTempState.frame = gCurrAnimFrame;
        gGeoTempState.translationMultiplier = gCurrAnimTranslationMultiplier;
        gGeoTempState.attribute = gCurrAnimAttribute;
        gGeoTempState.data = gCurrAnimData;
        gCurrAnimType = 0;
        gCurGraphNodeHeldObject = (void *) node;
        if (node->objNode->header.gfx.animInfo.curAnim != NULL) {
            geo_set_animation_globals(&node->objNode->header.gfx.animInfo, hasAnimation);
        }

        geo_process_node_and_siblings(node->objNode->header.gfx.sharedChild);
        gCurGraphNodeHeldObject = NULL;
        gCurrAnimType = gGeoTempState.type;
        gCurrAnimEnabled = gGeoTempState.enabled;
        gCurrAnimFrame = gGeoTempState.frame;
        gCurrAnimTranslationMultiplier = gGeoTempState.translationMultiplier;
        gCurrAnimAttribute = gGeoTempState.attribute;
        gCurrAnimData = gGeoTempState.data;
        gMatStackIndex--;
    }

    if (node->fnNode.node.children != NULL) {
        geo_process_node_and_siblings(node->fnNode.node.children);
    }
}

/**
 * Processes the children of the given GraphNode if it has any
 */
void geo_try_process_children(struct GraphNode *node) {
    if (node->children != NULL) {
        geo_process_node_and_siblings(node->children);
    }
}

/**
 * Process a generic geo node and its siblings.
 * The first argument is the start node, and all its siblings will
 * be iterated over.
 */
// Saturn: profile per kind of node, outermost calls only (sm64_profile.c)
enum { GEOP_OBJECT, GEOP_BACKGROUND, GEOP_GENERATED, GEOP_SHADOW, GEOP_ANIMATED, GEOP_BILLBOARD, GEOP_COUNT };
u32 gSatGeoTicks[GEOP_COUNT];
static u8 sGeoDepth[GEOP_COUNT];
unsigned short sat_ticks(void);
#ifndef SAT_INSTR
#define SAT_INSTR 0
#endif
#if SAT_INSTR
#define GEO_TIMED(kind, call)                                                                      \
    do {                                                                                           \
        if (sGeoDepth[kind]++ == 0) {                                                              \
            const u16 t0_ = sat_ticks();                                                           \
            call;                                                                                  \
            gSatGeoTicks[kind] += (u16) (sat_ticks() - t0_);                                       \
        } else {                                                                                   \
            call;                                                                                  \
        }                                                                                          \
        sGeoDepth[kind]--;                                                                         \
    } while (0)
#else
#define GEO_TIMED(kind, call) call
#endif

void geo_process_node_and_siblings(struct GraphNode *firstNode) {
    s16 iterateChildren = TRUE;
    struct GraphNode *curGraphNode = firstNode;
    struct GraphNode *parent = curGraphNode->parent;

    // In the case of a switch node, exactly one of the children of the node is
    // processed instead of all children like usual
    if (parent != NULL) {
        iterateChildren = (parent->type != GRAPH_NODE_TYPE_SWITCH_CASE);
    }

    do {
        if (curGraphNode->flags & GRAPH_RENDER_ACTIVE) {
            if (curGraphNode->flags & GRAPH_RENDER_CHILDREN_FIRST) {
                geo_try_process_children(curGraphNode);
            } else {
                // Bones and objects keep their parents' matrices in fixed point; anything else
                // may read the floats (geo_fix_store())
                if (curGraphNode->type == GRAPH_NODE_TYPE_HELD_OBJ) {
                    geo_sync_all();
                } else if (curGraphNode->type != GRAPH_NODE_TYPE_ANIMATED_PART
                           && curGraphNode->type != GRAPH_NODE_TYPE_DISPLAY_LIST) {
                    geo_sync(gMatStackIndex);
                }
                switch (curGraphNode->type) {
                    case GRAPH_NODE_TYPE_ORTHO_PROJECTION:
                        geo_process_ortho_projection((struct GraphNodeOrthoProjection *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_PERSPECTIVE:
                        geo_process_perspective((struct GraphNodePerspective *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_MASTER_LIST:
                        geo_process_master_list((struct GraphNodeMasterList *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_LEVEL_OF_DETAIL:
                        geo_process_level_of_detail((struct GraphNodeLevelOfDetail *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_SWITCH_CASE:
                        geo_process_switch((struct GraphNodeSwitchCase *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_CAMERA:
                        geo_process_camera((struct GraphNodeCamera *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_TRANSLATION_ROTATION:
                        geo_process_translation_rotation(
                            (struct GraphNodeTranslationRotation *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_TRANSLATION:
                        geo_process_translation((struct GraphNodeTranslation *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_ROTATION:
                        geo_process_rotation((struct GraphNodeRotation *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_OBJECT:
                        GEO_TIMED(GEOP_OBJECT, geo_process_object((struct Object *) curGraphNode));
                        break;
                    case GRAPH_NODE_TYPE_ANIMATED_PART:
                        GEO_TIMED(GEOP_ANIMATED, geo_process_animated_part((struct GraphNodeAnimatedPart *) curGraphNode));
                        break;
                    case GRAPH_NODE_TYPE_BILLBOARD:
                        GEO_TIMED(GEOP_BILLBOARD, geo_process_billboard((struct GraphNodeBillboard *) curGraphNode));
                        break;
                    case GRAPH_NODE_TYPE_DISPLAY_LIST:
                        geo_process_display_list((struct GraphNodeDisplayList *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_SCALE:
                        geo_process_scale((struct GraphNodeScale *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_SHADOW:
                        GEO_TIMED(GEOP_SHADOW, geo_process_shadow((struct GraphNodeShadow *) curGraphNode));
                        break;
                    case GRAPH_NODE_TYPE_OBJECT_PARENT:
                        geo_process_object_parent((struct GraphNodeObjectParent *) curGraphNode);
                        break;
                    case GRAPH_NODE_TYPE_GENERATED_LIST:
                        GEO_TIMED(GEOP_GENERATED, geo_process_generated_list((struct GraphNodeGenerated *) curGraphNode));
                        break;
                    case GRAPH_NODE_TYPE_BACKGROUND:
                        GEO_TIMED(GEOP_BACKGROUND, geo_process_background((struct GraphNodeBackground *) curGraphNode));
                        break;
                    case GRAPH_NODE_TYPE_HELD_OBJ:
                        geo_process_held_object((struct GraphNodeHeldObject *) curGraphNode);
                        break;
                    default:
                        geo_try_process_children((struct GraphNode *) curGraphNode);
                        break;
                }
            }
        } else {
            if (curGraphNode->type == GRAPH_NODE_TYPE_OBJECT) {
                ((struct GraphNodeObject *) curGraphNode)->throwMatrix = NULL;
            }
        }
    } while (iterateChildren && (curGraphNode = curGraphNode->next) != firstNode);
}

/**
 * Process a root node. This is the entry point for processing the scene graph.
 * The root node itself sets up the viewport, then all its children are processed
 * to set up the projection and draw display lists.
 */
void geo_process_root(struct GraphNodeRoot *node, Vp *b, Vp *c, s32 clearColor) {
    UNUSED u8 filler[4];

    if (node->node.flags & GRAPH_RENDER_ACTIVE) {
        Mtx *initialMatrix;
        Vp *viewport = alloc_display_list(sizeof(*viewport));

        gDisplayListHeap = alloc_only_pool_init(main_pool_available() - sizeof(struct AllocOnlyPool),
                                                MEMORY_POOL_LEFT);
        initialMatrix = alloc_display_list(sizeof(*initialMatrix));
        gMatStackIndex = 0;
        gCurrAnimType = 0;
        vec3s_set(viewport->vp.vtrans, node->x * 4, node->y * 4, 511);
        vec3s_set(viewport->vp.vscale, node->width * 4, node->height * 4, 511);
        if (b != NULL) {
            clear_framebuffer(clearColor);
            make_viewport_clip_rect(b);
            *viewport = *b;
        }

        else if (c != NULL) {
            clear_framebuffer(clearColor);
            make_viewport_clip_rect(c);
        }

        mtxf_identity(gMatStack[gMatStackIndex]);
        mtxf_to_mtx(initialMatrix, gMatStack[gMatStackIndex]);
        gMatStackFixed[gMatStackIndex] = initialMatrix;
        gSPViewport(gDisplayListHead++, VIRTUAL_TO_PHYSICAL(viewport));
        gSPMatrix(gDisplayListHead++, VIRTUAL_TO_PHYSICAL(gMatStackFixed[gMatStackIndex]),
                  G_MTX_MODELVIEW | G_MTX_LOAD | G_MTX_NOPUSH);
        gCurGraphNodeRoot = node;
        if (node->node.children != NULL) {
            geo_process_node_and_siblings(node->node.children);
        }
        gCurGraphNodeRoot = NULL;
        if (gShowDebugText) {
            print_text_fmt_int(180, 36, "MEM %d",
                               gDisplayListHeap->totalSpace - gDisplayListHeap->usedSpace);
        }
        main_pool_free(gDisplayListHeap);
    }
}
