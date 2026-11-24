#pragma once
// AC4VR BOOTWATCH: records what every thread waits in while the game shows no picture at start-up (slow ~23 s launches).
namespace bvr::ac4::bootwatch {
void install();       // at our start
void note_present();  // every Present (first one ends the recording)
}
