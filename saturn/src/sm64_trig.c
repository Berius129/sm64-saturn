// sinf and cosf for the decomp, in place of libultra's (lib/src/math/sinf.c, cosf.c), which
// evaluate their polynomials in double precision: on the SH-2 every step is a soft-float double.
// Shadows call them for each of their vertices every frame (calculate_vertex_xyz), and that
// took most of the 9% the master SH-2 spent on doubles while walking around the castle.
// SM64's own sine table (4096 steps a turn, as sins() and coss() use) is plenty for what they
// position: shadows, guRotate, guPerspective.
#include <ultra64.h>

#include "engine/math_util.h"

// Radians to SM64 angle units (0x10000 a turn)
#define RAD_TO_ANGLE 10430.378f

float sinf(float x) {
    return sins((s16) (s32) (x * RAD_TO_ANGLE));
}

float cosf(float x) {
    return coss((s16) (s32) (x * RAD_TO_ANGLE));
}
