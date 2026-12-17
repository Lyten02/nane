#include "images.hpp"
#include <windows.h>
#include <SDL3/SDL.h>
#include <fstream>

namespace nane::team {
namespace {
using Surface = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;
struct Clipboard {
    Clipboard() { require(OpenClipboard(nullptr) != FALSE, "Clipboard busy. Try again."); }
    ~Clipboard() noexcept { CloseClipboard(); }
    Clipboard(const Clipboard&) = delete;
    Clipboard& operator=(const Clipboard&) = delete;
};
struct Screen {
    HDC dc = GetDC(nullptr);
    ~Screen() noexcept {
        if (dc) ReleaseDC(nullptr, dc);
    }
    Screen() = default;
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;
};
bool valid_size(std::uint32_t w, std::uint32_t h) noexcept {
    return w && h && w <= 8192 && h <= 8192 && w * h <= 16777216;
}
Surface decode(std::span<const unsigned char> bytes) {
    constexpr std::array<unsigned char, 8> magic{137, 80, 78, 71, 13, 10, 26, 10};
    require(bytes.size() >= 33 && std::ranges::equal(magic, bytes.first(8)) &&
                std::memcmp(bytes.data() + 12, "IHDR", 4) == 0,
            "Invalid PNG header");
    auto number = [&](int i) {
        std::uint32_t value;
        std::memcpy(&value, bytes.data() + i, 4);
        return SDL_Swap32BE(value);
    };
    require(valid_size(number(16), number(20)), "PNG exceeds 16 megapixels or 8192 pixels per side");
    Surface result(SDL_LoadPNG_IO(SDL_IOFromConstMem(bytes.data(), bytes.size()), true), SDL_DestroySurface);
    require(bool(result), "PNG decode failed");
    return result;
}
Surface bitmap_image(HBITMAP bitmap);
Surface clipboard_image() {
    Clipboard clip;
    const auto png = RegisterClipboardFormatW(L"PNG");
    if (png)
        if (auto h = GetClipboardData(png)) {
            const auto size = GlobalSize(h);
            if (size > 0 && size <= (80U << 20)) {
                const auto release = [h](const unsigned char*) noexcept { GlobalUnlock(h); };
                std::unique_ptr<const unsigned char, decltype(release)> data(
                    static_cast<const unsigned char*>(GlobalLock(h)), release);
                if (data) return decode({data.get(), size});
            }
        }
    // Windows synthesizes CF_BITMAP from CF_DIB/CF_DIBV5 (including Snipping Tool).
    return bitmap_image(static_cast<HBITMAP>(GetClipboardData(CF_BITMAP)));
}
Surface bitmap_image(HBITMAP bitmap) {
    BITMAP info{};
    if (!bitmap || !GetObjectW(bitmap, sizeof(info), &info))
        throw std::runtime_error("Copy an image to the clipboard first");
    require(valid_size(info.bmWidth, info.bmHeight), "Screenshot exceeds 16 megapixels or 8192 pixels per side");
    BITMAPINFO format{};
    format.bmiHeader = {sizeof(BITMAPINFOHEADER), info.bmWidth, -info.bmHeight, 1, 32, BI_RGB};
    Surface image(SDL_CreateSurface(info.bmWidth, info.bmHeight, SDL_PIXELFORMAT_BGRX32), SDL_DestroySurface);
    Screen screen;
    require(image && screen.dc && image->pitch == info.bmWidth * 4 &&
                GetDIBits(screen.dc, bitmap, 0, info.bmHeight, image->pixels, &format, DIB_RGB_COLORS) ==
                    info.bmHeight,
            "Cannot read clipboard bitmap");
    return image;
}
} // namespace
static std::vector<unsigned char> encode(const Surface& surface) {
    std::unique_ptr<SDL_IOStream, decltype(&SDL_CloseIO)> io(SDL_IOFromDynamicMem(), SDL_CloseIO);
    require(io && SDL_SavePNG_IO(surface.get(), io.get(), false), "PNG encoding failed");
    const auto size = SDL_GetIOSize(io.get());
    require(size > 0 && size <= (80U << 20) && SDL_SeekIO(io.get(), 0, SDL_IO_SEEK_SET) == 0, "Invalid PNG size");
    std::vector<unsigned char> bytes(static_cast<size_t>(size));
    require(SDL_ReadIO(io.get(), bytes.data(), bytes.size()) == bytes.size(), "Cannot read encoded PNG");
    return bytes;
}
std::vector<unsigned char> clipboard_png(void* private_bitmap) {
    return encode(private_bitmap ? bitmap_image(static_cast<HBITMAP>(private_bitmap)) : clipboard_image());
}

static Surface load(const Store& store, const std::string& name) {
    const auto path = store.image(name);
    const auto size = fs::file_size(path);
    require(size <= (80U << 20), "PNG too large");
    std::vector<unsigned char> bytes(static_cast<size_t>(size));
    std::ifstream input(path, std::ios::binary);
    require(bool(input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))),
            "Missing screenshot");
    return decode(bytes);
}

