#pragma once
namespace bvr::ac4::fx {
bool install();                  // before the game creates its device (shader creation hooks)
bool command(const char* args);  // aa fx flare on|off, aa fx drops on|off  (on = removed)
void status();
bool removed(int kind);          // 0 lens flare, 1 lens raindrops
void set_removed(int kind, bool on);
unsigned take_menu_text_draws(); unsigned take_menu_panel_draws();   // MAPSHAPE: panel draws (vs 9805599B + ps 6103591D) since the last call   // MENUTEXT: distance-field text draws (vs 2FF7CEC1 + ps 5A4943EE) since the last call
}
