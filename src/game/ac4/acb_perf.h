#pragma once
#include <windows.h>

// ACBVR PERF AUDIT P1 (2026-11-20, JJ: frame rate "pretty abysmal"; notes/PERF_AUDIT.md, ACB_PLAN.md TEST PLAN P1).
// Instruments only - nothing here changes what the game draws.
//  - STAGE LEDGER (playbook 19 "three ledgers", PERF-006): per eye frame, wall ms of
//      gap     = our previous Present returned -> this eye's scene starts (game update, jobs, anything that waits there)
//      submit  = scene start -> the game's D3D9 Present (the engine's draw submission + our draw hooks)
//      present = our Present work (copy, HUD, XR hand-off incl. the DLSS helper wait, desktop Present)
//    plus the pair period and the render thread's own CPU use. One "[acb perf]" line per 5 s heartbeat.
//  - WAIT LEDGER: exact time the game spends in D3D9 calls that make the CPU wait for the GPU (occlusion / event query
//    GetData, GetRenderTargetData), per eye frame.
//  - PROF (`aa prof <s> [tid..]`): x86 sampling profiler (no .pdata on x86: return addresses are found by scanning the
//    stack for code addresses that follow a CALL). Weighted by CPU cycles AND by wall samples, per module and per
//    function; acbvr.dll named from its PDB. Report: %LOCALAPPDATA%\ACBVR\captures\prof_<tick>.txt.
// Off (`aa perf off`) = one relaxed atomic load per hook call.
namespace bvr::acb::perf {

double now_ms();
bool on();
void frame_begin(int eye);     // hud9::begin_eye: the eye's scene starts (eye -1 left, +1 right, 0 flat)
void d3d_call();               // a game D3D9 call (SetRenderTarget / depth); the render thread's first one after Present starts its frame
void present_enter(int eye);   // our D3D9 Present hook entered (native::present_eye())
void present_exit(int eye);    // our D3D9 Present hook about to return

enum Wait { kOccGetData, kEventGetData, kRtData, kJobWait, kDrainColour, kDrainDepth, kDlssWait, kWaitCount };   // P2: our own drains + DLSS answer wait   // kJobWait: the render thread asleep in the engine's job-group wait (0xBECBE0 -> 0x411F90)
bool waits_on();
void wait(int kind, double ms, bool notReady);   // any thread; booked to the eye frame in progress

// P4 SPANS: CPU ms of our own steps inside the Present work, per pair (render thread).
enum Span { kSpRenderScene, kSpStockCopy, kSpDlssInput, kSpDlssProcess, kSpComposeHud, kSpFinishLeft, kSpPublishHud, kSpColour, kSpMirror,
            kSpDlssMutexIn, kSpDlssMotion, kSpDlssOutput, kSpDesktopPresent, kSpanCount };
void span(int id, double ms);
struct SpanScope { int id; double t0; explicit SpanScope(int i) : id(i), t0(on() ? now_ms() : 0) {} ~SpanScope() { if (t0 > 0) span(id, now_ms() - t0); } };
bool command(const char* line);   // perf on|off|status|mark <tag> | prof <s> [tid..]
void status();                    // heartbeat

} // namespace bvr::acb::perf
