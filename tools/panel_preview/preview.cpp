// AC4VR panel preview (2026-11-26): draws the real in-headset panel (src/game/ac4/ac4_panel_ui.cpp + theme) without the game, with
// sample values, into a 1440 x 1440 picture per section (BMP; tools convert to PNG). Lets the design be reviewed and iterated with
// no headset and no game. usage: ac4_panel_preview.exe <out_dir> [hoverX hoverY]
#include "game/ac4/ac4_panel_ui.hpp"
#include "game/ac4/ac4_panel_theme.hpp"
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_dx11.h>
#include <d3d11.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>

struct Fake : ac4::panel::PanelApi {
    bool b3d = true, lvl = true, l3 = true, afwOn = false, pin = true, rem[2] = {true, true};
    float ws = 1.f, co[6] = {0, 0, -1.f, 0, 0, 0}, hd = 4.f, hw = 5.73f, hu = 0.f, hl = 0.f, tm = 1.2f;
    int next = 3, last = 3, pct = 100, preset = 0, afwM = 2, lens = 1, ms = 1;
    char nt[160] = "PICTURES SAVED";
    bool on3d() override { return b3d; } void set_on3d(bool v) override { b3d = v; } unsigned pairs_per_second() override { return 61; }
    void recentre() override {} bool head_aim() override { return ha; } void set_head_aim(bool v) override { ha = v; } bool ha = true; bool level_horizon() override { return lvl; } void set_level_horizon(bool v) override { lvl = v; }
    bool load_3d() override { return l3; } void set_load_3d(bool v) override { l3 = v; }
    float world_scale() override { return ws; } void set_world_scale(float v) override { ws = v; }
    float cam_offset(int a) override { return co[a]; } void set_cam_offset(int a, float v) override { co[a] = v; }
    int dlss_now() override { return 3; } int dlss_next() override { return next; } int dlss_last() override { return last; }
    void store_picture(int m, int p) override { next = m; pct = p; if (m) last = m; }
    void picture_for(int mode, int p, unsigned& w, unsigned& h) override { static const float f[] = {1.f, .77f, 2.f / 3.f, .58f, .5f}; const float k = mode >= 1 && mode <= 5 ? f[mode - 1] : p * .01f; w = unsigned(2284 * k) & ~1u; h = unsigned(2448 * k) & ~1u; }
    void headset_size(unsigned& w, unsigned& h) override { w = 2284; h = 2448; } void render_size(unsigned& w, unsigned& h) override { w = 1522; h = 1632; }
    int no_dlss_percent() override { return pct; } void set_no_dlss_percent(int v) override { pct = v; }
    int dlss_preset() override { return preset; } void set_dlss_preset(int v) override { preset = v; } int driver_preset() override { return 0; }
    bool afw() override { return afwOn; } void set_afw(bool v) override { afwOn = v; } int afw_mode() override { return afwM; } void set_afw_mode(int v) override { afwM = v; }
    int lens_mode() override { return lens; } void set_lens_mode(int v) override { lens = v; }
    bool cpu_pin() override { return pin; } void set_cpu_pin(bool v) override { pin = v; } int cpu_pin_kind(unsigned* c) override { if (c) *c = 8; return 1; }
    void hud(float& d, float& w, float& u) override { d = hd; w = hw; u = hu; } void set_hud(float d, float w, float u) override { hd = d; hw = w; hu = u; }
    float hud_lower() override { return hl; } void set_hud_lower(float v) override { hl = v; }
    int menu_screen() override { return ms; } void set_menu_screen(int v) override { ms = v; }
    bool removed(int k) override { return rem[k]; } void set_removed(int k, bool v) override { rem[k] = v; }
    float turn_margin() override { return tm; } void set_turn_margin(float v) override { tm = v; }
    void save_pictures() override {} void save_history() override {} const char* build_id() override { return "AC4VR-preview"; }
    const char* rendering_status() override { return "Native stereo - both eyes from one game moment"; }
    void draw_tests() override { ImGui::TextWrapped("(the mod's diagnostic switches appear here)"); static bool x = true; ImGui::Checkbox("example switch", &x); }
    char* note() override { return nt; } double time() override { return 12.5; }
};

static bool save_bmp(const char* path, const unsigned char* bgra, int w, int h, int pitch) {
    FILE* f = nullptr; if (fopen_s(&f, path, "wb") || !f) return false;
    const int row = w * 3, pad = (4 - row % 4) % 4, size = 54 + (row + pad) * h;
    unsigned char hd[54]{'B', 'M'}; auto put = [&](int o, int v) { std::memcpy(hd + o, &v, 4); };
    put(2, size); put(10, 54); put(14, 40); put(18, w); put(22, h); hd[26] = 1; hd[28] = 24; fwrite(hd, 1, 54, f);
    std::vector<unsigned char> line(row + pad);
    for (int y = h - 1; y >= 0; --y) { const unsigned char* s = bgra + y * pitch; for (int x = 0; x < w; ++x) { line[x * 3] = s[x * 4 + 2]; line[x * 3 + 1] = s[x * 4 + 1]; line[x * 3 + 2] = s[x * 4]; } fwrite(line.data(), 1, line.size(), f); }
    fclose(f); return true;
}

