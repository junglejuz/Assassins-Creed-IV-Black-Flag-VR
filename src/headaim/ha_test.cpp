// Offline self-check for ac4vr_headaim.dll: load, init with a fake host, commands, a fake aim turn at the compute site, view, reload.
#include <windows.h>
#include <cstdio>
#include <cmath>
#include "game/ac4/headaim_api.h"
static float g_game[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};   // rows: right, forward (+Y), up
static float g_yawRef = 0;
static bool head(float* q, float* p) { const float y = 0.5f; q[0] = 0; q[1] = std::sin(y / 2); q[2] = 0; q[3] = std::cos(y / 2); p[0] = p[1] = p[2] = 0; return true; }   // head yawed 0.5 rad
static bool yes(unsigned) { return true; }
static bool t() { return true; }
static bool f() { return false; }
static void log(const char* l) { printf("LOG %s\n", l); }
int main() {
    HaHost h{}; h.version = HA_VERSION; h.head = head; h.aim_seen = yes; h.stereo_active = t; h.have_game = t; h.menu_now = f; h.engine_loading = f;
    h.log = log; h.game_matrix = g_game; h.yaw_ref = &g_yawRef; h.settings = L"C:\\nonexistent\\ac4vr.ini";
    for (int round = 0; round < 2; ++round) {
        HMODULE m = LoadLibraryW(L"ac4vr_headaim.dll"); if (!m) { printf("FAIL load %lu\n", GetLastError()); return 1; }
        auto init = (HaInit_t)GetProcAddress(m, "ha_init"); HaPlugin pl{};
        if (!init || !init(&h, &pl) || pl.version != HA_VERSION) { printf("FAIL init\n"); return 1; }
        pl.command("headcam on"); pl.command("headcam layout 0"); pl.command("headcam orbit 2");
        alignas(16) float cs[64] = {}; cs[4] = 10; cs[5] = 20; cs[6] = 1.5f;   // +0x10 position
        cs[8] = 0; cs[9] = 0; cs[10] = 0; cs[11] = 1;                          // +0x20 orientation (identity)
        for (int i = 0; i < 40; ++i) { cs[4] = 10; cs[5] = 20; cs[8] = 0; cs[9] = 0; cs[10] = 0; cs[11] = 1; pl.on_write(cs, 1); pl.on_write(cs, 2); Sleep(10); }
        const float* v = pl.view(g_game);
        printf("round %d: orientation after K turn q = %.3f %.3f %.3f %.3f | pos %.2f %.2f | view changed %d\n", round, cs[8], cs[9], cs[10], cs[11], cs[4], cs[5], v != g_game);
        {   // v19 UNTURN: a camera matrix carrying the K turn (forward = turned quaternion's column 1, pitch on too) must come back to identity
            const float x = cs[8], y = cs[9], z = cs[10], w = cs[11];
            const float c0[3] = {1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w)}, c1[3] = {2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w)}, c2[3] = {2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)};
            float mt[16] = {c0[0], c0[1], c0[2], 0, c1[0], c1[1], c1[2], 0, c2[0], c2[1], c2[2], 0, 5, 6, 7, 1}, mo[16];
            const bool ok = pl.unturn && pl.unturn(mt, mo);
            printf("round %d: unturn %s | forward %.3f %.3f %.3f (want 0 1 0) | right %.3f %.3f %.3f | pos %.0f %.0f %.0f\n", round, ok ? "HIT" : "MISS", mo[4], mo[5], mo[6], mo[0], mo[1], mo[2], mo[12], mo[13], mo[14]);
        }
        pl.command("headcam");
        pl.shutdown();
        { HaHost h1 = h; h1.version = 1; HaPlugin p1{}; init(&h1, &p1); printf("round %d: old host gets unturn: %s\n", round, (p1.unturn || p1.version != 1) ? "YES (BAD)" : "no (ok)"); if (p1.shutdown) p1.shutdown(); }
        FreeLibrary(m);
    }
    printf("DONE\n"); return 0;
}
