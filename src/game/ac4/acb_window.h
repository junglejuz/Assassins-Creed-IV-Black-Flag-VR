#pragma once
namespace bvr::acb {
// The eye render size the engine is told (GetWindowRect of its window) and the back buffer size. False until known.
bool render_size(unsigned& w, unsigned& h);
// 2026-11-20 (panel: DLSS + resolution in real time): the game re-reads its window size every frame and rebuilds its targets,
// so a new eye render size applies live. The headset images stay at the size fixed at launch (output_size).
bool set_render_size(unsigned w, unsigned h);
bool output_size(unsigned& w, unsigned& h);
}
