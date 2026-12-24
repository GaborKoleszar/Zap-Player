// Tuning of motion-compensated interpolation. Plain macros so that the same file is included by
// the C++ code and by the HLSL shaders (fxc /I): the two engines must agree bit for bit.
#ifndef VP_MOTION_PARAMS_H
#define VP_MOTION_PARAMS_H

#define MC_BLOCK 16              // motion block, pixels
#define MC_COARSE_DIV 4          // coarse search runs at 1/4 resolution
#define MC_COARSE_RANGE 12       // full search +-12 coarse pixels (+-48 pixels)
#define MC_COARSE_WIN 8          // coarse match window: the block's 4x4 footprint plus a 2-pixel border
#define MC_COARSE_LAMBDA 1       // vector-length penalty per coarse pixel
#define MC_HIST_RANGE 128        // global-motion histogram covers +-128 pixels
#define MC_LAMBDA 4              // vector-length penalty per pixel (16x16 SAD)
#define MC_OCC_MUL 2             // occlusion: one side's cost > MC_OCC_MUL * other + MC_OCC_ADD
#define MC_OCC_ADD 1024
#define MC_SCENE_BLOCK_COST 7680 // 30 per pixel: above this a block "does not match"
// A scene cut is declared when more than half of the forward blocks do not match.

#endif
