#include "platform/thumbnail_provider.h"
#include "core/path.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <wincodec.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace pbfiler::platform {
namespace {

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr &) = delete;
    ComPtr &operator=(const ComPtr &) = delete;

    T *get() const noexcept { return value_; }
    T *operator->() const noexcept { return value_; }

    T **put() noexcept
    {
        reset();
        return &value_;
    }

    void reset() noexcept
    {
        if (value_) {
            value_->Release();
            value_ = nullptr;
        }
    }

private:
    T *value_ = nullptr;
};

class ThreadComApartment {
public:
    ThreadComApartment() noexcept
        : result_(CoInitializeEx(nullptr,
              COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))
    {
    }

    ~ThreadComApartment()
    {
        if (SUCCEEDED(result_)) {
            CoUninitialize();
        }
    }

    bool usable() const noexcept
    {
        // A caller may already have initialized this worker with another
        // apartment model. RPC_E_CHANGED_MODE still means COM is initialized.
        return SUCCEEDED(result_) || result_ == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT result_ = E_FAIL;
};

bool com_is_ready() noexcept
{
    // The owning ThumbnailWorker uses persistent pool threads, so initialize
    // COM once per worker and balance it when that worker exits.
    thread_local ThreadComApartment apartment;
    return apartment.usable();
}

class UniqueBitmap {
public:
    UniqueBitmap() = default;
    ~UniqueBitmap() { reset(); }
    UniqueBitmap(const UniqueBitmap &) = delete;
    UniqueBitmap &operator=(const UniqueBitmap &) = delete;

    HBITMAP get() const noexcept { return value_; }

    HBITMAP *put() noexcept
    {
        reset();
        return &value_;
    }

    void reset() noexcept
    {
        if (value_) {
            DeleteObject(value_);
            value_ = nullptr;
        }
    }

private:
    HBITMAP value_ = nullptr;
};

class UniqueDc {
public:
    UniqueDc() noexcept : value_(CreateCompatibleDC(nullptr)) {}
    ~UniqueDc()
    {
        if (value_) {
            DeleteDC(value_);
        }
    }
    UniqueDc(const UniqueDc &) = delete;
    UniqueDc &operator=(const UniqueDc &) = delete;

