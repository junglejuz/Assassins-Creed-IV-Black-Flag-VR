#pragma once

#include <cstdint>
struct IDXGISwapChain;

namespace bvr::d3d11_hook {

// Discovers the game's IDXGISwapChain vtable via a throwaway device/swapchain
// (kiero technique) and hooks Present + ResizeBuffers with MinHook. The game's
// own swapchain shares the vtable, so the hooks fire on its frames.
//
// If the game is running its D3D9 renderer instead, Present simply never
// fires — the log will show "installed" but no "first Present" line.
bool install();
// Asylum: process a completed 9On12 game frame without an additional desktop Present.
void process_bridge_frame(IDXGISwapChain* frame);
// P4: as above, with `mid` run right after the frame start (before anything that needs the picture)
void process_bridge_frame_mid(IDXGISwapChain* frame, void (*mid)());

// Lifetime Present count (telemetry: presents-per-frame-root ratios etc.).
uint64_t present_count();

// Thread id observed on the most recent Present (telemetry: single- vs
// multi-threaded render attribution - session 26, BS2 substrate work).
uint32_t last_present_tid();

// AC4VR WINLIVE (2026-11-28): a game hook run inside the ResizeBuffers detour BEFORE the real call. It may drop the game side's
// back-buffer references and change the size passed on (width / height in, out). Null = unchanged behaviour.
using PreResizeHook = void (*)(IDXGISwapChain* sc, unsigned& width, unsigned& height);
void set_pre_resize_hook(PreResizeHook fn);
// The game hook after the real call (hr = its result).
using PostResizeHook = void (*)(IDXGISwapChain* sc, unsigned width, unsigned height, long hr);
void set_post_resize_hook(PostResizeHook fn);

} // namespace bvr::d3d11_hook
