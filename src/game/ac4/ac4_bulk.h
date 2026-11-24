#pragma once
namespace bvr::ac4::bulk {
bool install();                  // hooks the per-view bulk traversal 0x914020
bool command(const char* args);  // aa bulk list
}