    HDC get() const noexcept { return value_; }

private:
    HDC value_ = nullptr;
};

bool checked_pixel_bytes(std::uint32_t width, std::uint32_t height,
                         std::size_t &bytes) noexcept
{
    if (width == 0 || height == 0) {
        return false;
    }
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();
    const auto height_value = static_cast<std::size_t>(height);
    const auto width_value = static_cast<std::size_t>(width);
    if (height_value > maximum / 4
        || width_value > maximum / (height_value * 4)) {
        return false;
    }
    bytes = width_value * height_value * 4;
    return true;
}

ThumbnailPixels bitmap_to_rgba(HBITMAP bitmap, std::stop_token stop)
{
    if (!bitmap || stop.stop_requested()) {
        return {};
    }

    BITMAP native{};
    if (GetObjectW(bitmap, static_cast<int>(sizeof(native)), &native)
            != static_cast<int>(sizeof(native))
        || native.bmWidth <= 0 || native.bmHeight == 0
        || native.bmHeight == std::numeric_limits<LONG>::min()) {
        return {};
    }

    const auto absolute_height = native.bmHeight < 0
        ? -native.bmHeight : native.bmHeight;
    const auto width = static_cast<std::uint32_t>(native.bmWidth);
    const auto height = static_cast<std::uint32_t>(absolute_height);
    std::size_t bytes = 0;
    if (!checked_pixel_bytes(width, height, bytes)) {
        return {};
    }

    std::vector<std::uint8_t> bgra(bytes);
    BITMAPINFO description{};
    description.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    description.bmiHeader.biWidth = native.bmWidth;
    description.bmiHeader.biHeight = -absolute_height; // top-down output
    description.bmiHeader.biPlanes = 1;
    description.bmiHeader.biBitCount = 32;
    description.bmiHeader.biCompression = BI_RGB;

    UniqueDc dc;
    if (!dc.get() || stop.stop_requested()) {
        return {};
    }
    const auto copied = GetDIBits(dc.get(), bitmap, 0,
        static_cast<UINT>(height), bgra.data(), &description, DIB_RGB_COLORS);
    if (copied != static_cast<int>(height) || stop.stop_requested()) {
        return {};
    }

    bool any_alpha = false;
    bool partial_alpha = false;
    bool can_be_premultiplied = true;
    for (std::size_t offset = 0; offset < bgra.size(); offset += 4) {
        const auto alpha = bgra[offset + 3];
        any_alpha = any_alpha || alpha != 0;
        partial_alpha = partial_alpha || (alpha != 0 && alpha != 255);
        if (bgra[offset] > alpha || bgra[offset + 1] > alpha
            || bgra[offset + 2] > alpha) {
            can_be_premultiplied = false;
        }
    }

    ThumbnailPixels result;
    result.width = width;
    result.height = height;
    result.rgba.resize(bytes);
    for (std::size_t offset = 0; offset < bgra.size(); offset += 4) {
        if ((offset & 0xffffu) == 0 && stop.stop_requested()) {
            return {};
        }
        auto blue = static_cast<unsigned int>(bgra[offset]);
        auto green = static_cast<unsigned int>(bgra[offset + 1]);
        auto red = static_cast<unsigned int>(bgra[offset + 2]);
        auto alpha = static_cast<unsigned int>(bgra[offset + 3]);

        // Some GDI bitmaps leave the reserved byte at zero. Shell bitmaps
        // carrying real alpha are normally premultiplied BGRA; convert those
        // to the straight RGBA representation consumed by the core.
        if (!any_alpha) {
            alpha = 255;
        } else if (alpha == 0) {
            red = green = blue = 0;
        } else if (partial_alpha && can_be_premultiplied && alpha < 255) {
            const auto half_alpha = alpha / 2;
            red = std::min(255u, (red * 255u + half_alpha) / alpha);
            green = std::min(255u, (green * 255u + half_alpha) / alpha);
            blue = std::min(255u, (blue * 255u + half_alpha) / alpha);
        }

        result.rgba[offset] = static_cast<std::uint8_t>(red);
        result.rgba[offset + 1] = static_cast<std::uint8_t>(green);
        result.rgba[offset + 2] = static_cast<std::uint8_t>(blue);
        result.rgba[offset + 3] = static_cast<std::uint8_t>(alpha);
    }
    return stop.stop_requested() ? ThumbnailPixels{} : std::move(result);
}

ThumbnailPixels image_from_factory(IShellItemImageFactory &factory,
                                   SIZE requested, SIIGBF flags,
                                   std::stop_token stop)
{
    if (stop.stop_requested()) {
        return {};
    }
    UniqueBitmap bitmap;
    const auto status = factory.GetImage(requested, flags, bitmap.put());
    if (stop.stop_requested() || FAILED(status) || !bitmap.get()) {
        return {};
    }
    return bitmap_to_rgba(bitmap.get(), stop);
}

std::vector<std::uint8_t> draw_icon(HICON icon, ThumbnailSize size, bool white)
{
    UniqueDc dc;
    if (!dc.get()) return {};
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = static_cast<LONG>(size.width);
    info.bmiHeader.biHeight = -static_cast<LONG>(size.height);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void *bits = nullptr;
    UniqueBitmap bitmap;
    *bitmap.put() = CreateDIBSection(dc.get(), &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap.get() || !bits) return {};
    const auto bytes = static_cast<std::size_t>(size.width) * size.height * 4;
    auto *data = static_cast<std::uint8_t *>(bits);
    for (std::size_t i = 0; i < bytes; i += 4) {
        data[i] = data[i + 1] = data[i + 2] = white ? 255 : 0;
        data[i + 3] = 255;
    }
    const auto previous = SelectObject(dc.get(), bitmap.get());
    const bool drawn = DrawIconEx(dc.get(), 0, 0, icon,
        static_cast<int>(size.width), static_cast<int>(size.height), 0, nullptr, DI_NORMAL);
    GdiFlush();
    SelectObject(dc.get(), previous);
    return drawn ? std::vector<std::uint8_t>(data, data + bytes) : std::vector<std::uint8_t>{};
}

struct OwnedIcon {
    HICON handle;
    ~OwnedIcon() { if (handle) DestroyIcon(handle); }
};

ThumbnailPixels icon_pixels(HICON icon, ThumbnailSize size, std::stop_token stop)
{
    auto black = draw_icon(icon, size, false);
    auto white = draw_icon(icon, size, true);
    if (black.empty() || white.empty() || stop.stop_requested()) return {};
    ThumbnailPixels result{size.width, size.height, std::vector<std::uint8_t>(black.size())};
    // Rendering against both backgrounds preserves alpha for legacy mask
    // icons as well as modern alpha icons, without inventing opaque pixels.
    for (std::size_t i = 0; i < black.size(); i += 4) {
        const int transparency = std::max({0, int(white[i]) - black[i],
            int(white[i + 1]) - black[i + 1], int(white[i + 2]) - black[i + 2]});
        const int alpha = 255 - transparency;
        for (int channel = 0; channel < 3; ++channel)
            result.rgba[i + channel] = alpha
                ? static_cast<std::uint8_t>(std::min(255, (int(black[i + 2 - channel]) * 255 + alpha / 2) / alpha)) : 0;
        result.rgba[i + 3] = static_cast<std::uint8_t>(alpha);
    }
    return result;
}

ThumbnailPixels shell_item_icon(const std::filesystem::path &source, ThumbnailSize size,
                                std::stop_token stop)
{
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(path::for_io(source).c_str(), &data);
    const bool folder_link = find != INVALID_HANDLE_VALUE
        && (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        && (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        && data.dwReserved0 == IO_REPARSE_TAG_SYMLINK;
    if (find != INVALID_HANDLE_VALUE) FindClose(find);

    const UINT flags = SHGFI_ICON | SHGFI_SYSICONINDEX | SHGFI_ADDOVERLAYS
        | (folder_link ? SHGFI_LINKOVERLAY : 0)
        | (size.width <= 20 ? SHGFI_SMALLICON : SHGFI_LARGEICON);
    SHFILEINFOW info{};
    PIDLIST_ABSOLUTE pidl = nullptr;
    DWORD_PTR list = 0;
    if (SUCCEEDED(SHParseDisplayName(source.c_str(), nullptr, &pidl, 0, nullptr))) {
        list = SHGetFileInfoW(reinterpret_cast<LPCWSTR>(pidl), 0, &info, sizeof(info), flags | SHGFI_PIDL);
        CoTaskMemFree(pidl);
    }
    if (!list && folder_link) {
        // The target can be offline or too long for a shell extension.
        list = SHGetFileInfoW(L"folder", FILE_ATTRIBUTE_DIRECTORY, &info, sizeof(info),
                              flags | SHGFI_USEFILEATTRIBUTES);
    }
    OwnedIcon decorated{info.hIcon};
    if (!list || !decorated.handle || stop.stop_requested()) return {};
    auto pixels = icon_pixels(decorated.handle, size, stop);
    if (!folder_link || !pixels.valid()) return pixels;

    OwnedIcon base{ImageList_GetIcon(reinterpret_cast<HIMAGELIST>(list), info.iIcon, ILD_TRANSPARENT)};
    if (!base.handle) return pixels;
    const auto plain = icon_pixels(base.handle, size, stop);
    if (!plain.valid()) return pixels;
    for (size_t i = 0; i < pixels.rgba.size(); i += 4) {
        auto *rgb = pixels.rgba.data() + i;
        // Pixels changed by the Shell overlay retain its original artwork.
        if (!rgb[3] || !std::equal(rgb, rgb + 4, plain.rgba.data() + i)) continue;
        const int low = std::min({rgb[0], rgb[1], rgb[2]});
        const int high = std::max({rgb[0], rgb[1], rgb[2]});
        // Give monochrome custom artwork a green midtone too, keeping pure
        // highlights, shadows, transparency and the native badge intact.
        const int chroma = std::max(high - low, std::min(high, 255 - high) / 2);
        rgb[0] = high - chroma * 8 / 9;
        rgb[1] = high - chroma / 5;
        rgb[2] = high - chroma * 2 / 3;
    }
    return pixels;
}

} // namespace

ThumbnailPixels load_thumbnail(const std::filesystem::path &source,
                               ThumbnailSize size,
                               std::stop_token stop) noexcept
{
    try {
        if (stop.stop_requested() || source.empty()
            || size.width == 0 || size.height == 0
            || size.width > static_cast<std::uint32_t>(
                std::numeric_limits<LONG>::max())
            || size.height > static_cast<std::uint32_t>(
                std::numeric_limits<LONG>::max())
            || !com_is_ready()) {
            return {};
        }

        ComPtr<IShellItemImageFactory> factory;
        const auto created = SHCreateItemFromParsingName(source.c_str(), nullptr,
            IID_PPV_ARGS(factory.put()));
        if (stop.stop_requested() || FAILED(created) || !factory.get()) {
            return {};
        }

        const SIZE requested{static_cast<LONG>(size.width),
                             static_cast<LONG>(size.height)};
        auto result = image_from_factory(*factory.get(), requested,
            SIIGBF_THUMBNAILONLY, stop);
        if (result.valid() || stop.stop_requested()) {
            return result;
        }

        // Explicitly request the registered per-item/per-class icon only
        // after thumbnail extraction fails (documents, unknown formats, etc.).
        const auto icon_flags = static_cast<SIIGBF>(
            SIIGBF_ICONONLY | SIIGBF_SCALEUP);
        result = image_from_factory(*factory.get(), requested, icon_flags, stop);
        return stop.stop_requested() ? ThumbnailPixels{} : std::move(result);
    } catch (...) {
        // Shell extensions and allocations are untrusted at this boundary.
        return {};
    }
}

ThumbnailPixels load_bookmark_icon(const std::filesystem::path &source,
                                  ThumbnailSize size, std::stop_token stop) noexcept
{
    try {
        if (stop.stop_requested() || source.empty() || !size.width || !size.height
            || size.width > 4096 || size.height > 4096 || !com_is_ready()) return {};
        ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(factory.put())))) return {};
        ComPtr<IWICBitmapDecoder> decoder;
        if (FAILED(factory->CreateDecoderFromFilename(source.c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnDemand, decoder.put()))) return {};
        UINT count = 0;
        if (FAILED(decoder->GetFrameCount(&count)) || !count) return {};
        // ICO containers may contain multiple resolutions. Select the smallest
        // frame that covers the requested size, otherwise the largest frame.
        UINT selected = 0;
        unsigned long long best = ~0ULL;
        for (UINT i = 0; i < std::min(count, 256u); ++i) {
            ComPtr<IWICBitmapFrameDecode> frame;
            UINT w = 0, h = 0;
            if (FAILED(decoder->GetFrame(i, frame.put()))
                || FAILED(frame->GetSize(&w, &h)) || !w || !h) continue;
            const auto area = static_cast<unsigned long long>(w) * h;
            const auto score = w >= size.width && h >= size.height
                ? area : (1ULL << 63) - area;
            if (score < best) { selected = i; best = score; }
        }
        ComPtr<IWICBitmapFrameDecode> frame;
        UINT width = 0, height = 0;
        if (FAILED(decoder->GetFrame(selected, frame.put()))
            || FAILED(frame->GetSize(&width, &height)) || !width || !height
            || static_cast<unsigned long long>(width) * height > 64000000ULL) return {};
        const auto scale = std::min(double(size.width) / width, double(size.height) / height);
        const UINT out_width = std::max(1u, static_cast<UINT>(width * scale + 0.5));
        const UINT out_height = std::max(1u, static_cast<UINT>(height * scale + 0.5));
        // Interpolate premultiplied pixels to avoid dark/colored fringes, then
        // convert to straight RGBA for Slint's Rgba8Pixel buffer.
        ComPtr<IWICFormatConverter> premultiplied;
        if (FAILED(factory->CreateFormatConverter(premultiplied.put()))
            || FAILED(premultiplied->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return {};
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(factory->CreateBitmapScaler(scaler.put()))
            || FAILED(scaler->Initialize(premultiplied.get(), out_width, out_height,
                WICBitmapInterpolationModeFant))) return {};
        ComPtr<IWICFormatConverter> rgba;
        if (FAILED(factory->CreateFormatConverter(rgba.put()))
            || FAILED(rgba->Initialize(scaler.get(), GUID_WICPixelFormat32bppRGBA,
                WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return {};
        ThumbnailPixels result;
        result.width = out_width; result.height = out_height;
        result.rgba.resize(static_cast<std::size_t>(out_width) * out_height * 4);
        if (stop.stop_requested() || FAILED(rgba->CopyPixels(nullptr, out_width * 4,
                static_cast<UINT>(result.rgba.size()), result.rgba.data()))) return {};
        return result;
    } catch (...) { return {}; }
}

ThumbnailPixels load_file_icon(const std::filesystem::path &source,
                               ThumbnailSize size,
                               std::stop_token stop) noexcept
{
    try {
        if (stop.stop_requested() || source.empty() || size.width == 0 || size.height == 0
            || size.width > static_cast<std::uint32_t>(std::numeric_limits<LONG>::max())
            || size.height > static_cast<std::uint32_t>(std::numeric_limits<LONG>::max())
            || !com_is_ready()) return {};
        if (auto pixels = shell_item_icon(source, size, stop); pixels.valid() || stop.stop_requested())
            return pixels;
        ComPtr<IShellItemImageFactory> factory;
        const auto created = SHCreateItemFromParsingName(source.c_str(), nullptr,
            IID_PPV_ARGS(factory.put()));
        if (stop.stop_requested() || FAILED(created) || !factory.get()) return {};
        const SIZE requested{static_cast<LONG>(size.width), static_cast<LONG>(size.height)};
        const auto flags = static_cast<SIIGBF>(SIIGBF_ICONONLY | SIIGBF_SCALEUP);
        return image_from_factory(*factory.get(), requested, flags, stop);
    } catch (...) {
        return {};
    }
}

ThumbnailPixels load_file_type_icon(const std::filesystem::path &extension,
                                    ThumbnailSize size, std::stop_token stop) noexcept
{
    try {
        if (stop.stop_requested() || !size.width || !size.height
            || size.width > 256 || size.height > 256 || !com_is_ready()) return {};
        SHFILEINFOW info{};
        const auto name = extension.empty() ? std::wstring(L"file") : extension.wstring();
        if (!SHGetFileInfoW(name.c_str(), FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
                SHGFI_USEFILEATTRIBUTES | SHGFI_ICON
                | (size.width <= 16 ? SHGFI_SMALLICON : SHGFI_LARGEICON)) || !info.hIcon) return {};
        OwnedIcon icon{info.hIcon};
        return icon_pixels(icon.handle, size, stop);
    } catch (...) { return {}; }
}

} // namespace pbfiler::platform
