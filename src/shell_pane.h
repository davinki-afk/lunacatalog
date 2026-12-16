#pragma once

#include <windows.h>
#include <array>
#include <string>

namespace luna {

class ShellPane {
public:
    class Background {
    public:
        Background() = default;
        Background(const Background&) = delete;
        Background& operator=(const Background&) = delete;
        ~Background();

        void Load(HMODULE module, const std::string& value);
        bool Draw(HDC dc, const RECT& rect, bool header = false) const;
        SIZE Size() const { return size_; }

    private:
        HBITMAP image_ = nullptr;
        SIZE size_ = {};
        COLORREF first_ = CLR_INVALID, last_ = CLR_INVALID, key_ = RGB(255, 0, 255);
        bool alpha_ = false, vertical_ = true;
    };

    void Load(bool enabled, int dpi);
    Background pane, header, body;
    std::array<Background, 4> arrows;
    COLORREF title = CLR_INVALID, hotTitle = CLR_INVALID, link = CLR_INVALID, hotLink = CLR_INVALID;
    COLORREF bodyBorder = CLR_INVALID, paneBorder = CLR_INVALID;
    RECT paneInsets = {}, headerInsets = {}, bodyInsets = {};
    RECT paneEdge = {}, bodyEdge = {}, headerEdge = {};
    int gap = 0;
    bool hasPaneInsets = false, hasHeaderInsets = false, hasBodyInsets = false;
};

}
