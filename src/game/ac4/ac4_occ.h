#pragma once
struct IDXGISwapChain;
namespace bvr::ac4::occ {
bool install();                       // device hooks (CreateQuery / CreatePredicate), before the game creates its device
void on_present(IDXGISwapChain* sc);  // first call hooks the context methods (Begin / End / GetData / SetPredication)
bool command(const char* args);       // aa occ 0|1|2
void status();
}