int main(int argc, char** argv) {
    const char* out = argc > 1 ? argv[1] : ".";
    const float hx = argc > 3 ? float(atof(argv[2])) : -1.f, hy = argc > 3 ? float(atof(argv[3])) : -1.f;
    const int S = 1440;
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx)) &&
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx))) { std::puts("no D3D11 device"); return 1; }
    D3D11_TEXTURE2D_DESC td{}; td.Width = td.Height = S; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET; ID3D11Texture2D* rt = nullptr; dev->CreateTexture2D(&td, nullptr, &rt);
    ID3D11RenderTargetView* rtv = nullptr; dev->CreateRenderTargetView(rt, nullptr, &rtv);
    D3D11_TEXTURE2D_DESC sd = td; sd.BindFlags = 0; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; ID3D11Texture2D* st = nullptr; dev->CreateTexture2D(&sd, nullptr, &st);

    ImGui::CreateContext(); ImGuiIO& io = ImGui::GetIO(); io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
    ac4::panel_theme::apply(io);
    ImGui_ImplDX11_Init(dev, ctx);
    io.DisplaySize = ImVec2(float(S), float(S)); io.DeltaTime = 1.f / 60;
    Fake api;
    if (std::getenv("PV_AFW")) api.afwOn = true;   // PANELFIT: worst case of PICTURE (AFW's extra row)
    if (argc > 2 && !std::strcmp(argv[2], "nav")) {   // NAVTEST: D-pad down step by step through every section, log where the cursor lands
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        auto frame = [&](int req) { ImGui_ImplDX11_NewFrame(); ImGui::NewFrame(); ac4::panel::draw(api, 0, req); ImGui::Render(); ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData()); };
        const int only = argc > 3 ? atoi(argv[3]) : -1;   // one section per run: no presses carried over from the previous section
        for (int tab = 0; tab < ac4::panel::section_count(); ++tab) {
            if (only >= 0 && tab != only) continue;
            ImGuiContext& g = *ImGui::GetCurrentContext();
            frame(tab); std::printf("tab %d settle -1 nav %08X\n", tab, g.NavId); for (int i = 0; i < 4; ++i) { frame(-1); std::printf("tab %d settle %d nav %08X y %.0f\n", tab, i, g.NavId, g.NavWindow ? g.NavWindow->NavRectRel[0].Min.y : 0.f); }
            ImGuiID last = 0; int same = 0;
            for (int step = 0; step < 40; ++step) {
                ImGuiWindow* w = g.NavWindow; const ImRect r = w ? w->NavRectRel[0] : ImRect();
                std::printf("tab %d step %2d nav %08X win %s y %.0f-%.0f x %.0f scroll %.0f of %.0f\n", tab, step, g.NavId, w ? w->Name : "-", r.Min.y, r.Max.y, r.Min.x, w ? w->Scroll.y : 0.f, w ? w->ScrollMax.y : 0.f);
                if (g.NavId == last) { if (++same >= 3) break; } else same = 0; last = g.NavId;
                io.AddKeyEvent(ImGuiKey_GamepadDpadDown, true); frame(-1); io.AddKeyEvent(ImGuiKey_GamepadDpadDown, false); frame(-1); frame(-1);
            }
        }
        ImGui_ImplDX11_Shutdown(); ImGui::DestroyContext(); return 0;
    }
    for (int tab = 0; tab < ac4::panel::section_count(); ++tab) {
        for (int frame = 0; frame < 4; ++frame) {   // a few frames: layout, focus and fonts settle
            io.AddMousePosEvent(hx, hy);
            if (argc > 4 && frame >= 1) io.AddMouseWheelEvent(0.f, float(atof(argv[4])));   // [wheel]: scroll the card under the hover point
            ImGui_ImplDX11_NewFrame(); ImGui::NewFrame();
            ac4::panel::draw(api, 0, frame == 0 ? tab : -1);
            ImGui::Render();
            const float clear[4] = {0, 0, 0, 1}; ctx->OMSetRenderTargets(1, &rtv, nullptr); ctx->ClearRenderTargetView(rtv, clear);
            D3D11_VIEWPORT vp{0, 0, float(S), float(S), 0, 1}; ctx->RSSetViewports(1, &vp);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
        ctx->CopyResource(st, rt); D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            char path[512]; std::snprintf(path, sizeof path, "%s\\panel_%d.bmp", out, tab);
            std::printf("%s %s\n", path, save_bmp(path, static_cast<unsigned char*>(m.pData), S, S, int(m.RowPitch)) ? "ok" : "FAILED");
            ctx->Unmap(st, 0);
        }
    }
    ImGui_ImplDX11_Shutdown(); ImGui::DestroyContext();
    return 0;
}
