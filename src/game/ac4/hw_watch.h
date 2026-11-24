#pragma once
#include <cstdint>
// Hardware read/write watch (debug register DR0 on every game thread), ported from SWBF2VR probe.cpp
// (memory hw-read-watch-finds-readers): logs each distinct instruction that touches a field, with its registers
// and the FC3 return addresses found on its stack. Test tool: finds which engine code reads a value (M2: the code
// that aims the player's shots).
namespace hw_watch {
// Arms DR0 on `address` (4 bytes, 4-aligned; writeOnly = writes only). Clears the site list. Returns threads armed.
int arm(uintptr_t address, bool writeOnly, const char* label, uintptr_t address2 = 0); // DR0 (+ DR1)
int disarm();
// Range of the engine module for the stack scan.
void set_module(uintptr_t base, uintptr_t size);
// Guard-page watch: logs every distinct (instruction, offset) touching [start, start+length) (and the same range at
// start2), any thread. Heavy: arm only for a few seconds.
int guard_arm(uintptr_t start, uintptr_t length, const char* label, uintptr_t start2 = 0);
void guard_disarm(bool log = true);
}

