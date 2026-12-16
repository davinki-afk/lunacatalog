#include "shell_pane.h"

#include <uxtheme.h>
#include <algorithm>
#include <cstdlib>
#include <cstdio>

namespace luna {
namespace {

std::string ReadRules(HMODULE module) {
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(1), L"UIFILE");
    if (!resource) return {};
    const auto handle = LoadResource(module, resource);
    const auto bytes = handle ? static_cast<const BYTE*>(LockResource(handle)) : nullptr;
    const auto size = SizeofResource(module, resource);
    if (!bytes || size < 2 || size > 512 * 1024) return {};

    const bool bom = bytes[0] == 255 && bytes[1] == 254;
    const bool wide = bom || (bytes[0] && !bytes[1]);
    std::string result;
    for (DWORD i = bom ? 2 : 0; i + (wide ? 1 : 0) < size; i += wide ? 2 : 1) {
        const auto c = bytes[i];
        if (wide && bytes[i + 1]) continue;
        if (c > ' ' && c != '"' && c != '\'')
            result += c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
    }
    for (auto start = result.find("/*"); start != std::string::npos; start = result.find("/*", start)) {
        const auto end = result.find("*/", start + 2);
        result.erase(start, end == std::string::npos ? end : end + 2 - start);
    }
    return result;
}

std::string Section(const std::string& ui, const char* name) {
    const std::string tag = std::string("<styleresid=") + name + ">";
    const auto start = ui.find(tag);
    if (start == std::string::npos) return {};
    const auto text = start + tag.size();
    return ui.substr(text, ui.find("</style>", text) - text);
}

std::string Property(const std::string& rules, const char* selector, const char* name) {
    const std::string field = std::string(name) + ':';
    for (size_t start = 0; start < rules.size();) {
        const auto open = rules.find('{', start);
        if (open == std::string::npos) break;
        const auto close = rules.find('}', open + 1);
        if (close == std::string::npos) break;
        if (rules.compare(start, open - start, selector) == 0) {
            for (size_t i = open + 1; i < close;) {
                const auto end = (std::min)(rules.find(';', i), close);
                if (rules.compare(i, field.size(), field) == 0)
                    return rules.substr(i + field.size(), end - i - field.size());
                i = end + 1;
            }
        }
        start = close + 1;
    }
    return {};
}

COLORREF Color(const std::string& value, bool gradient = false) {
    if (value == "white") return RGB(255, 255, 255);
    if (value == "black") return RGB(0, 0, 0);
    if (value.size() == 7 && value[0] == '#') {
        char* end = nullptr;
        const auto color = std::strtoul(value.c_str() + 1, &end, 16);
        if (!*end) return RGB(color >> 16, color >> 8, color);
    }
    int a = 255, r = 0, g = 0, b = 0;
    const bool argb = value.compare(0, 5, "argb(") == 0;
    const int count = argb ? std::sscanf(value.c_str(), "argb(%3d,%3d,%3d,%3d)", &a, &r, &g, &b) :
                             std::sscanf(value.c_str(), "rgb(%3d,%3d,%3d)", &r, &g, &b);
    if (count != (argb ? 4 : 3) || (!gradient && a == 0) ||
        r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255) return CLR_INVALID;
    return RGB(r, g, b);
}

bool Insets(const std::string& value, int dpi, RECT& out) {
    out = {};
    if (value.compare(0, 5, "rect(") != 0) return false;
    const char* next = value.c_str() + 5;
    RECT rect = {};
    for (auto side : {&rect.left, &rect.top, &rect.right, &rect.bottom}) {
        char* end = nullptr;
        const auto n = std::strtol(next, &end, 10);
        if (end == next || n < 0 || n > 100) return false;
        const bool scale = end[0] == 'r' && end[1] == 'p';
        if (scale) end += 2;
        if (*end != (side == &rect.bottom ? ')' : ',')) return false;
        *side = scale ? MulDiv(n, dpi, 96) : n;
        next = end + 1;
    }
    out = rect;
    return true;
}

}

