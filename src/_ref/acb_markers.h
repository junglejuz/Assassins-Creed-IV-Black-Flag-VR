#pragma once
// ACBVR world markers (R13, 2026-11-20). The HUD's 3D layer (0xA177B0, matrix at layer+0x60) projects each world marker through
// Project 0x47F0F0; acb_stereo feeds the anchors and the per-pair eye matrices, this module draws the matching HUD pieces into
// per-eye layers as upright cards at the marker's world point (VR_WORLD_MARKERS_GUIDE §5b shortcut: the UI vertex shader's full
// 4x4 g_WorldViewProj c0..c3 carries the card mapping). Implements bvr::aa::markers9 for the kept hud9 / bridge plumbing.
#include "game/asylum/stereo_math.h"
#include <cstdint>
namespace bvr::acb::markers {
void set_stage_x(float x);                                          // eye aspect / (16/9): the HUD layer is a 16:9 stage
void layer_enter(); void layer_leave();                             // around the HUD 3D layer render 0xA17A10
void set_begin();                                                   // the HUD layer was rebuilt (start of a marker set)
void anchor(const float world[3], const float clip[4]);             // a marker point and the game's own projection of it
void publish_pass(uint32_t generation, const bvr::aa::math::M& baseView, const bvr::aa::math::M& baseVP, const bvr::aa::math::M eyeVP[2], float sizeScale = 1.f);
bool command(const char* args);
bool routing();
void status();
}
