#include "ModuleThumbnail.h"
#include "ModuleContents.h"

#include <strsafe.h>
#include <wil/resource.h>
#include <wil/result_macros.h>
#include <algorithm>
#include <vector>

namespace {
constexpr COLORREF kBorder = RGB(0xC4, 0xC4, 0xC4);
constexpr COLORREF kBackground = RGB(0xF3, 0xF3, 0xF3);
constexpr COLORREF kHeaders = RGB(0x8A, 0x88, 0x86);
constexpr COLORREF kCode = RGB(0x00, 0x67, 0xC0);
constexpr COLORREF kWritableData = RGB(0xF7, 0xA6, 0x00);
constexpr COLORREF kReadOnlyData = RGB(0x49, 0x82, 0x05);
constexpr COLORREF kChanged = RGB(0xE8, 0x11, 0x23);
constexpr COLORREF kText = RGB(0xFF, 0xFF, 0xFF);

COLORREF ColorOf(const ModuleContents::Entry& section) {
    if (section.characteristics & IMAGE_SCN_MEM_EXECUTE) {
        return kCode;
    }
    if (section.characteristics & IMAGE_SCN_MEM_WRITE) {
        return kWritableData;
    }
    if (section.characteristics & IMAGE_SCN_MEM_READ) {
        return kReadOnlyData;
    }
    return kHeaders;
}

void Fill(HDC dc, const RECT& rect, COLORREF color) {
    const wil::unique_hbrush brush(CreateSolidBrush(color));
    FillRect(dc, &rect, brush.get());
}

// A part of the module in memory, from rva to end, and where the map shows it.
struct Band {
    DWORD rva;
    DWORD end;
    COLORREF color;
    // For sections.
    const std::wstring* name;
    RECT rect = {};

    UINT64 Span() const {
        return end > rva ? end - rva : 1;
    }

    bool Contains(DWORD address) const {
        return address >= rva && address < end;
    }

    // Where address, which the band contains, is in the map.
    int Top(DWORD address) const {
        return rect.top + static_cast<int>((address - rva) * (rect.bottom - rect.top) / Span());
    }
};

// Stacks the bands in area, from the top: each gets minHeight pixels, so that small ones show too, and the rest
// of the height is shared in proportion to their sizes.
void LayOut(std::vector<Band>& bands, const RECT& area, int minHeight) {
    const int height = area.bottom - area.top;
    const int count = static_cast<int>(bands.size());
    minHeight = std::min(minHeight, height / std::max(count, 1));
    const UINT64 spare = height - minHeight * count;
    UINT64 total = 0;
    for (const Band& band : bands) {
        total += band.Span();
    }
    UINT64 before = 0;
    for (int i = 0; i < count; ++i) {
        Band& band = bands[i];
        const int top = area.top + minHeight * i + static_cast<int>(before * spare / total);
        before += band.Span();
        const int bottom = area.top + minHeight * (i + 1) + static_cast<int>(before * spare / total);
        band.rect = { area.left, top, area.right, bottom };
    }
}

// Draws the map on a DIB section, size pixels square, that is transparent outside the card.
wil::unique_hbitmap Draw(const ModuleContents::MemoryMap& map, int size) {
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size; // top-down, so row 0 is the top
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    wil::unique_hbitmap bitmap(CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0));
    const wil::unique_hdc dc(CreateCompatibleDC(nullptr));
    if (!bitmap || !dc) {
        return {};
    }
    const auto selectedBitmap = wil::SelectObject(dc.get(), bitmap.get());

    // A page-shaped card, with the image inside, from its base address at the top.
    const int margin = std::max(1, size / 16);
    const int cardWidth = size * 5 / 8;
    const RECT card = {(size - cardWidth) / 2, margin, (size + cardWidth) / 2, size - margin};
    Fill(dc.get(), card, kBorder);
    RECT inside = card;
    InflateRect(&inside, -1, -1);
    Fill(dc.get(), inside, kBackground);
    const int padding = std::max(1, size / 48);
    InflateRect(&inside, -padding, -padding);

    // The headers, then each section, each up to where the next one starts.
    std::vector<Band> bands;
    std::vector<const ModuleContents::Entry*> sections;
    for (const auto& section : map.sections) {
        sections.push_back(&section);
    }
    std::ranges::sort(sections, {}, &ModuleContents::Entry::rva);
    bands.push_back({ 0, sections.empty() ? map.imageSize : sections.front()->rva, kHeaders, nullptr });
    for (size_t i = 0; i < sections.size(); ++i) {
        const DWORD end = i + 1 < sections.size() ? sections[i + 1]->rva : map.imageSize;
        bands.push_back({ sections[i]->rva, end, ColorOf(*sections[i]), &sections[i]->name });
    }
    LayOut(bands, inside, std::max(2, size / 48));