ShellPane::Background::~Background() {
    if (image_) DeleteObject(image_);
}

void ShellPane::Background::Load(HMODULE module, const std::string& value) {
    if (image_) DeleteObject(image_);
    image_ = nullptr;
    size_ = {};
    first_ = Color(value);
    last_ = CLR_INVALID;
    alpha_ = false;
    vertical_ = true;
    key_ = RGB(255, 0, 255);

    if (value.compare(0, 9, "gradient(") == 0) {
        const auto split = value.find("),", 9);
        if (split == std::string::npos) return;
        const auto end = value.find("),", split + 2);
        if (end == std::string::npos) return;
        first_ = Color(value.substr(9, split - 8), true);
        last_ = Color(value.substr(split + 2, end - split - 1), true);
        vertical_ = std::atoi(value.c_str() + end + 2) != 0;
    }
    if (!module || value.compare(0, 6, "rcbmp(") != 0) return;
    char* end = nullptr;
    const auto id = std::strtol(value.c_str() + 6, &end, 10);
    if (*end != ',' || id <= 0 || id > 65535) return;
    std::strtol(end + 1, &end, 10);
    if (*end != ',') return;
    const std::string rest(end + 1);
    const auto key = Color(rest.substr(0, rest.find(',')));
    if (key != CLR_INVALID) key_ = key;
    else if (rest.find_first_not_of("0123456789") == rest.find(','))
        key_ = static_cast<COLORREF>(std::strtoul(rest.c_str(), nullptr, 10));
    auto bitmap = static_cast<HBITMAP>(LoadImageW(module, MAKEINTRESOURCEW(id), IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
    BITMAP bits = {};
    if (!bitmap) return;
    if (!GetObjectW(bitmap, sizeof(bits), &bits) || bits.bmWidth <= 0 || bits.bmHeight <= 0 ||
        bits.bmWidth > 4096 || bits.bmHeight > 4096) {
        DeleteObject(bitmap);
        return;
    }
    image_ = bitmap;
    size_ = {bits.bmWidth, bits.bmHeight};
    if (bits.bmBitsPixel == 32 && bits.bmBits) {
        bool straight = false;
        for (LONG y = 0; y < bits.bmHeight; ++y) {
            for (LONG x = 0; x < bits.bmWidth; ++x) {
                const auto pixel = static_cast<BYTE*>(bits.bmBits) + y * bits.bmWidthBytes + x * 4;
                alpha_ = alpha_ || pixel[3] != 0;
                straight = straight || (pixel[3] && (std::max)({pixel[0], pixel[1], pixel[2]}) > pixel[3]);
            }
        }
        if (alpha_) {
            for (LONG y = 0; y < bits.bmHeight; ++y) {
                for (LONG x = 0; x < bits.bmWidth; ++x) {
                    auto pixel = static_cast<BYTE*>(bits.bmBits) + y * bits.bmWidthBytes + x * 4;
                    if (straight || !pixel[3])
                        for (int c = 0; c < 3; ++c) pixel[c] = (pixel[c] * pixel[3] + 127) / 255;
                }
            }
        }
    }
}

bool ShellPane::Background::Draw(HDC dc, const RECT& rect, bool header) const {
    const int width = rect.right - rect.left, height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) return false;
    if (image_) {
        const auto memory = CreateCompatibleDC(dc);
        if (!memory) return false;
        const auto old = SelectObject(memory, image_);
        bool painted = false;
        if (old && old != HGDI_ERROR) {
            const auto paint = [&](int dst, int dstWidth, int src, int srcWidth) {
                if (alpha_) {
                    const BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                    return AlphaBlend(dc, dst, rect.top, dstWidth, height, memory, src, 0, srcWidth, size_.cy, blend);
                }
                return TransparentBlt(dc, dst, rect.top, dstWidth, height, memory, src, 0, srcWidth, size_.cy, key_);
            };
            const int edge = header ? (std::min)({4, width / 3, static_cast<int>(size_.cx / 3)}) : 0;
            painted = paint(rect.left + edge, width - 2 * edge, edge, size_.cx - 2 * edge) != FALSE;
            if (edge) {
                paint(rect.left, edge, 0, edge);
                paint(rect.right - edge, edge, size_.cx - edge, edge);
            }
            SelectObject(memory, old);
        }
        DeleteDC(memory);
        return painted;
    }
    if (first_ == CLR_INVALID) return false;
    if (last_ == CLR_INVALID) {
        SetDCBrushColor(dc, first_);
        return FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH))) != 0;
    }
    const auto vertex = [](LONG x, LONG y, COLORREF color) {
        return TRIVERTEX{x, y, static_cast<COLOR16>(GetRValue(color) << 8),
                         static_cast<COLOR16>(GetGValue(color) << 8), static_cast<COLOR16>(GetBValue(color) << 8), 0};
    };
    TRIVERTEX points[] = {vertex(rect.left, rect.top, first_), vertex(rect.right, rect.bottom, last_)};
    GRADIENT_RECT mesh = {0, 1};
    return GradientFill(dc, points, 2, &mesh, 1, vertical_ ? GRADIENT_FILL_RECT_V : GRADIENT_FILL_RECT_H) != FALSE;
}

