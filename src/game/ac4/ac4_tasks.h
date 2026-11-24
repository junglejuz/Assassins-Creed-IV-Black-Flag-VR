#pragma once
namespace bvr::ac4::tasks {
bool install();                    // hooks the task graph's run / skip node signals (0xA10330 / 0xA103B0)
void status();                     // HELDRUN counter + census report (when on)
bool command(const char* args);    // aa tasks census on|off | dump | heldrun <name>[,<name>...] | heldrun off
}