    // Section names, where they fit.
    const int fontHeight = std::max(8, size / 14);
    const wil::unique_hfont font(CreateFontW(-fontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI"));
    const auto selectedFont = wil::SelectObject(dc.get(), font.get());
    SetBkMode(dc.get(), TRANSPARENT);
    SetTextColor(dc.get(), kText);
    const bool showNames = size >= 64;
    for (const Band& band : bands) {
        // A line of the background between bands that have room for it, so that sections of the same kind show
        // apart.
        RECT fill = band.rect;
        if (fill.bottom - fill.top >= 3) {
            --fill.bottom;
        }
        Fill(dc.get(), fill, band.color);
        if (showNames && band.name && band.rect.bottom - band.rect.top >= fontHeight + 2) {
            RECT text = band.rect;
            text.left += padding * 2;
            DrawTextW(dc.get(), band.name->c_str(), -1, &text,
                DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
    }

    // Changes are only a few bytes, so they get a mark a few pixels high, over everything else and across the card.
    const int markHeight = std::max(2, size / 64);
    for (const auto& change : map.changes) {
        const auto band = std::ranges::find_if(bands, [&](const Band& b) { return b.Contains(change.rva); });
        if (band != bands.end()) {
            const int top = band->Top(change.rva);
            Fill(dc.get(), { card.left + 1, top, card.right - 1, top + markHeight }, kChanged);
        }
    }
    GdiFlush();

    // GDI leaves the alpha channel at 0. Make the card opaque and everything around it transparent (and, as
    // premultiplied alpha requires there, black).
    auto* pixels = static_cast<DWORD*>(bits);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            DWORD& pixel = pixels[y * size + x];
            const POINT point = {x, y};
            pixel = PtInRect(&card, point) ? (pixel | 0xFF000000) : 0;
        }
    }
    return bitmap;
}
} // namespace

HRESULT ModuleThumbnail::RuntimeClassInitialize(const std::wstring& path, void* baseAddress, bool loaded) try {
    path_ = path;
    baseAddress_ = baseAddress;
    loaded_ = loaded;
    return S_OK;
} CATCH_RETURN();

HRESULT ModuleThumbnail::Render(UINT size, HBITMAP* bitmap) const try {
    if (!bitmap) {
        return E_POINTER;
    }
    *bitmap = nullptr;
    if (size == 0 || size > 2048) {
        return E_INVALIDARG;
    }
    const auto map = ModuleContents::ReadMemoryMap(path_, baseAddress_, loaded_);
    if (!map || map->imageSize == 0) {
        return E_FAIL;
    }
    auto drawn = Draw(*map, static_cast<int>(size));
    RETURN_LAST_ERROR_IF(!drawn);
    *bitmap = drawn.release();
    return S_OK;
} CATCH_RETURN();

IFACEMETHODIMP ModuleThumbnail::GetThumbnail(UINT cx, HBITMAP* bitmap, WTS_ALPHATYPE* alphaType) {
    if (!alphaType) {
        return E_POINTER;
    }
    RETURN_IF_FAILED(Render(cx, bitmap));
    *alphaType = WTSAT_ARGB;
    return S_OK;
}

// IExtractImage asks in two steps, like IExtractIcon: first for a name of the image, for caching, with the size
// it wants; then for the image itself.
IFACEMETHODIMP ModuleThumbnail::GetLocation(LPWSTR location, DWORD cchMax, DWORD* priority, const SIZE* size,
    DWORD /*colorDepth*/, DWORD* flags) {
    if (!location || !size || !flags) {
        return E_POINTER;
    }
    size_ = static_cast<UINT>(std::max(0L, std::min(size->cx, size->cy)));
    // The image shows this load of the module.
    RETURN_IF_FAILED(StringCchPrintfW(location, cchMax, L"%s|%p", path_.c_str(), baseAddress_));
    if (priority) {
        *priority = IEIT_PRIORITY_NORMAL;
    }
    // Reading the module takes a moment. Callers that pass IEIFLAG_ASYNC call Extract on a background thread
    // after E_PENDING.
    return (*flags & IEIFLAG_ASYNC) ? E_PENDING : S_OK;
}

IFACEMETHODIMP ModuleThumbnail::Extract(HBITMAP* bitmap) {
    return Render(size_, bitmap);
}
