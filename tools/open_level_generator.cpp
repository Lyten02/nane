#include "open_level.hpp"

#include <charconv>
#include <iostream>
#include <span>
#include <string_view>
#include <vector>

namespace {
template <class T> bool parse_number(const std::filesystem::path& argument, T& value) {
    const auto bytes = argument.u8string();
    const std::string text(bytes.begin(), bytes.end());
    const auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end;
}
std::string utf8(const std::filesystem::path& path) {
    const auto bytes = path.u8string();
    return {bytes.begin(), bytes.end()};
}
constexpr auto usage =
    "nane_open_level --assets <project/assets> --name <name> [--heightmap gray.png]\n"
    "  [--overview color.png] [--detail tile.png] [--seed N] [--samples N]\n"
    "  [--size metres] [--relief metres] [--tile-size metres] [--fade-start metres] [--fade-end metres]\n";

// Arguments exclude the program name. On success `generated` holds the new scene file.
int run(std::span<const std::filesystem::path> args, std::filesystem::path& generated) {
    nane::OpenLevelSettings s;
    std::filesystem::path root, scene;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string key = utf8(args[i]);
        if (key == "--help") {
            std::cout << usage;
            return 0;
        }
        if (++i == args.size()) {
            std::cerr << usage;
            return 2;
        }
        const std::filesystem::path& value = args[i];
        if (key == "--assets")
            root = value;
        else if (key == "--name")
            s.name = utf8(value);
        else if (key == "--heightmap")
            s.heightmap = value;
        else if (key == "--overview")
            s.overview = value;
        else if (key == "--detail")
            s.detail = value;
        else if (!((key == "--seed" && parse_number(value, s.seed)) ||
                   (key == "--samples" && parse_number(value, s.samples)) ||
                   (key == "--size" && parse_number(value, s.width_m)) ||
                   (key == "--relief" && parse_number(value, s.relief_m)) ||
                   (key == "--tile-size" && parse_number(value, s.detail_period_m)) ||
                   (key == "--fade-start" && parse_number(value, s.fade_start_m)) ||
                   (key == "--fade-end" && parse_number(value, s.fade_end_m)))) {
            std::cerr << "Invalid argument: " << key << " " << utf8(value) << '\n';
            return 2;
        }
    }
    if (root.empty()) {
        std::cerr << usage;
        return 2;
    }
    std::string error;
    if (!nane::generate_open_level(root, s, scene, error)) {
        std::cerr << error << '\n';
        return 1;
    }
    generated = root / scene;
    return 0;
}
} // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    const std::vector<std::filesystem::path> args(argv + 1, argv + argc);
    std::filesystem::path generated;
    const int code = run(args, generated);
    if (!generated.empty()) std::wcout << generated.wstring() << L'\n';
    return code;
}
#else
int main(int argc, char** argv) {
    const std::vector<std::filesystem::path> args(argv + 1, argv + argc);
    std::filesystem::path generated;
    const int code = run(args, generated);
    if (!generated.empty()) std::cout << generated.native() << '\n';
    return code;
}
#endif