std::vector<unsigned char> sketch_png(const Item& item, const Store& store) {
    // Rasterize only on a committed sketch change. No renderer or GPU readback
    // is needed to inspect a Canvas from an agent or CI checkout.
    const float aspect = item.context.value("aspect", 1.77778F);
    const int w = std::max(1, static_cast<int>(std::min(1200.F, 1200.F * aspect)));
    const int h = std::max(1, static_cast<int>(static_cast<float>(w) / aspect));
    Surface surface(SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32), SDL_DestroySurface);
    require(surface && SDL_FillSurfaceRect(surface.get(), nullptr, SDL_MapSurfaceRGB(surface.get(), 26, 33, 44)),
            "Cannot create Canvas preview");
    if (!item.background.empty()) {
        const auto bg = load(store, item.background);
        require(SDL_BlitSurfaceScaled(bg.get(), nullptr, surface.get(), nullptr, SDL_SCALEMODE_LINEAR),
                "Cannot scale Canvas background");
    }
    const float width = float(w - 1), height = float(h - 1);
    for (const auto& s : item.strokes) {
        const auto color = SDL_MapSurfaceRGB(surface.get(), static_cast<Uint8>(s.color),
                                             static_cast<Uint8>(s.color >> 8), static_cast<Uint8>(s.color >> 16));
        const int r = std::max(1, static_cast<int>(s.width * width / 1800.F));
        auto previous = s.points.front();
        for (const auto& p : s.points) {
            const float dx = (p[0] - previous[0]) * width, dy = (p[1] - previous[1]) * height;
            const int count = std::max(1, static_cast<int>(std::ceil(std::max(std::abs(dx), std::abs(dy)))));
            for (int n = 0; n <= count; ++n) {
                const float t = float(n) / float(count);
                const int x = static_cast<int>(previous[0] * width + dx * t),
                          y = static_cast<int>(previous[1] * height + dy * t);
                const SDL_Rect rect{x - r, y - r, 2 * r + 1, 2 * r + 1};
                require(SDL_FillSurfaceRect(surface.get(), &rect, color), "Cannot draw Canvas stroke");
            }
            previous = p;
        }
    }
    return encode(surface);
}
ImTextureID preview(Frame& frame, const Store& store, const std::string& name, float& aspect) {
    if (const auto id = frame.preview(frame.host, name.c_str(), 0, 0, nullptr)) return id;
    const auto source = load(store, name);
    Surface img(SDL_ConvertSurface(source.get(), SDL_PIXELFORMAT_RGBA32), SDL_DestroySurface);
    require(img && img->pitch == img->w * 4, "Cannot read screenshot pixels");
    aspect = static_cast<float>(img->w) / static_cast<float>(img->h);
    const auto id =
        frame.preview(frame.host, name.c_str(), img->w, img->h, static_cast<unsigned char*>(img->pixels));
    require(id != 0, "Screenshot upload failed");
    return id;
}
} // namespace nane::team