void ShellPane::Load(bool enabled, int dpi) {
    HMODULE module = nullptr;
    wchar_t file[MAX_PATH] = {}, scheme[64] = {};
    if (enabled && SUCCEEDED(GetCurrentThemeName(file, ARRAYSIZE(file), scheme, ARRAYSIZE(scheme), nullptr, 0))) {
        const std::wstring path(file);
        const auto slash = path.find_last_of(L"\\/");
        if (slash != std::wstring::npos && scheme[0])
            module = LoadLibraryExW((path.substr(0, slash + 1) + L"Shell\\" + scheme +
                                     L"\\ShellStyle.dll").c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
    }
    const auto ui = module ? ReadRules(module) : std::string();
    const auto paneRules = Section(ui, "taskpane");
    const auto groups = Section(ui, "sectionss");
    const auto links = Section(ui, "sectiontaskss");
    const char* list = "element[id=atom(sectionlist)]";
    const char* tasks = "tasklist[id=atom(tasklist)]";
    const char* hotLabel = "element[id=atom(title)][mousefocused]";
    pane.Load(module, Property(paneRules, list, "background"));
    header.Load(module, Property(groups, "button", "background"));
    body.Load(module, Property(groups, tasks, "background"));
    const char* arrowRules[] = {"element[id=atom(arrow)]", "element[id=atom(arrow)][mousefocused]",
                                "element[id=atom(arrow)][selected]", "element[id=atom(arrow)][selected][mousefocused]"};
    for (size_t i = 0; i < arrows.size(); ++i)
        arrows[i].Load(module, Property(groups, arrowRules[i], "content"));
    title = Color(Property(groups, "button", "foreground"));
    hotTitle = Color(Property(groups, hotLabel, "foreground"));
    link = Color(Property(links, "button", "foreground"));
    hotLink = Color(Property(links, hotLabel, "foreground"));
    paneBorder = Color(Property(paneRules, list, "bordercolor"));
    bodyBorder = Color(Property(groups, tasks, "bordercolor"));
    Insets(Property(paneRules, list, "borderthickness"), dpi, paneEdge);
    Insets(Property(groups, tasks, "borderthickness"), dpi, bodyEdge);
    hasPaneInsets = Insets(Property(paneRules, list, "padding"), dpi, paneInsets);
    hasHeaderInsets = Insets(Property(groups, "button", "padding"), dpi, headerInsets);
    Insets(Property(groups, "button", "borderthickness"), dpi, headerEdge);
    hasBodyInsets = Insets(Property(groups, tasks, "padding"), dpi, bodyInsets);
    RECT margin = {};
    Insets(Property(groups, "expando", "margin"), dpi, margin);
    gap = (std::max)(margin.top, margin.bottom);
    if (module) FreeLibrary(module);
}

}
