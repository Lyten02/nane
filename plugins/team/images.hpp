#pragma once
#include "store.hpp"
#include "team.hpp"

namespace nane::team {
std::vector<unsigned char> clipboard_png(void* private_bitmap);
std::vector<unsigned char> sketch_png(const Item& item, const Store& store);
ImTextureID preview(Frame& frame, const Store& store, const std::string& name, float& aspect);
} // namespace nane::team
