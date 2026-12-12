#pragma once

#include "cooked_model_asset.hpp"
#include "icon_system.hpp"

#include <array>
#include <filesystem>
#include <stop_token>

namespace nane::thumbnails {

inline constexpr unsigned columns = 8;
inline constexpr unsigned capacity = columns * columns;
inline constexpr unsigned side = 96;

struct Request {
    std::uint64_t revision = 0;
    std::filesystem::path root;
    std::vector<std::pair<unsigned, std::filesystem::path>> models;
};

struct Atlas {
    std::uint64_t revision = 0;
    IconRgbaImage pixels;
    std::uint64_t populated = 0;
};

[[nodiscard]] Atlas prepare(const Request& request, std::stop_token stop);

} // namespace nane::thumbnails
