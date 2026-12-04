#pragma once
// Interface between ac4vr.dll (host) and ac4vr_headaim.dll (reloadable head-aim plugin).
#define HA_VERSION 2   // 2 (2026-12-04): HaPlugin.unturn; a v2 plugin fills it only for a v2 host (an old host's struct is shorter)
struct HaHost {
    int version;
    bool (*head)(float* q4, float* p3);   // latest head pose (XR local), false while not tracking
    bool (*aim_seen)(unsigned ms);        // pistol reticle drawn within ms
    bool (*stereo_active)();
    bool (*have_game)();
    bool (*menu_now)();
    bool (*engine_loading)();
    void (*log)(const char* line);
    const float* game_matrix;             // the game camera the eyes are built from (16 floats)
    float* yaw_ref;                        // the head's straight-ahead (radians)
    const wchar_t* settings;              // ac4vr.ini path
    int (*pad_lt)(unsigned* age_ms);      // v16: left trigger (0-255) in the game's own latest pad read, age of that read; -1 = never read
};
struct HaPlugin {
    int version;
    void (*on_write)(float* cs, int site);         // game thread, at the camera system unlock (site 1 copy, 2 compute)
    const float* (*view)(const float* g);         // render thread: camera the eyes are built from
    bool (*command)(const char* args);            // "headcam ..."
    void (*shutdown)();
    void (*on_pad)(int v);                         // v16: the game's own pad-0 read before it acts on it: left trigger | right trigger << 8
    bool (*unturn)(const float* m, float* out);    // v2, ANY thread: m with our head-aim turn taken out (rows 0-2), false = m carries no turn of ours
};
using HaInit_t = bool (*)(const HaHost*, HaPlugin*);
