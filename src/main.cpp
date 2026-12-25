#include "catalog.h"
#include "catalog_cache.h"
#include "description.h"
#include "distribution.h"
#include "shell_pane.h"
#include "../res/settings.h"

#include <commctrl.h>
#include <commdlg.h>
#include <richedit.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <windowsx.h>
#include <wincrypt.h>
#include <uxtheme.h>
#include <vsstyle.h>
#include <vssym32.h>
#include <objidl.h>
#include <gdiplus.h>
#include <process.h>
#include <shlobj.h>
#include <htmlhelp.h>

#include "../res/version.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace {

using namespace luna;

enum Control {
    Back = 100, Refresh, Open, Save, CancelDownload, Exit,
    Categories, Tiles, Builds, ToggleCategories, ExplorerTiles, StoreCards, ViewMenu, Up, Forward, Home, Downloads, DownloadList, DownloadStop, DownloadRetry, DownloadFolder, Install, DeveloperSite, About, Settings, DownloadHistoryMenu, DownloadHistoryRemove, DownloadHistoryClear, QueueDistribution, DownloadStart, AddToDownloads, DownloadPause, CatalogSearch, RunCatalogSearch, CatalogIcons, CatalogList, CatalogDetails, CatalogDetailsLarge, CopyAppLink, Account, ReviewStars, ReviewTextEdit, ReviewSave, ReviewDelete, ReviewSignIn, MyProfile, Notifications, Collections, AddDefaultCollection, PickCollections, CheckUpdates, CheckUpdatesOnStartup, OpenInLunaStore, HelpContents, MenuHeightSpacer, AppAddons
};

constexpr UINT_PTR PollTimer = 1;
constexpr UINT_PTR PaneTimer = 2;
constexpr UINT_PTR CacheMaintenanceTimer = 4;
constexpr UINT_PTR MenuFlagTimer = 5;
constexpr int MenuFlagFrames = 50;
constexpr UINT MenuFlagFrameTime = 40;
constexpr int OffscreenDetailX = -32768;
constexpr size_t ImageBatchSize = 8;
constexpr UINT PaneTextFlags = DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL;

enum class DistributionAction : DWORD { UseType, DownloadOnly, OpenFolder };

struct DistributionLaunch {
    DistributionType type;
    std::wstring file, archivePath;
};

struct InstallerCleanup {
    std::wstring file;
    BY_HANDLE_FILE_INFORMATION identity = {};
    bool msi = false;
};

// These values are persisted in the user settings.
enum class CatalogView : DWORD { Icons = 0, List = 1, Details = 2, DetailsLarge = 3, Tiles = 4, Cards = 5 };

struct CatalogIconList {
    HIMAGELIST images = nullptr;
    std::vector<bool> ready;

    ~CatalogIconList() { if (images) ImageList_Destroy(images); }
};

enum class SearchKind { Apps, Users, Collections };

enum SearchField : DWORD {
    SearchAppTitle = 1u << 0, SearchAppSlogan = 1u << 1, SearchAppDescription = 1u << 2,
    SearchAppRequirements = 1u << 3, SearchAppPlatforms = 1u << 4, SearchAppAuthor = 1u << 5,
    SearchAppPublisher = 1u << 6, SearchAppVersion = 1u << 7, SearchAppReviews = 1u << 8,
    SearchCollectionTitle = 1u << 9, SearchCollectionDescription = 1u << 10, SearchCollectionOwner = 1u << 11,
    SearchUserName = 1u << 12, SearchUserDescription = 1u << 13, SearchUserApps = 1u << 14
};

constexpr DWORD DefaultSearchFields = SearchAppTitle | SearchCollectionTitle | SearchUserName;

struct SearchOption {
    int control;
    SearchField field;
    const wchar_t* russian;
    const wchar_t* english;
};

constexpr SearchOption SearchOptions[] = {
    {IDC_SEARCH_APP_TITLE, SearchAppTitle, L"Название", L"Title"},
    {IDC_SEARCH_APP_SLOGAN, SearchAppSlogan, L"Слоган", L"Tagline"},
    {IDC_SEARCH_APP_DESCRIPTION, SearchAppDescription, L"Описание", L"Description"},
    {IDC_SEARCH_APP_REQUIREMENTS, SearchAppRequirements, L"Требования", L"Requirements"},
    {IDC_SEARCH_APP_PLATFORMS, SearchAppPlatforms, L"Платформы", L"Platforms"},
    {IDC_SEARCH_APP_AUTHOR, SearchAppAuthor, L"Автор", L"Author"},
    {IDC_SEARCH_APP_PUBLISHER, SearchAppPublisher, L"Издатель", L"Publisher"},
    {IDC_SEARCH_APP_VERSION, SearchAppVersion, L"Версия", L"Version"},
    {IDC_SEARCH_APP_REVIEWS, SearchAppReviews, L"Загруженные отзывы", L"Loaded reviews"},
    {IDC_SEARCH_COLLECTION_TITLE, SearchCollectionTitle, L"Название", L"Title"},
    {IDC_SEARCH_COLLECTION_DESCRIPTION, SearchCollectionDescription, L"Описание", L"Description"},
    {IDC_SEARCH_COLLECTION_OWNER, SearchCollectionOwner, L"Автор", L"Author"},
    {IDC_SEARCH_USER_NAME, SearchUserName, L"Имя", L"Username"},
    {IDC_SEARCH_USER_DESCRIPTION, SearchUserDescription, L"Описание профиля", L"Profile description"},
    {IDC_SEARCH_USER_APPS, SearchUserApps, L"Опубликованные приложения", L"Published apps"}
};

struct UserSearchBatch {
    std::shared_ptr<const std::vector<std::pair<int, std::wstring>>> publishedApps;
    std::vector<UserSearchResult> matches;
};

enum class PaneGroup { None, Account, Categories, Details };

struct PaneSlide {
    bool expanded = true;
    double visible = 1.0;
    double from = 1.0;
    DWORD started = 0;
    DWORD duration = 0;

    void Finish() {
        duration = 0;
        visible = expanded ? 1.0 : 0.0;
    }

    void Toggle(DWORD now, DWORD speed) {
        Advance(now);
        expanded = !expanded;
        from = visible;
        started = now;
        duration = static_cast<DWORD>(speed * (expanded ? 1.0 - from : from));
        if (!duration) Finish();
    }

    void Advance(DWORD now) {
        if (!duration) return;
        const DWORD elapsed = now - started;
        if (elapsed >= duration) {
            Finish();
            return;
        }
        const double t = static_cast<double>(elapsed) / duration;
        const double progress = t * t * t * (10.0 + t * (6.0 * t - 15.0));
        visible = from + ((expanded ? 1.0 : 0.0) - from) * progress;
    }
};

struct PreparedTileIcons {
    HIMAGELIST images = nullptr;
    std::unordered_map<std::wstring, int> indices;

    ~PreparedTileIcons() { if (images) ImageList_Destroy(images); }
};

struct Job {
    Handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Handle thread;
    HANDLE downloadRunning = nullptr;
    volatile LONG downloadedKiB = 0;
    volatile LONG downloadPercent = -1;
    std::wstring error;
    std::function<void(const Transfer&)> run;
    std::function<void(const std::wstring&)> finish;
};

unsigned __stdcall RunJob(void* argument) {
    auto& job = *static_cast<Job*>(argument);
    try {
        job.run(Transfer{job.stop.get(), &job.downloadedKiB, &job.downloadPercent, job.downloadRunning});
    } catch (const std::wstring& message) {
        job.error = message;
    } catch (const std::exception&) {
        job.error = Tr(L"Не удалось прочитать данные LunaStore.", L"Could not read LunaStore data.");
    }
    return 0;
}

struct DownloadEntry : DownloadRecord {
    explicit DownloadEntry(DownloadRecord record) : DownloadRecord(std::move(record)) {}
    int icon = 0;
    bool iconRequested = false;
    bool restored = false;
    bool launchRequested = false;
};

struct HomeEntry {
    enum class Kind { Heading, App, More, Message };
    Kind kind;
    App app;
    int category;
    std::wstring text;
    RECT bounds = {};
    HBITMAP image = nullptr;

    bool CanOpen() const { return kind == Kind::App || kind == Kind::More; }
};

struct AlertAppearance {
    const wchar_t* title;
    COLORREF background;
    COLORREF border;
};

AlertAppearance DescribeAlert(DescriptionAlert type) {
    switch (type) {
    case DescriptionAlert::Note: return {Tr(L"Примечание", L"Note"), RGB(187, 222, 251), RGB(41, 98, 255)};
    case DescriptionAlert::Tip: return {Tr(L"Совет", L"Tip"), RGB(195, 244, 211), RGB(0, 100, 0)};
    case DescriptionAlert::Important: return {Tr(L"Важно", L"Important"), RGB(231, 216, 251), RGB(81, 45, 168)};
    case DescriptionAlert::Warning: return {Tr(L"Предупреждение", L"Warning"), RGB(255, 239, 191), RGB(230, 93, 0)};
    case DescriptionAlert::Caution: return {Tr(L"Осторожно", L"Caution"), RGB(255, 204, 204), RGB(230, 0, 0)};
    case DescriptionAlert::None: return {L"", CLR_INVALID, CLR_INVALID};
    }
    return {L"", CLR_INVALID, CLR_INVALID};
}

struct DetailTextBlock {
    DescriptionAlert alert = DescriptionAlert::None;
    HWND control = nullptr;
    bool rich = false;
    bool hasText = false;
    int top = 0;
    int height = 0;
    COLORREF background = CLR_INVALID;
    std::vector<DescriptionLink> links;
};

struct DetailTextSection {
    const wchar_t* title;
    int top = 0;
    std::vector<DetailTextBlock> blocks;
};

class RedrawPause {
public:
    explicit RedrawPause(HWND control) : control_(IsWindowVisible(control) ? control : nullptr) {
        if (control_) SendMessageW(control_, WM_SETREDRAW, FALSE, 0);
    }
    ~RedrawPause() {
        if (!control_) return;
        SendMessageW(control_, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(control_, nullptr, FALSE);
    }
private:
    HWND control_;
};

class PaintBuffer {
public:
    ~PaintBuffer() {
        if (memory_) DeleteDC(memory_);
        if (bitmap_) DeleteObject(bitmap_);
    }

    HDC Begin(HDC screen, const RECT& dirty) {
        const int width = dirty.right - dirty.left;
        const int height = dirty.bottom - dirty.top;
        if (width <= 0 || height <= 0) return screen;
        if (!memory_) memory_ = CreateCompatibleDC(screen);
        if (!memory_) return screen;

        if (width > width_ || height > height_) {
            const int newWidth = (std::max)(width_, (width + 127) / 128 * 128);
            const int newHeight = (std::max)(height_, (height + 127) / 128 * 128);
            const auto bitmap = CreateCompatibleBitmap(screen, newWidth, newHeight);
            if (!bitmap) return screen;
            const auto old = SelectObject(memory_, bitmap);
            if (!old || old == HGDI_ERROR) {
                DeleteObject(bitmap);
                return screen;
            }
            if (bitmap_) DeleteObject(bitmap_);
            bitmap_ = bitmap;
            width_ = newWidth;
            height_ = newHeight;
        }

        saved_ = SaveDC(memory_);
        if (!saved_) return screen;
        SetViewportOrgEx(memory_, -dirty.left, -dirty.top, nullptr);
        if (IntersectClipRect(memory_, dirty.left, dirty.top, dirty.right, dirty.bottom) == ERROR) {
            RestoreDC(memory_, saved_);
            return screen;
        }
        return memory_;
    }

    void Finish() { RestoreDC(memory_, saved_); }

    void Copy(HDC screen, const RECT& dirty, int sourceX, int sourceY) const {
        BitBlt(screen, dirty.left, dirty.top, dirty.right - dirty.left, dirty.bottom - dirty.top,
               memory_, sourceX, sourceY, SRCCOPY);
    }

    void End(HDC screen, HDC source, const RECT& dirty, BYTE opacity = 255) {
        if (source != memory_) return;
        Finish();
        const int width = dirty.right - dirty.left;
        const int height = dirty.bottom - dirty.top;
        if (opacity == 255) {
            BitBlt(screen, dirty.left, dirty.top, width, height, memory_, 0, 0, SRCCOPY);
        } else {
            const BLENDFUNCTION blend = {AC_SRC_OVER, 0, opacity, 0};
            AlphaBlend(screen, dirty.left, dirty.top, width, height, memory_, 0, 0, width, height, blend);
        }
    }

private:
    HDC memory_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    int width_ = 0, height_ = 0, saved_ = 0;
};

class PaintSnapshot {
public:
    void Invalidate() { valid_ = false; }

    template<class Render>
    bool Draw(HDC target, const RECT& destination, UINT state, Render render) {
        const RECT bounds = {0, 0, destination.right - destination.left, destination.bottom - destination.top};
        if (IsRectEmpty(&bounds)) return true;
        if (!valid_ || !EqualRect(&bounds, &bounds_) || state != state_) {
            valid_ = false;
            const auto buffer = buffer_.Begin(target, bounds);
            if (buffer == target) return false;
            render(buffer, bounds);
            buffer_.Finish();
            bounds_ = bounds;
            state_ = state;
            valid_ = true;
        }
        buffer_.Copy(target, destination, 0, 0);
        return true;
    }

private:
    PaintBuffer buffer_;
    RECT bounds_ = {};
    UINT state_ = 0;
    bool valid_ = false;
};

void ChangeText(HWND control, const std::wstring& text) {
    SetWindowTextW(control, text.c_str());
}

COLORREF MixColor(COLORREF base, COLORREF accent, int amount) {
    const auto mix = [amount](int from, int to) { return (from * (100 - amount) + to * amount) / 100; };
    return RGB(mix(GetRValue(base), GetRValue(accent)),
               mix(GetGValue(base), GetGValue(accent)),
               mix(GetBValue(base), GetBValue(accent)));
}

void Gradient(HDC dc, const RECT& rect, COLORREF from, COLORREF to, bool vertical = true) {
    const TRIVERTEX colors[] = {
        {rect.left, rect.top, COLOR16(GetRValue(from) << 8), COLOR16(GetGValue(from) << 8),
         COLOR16(GetBValue(from) << 8), 0},
        {rect.right, rect.bottom, COLOR16(GetRValue(to) << 8), COLOR16(GetGValue(to) << 8),
         COLOR16(GetBValue(to) << 8), 0}
    };
    TRIVERTEX vertices[] = {colors[0], colors[1]};
    GRADIENT_RECT mesh = {0, 1};
    GradientFill(dc, vertices, ARRAYSIZE(vertices), &mesh, 1,
                 vertical ? GRADIENT_FILL_RECT_V : GRADIENT_FILL_RECT_H);
}

HICON ShellIcon(const wchar_t* name, DWORD attributes, bool small) {
    SHFILEINFOW info = {};
    SHGetFileInfoW(name, attributes, &info, sizeof(info), SHGFI_ICON | SHGFI_USEFILEATTRIBUTES |
                  (small ? SHGFI_SMALLICON : SHGFI_LARGEICON));
    return info.hIcon;
}

void PaintBitmap(HDC dc, HBITMAP image, const RECT& rect, bool tinted = false, BYTE opacity = 255) {
    if (!image) return;
    BITMAP size = {};
    if (!GetObjectW(image, sizeof(size), &size)) return;
    if (tinted && size.bmBitsPixel == 32 && size.bmBits) {
        const auto color = GetSysColor(COLOR_HIGHLIGHT);
        constexpr float tint = 0.25f;
        const Gdiplus::ColorMatrix matrix = {{
            {1 - tint, 0, 0, 0, 0},
            {0, 1 - tint, 0, 0, 0},
            {0, 0, 1 - tint, 0, 0},
            {0, 0, 0, opacity / 255.0f, 0},
            {tint * GetRValue(color) / 255, tint * GetGValue(color) / 255,
             tint * GetBValue(color) / 255, 0, 1}
        }};
        Gdiplus::Bitmap bitmap(size.bmWidth, size.bmHeight, size.bmWidthBytes,
                               PixelFormat32bppPARGB, static_cast<BYTE*>(size.bmBits));
        Gdiplus::ImageAttributes attributes;
        attributes.SetColorMatrix(&matrix);
        Gdiplus::Graphics graphics(dc);
        const Gdiplus::Rect target(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
        if (graphics.DrawImage(&bitmap, target, 0, 0, size.bmWidth, size.bmHeight,
                               Gdiplus::UnitPixel, &attributes) == Gdiplus::Ok) return;
    }
    const auto memory = CreateCompatibleDC(dc);
    if (!memory) return;
    const auto old = SelectObject(memory, image);
    if (old && old != HGDI_ERROR) {
        const BLENDFUNCTION blend = {AC_SRC_OVER, 0, opacity, AC_SRC_ALPHA};
        AlphaBlend(dc, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                   memory, 0, 0, size.bmWidth, size.bmHeight, blend);
        SelectObject(memory, old);
    }
    DeleteDC(memory);
}

HBITMAP PictureBitmap(const std::string& bytes, int boxWidth, int boxHeight, double maxScale = 2048,
                     unsigned sourceLimit = 2048, bool pad = true, bool trimIcon = false) {
    if (bytes.empty() || boxWidth <= 0 || boxHeight <= 0) return nullptr;
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!memory) return nullptr;
    auto buffer = GlobalLock(memory);
    if (!buffer) {
        GlobalFree(memory);
        return nullptr;
    }
    memcpy(buffer, bytes.data(), bytes.size());
    GlobalUnlock(memory);
    IStream* stream = nullptr;
    if (FAILED(CreateStreamOnHGlobal(memory, TRUE, &stream))) {
        GlobalFree(memory);
        return nullptr;
    }

    HBITMAP bitmap = nullptr;
    bool decoded = true;
    {
        Gdiplus::Bitmap icon(stream);
        const auto width = icon.GetWidth();
        const auto height = icon.GetHeight();
        if (icon.GetLastStatus() == Gdiplus::Ok && width && height && width <= sourceLimit && height <= sourceLimit) {
            Gdiplus::Rect source(0, 0, static_cast<int>(width), static_cast<int>(height));
            if (trimIcon) {
                Gdiplus::BitmapData data = {};
                if (icon.LockBits(&source, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) == Gdiplus::Ok) {
                    int left = source.Width, top = source.Height, right = 0, bottom = 0;
                    for (int y = 0; y < source.Height; ++y) {
                        const auto row = static_cast<const BYTE*>(data.Scan0) + static_cast<ptrdiff_t>(y) * data.Stride;
                        for (int x = 0; x < source.Width; ++x) {
                            if (row[4 * x + 3] < 16) continue;
                            left = (std::min)(left, x);
                            right = (std::max)(right, x + 1);
                            top = (std::min)(top, y);
                            bottom = y + 1;
                        }
                    }
                    icon.UnlockBits(&data);
                    if (right > left && bottom > top)
                        source = Gdiplus::Rect(left, top, right - left, bottom - top);
                }
            }
            const double scale = (std::min)({static_cast<double>(boxWidth) / source.Width,
                                            static_cast<double>(boxHeight) / source.Height, maxScale});
            const int w = (std::max)(1, static_cast<int>(source.Width * scale));
            const int h = (std::max)(1, static_cast<int>(source.Height * scale));
            if (!pad) {
                boxWidth = w;
                boxHeight = h;
            }
            BITMAPINFO info = {};
            info.bmiHeader.biSize = sizeof(info.bmiHeader);
            info.bmiHeader.biWidth = boxWidth;
            info.bmiHeader.biHeight = -boxHeight;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            void* pixels = nullptr;
            bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
            decoded = bitmap && pixels;
            if (decoded) {
                Gdiplus::Bitmap target(boxWidth, boxHeight, boxWidth * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(pixels));
                Gdiplus::Graphics graphics(&target);
                graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
                graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                const Gdiplus::Rect destination((boxWidth - w) / 2, (boxHeight - h) / 2, w, h);
                Gdiplus::ImageAttributes edges;
                if (trimIcon) edges.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
                if (graphics.DrawImage(&icon, destination, source.X, source.Y, source.Width, source.Height,
                                       Gdiplus::UnitPixel, trimIcon ? &edges : nullptr) != Gdiplus::Ok) {
                    // Destroy the bitmap after GDI+ releases its pixel buffer.
                    decoded = false;
                }
            }
        }
    }
    stream->Release();
    if (!decoded || !bitmap) {
        if (bitmap) DeleteObject(bitmap);
        return nullptr;
    }
    return bitmap;
}

std::wstring EditLines(const std::wstring& text) {
    std::wstring result;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\r') {
            if (i + 1 < text.size() && text[i + 1] == L'\n') ++i;
            result += L"\r\n";
        } else if (text[i] == L'\n') {
            result += L"\r\n";
        } else {
            result += text[i];
        }
    }
    return result;
}

class Window {
public:
    explicit Window(HINSTANCE instance, LanguagePreferences languages)
        : instance_(instance), languagePreferences_(languages) {}
    ~Window() {
        for (auto& job : jobs_) if (job.get() != accountJob_) SetEvent(job->stop.get());
        for (auto& job : jobs_) WaitForSingleObject(job->thread.get(), INFINITE);
        if (cacheOpened_) {
            try { PruneCache(true); }
            catch (const std::wstring&) {
                // Retry cleanup on the next launch.
            }
        }
        for (auto& entry : homeEntries_) if (entry.image) DeleteObject(entry.image);
        if (imageList_) ImageList_Destroy(imageList_);
        if (bannerBitmap_) DeleteObject(bannerBitmap_);
        CloseUserProfile();
        if (userSearchImages_) ImageList_Destroy(userSearchImages_);
        ClearDetailMedia();
        if (richEdit_) FreeLibrary(richEdit_);
        if (folderImages_) ImageList_Destroy(folderImages_);
        if (downloadImages_) ImageList_Destroy(downloadImages_);
        if (downloadProgressTheme_) CloseThemeData(downloadProgressTheme_);
        if (downloadActionsTheme_) CloseThemeData(downloadActionsTheme_);
        if (paneInstallIcon_) DestroyIcon(paneInstallIcon_);
        if (paneWebsiteIcon_) DestroyIcon(paneWebsiteIcon_);
        if (paneAddonsIcon_) DestroyIcon(paneAddonsIcon_);
        if (paneLunaStoreLogo_) DeleteObject(paneLunaStoreLogo_);
        if (paneAccountIcons_) DeleteObject(paneAccountIcons_);
        if (installArrow_) DeleteObject(installArrow_);
        if (installArrowIcon_) DestroyIcon(installArrowIcon_);
        if (reviewDeleteIcon_) DestroyIcon(reviewDeleteIcon_);
        if (toolbarImages_) ImageList_Destroy(toolbarImages_);
        if (hotToolbarImages_) ImageList_Destroy(hotToolbarImages_);
        if (searchImages_) ImageList_Destroy(searchImages_);
        if (hotSearchImages_) ImageList_Destroy(hotSearchImages_);
        if (menuBackground_) DeleteObject(menuBackground_);
        if (menuFlag_) DeleteObject(menuFlag_);
        if (appContextMenu_) DestroyMenu(appContextMenu_);
        if (historyContextMenu_) DestroyMenu(historyContextMenu_);
        if (windowIcon_) DestroyIcon(windowIcon_);
        if (smallWindowIcon_) DestroyIcon(smallWindowIcon_);
        if (font_) DeleteObject(font_);
        if (bold_) DeleteObject(bold_);
        if (underline_) DeleteObject(underline_);
        if (boldUnderline_) DeleteObject(boldUnderline_);
        if (titleFont_) DeleteObject(titleFont_);
        if (ratingFont_) DeleteObject(ratingFont_);
        if (notificationFont_) DeleteObject(notificationFont_);
        if (ratingStars_) DeleteObject(ratingStars_);
        if (sidebarTheme_) CloseThemeData(sidebarTheme_);
        if (treeTheme_) CloseThemeData(treeTheme_);
    }

    HWND Create(int show) {
        WNDCLASSEXW type = {};
        type.cbSize = sizeof(type);
        type.lpfnWndProc = Dispatch;
        type.hInstance = instance_;
        windowIcon_ = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                                   GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
        smallWindowIcon_ = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                                        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
        type.hIcon = windowIcon_ ? windowIcon_ : LoadIconW(nullptr, IDI_APPLICATION);
        type.hIconSm = smallWindowIcon_;
        type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        type.lpszClassName = L"LunaCatalogWindow";
        if (!RegisterClassExW(&type)) return nullptr;
        WNDCLASSW paneType = {};
        paneType.lpfnWndProc = PaneDispatch;
        paneType.hInstance = instance_;
        paneType.hCursor = type.hCursor;
        paneType.lpszClassName = L"LunaCatalogPane";
        if (!RegisterClassW(&paneType)) return nullptr;
        WNDCLASSW homeType = {};
        homeType.style = CS_DBLCLKS;
        homeType.lpfnWndProc = DefWindowProcW;
        homeType.hInstance = instance_;
        homeType.hCursor = type.hCursor;
        homeType.lpszClassName = L"LunaCatalogHome";
        if (!RegisterClassW(&homeType)) return nullptr;
        HDC screen = GetDC(nullptr);
        if (screen) {
            const int dpi = GetDeviceCaps(screen, LOGPIXELSX);
            if (dpi > 0) dpi_ = dpi;
            ReleaseDC(nullptr, screen);
        }
        RECT work = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const auto width = (std::min)(Px(976), static_cast<int>(work.right - work.left) - Px(12));
        const auto height = (std::min)(Px(666), static_cast<int>(work.bottom - work.top) - Px(12));
        const int x = (work.left + work.right - width) / 2;
        const int y = (work.top + work.bottom - height) / 2;
        auto window = CreateWindowExW(0, type.lpszClassName, L"LunaCatalog",
                                     WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x,
                                     y, width, height, nullptr, nullptr, instance_, this);
        if (window) {
            ShowWindow(window, show);
            UpdateWindow(window);
        }
        return window;
    }

    bool RouteDistributionKeys(MSG& message) {
        if (!distributionWindow_ || !IsChild(distributionWindow_, message.hwnd) ||
            message.message != WM_KEYDOWN) return false;
        if (message.wParam == VK_ESCAPE) {
            DestroyWindow(distributionWindow_);
            return true;
        }
        return message.wParam == VK_TAB && IsDialogMessageW(distributionWindow_, &message);
    }

    bool RouteContentWheel(const MSG& message) {
        if (message.message != WM_MOUSEWHEEL) return false;
        const POINT point = {GET_X_LPARAM(message.lParam), GET_Y_LPARAM(message.lParam)};
        const auto target = WindowFromPoint(point);
        const bool overUserResults = userSearchList_ && target == userSearchList_ && IsWindowVisible(userSearchList_);
        const bool overCatalog = tiles_ && target == tiles_ && IsWindowVisible(tiles_);
        if ((overUserResults || overCatalog) && catalogView_ == CatalogView::List) {
            catalogListWheel_ += GET_WHEEL_DELTA_WPARAM(message.wParam);
            const int columns = catalogListWheel_ / WHEEL_DELTA;
            catalogListWheel_ %= WHEEL_DELTA;
            if (columns) ListView_Scroll(target, -columns * ListView_GetColumnWidth(target, 0), 0);
            return true;
        }
        if (overUserResults) {
            SendMessageW(userSearchList_, message.message, message.wParam, message.lParam);
            return true;
        }
        if (selectedCollection_.id && target == tiles_ && IsWindowVisible(tiles_)) {
            SendMessageW(tiles_, message.message, message.wParam, message.lParam);
            return true;
        }
        if (versions_ && target == versions_) {
            SendMessageW(versions_, message.message, message.wParam, message.lParam);
            return true;
        }
        if (homePanel_ && IsWindowVisible(homePanel_) &&
            (target == homePanel_ || IsChild(homePanel_, target))) {
            SendMessageW(homePanel_, message.message, message.wParam, message.lParam);
            return true;
        }
        if (detailPanel_ && IsWindowVisible(detailPanel_) &&
            (target == detailPanel_ || IsChild(detailPanel_, target))) {
            SCROLLINFO info = {sizeof(info), SIF_RANGE | SIF_PAGE, 0, 0, 0, 0, 0};
            const bool insideEditor = target == reviewText_ && IsWindowEnabled(reviewText_) &&
                GetScrollInfo(reviewText_, SB_VERT, &info) &&
                info.nMax - info.nMin + 1 > static_cast<int>(info.nPage);
            SendMessageW(insideEditor ? reviewText_ : detailPanel_, message.message, message.wParam, message.lParam);
            return true;
        }
        if (!sidebarVisible_ || !pane_ || (target != pane_ && !IsChild(pane_, target))) return false;
        SendMessageW(pane_, message.message, message.wParam, message.lParam);
        return true;
    }

private:
    static LRESULT CALLBACK Dispatch(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        auto self = reinterpret_cast<Window*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->window_ = window;
        }
        return self ? self->Message(message, wParam, lParam) : DefWindowProcW(window, message, wParam, lParam);
    }

    static LRESULT CALLBACK PaneDispatch(HWND pane, UINT message, WPARAM wParam, LPARAM lParam) {
        auto self = reinterpret_cast<Window*>(GetWindowLongPtrW(pane, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
            SetWindowLongPtrW(pane, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(pane, message, wParam, lParam);
        switch (message) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            self->PaintPane(pane);
            return 0;
        case WM_NOTIFY:
        case WM_COMMAND:
            return SendMessageW(self->window_, message, wParam, lParam);
        case WM_TIMER:
            if (wParam == PaneTimer) self->AdvancePane();
            return 0;
        case WM_VSCROLL:
            if (reinterpret_cast<HWND>(lParam) != self->paneBar_) break;
            self->ScrollPane(LOWORD(wParam));
            return 0;
        case WM_MOUSEWHEEL:
            self->WheelPane(GET_WHEEL_DELTA_WPARAM(wParam));
            return 0;
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT tracking = {sizeof(tracking), TME_LEAVE, pane, 0};
            TrackMouseEvent(&tracking);
            self->UpdatePaneHover({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            return 0;
        }
        case WM_MOUSELEAVE:
            self->UpdatePaneHover({-1, -1});
            return 0;
        case WM_SETCURSOR: {
            POINT point = {};
            GetCursorPos(&point);
            ScreenToClient(pane, &point);
            HWND tree = nullptr;
            const auto link = self->HitPageAction(point);
            if (self->HitPaneGroup(point.x, point.y) != PaneGroup::None ||
                self->HitPaneTree(point, tree) || (link && IsWindowEnabled(link))) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            const auto group = self->HitPaneGroup(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (group != PaneGroup::None) {
                self->pressedGroup_ = group;
                self->SetHotGroup(group);
                SetCapture(pane);
                self->InvalidatePaneHeader(group);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const auto released = self->HitPaneGroup(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            const auto pressed = self->pressedGroup_;
            if (GetCapture() == pane) ReleaseCapture();
            if (pressed != PaneGroup::None && pressed == released) self->TogglePaneGroup(pressed);
            else if (pressed == PaneGroup::None) self->ActivatePanePoint({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            return 0;
        }
        case WM_CAPTURECHANGED: {
            const auto group = self->pressedGroup_;
            self->pressedGroup_ = PaneGroup::None;
            self->InvalidatePaneHeader(group);
            return 0;
        }
        default:
            break;
        }
        return DefWindowProcW(pane, message, wParam, lParam);
    }

    static LRESULT CALLBACK ActionLinkDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                            UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            if (GetParent(control) == self.pane_) InvalidateRect(self.pane_, nullptr, FALSE);
            break;
        case WM_MOUSEMOVE:
            if (self.hotActionLink_ != control) {
                if (self.hotActionLink_) InvalidateRect(self.hotActionLink_, nullptr, FALSE);
                self.hotActionLink_ = control;
                TRACKMOUSEEVENT tracking = {sizeof(tracking), TME_LEAVE, control, 0};
                TrackMouseEvent(&tracking);
                InvalidateRect(control, nullptr, FALSE);
                if (GetParent(control) == self.pane_) self.SetHotGroup(PaneGroup::None);
            }
            break;
        case WM_MOUSELEAVE:
        case WM_SHOWWINDOW:
            if ((message == WM_MOUSELEAVE || !wParam) && self.hotActionLink_ == control) {
                self.hotActionLink_ = nullptr;
                InvalidateRect(control, nullptr, FALSE);
            }
            break;
        case WM_SETCURSOR:
            if (IsWindowEnabled(control) && LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_KEYDOWN:
            if (wParam == VK_RETURN) {
                SendMessageW(control, BM_CLICK, 0, 0);
                return 0;
            }
            break;
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    static LRESULT CALLBACK RebarDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                          UINT_PTR id, DWORD_PTR context) {
        const auto self = reinterpret_cast<Window*>(context);
        if (message == WM_NCDESTROY) RemoveWindowSubclass(control, RebarDispatch, id);
        if (self->menuBackground_) {
            if (message == WM_PAINT) {
                PAINTSTRUCT paint;
                const auto dc = BeginPaint(control, &paint);
                self->PaintTopBackground(control, dc, paint.rcPaint);
                EndPaint(control, &paint);
                return 0;
            }
            if (message == WM_ERASEBKGND || message == WM_PRINTCLIENT) {
                RECT client = {};
                GetClientRect(control, &client);
                self->PaintTopBackground(control, reinterpret_cast<HDC>(wParam), client);
                return message == WM_ERASEBKGND ? 1 : 0;
            }
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    static LRESULT CALLBACK TreeDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                         UINT_PTR id, DWORD_PTR context) {
        const auto self = reinterpret_cast<Window*>(context);
        if (message == WM_ERASEBKGND) return 1;
        if ((control == self->treeViewport_ || control == self->accountViewport_) && message == WM_NOTIFY)
            return SendMessageW(self->pane_, message, wParam, lParam);
        if (control == self->tree_ || control == self->accountTree_) {
            if (message == WM_KEYDOWN && (wParam == VK_RETURN || wParam == VK_SPACE)) {
                const auto row = TreeView_GetSelection(control);
                if (control == self->accountTree_) self->ActivateAccountItem(row);
                else self->ActivateCategoryItem(row);
                return 0;
            }
            if (message == WM_SETFOCUS || message == WM_KILLFOCUS)
                InvalidateRect(self->pane_, nullptr, FALSE);
        }
        if (message == WM_NCDESTROY) RemoveWindowSubclass(control, TreeDispatch, id);
        return DefSubclassProc(control, message, wParam, lParam);
    }

    RECT PaneTreeBounds(HWND tree) const {
        return BodyContent(BodyRect(tree == accountTree_ ? AccountGroup(true) : CategoryGroup(true)));
    }

    HTREEITEM HitPaneTree(POINT point, HWND& tree) const {
        for (auto list : {accountTree_, tree_}) {
            if (!list) continue;
            const auto bounds = PaneTreeBounds(list);
            const auto group = list == accountTree_ ? AccountGroup() : CategoryGroup();
            if (!PtInRect(&bounds, point) || !PtInRect(&group, point)) continue;
            TVHITTESTINFO hit = {};
            hit.pt = {point.x - bounds.left, point.y - bounds.top};
            if (const auto item = TreeView_HitTest(list, &hit)) {
                tree = list;
                return item;
            }
        }
        return nullptr;
    }

    RECT PageActionRect(HWND link) const {
        auto row = BodyContent(BodyRect(PageActionsGroup()));
        const int height = TreeView_GetItemHeight(tree_);
        if (ShowingApplication()) {
            if (link == paneWebsite_) row.top += height;
            if (link == paneLunaStore_) row.top += 2 * height;
            if (link == paneAddons_) row.top += 3 * height;
        }
        row.bottom = row.top + height;
        return row;
    }

    HWND HitPageAction(POINT point) const {
        for (auto link : {paneInstall_, paneWebsite_, paneLunaStore_, paneAddons_}) {
            if (!ShowingPageAction(link)) continue;
            const auto row = PageActionRect(link);
            if (PtInRect(&row, point)) return link;
        }
        return nullptr;
    }

    void UpdatePaneHover(POINT point) {
        SetHotGroup(HitPaneGroup(point.x, point.y));
        HWND tree = nullptr;
        const auto item = HitPaneTree(point, tree);
        const auto category = tree == tree_ ? item : nullptr;
        const auto account = tree == accountTree_ ? item : nullptr;
        const auto link = HitPageAction(point);
        if (category != hotCategory_ || account != hotAccountItem_ || link != hotPaneLink_) {
            hotCategory_ = category;
            hotAccountItem_ = account;
            hotPaneLink_ = link;
            InvalidateRect(pane_, nullptr, FALSE);
        }
    }

    void ActivatePanePoint(POINT point) {
        if (const auto link = HitPageAction(point)) {
            if (IsWindowEnabled(link)) {
                SetFocus(link);
                Command(GetDlgCtrlID(link));
            }
            return;
        }
        HWND tree = nullptr;
        const auto row = HitPaneTree(point, tree);
        if (!row) return;
        SetFocus(tree);
        const bool same = TreeView_GetSelection(tree) == row;
        TreeView_SelectItem(tree, row);
        if (tree == accountTree_) ActivateAccountItem(row);
        else if (same) ActivateCategoryItem(row);
    }

    PaneGroup HitPaneGroup(int x, int y) const {
        const POINT click = {x, y};
        const auto account = HeaderRect(AccountGroup());
        if (PtInRect(&account, click)) return PaneGroup::Account;
        const auto categories = HeaderRect(CategoryGroup());
        const auto details = HeaderRect(DetailsGroup());
        if (PtInRect(&categories, click)) return PaneGroup::Categories;
        if (PtInRect(&details, click)) return PaneGroup::Details;
        return PaneGroup::None;
    }

    void InvalidatePaneHeader(PaneGroup group) const {
        if (group == PaneGroup::None) return;
        const auto header = HeaderRect(group == PaneGroup::Account ? AccountGroup() :
                                       group == PaneGroup::Categories ? CategoryGroup() : DetailsGroup());
        InvalidateRect(pane_, &header, FALSE);
    }

    void SetHotGroup(PaneGroup group) {
        if (hotGroup_ == group) return;
        InvalidatePaneHeader(hotGroup_);
        hotGroup_ = group;
        InvalidatePaneHeader(hotGroup_);
    }

    void TogglePaneGroup(PaneGroup group) {
        auto& slide = group == PaneGroup::Account ? accountSlide_ :
                      group == PaneGroup::Categories ? categorySlide_ : detailSlide_;
        slide.Toggle(GetTickCount(), paneAnimation_ ? 330 : 0);
        if (!slide.expanded && group == PaneGroup::Categories && GetFocus() == tree_)
            SetFocus(tiles_);
        if (!slide.expanded && group == PaneGroup::Account && GetFocus() == accountTree_) SetFocus(pane_);
        if (slide.duration && !SetTimer(pane_, PaneTimer, 15, nullptr)) slide.Finish();
        UpdatePaneLayout();
        InvalidatePaneHeader(group);
    }

    void AdvancePane() {
        const auto now = GetTickCount();
        accountSlide_.Advance(now);
        categorySlide_.Advance(now);
        detailSlide_.Advance(now);
        if (!accountSlide_.duration && !categorySlide_.duration && !detailSlide_.duration) KillTimer(pane_, PaneTimer);
        UpdatePaneLayout();
    }

    LRESULT Message(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
        case WM_CREATE:
            return Initialize() ? 0 : -1;
        case WM_ENTERSIZEMOVE:
            inSizeMove_ = true;
            resizedInSizeMove_ = false;
            return 0;
        case WM_EXITSIZEMOVE:
            inSizeMove_ = false;
            if (!resizedInSizeMove_) return 0;
            UpdateMenuBackground();
            if (PageActionRows() && sidebarVisible_) {
                const auto group = PageActionsGroup();
                InvalidateRect(pane_, &group, FALSE);
            }
            Layout();
            return 0;
        case WM_SIZE: {
            if (wParam == SIZE_MINIMIZED) return 0;
            if (inSizeMove_) {
                if (layoutWidth_ == LOWORD(lParam) && layoutHeight_ == HIWORD(lParam)) return 0;
                resizedInSizeMove_ = true;
            }
            Layout(inSizeMove_);
            if (inSizeMove_) {
                if (downloadsVisible_) {
                    if (downloadsPanel_)
                        RedrawWindow(downloadsPanel_, nullptr, nullptr, RDW_UPDATENOW | RDW_ALLCHILDREN);
                } else {
                    PaintLivePageHeaders();
                }
                if (const auto topBar = rebar_ ? rebar_ : toolbar_)
                    RedrawWindow(topBar, nullptr, nullptr, RDW_UPDATENOW | RDW_ALLCHILDREN);
            }
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto& size = *reinterpret_cast<MINMAXINFO*>(lParam);
            size.ptMinTrackSize.x = Px(690);
            size.ptMinTrackSize.y = Px(495);
            return 0;
        }
        case WM_NCHITTEST:
            if (IsMenuFlagPoint(lParam)) return HTBORDER;
            return DefWindowProcW(window_, message, wParam, lParam);
        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONUP:
        case WM_NCLBUTTONDBLCLK:
        case WM_NCRBUTTONDOWN:
        case WM_NCRBUTTONUP:
        case WM_NCRBUTTONDBLCLK:
            if (IsMenuFlagPoint(lParam)) return 0;
            return DefWindowProcW(window_, message, wParam, lParam);
        case WM_NCPAINT:
            return PaintNonClient(wParam, lParam);
        case WM_MENUSELECT: {
            const auto result = DefWindowProcW(window_, message, wParam, lParam);
            if (reinterpret_cast<HMENU>(lParam) == GetMenu(window_) && LOWORD(wParam) == MenuHeightSpacer)
                PaintBufferedMenuBar();
            return result;
        }
        case WM_NCACTIVATE:
        case WM_ENTERMENULOOP:
        case WM_EXITMENULOOP: {
            const auto result = DefWindowProcW(window_, message, wParam, lParam);
            PaintBufferedMenuBar();
            return result;
        }
        case WM_THEMECHANGED:
        case WM_SYSCOLORCHANGE:
        case WM_SETTINGCHANGE:
            ApplyTheme();
            Layout();
            InvalidateRect(pane_ ? pane_ : window_, nullptr, FALSE);
            if (homePanel_) InvalidateRect(homePanel_, nullptr, FALSE);
            if (tiles_) InvalidateRect(tiles_, nullptr, FALSE);
            InvalidateRect(window_, nullptr, FALSE);
            return DefWindowProcW(window_, message, wParam, lParam);
        case WM_ERASEBKGND:
        case WM_PRINTCLIENT: {
            RECT client = {};
            GetClientRect(window_, &client);
            const auto dc = reinterpret_cast<HDC>(wParam);
            // Flat child toolbars ask the parent to paint their background.
            if (message == WM_PRINTCLIENT || downloadsVisible_)
                FillRect(dc, &client, GetSysColorBrush(COLOR_WINDOW));
            client.bottom = ContentTop();
            PaintTopBackground(window_, dc, client);
            PaintPanelDivider(dc, client, ToolbarHeight());
            PaintPanelDivider(dc, client, ContentTop() - 2);
            return message == WM_ERASEBKGND ? 1 : 0;
        }
        case WM_PAINT:
            Paint();
            return 0;
        case WM_MEASUREITEM: {
            auto& item = *reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
            if (item.CtlType == ODT_MENU && item.itemData == MenuHeightSpacer) {
                item.itemWidth = Px(1);
                item.itemHeight = GetSystemMetrics(SM_CYMENUSIZE) + Px(2);
                return TRUE;
            }
            return DefWindowProcW(window_, message, wParam, lParam);
        }
        case WM_DRAWITEM: {
            const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (item.CtlType == ODT_MENU && item.itemData == MenuHeightSpacer) return TRUE;
            if (item.hwndItem == searchLabel_) {
                PaintPanelBackground(searchLabel_, item.hDC, item.rcItem);
                SetBkMode(item.hDC, TRANSPARENT);
                TextAt(item.hDC, font_, GetSysColor(COLOR_BTNTEXT), item.rcItem, Tr(L"Адрес", L"Address"));
                return TRUE;
            }
            return DefWindowProcW(window_, message, wParam, lParam);
        }
        case WM_CTLCOLORSTATIC:
            SetTextColor(reinterpret_cast<HDC>(wParam), GetSysColor(COLOR_WINDOWTEXT));
            SetBkColor(reinterpret_cast<HDC>(wParam), GetSysColor(COLOR_WINDOW));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        case WM_TIMER:
            if (wParam == PollTimer) {
                Poll();
                if (cacheOptimizeJob_) UpdateCacheOptimization();
            }
            else if (wParam == CacheMaintenanceTimer) MaintainCache();
            else if (wParam == MenuFlagTimer) AdvanceMenuFlag();
            return 0;
        case WM_NOTIFY: {
            const auto& header = *reinterpret_cast<const NMHDR*>(lParam);
            if (header.code == NM_CUSTOMDRAW) {
                if (header.hwndFrom == searchToolbar_) return DrawSearchButton(*reinterpret_cast<const NMCUSTOMDRAW*>(lParam));
                if (header.hwndFrom == userSearchList_) return DrawUserSearchTile(*reinterpret_cast<const NMCUSTOMDRAW*>(lParam));
                if (header.hwndFrom == tiles_) return DrawTile(reinterpret_cast<const NMLVCUSTOMDRAW*>(lParam)->nmcd);
                if (header.hwndFrom == downloads_) return DrawDownloadProgress(*reinterpret_cast<const NMLVCUSTOMDRAW*>(lParam));
            }
            Notify(header);
            return 0;
        }
        case WM_CONTEXTMENU: {
            const auto source = reinterpret_cast<HWND>(wParam);
            if (downloadsVisible_ && source == downloads_)
                ShowDownloadHistoryContext(lParam);
            else
                ShowAppContext(source, lParam);
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == RunCatalogSearch && HIWORD(wParam) == BN_CLICKED) {
                SubmitSearch();
            } else {
                Command(LOWORD(wParam));
            }
            return 0;
        case WM_CLOSE:
            if ((downloadJob_ && WaitForSingleObject(downloadJob_->stop.get(), 0) != WAIT_OBJECT_0) ||
                updateDownloadJob_) {
                if (MessageBoxW(window_, Tr(L"Прервать скачивание и закрыть LunaCatalog?", L"Cancel the download and close LunaCatalog?"), L"LunaCatalog",
                                MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
            }
            FinishDistribution();
            SaveDwordSetting(L"CatalogView", static_cast<DWORD>(catalogView_));
            DestroyWindow(window_);
            return 0;
        case WM_DESTROY:
            if (htmlHelp_) htmlHelp_(nullptr, nullptr, HH_CLOSE_ALL, 0);
            KillTimer(window_, PollTimer);
            KillTimer(window_, CacheMaintenanceTimer);
            KillTimer(window_, MenuFlagTimer);
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(window_, message, wParam, lParam);
        }
    }

    int Px(int units) const { return MulDiv(units, dpi_, 96); }

    HWND ControlWindow(const wchar_t* type, const wchar_t* text, DWORD style,
                       int id = 0, DWORD extended = 0, HWND parent = nullptr) const {
        auto control = CreateWindowExW(extended, type, text, WS_CHILD | style, 0, 0, 0, 0,
                                       parent ? parent : window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                       instance_, nullptr);
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font_), FALSE);
        return control;
    }

    bool Initialize() {
        font_ = CreateFontW(-Px(11), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                            DEFAULT_PITCH, L"Tahoma");
        bold_ = CreateFontW(-Px(11), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                            DEFAULT_PITCH, L"Tahoma");
        LOGFONTW linkFont = {};
        if (GetObjectW(font_, sizeof(linkFont), &linkFont)) {
            linkFont.lfUnderline = TRUE;
            underline_ = CreateFontIndirectW(&linkFont);
            linkFont.lfWeight = FW_BOLD;
            boldUnderline_ = CreateFontIndirectW(&linkFont);
        }
        titleFont_ = CreateFontW(-Px(23), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                                 DEFAULT_PITCH, L"Tahoma");
        notificationFont_ = CreateFontW(-Px(18), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                                        DEFAULT_PITCH, L"Tahoma");
        ratingFont_ = CreateFontW(-Px(52), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                                  DEFAULT_PITCH, L"Tahoma");
        const auto resource = FindResourceW(instance_, MAKEINTRESOURCEW(IDR_RATING_STARS), RT_RCDATA);
        if (resource) {
            const auto loaded = LoadResource(instance_, resource);
            if (const auto* bytes = static_cast<const char*>(LockResource(loaded)))
                ratingStars_ = PictureBitmap(std::string(bytes, SizeofResource(instance_, resource)), 80, 176);
        }

        const auto menu = CreateMenu();
        const auto catalog = CreatePopupMenu();
        AppendMenuW(catalog, MF_STRING, Open, Tr(L"&Открыть\tEnter", L"&Open\tEnter"));
        AppendMenuW(catalog, MF_STRING, Refresh, Tr(L"О&бновить\tF5", L"&Refresh\tF5"));
        AppendMenuW(catalog, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(catalog, MF_STRING, Settings, Tr(L"&Настройки программы…", L"&Settings…"));
        AppendMenuW(catalog, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(catalog, MF_STRING, Exit, Tr(L"В&ыход", L"E&xit"));
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(catalog), Tr(L"&Файл", L"&File"));
        viewMenu_ = CreatePopupMenu();
        AppendMenuW(viewMenu_, MF_STRING, CatalogIcons, Tr(L"&Иконки", L"&Icons"));
        AppendMenuW(viewMenu_, MF_STRING, CatalogList, Tr(L"&Список", L"&List"));
        AppendMenuW(viewMenu_, MF_STRING, CatalogDetails, Tr(L"&Детали", L"&Details"));
        AppendMenuW(viewMenu_, MF_STRING, CatalogDetailsLarge, Tr(L"Детали (24 пикселя)", L"Details (24 pixels)"));
        AppendMenuW(viewMenu_, MF_STRING, ExplorerTiles, Tr(L"&Плитка", L"&Tiles"));
        AppendMenuW(viewMenu_, MF_STRING, StoreCards, Tr(L"&Карточки LunaStore", L"LunaStore &cards"));
        AppendMenuW(viewMenu_, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(viewMenu_, MF_STRING | MF_CHECKED, ToggleCategories, Tr(L"&Категории", L"&Categories"));
        AppendMenuW(viewMenu_, MF_STRING, Refresh, Tr(L"&Обновить\tF5", L"&Refresh\tF5"));
        CheckMenuRadioItem(viewMenu_, 0, static_cast<UINT>(CatalogView::Cards), static_cast<UINT>(catalogView_), MF_BYPOSITION);
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(viewMenu_), Tr(L"&Вид", L"&View"));
        AppendMenuW(menu, MF_STRING, Account, Tr(L"&Аккаунт", L"&Account"));
        const auto tools = CreatePopupMenu();
        AppendMenuW(tools, MF_STRING, CheckUpdates, Tr(L"Проверить обновления…", L"Check for updates…"));
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(tools), Tr(L"&Инструменты", L"&Tools"));
        const auto help = CreatePopupMenu();
        AppendMenuW(help, MF_STRING, HelpContents, Tr(L"&Содержание справки\tF1", L"&Help contents\tF1"));
        AppendMenuW(help, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(help, MF_STRING, About, Tr(L"&О программе…", L"&About…"));
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(help), Tr(L"&Справка", L"&Help"));
        menuFlag_ = static_cast<HBITMAP>(LoadImageW(instance_, MAKEINTRESOURCEW(IDB_MENU_FLAG),
                                                    IMAGE_BITMAP, Px(22), Px(22) * MenuFlagFrames, LR_CREATEDIBSECTION));
        paneLunaStoreLogo_ = static_cast<HBITMAP>(LoadImageW(instance_, MAKEINTRESOURCEW(IDB_LUNASTORE_LOGO),
                                                           IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
        DWORD menuLogo = 0;
        menuLogoLunaStore_ = ReadDwordSetting(L"MenuLogo", menuLogo) && menuLogo == 1;
        // Reserve native menu height with a disabled, one-pixel item inside the decorative area.
        MENUITEMINFOW spacer = {};
        spacer.cbSize = sizeof(spacer);
        spacer.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_DATA | MIIM_BITMAP;
        spacer.fType = MFT_RIGHTJUSTIFY;
        spacer.fState = MFS_DISABLED;
        spacer.wID = MenuHeightSpacer;
        spacer.dwItemData = MenuHeightSpacer;
        spacer.hbmpItem = HBMMENU_CALLBACK;
        InsertMenuItemW(menu, GetMenuItemCount(menu), TRUE, &spacer);
        SetMenu(window_, menu);
        appContextMenu_ = CreatePopupMenu();
        if (appContextMenu_) {
            AppendMenuW(appContextMenu_, MF_STRING, AddToDownloads,
                        Tr(L"Загрузить или Добавить...", L"Download or Add..."));
            AppendMenuW(appContextMenu_, MF_STRING, CopyAppLink,
                        Tr(L"Копировать ссылку", L"Copy link"));
        }
        historyContextMenu_ = CreatePopupMenu();
        if (historyContextMenu_) {
            AppendMenuW(historyContextMenu_, MF_STRING, DownloadHistoryRemove, Tr(L"Удалить из истории", L"Remove from history"));
            AppendMenuW(historyContextMenu_, MF_STRING, DownloadHistoryClear, Tr(L"Очистить историю…", L"Clear history…"));
        }

        InitializeToolbar();
        LoadInstallArrow();
        searchLabel_ = ControlWindow(L"STATIC", Tr(L"Адрес", L"Address"), WS_VISIBLE | SS_OWNERDRAW);
        searchEdit_ = ControlWindow(L"EDIT", L"", WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                    CatalogSearch, WS_EX_CLIENTEDGE);
        if (!searchLabel_ || !searchEdit_ || !InitializeSearchToolbar() ||
            !SetWindowSubclass(searchEdit_, SearchEditDispatch, 1, reinterpret_cast<DWORD_PTR>(this)))
            return false;
        SendMessageW(searchEdit_, EM_SETLIMITTEXT, 256, 0);
        status_ = ControlWindow(STATUSCLASSNAMEW, L"", WS_VISIBLE | WS_CLIPCHILDREN | SBARS_SIZEGRIP);
        if (!status_) return false;
        statusProgress_ = ControlWindow(PROGRESS_CLASSW, L"", 0, 0, 0, status_);
        if (!statusProgress_) return false;
        SendMessageW(statusProgress_, PBM_SETRANGE32, 0, 100);

        pane_ = CreateWindowExW(WS_EX_CONTROLPARENT, L"LunaCatalogPane", L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                0, 0, 0, 0, window_, nullptr, instance_, this);
        if (!pane_) return false;
        paneBar_ = ControlWindow(L"SCROLLBAR", Tr(L"Прокрутка боковой панели", L"Sidebar scroll"),
                                 SBS_VERT, 0, 0, pane_);
        if (!paneBar_) return false;
        treeViewport_ = ControlWindow(L"STATIC", L"", WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                       0, WS_EX_CONTROLPARENT, pane_);
        if (!treeViewport_ || !SetWindowSubclass(treeViewport_, TreeDispatch, 1,
                                                  reinterpret_cast<DWORD_PTR>(this))) return false;
        tree_ = ControlWindow(WC_TREEVIEWW, L"", WS_VISIBLE | WS_TABSTOP | TVS_SHOWSELALWAYS |
                              TVS_FULLROWSELECT | TVS_NOSCROLL | TVS_NOTOOLTIPS,
                              Categories, 0, treeViewport_);
        if (!tree_ || !SetWindowSubclass(tree_, TreeDispatch, 1, reinterpret_cast<DWORD_PTR>(this))) return false;
        ApplyTheme();
        TreeView_SetItemHeight(tree_, (std::max)(Px(20), GetSystemMetrics(SM_CYSMICON) + Px(4)));
        folderImages_ = ImageList_Create(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                         ILC_COLOR32 | ILC_MASK, 2, 1);
        const auto folderIcon = ShellIcon(L"folder", FILE_ATTRIBUTE_DIRECTORY, true);
        if (folderIcon) {
            ImageList_AddIcon(folderImages_, folderIcon);
            DestroyIcon(folderIcon);
        }
        TreeView_SetImageList(tree_, folderImages_, TVSIL_NORMAL);
        FillTree();

        tiles_ = ControlWindow(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_SINGLESEL | LVS_SHOWSELALWAYS |
                               LVS_SHAREIMAGELISTS | LVS_AUTOARRANGE | LVS_ALIGNTOP, Tiles);
        if (!tiles_) return false;
        ListView_SetExtendedListViewStyle(tiles_, LVS_EX_DOUBLEBUFFER);
        SetCatalogListStyles(tiles_);
        AddColumn(tiles_, 0, Tr(L"Название", L"Name"), 190);
        AddColumn(tiles_, 1, Tr(L"Автор", L"Author"), 120);
        AddColumn(tiles_, 2, Tr(L"Описание", L"Description"), 200);
        ListView_SetView(tiles_, LV_VIEW_TILE);

        userSearchList_ = ControlWindow(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_ICON |
                                       LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS |
                                       LVS_AUTOARRANGE | LVS_ALIGNTOP);
        userSearchMessage_ = ControlWindow(L"STATIC", L"", SS_NOPREFIX);
        if (!userSearchList_ || !userSearchMessage_) return false;
        ListView_SetExtendedListViewStyle(userSearchList_, LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        AddColumn(userSearchList_, 0, Tr(L"Имя", L"Name"), 190);
        AddColumn(userSearchList_, 1, Tr(L"Описание", L"Description"), 200);
        ListView_SetIconSpacing(userSearchList_, Px(96), Px(88));
        userSearchImages_ = ImageList_Create(Px(48), Px(48), ILC_COLOR32 | ILC_MASK, 1, 16);
        if (userSearchImages_) {
            ListView_SetImageList(userSearchList_, userSearchImages_, LVSIL_NORMAL);
            if (const auto fallback = ShellIcon(L"user.contact", FILE_ATTRIBUTE_NORMAL, false)) {
                userSearchFallback_ = ImageList_AddIcon(userSearchImages_, fallback);
                DestroyIcon(fallback);
            }
        }

        detailPanel_ = ControlWindow(L"LunaCatalogHome", Tr(L"Приложение", L"Application"), WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                     0, WS_EX_CONTROLPARENT);
        if (!detailPanel_ || !SetWindowSubclass(detailPanel_, DetailDispatch, 1, reinterpret_cast<DWORD_PTR>(this)))
            return false;
        detailBar_ = ControlWindow(L"SCROLLBAR", Tr(L"Прокрутка приложения", L"Scroll application"), WS_VISIBLE | SBS_VERT, 0, 0, detailPanel_);
        detailInstall_ = ControlWindow(L"BUTTON", Tr(L"Установить…", L"Install…"), WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW, Install, 0, detailPanel_);
        detailAllAddons_ = ControlWindow(L"BUTTON", Tr(L"Все аддоны", L"All add-ons"),
            WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW, AppAddons, 0, detailPanel_);
        detailAddCollection_ = ControlWindow(L"BUTTON", Tr(L"Добавить", L"Add"),
            WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW, AddDefaultCollection, 0, detailPanel_);
        detailPickCollections_ = ControlWindow(L"BUTTON", Tr(L"в коллекцию", L"to collection"),
            WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW, PickCollections, 0, detailPanel_);
        reviewStars_ = ControlWindow(L"BUTTON", Tr(L"Ваша оценка", L"Your rating"),
                                     WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW, ReviewStars, 0, detailPanel_);
        reviewText_ = ControlWindow(L"EDIT", L"", WS_CLIPSIBLINGS | WS_TABSTOP | WS_VSCROLL |
            ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN, ReviewTextEdit, 0, detailPanel_);
        reviewSave_ = ControlWindow(L"BUTTON", Tr(L"Отправить отзыв", L"Submit review"),
                                    WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW, ReviewSave, 0, detailPanel_);
        reviewDelete_ = ControlWindow(L"BUTTON", Tr(L"Удалить отзыв", L"Delete review"),
                                      WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW, ReviewDelete, 0, detailPanel_);
        reviewSignIn_ = ControlWindow(L"BUTTON", Tr(L"Войти…", L"Sign in…"),
                                      WS_CLIPSIBLINGS | WS_TABSTOP, ReviewSignIn, 0, detailPanel_);
        if (!reviewStars_ || !reviewText_ || !reviewSave_ || !reviewDelete_ || !reviewSignIn_ ||
            !SetWindowSubclass(reviewStars_, ReviewStarsDispatch, 1, reinterpret_cast<DWORD_PTR>(this)))
            return false;
        SendMessageW(reviewText_, EM_SETLIMITTEXT, 2000, 0);
        paneInstall_ = ControlWindow(L"BUTTON", Tr(L"Установить…", L"Install…"), WS_TABSTOP | BS_OWNERDRAW, Install, 0, pane_);
        paneWebsite_ = ControlWindow(L"BUTTON", Tr(L"Сайт разработчика", L"Developer website"), WS_TABSTOP | BS_OWNERDRAW, DeveloperSite, 0, pane_);
        paneLunaStore_ = ControlWindow(L"BUTTON", Tr(L"Открыть в LunaStore", L"Open in LunaStore"),
                                      WS_TABSTOP | BS_OWNERDRAW, OpenInLunaStore, 0, pane_);
        paneAddons_ = ControlWindow(L"BUTTON", Tr(L"Аддоны", L"Add-ons"),
                                    WS_TABSTOP | BS_OWNERDRAW, AppAddons, 0, pane_);
        paneAddonsIcon_ = reinterpret_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_APP_ADDONS), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
        paneInstallIcon_ = ShellIcon(L"package.msi", FILE_ATTRIBUTE_NORMAL, true);
        paneWebsiteIcon_ = ShellIcon(L"website.url", FILE_ATTRIBUTE_NORMAL, true);
        for (auto link : {paneInstall_, paneWebsite_, paneLunaStore_, paneAddons_, detailInstall_, reviewDelete_, reviewSave_}) {
            if (!link || !SetWindowSubclass(link, ActionLinkDispatch, 1, reinterpret_cast<DWORD_PTR>(this)))
                return false;
        }
        accountViewport_ = ControlWindow(L"STATIC", L"", WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                          0, WS_EX_CONTROLPARENT, pane_);
        if (!accountViewport_ || !SetWindowSubclass(accountViewport_, TreeDispatch, 1, reinterpret_cast<DWORD_PTR>(this)))
            return false;
        accountTree_ = ControlWindow(WC_TREEVIEWW, Tr(L"Аккаунт", L"Account"), WS_VISIBLE | WS_TABSTOP |
                                      TVS_SHOWSELALWAYS | TVS_FULLROWSELECT | TVS_NOSCROLL | TVS_NOTOOLTIPS,
                                      0, 0, accountViewport_);
        if (!accountTree_ || !SetWindowSubclass(accountTree_, TreeDispatch, 1, reinterpret_cast<DWORD_PTR>(this)))
            return false;
        TreeView_SetItemHeight(accountTree_, TreeView_GetItemHeight(tree_));
        TreeView_SetImageList(accountTree_, folderImages_, TVSIL_NORMAL);
        const int accountCommands[] = {MyProfile, Notifications, Collections};
        for (size_t i = 0; i < ARRAYSIZE(accountCommands); ++i) {
            TVINSERTSTRUCTW item = {};
            item.hParent = TVI_ROOT;
            item.hInsertAfter = TVI_LAST;
            item.item.mask = TVIF_TEXT | TVIF_IMAGE | TVIF_SELECTEDIMAGE | TVIF_PARAM;
            item.item.pszText = const_cast<wchar_t*>(PaneAccountLabel(i));
            item.item.lParam = accountCommands[i];
            if (!TreeView_InsertItem(accountTree_, &item)) return false;
        }
        const auto accountIcons = FindResourceW(instance_, MAKEINTRESOURCEW(IDR_ACCOUNT_ICONS), RT_RCDATA);
        if (accountIcons) {
            const auto loaded = LoadResource(instance_, accountIcons);
            if (const auto* bytes = static_cast<const char*>(LockResource(loaded)))
                paneAccountIcons_ = PictureBitmap(std::string(bytes, SizeofResource(instance_, accountIcons)), 24, 650);
        }
        for (auto control : {detailInstall_, detailAllAddons_, detailAddCollection_, detailPickCollections_, reviewStars_, reviewText_, reviewSave_, reviewDelete_, reviewSignIn_}) {
            if (!control || !SetWindowSubclass(control, DetailChildDispatch, 1, reinterpret_cast<DWORD_PTR>(this)))
                return false;
        }
        reviewTips_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP,
                                     CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                     window_, nullptr, instance_, nullptr);
        if (reviewTips_) {
            const std::pair<UINT_PTR, const wchar_t*> tools[] = {
                {ReviewDelete, Tr(L"Удалить отзыв", L"Delete review")},
                {ReviewSave, Tr(L"Отправить отзыв", L"Submit review")}
            };
            for (const auto& tip : tools) {
                TTTOOLINFOW tool = {};
                tool.cbSize = TTTOOLINFOW_V2_SIZE;
                tool.hwnd = detailPanel_;
                tool.uFlags = TTF_SUBCLASS;
                tool.uId = tip.first;
                tool.lpszText = const_cast<wchar_t*>(tip.second);
                SendMessageW(reviewTips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
            }
        }
        wchar_t systemDirectory[MAX_PATH];
        const auto systemLength = GetSystemDirectoryW(systemDirectory, ARRAYSIZE(systemDirectory));
        if (systemLength && systemLength < ARRAYSIZE(systemDirectory)) {
            const auto path = std::wstring(systemDirectory, systemLength) + L"\\riched20.dll";
            richEdit_ = LoadLibraryW(path.c_str());
        }
        if (!detailBar_ || !detailInstall_ || !paneInstall_ || !paneWebsite_) return false;
        placeholder_ = ControlWindow(L"STATIC", L"", SS_LEFT | SS_NOPREFIX);

        pageHeading_ = ControlWindow(L"LunaCatalogHome", L"", WS_CLIPSIBLINGS);
        if (!pageHeading_ || !SetWindowSubclass(pageHeading_, PageHeadingDispatch, 1,
                                                reinterpret_cast<DWORD_PTR>(this))) return false;
        homePanel_ = ControlWindow(L"LunaCatalogHome", Tr(L"Добро пожаловать!", L"Welcome!"),
                                  WS_TABSTOP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);
        if (!homePanel_ || !SetWindowSubclass(homePanel_, HomeDispatch, 1, reinterpret_cast<DWORD_PTR>(this)))
            return false;
        homeScrollbar_ = ControlWindow(L"SCROLLBAR", Tr(L"Прокрутка главной", L"Scroll home page"), WS_VISIBLE | SBS_VERT, 0, 0, homePanel_);
        if (!homeScrollbar_) return false;
        downloadsPanel_ = ControlWindow(L"LunaCatalogHome", Tr(L"Загрузки", L"Downloads"), WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                        0, WS_EX_CONTROLPARENT);
        if (!downloadsPanel_ || !SetWindowSubclass(downloadsPanel_, DownloadsPanelDispatch, 1,
                                                     reinterpret_cast<DWORD_PTR>(this))) return false;
        downloads_ = ControlWindow(WC_LISTVIEWW, L"", WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS |
                                   LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS, DownloadList,
                                   WS_EX_CLIENTEDGE, downloadsPanel_);
        if (!downloads_ || !InitializeDownloadActions()) return false;
        ListView_SetExtendedListViewStyle(downloads_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER |
                                         LVS_EX_LABELTIP | LVS_EX_INFOTIP);
        downloadImages_ = ImageList_Create(Px(24), Px(24), ILC_COLOR32 | ILC_MASK, 1, 4);
        if (!downloadImages_) return false;
        const auto fallback = ShellIcon(L"program.exe", FILE_ATTRIBUTE_NORMAL, false);
        ImageList_AddIcon(downloadImages_, fallback ? fallback : LoadIconW(nullptr, IDI_APPLICATION));
        if (fallback) DestroyIcon(fallback);
        ListView_SetImageList(downloads_, downloadImages_, LVSIL_SMALL);
        AddColumn(downloads_, 0, Tr(L"Приложение", L"Application"), 192);
        AddColumn(downloads_, 1, Tr(L"Прогресс", L"Progress"), 150);
        AddColumn(downloads_, 2, Tr(L"Версия", L"Version"), 85);
        AddColumn(downloads_, 3, Tr(L"Дата скачивания", L"Download date"), 120);
        RefreshDownloadTheme();
        downloadFolderPath_ = ReadDownloadFolder();
        distributionAction_ = ReadDistributionAction();
        DWORD savedSearchFields = 0;
        if (ReadDwordSetting(L"SearchFields", savedSearchFields)) searchFields_ = savedSearchFields;
        DWORD removeInstaller = 0;
        deleteInstaller_ = ReadDwordSetting(L"DeleteInstaller", removeInstaller) && removeInstaller == 1;
        try {
            cacheSettings_ = ReadCacheSettings();
            cacheOpened_ = true;
            PruneCache(true);
            availablePlatforms_ = ReadCachedPlatforms(languagePreferences_.catalog);
        } catch (const std::wstring& error) {
            Status(error);
        }
        RestoreDownloadHistory();

        SetTimer(window_, PollTimer, 80, nullptr);
        SetTimer(window_, CacheMaintenanceTimer, 60u * 60u * 1000u, nullptr);
        systemPlatform_ = DetectSystemPlatform();
        ReadPlatformPreferences();
        ResolveSystemPlatform();
        DWORD savedView = 0;
        if (ReadDwordSetting(L"CatalogView", savedView) && savedView <= static_cast<DWORD>(CatalogView::Cards))
            SetCatalogView(static_cast<CatalogView>(savedView), false);
        PrepareTileIcons();
        LoadPlatforms();
        LoadCachedCategories();
        LoadHomeFromCache();
        accountSession_.refresh = ReadSavedRefreshToken();
        if (!accountSession_.refresh.empty()) RestoreAccount();
        DWORD updateSettings = 0;
        if (ReadDwordSetting(L"ClientUpdates", updateSettings) && updateSettings <= 3)
            updateSettings_ = updateSettings;
        if (updateSettings_ & UpdateAutomatic)
            PostMessageW(window_, WM_COMMAND, CheckUpdatesOnStartup, 0);
        SetFocus(tree_);
        return true;
    }

    void DrawPageHeading(HDC dc, RECT heading, const wchar_t* title) const {
        DrawCatalogBanner(dc, heading);
        heading.left += Px(13);
        SetBkMode(dc, TRANSPARENT);
        TextAt(dc, titleFont_, CatalogBannerText(), heading, title);
    }

    void PaintPageHeading(HWND control, HDC dc, const RECT& update) const {
        RECT client = {}, dirty = {};
        GetClientRect(control, &client);
        if (!IntersectRect(&dirty, &client, &update)) return;
        if (ShowingEntitySearch()) {
            DrawPageHeading(dc, client, entitySearch_ == SearchKind::Users ?
                            Tr(L"Найденные пользователи", L"User search results") :
                            Tr(L"Найденные коллекции", L"Collection search results"));
        } else if (ShowingCollectionOverview()) {
            DrawPageHeading(dc, client, collectionsOwner_ ? Tr(L"Коллекции пользователя", L"User collections") :
                                                             Tr(L"Мои коллекции", L"My collections"));
        } else if (addonsParent_.id && !detail_) {
            const auto title = AddonsTitle(addonsParent_);
            DrawPageHeading(dc, client, title.c_str());
        } else if (home_) {
            const auto title = accountSession_ && !accountName_.empty() ?
                Tr(L"Добро пожаловать, ", L"Welcome, ") + accountName_ + L"!" :
                std::wstring(Tr(L"Добро пожаловать!", L"Welcome!"));
            DrawPageHeading(dc, client, title.c_str());
        } else {
            SetBkMode(dc, TRANSPARENT);
            DrawCategoryHeader(dc, client);
        }
    }

    static LRESULT CALLBACK PageHeadingDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                                UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_ERASEBKGND:
            return TRUE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_SIZE:
            InvalidateRect(control, nullptr, FALSE);
            return 0;
        case WM_PRINTCLIENT: {
            RECT client = {};
            GetClientRect(control, &client);
            self.PaintPageHeading(control, reinterpret_cast<HDC>(wParam), client);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint = {};
            const auto dc = BeginPaint(control, &paint);
            self.PaintPageHeading(control, dc, paint.rcPaint);
            EndPaint(control, &paint);
            return 0;
        }
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    static LRESULT CALLBACK DownloadsPanelDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                                    UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_ERASEBKGND:
        case WM_PRINTCLIENT: {
            RECT client = {};
            GetClientRect(control, &client);
            FillRect(reinterpret_cast<HDC>(wParam), &client, GetSysColorBrush(COLOR_WINDOW));
            return message == WM_ERASEBKGND ? TRUE : 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint = {};
            const auto dc = BeginPaint(control, &paint);
            RECT client = {};
            GetClientRect(control, &client);
            const auto divider = (std::min)(client.bottom, static_cast<LONG>(self.Px(44)));
            const RECT body = {0, divider, client.right, client.bottom};
            RECT dirty = {};
            if (IntersectRect(&dirty, &body, &paint.rcPaint))
                FillRect(dc, &dirty, GetSysColorBrush(COLOR_WINDOW));
            const RECT heading = {0, 0, client.right, divider};
            if (IntersectRect(&dirty, &heading, &paint.rcPaint)) self.DrawPageHeading(dc, heading, Tr(L"Загрузки", L"Downloads"));
            EndPaint(control, &paint);
            return 0;
        }
        case WM_NOTIFY:
        case WM_COMMAND:
        case WM_CONTEXTMENU:
            return SendMessageW(self.window_, message, wParam, lParam);
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    void DrawDisabledDownloadIcon(HDC dc, int index, int x, int y, int size) {
        BITMAPINFO info = {};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = size;
        info.bmiHeader.biHeight = -size;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        if (static_cast<size_t>(index) >= disabledDownloadIcons_.size())
            disabledDownloadIcons_.resize(static_cast<size_t>(index) + 1);
        auto& cached = disabledDownloadIcons_[index];
        if (cached.empty()) {
            void* pixels = nullptr;
            const auto bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
            const auto memory = CreateCompatibleDC(dc);
            if (bitmap && memory) {
                const auto old = SelectObject(memory, bitmap);
                if (old && old != HGDI_ERROR) {
                    const RECT icon = {0, 0, size, size};
                    FillRect(memory, &icon, GetSysColorBrush(COLOR_WINDOW));
                    if (ImageList_Draw(toolbarImages_, index, memory, 0, 0, ILD_TRANSPARENT)) {
                        GdiFlush();
                        const auto colors = static_cast<const RGBQUAD*>(pixels);
                        cached.assign(colors, colors + size * size);
                        const auto background = GetSysColor(COLOR_WINDOW);
                        const auto red = GetRValue(background), green = GetGValue(background), blue = GetBValue(background);
                        // Preserve the background and mute the icon without losing its internal tones.
                        for (auto& pixel : cached) {
                            if (pixel.rgbRed == red && pixel.rgbGreen == green && pixel.rgbBlue == blue) continue;
                            const int gray = (77 * pixel.rgbRed + 150 * pixel.rgbGreen + 29 * pixel.rgbBlue) / 256;
                            pixel.rgbRed = static_cast<BYTE>((3 * gray + 2 * red) / 5);
                            pixel.rgbGreen = static_cast<BYTE>((3 * gray + 2 * green) / 5);
                            pixel.rgbBlue = static_cast<BYTE>((3 * gray + 2 * blue) / 5);
                        }
                    }
                    SelectObject(memory, old);
                }
            }
            if (memory) DeleteDC(memory);
            if (bitmap) DeleteObject(bitmap);
        }
        if (!cached.empty())
            SetDIBitsToDevice(dc, x, y, size, size, 0, 0, 0, size, cached.data(), &info, DIB_RGB_COLORS);
    }

    void DrawDownloadActions(HDC dc, const RECT& dirty) {
        FillRect(dc, &dirty, GetSysColorBrush(COLOR_WINDOW));
        SetBkMode(dc, TRANSPARENT);
        const auto control = downloadActions_;
        const int count = static_cast<int>(SendMessageW(control, TB_BUTTONCOUNT, 0, 0));
        const int hot = static_cast<int>(SendMessageW(control, TB_GETHOTITEM, 0, 0));
        const bool focused = GetFocus() == control;
        const int padding = Px(4);
        constexpr int iconSize = 24;
        for (int i = 0; i < count; ++i) {
            RECT rect = {}, clipped = {};
            if (!SendMessageW(control, TB_GETITEMRECT, i, reinterpret_cast<LPARAM>(&rect)) ||
                !IntersectRect(&clipped, &rect, &dirty)) continue;
            TBBUTTON button = {};
            if (!SendMessageW(control, TB_GETBUTTON, i, reinterpret_cast<LPARAM>(&button)) ||
                (button.fsState & TBSTATE_HIDDEN) || (button.fsStyle & BTNS_SEP)) continue;
            const bool enabled = (button.fsState & TBSTATE_ENABLED) != 0;
            const bool pressed = enabled && (button.fsState & TBSTATE_PRESSED);
            if (enabled && (pressed || i == hot)) {
                if (!downloadActionsTheme_ ||
                    FAILED(DrawThemeBackground(downloadActionsTheme_, dc, TP_BUTTON, pressed ? TS_PRESSED : TS_HOT,
                                               &rect, &dirty))) {
                    auto edge = rect;
                    DrawEdge(dc, &edge, pressed ? EDGE_SUNKEN : EDGE_RAISED, BF_RECT);
                }
            }

            wchar_t caption[64] = {};
            TBBUTTONINFOW info = {};
            info.cbSize = sizeof(info);
            info.dwMask = TBIF_TEXT;
            info.pszText = caption;
            info.cchText = ARRAYSIZE(caption);
            if (button.fsStyle & BTNS_SHOWTEXT)
                SendMessageW(control, TB_GETBUTTONINFOW, button.idCommand, reinterpret_cast<LPARAM>(&info));
            const int iconLeft = caption[0] ? rect.left + padding : (rect.left + rect.right - iconSize) / 2;
            if (button.iBitmap >= 0) {
                const int y = (rect.top + rect.bottom - iconSize) / 2;
                if (enabled) {
                    ImageList_Draw(toolbarImages_, button.iBitmap, dc, iconLeft, y, ILD_TRANSPARENT);
                } else {
                    DrawDisabledDownloadIcon(dc, button.iBitmap, iconLeft, y, iconSize);
                }
            }
            if (caption[0]) {
                const int left = button.iBitmap >= 0 ? iconLeft + iconSize + padding : rect.left + padding;
                TextAt(dc, font_, GetSysColor(enabled ? COLOR_BTNTEXT : COLOR_GRAYTEXT),
                       RECT{left, rect.top, rect.right - padding, rect.bottom}, caption);
            }
            if (focused && enabled && i == hot) {
                InflateRect(&rect, -2, -2);
                DrawFocusRect(dc, &rect);
            }
        }
    }

    static LRESULT CALLBACK DownloadActionsDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                                    UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_ERASEBKGND:
            return TRUE;
        case WM_PAINT: {
            PAINTSTRUCT paint = {};
            const auto screen = BeginPaint(control, &paint);
            if (!IsRectEmpty(&paint.rcPaint)) {
                const auto dc = self.downloadActionsBuffer_.Begin(screen, paint.rcPaint);
                self.DrawDownloadActions(dc, paint.rcPaint);
                self.downloadActionsBuffer_.End(screen, dc, paint.rcPaint);
            }
            EndPaint(control, &paint);
            return 0;
        }
        case WM_PRINTCLIENT: {
            RECT client = {};
            GetClientRect(control, &client);
            self.DrawDownloadActions(reinterpret_cast<HDC>(wParam), client);
            return 0;
        }
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            InvalidateRect(control, nullptr, FALSE);
            break;
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    bool InitializeDownloadActions() {
        downloadActions_ = ControlWindow(TOOLBARCLASSNAMEW, L"", WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS |
            TBSTYLE_FLAT | TBSTYLE_LIST | TBSTYLE_TOOLTIPS | CCS_NODIVIDER | CCS_NORESIZE | CCS_NOPARENTALIGN,
            0, 0, downloadsPanel_);
        if (!downloadActions_ || !SetWindowSubclass(downloadActions_, DownloadActionsDispatch, 1,
                                             reinterpret_cast<DWORD_PTR>(this)))
            return false;
        const auto addIcon = [&](WORD resource) {
            const auto bitmap = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(resource),
                                                              IMAGE_ICON, 24, 24, LR_DEFAULTCOLOR));
            if (!bitmap) return I_IMAGENONE;
            const int index = ImageList_AddIcon(toolbarImages_, bitmap);
            DestroyIcon(bitmap);
            return index < 0 ? I_IMAGENONE : index;
        };
        const int startIcon = addIcon(IDI_DOWNLOAD_START);
        const int historyIcon = addIcon(IDI_DOWNLOAD_HISTORY);
        downloadPauseIcon_ = addIcon(IDI_DOWNLOAD_PAUSE);
        downloadResumeIcon_ = addIcon(IDI_DOWNLOAD_RESUME);
        SendMessageW(downloadActions_, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
        SendMessageW(downloadActions_, TB_SETEXTENDEDSTYLE, 0, TBSTYLE_EX_MIXEDBUTTONS);
        SendMessageW(downloadActions_, TB_SETIMAGELIST, 0, reinterpret_cast<LPARAM>(toolbarImages_));
        SendMessageW(downloadActions_, TB_SETBITMAPSIZE, 0, MAKELPARAM(24, 24));
        SendMessageW(downloadActions_, TB_SETBUTTONSIZE, 0, MAKELPARAM(Px(32), Px(29)));
        const auto icon = [&](int command) {
            TBBUTTONINFO info = {};
            info.cbSize = sizeof(info);
            info.dwMask = TBIF_IMAGE;
            return SendMessageW(toolbar_, TB_GETBUTTONINFOW, command, reinterpret_cast<LPARAM>(&info)) >= 0
                ? info.iImage : I_IMAGENONE;
        };
        const TBBUTTON buttons[] = {
            {startIcon, DownloadStart, 0, BTNS_AUTOSIZE | BTNS_SHOWTEXT, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Загрузить", L"Download"))},
            {downloadPauseIcon_, DownloadPause, 0, BTNS_AUTOSIZE | BTNS_SHOWTEXT, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Пауза", L"Pause"))},
            {icon(CancelDownload), DownloadStop, 0, BTNS_AUTOSIZE | BTNS_SHOWTEXT, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Отменить", L"Cancel"))},
            {icon(Refresh), DownloadRetry, 0, BTNS_AUTOSIZE | BTNS_SHOWTEXT, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Повторить", L"Retry"))},
            {icon(Open), DownloadFolder, 0, BTNS_AUTOSIZE | BTNS_SHOWTEXT, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Открыть папку", L"Open folder"))},
            {historyIcon, DownloadHistoryMenu, TBSTATE_ENABLED, BTNS_AUTOSIZE | BTNS_SHOWTEXT, {}, 0,
             reinterpret_cast<INT_PTR>(Tr(L"История", L"History"))}
        };
        return SendMessageW(downloadActions_, TB_ADDBUTTONSW, ARRAYSIZE(buttons),
                            reinterpret_cast<LPARAM>(buttons)) != FALSE;
    }

    int DownloadActionsHeight(int width) {
        if (downloadActionsWidth_ < 0) {
            downloadActionsWidth_ = 0;
            const int count = static_cast<int>(SendMessageW(downloadActions_, TB_BUTTONCOUNT, 0, 0));
            for (int i = 0; i < count; ++i) {
                RECT rect = {};
                if (SendMessageW(downloadActions_, TB_GETITEMRECT, i, reinterpret_cast<LPARAM>(&rect)))
                    downloadActionsWidth_ += rect.right - rect.left;
            }
        }
        const int rows = downloadActionsWidth_ > width ? 2 : 1;
        if (SendMessageW(downloadActions_, TB_GETROWS, 0, 0) != rows) {
            RECT rect = {};
            SendMessageW(downloadActions_, TB_SETROWS, MAKEWPARAM(rows, TRUE), reinterpret_cast<LPARAM>(&rect));
        }
        return Px(32) * rows;
    }

    void RefreshDownloadTheme() {
        downloadActionsWidth_ = -1;
        disabledDownloadIcons_.clear();
        if (downloadProgressTheme_) CloseThemeData(downloadProgressTheme_);
        downloadProgressTheme_ = downloads_ && !classicPane_ ? OpenThemeData(downloads_, L"Progress") : nullptr;
        if (downloadActionsTheme_) CloseThemeData(downloadActionsTheme_);
        downloadActionsTheme_ = downloadActions_ && !classicPane_ ? OpenThemeData(downloadActions_, L"Toolbar") : nullptr;
        if (downloadsPanel_)
            RedrawWindow(downloadsPanel_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    }

    void InitializeToolbar() {
        toolbar_ = ControlWindow(TOOLBARCLASSNAMEW, L"", WS_VISIBLE | WS_TABSTOP |
            TBSTYLE_FLAT | TBSTYLE_LIST | TBSTYLE_TOOLTIPS | TBSTYLE_TRANSPARENT |
            CCS_NODIVIDER | CCS_NORESIZE | CCS_NOPARENTALIGN);
        SendMessageW(toolbar_, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
        SendMessageW(toolbar_, TB_SETEXTENDEDSTYLE, 0, TBSTYLE_EX_MIXEDBUTTONS | TBSTYLE_EX_DRAWDDARROWS);
        const auto shell = GetModuleHandleW(L"shell32.dll");
        const int size = 24;
        toolbarImages_ = LoadToolbarImages(shell, size, false);
        hotToolbarImages_ = LoadToolbarImages(shell, size, true);
        const bool shellStrip = toolbarImages_ != nullptr;
        if (!toolbarImages_) toolbarImages_ = ImageList_Create(size, size, ILC_COLOR32 | ILC_MASK, 8, 1);
        const auto addToolbarIcon = [&](WORD resource) {
            const auto handle = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(resource),
                                                              IMAGE_ICON, size, size, LR_DEFAULTCOLOR));
            if (!handle) return I_IMAGENONE;
            const int index = ImageList_AddIcon(toolbarImages_, handle);
            if (hotToolbarImages_ && index >= 0 &&
                (!shellStrip || ImageList_AddIcon(hotToolbarImages_, handle) != index)) {
                ImageList_Destroy(hotToolbarImages_);
                hotToolbarImages_ = nullptr;
            }
            DestroyIcon(handle);
            return index < 0 ? I_IMAGENONE : index;
        };
        const int homeIcon = addToolbarIcon(IDI_TOOLBAR_HOME);
        const int historyIcon = addToolbarIcon(IDI_TOOLBAR_DOWNLOADS);
        const auto icon = [&](int slot, WORD resource) {
            if (shellStrip) return slot;
            auto handle = static_cast<HICON>(LoadImageW(shell, MAKEINTRESOURCEW(resource),
                                                        IMAGE_ICON, size, size, LR_DEFAULTCOLOR));
            if (!handle) handle = ShellIcon(L"folder", FILE_ATTRIBUTE_DIRECTORY, false);
            const int index = handle ? ImageList_AddIcon(toolbarImages_, handle) : I_IMAGENONE;
            if (handle) DestroyIcon(handle);
            return index < 0 ? I_IMAGENONE : index;
        };
        SendMessageW(toolbar_, TB_SETIMAGELIST, 0, reinterpret_cast<LPARAM>(toolbarImages_));
        if (hotToolbarImages_)
            SendMessageW(toolbar_, TB_SETHOTIMAGELIST, 0, reinterpret_cast<LPARAM>(hotToolbarImages_));
        SendMessageW(toolbar_, TB_SETBITMAPSIZE, 0, MAKELPARAM(size, size));
        SendMessageW(toolbar_, TB_SETBUTTONSIZE, 0, MAKELPARAM(Px(32), Px(36)));
        const int cancelIcon = icon(10, 240);
        removeIconIndex_ = cancelIcon;
        if (cancelIcon >= 0) reviewDeleteIcon_ = ImageList_GetIcon(toolbarImages_, cancelIcon, ILD_TRANSPARENT);
        const TBBUTTON buttons[] = {
            {icon(0, 255), Back, 0, BTNS_AUTOSIZE | BTNS_SHOWTEXT | BTNS_DROPDOWN,
             {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Назад", L"Back"))},
            {icon(1, 290), Forward, 0, BTNS_DROPDOWN, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Вперёд", L"Forward"))},
            {icon(28, 264), Up, 0, BTNS_BUTTON, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"На уровень вверх", L"Up one level"))},
            {0, 0, TBSTATE_ENABLED, BTNS_SEP, {}, 0, 0},
            {homeIcon, Home, TBSTATE_ENABLED, BTNS_AUTOSIZE | BTNS_SHOWTEXT,
             {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Домой", L"Home"))},
            {historyIcon, Downloads, TBSTATE_ENABLED, BTNS_AUTOSIZE | BTNS_SHOWTEXT,
             {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Загрузки", L"Downloads"))},
            {icon(43, 326), ToggleCategories, TBSTATE_ENABLED | TBSTATE_CHECKED,
             BTNS_CHECK | BTNS_AUTOSIZE | BTNS_SHOWTEXT, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Категории", L"Categories"))},
            {0, 0, TBSTATE_ENABLED, BTNS_SEP, {}, 0, 0},
            {icon(18, 320), Refresh, TBSTATE_ENABLED, BTNS_BUTTON, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Обновить", L"Refresh"))},
            {icon(12, 5), Open, 0, BTNS_BUTTON, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Открыть", L"Open"))},
            {0, 0, TBSTATE_ENABLED, BTNS_SEP, {}, 0, 0},
            {icon(32, 326), ViewMenu, TBSTATE_ENABLED, BTNS_WHOLEDROPDOWN, {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Вид", L"View"))},
            {cancelIcon, CancelDownload, TBSTATE_ENABLED | TBSTATE_HIDDEN, BTNS_BUTTON,
             {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Отменить скачивание", L"Cancel download"))}
        };
        SendMessageW(toolbar_, TB_ADDBUTTONSW, ARRAYSIZE(buttons), reinterpret_cast<LPARAM>(buttons));
        rebar_ = ControlWindow(REBARCLASSNAMEW, L"", WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS |
                               CCS_NODIVIDER | CCS_NOPARENTALIGN | CCS_NORESIZE);
        if (rebar_) {
            REBARBANDINFOW band = {};
            band.cbSize = REBARBANDINFO_V6_SIZE;
            band.fMask = RBBIM_STYLE | RBBIM_CHILD | RBBIM_CHILDSIZE | RBBIM_SIZE;
            band.fStyle = RBBS_NOGRIPPER;
            band.hwndChild = toolbar_;
            band.cx = Px(450);
            band.cxMinChild = Px(212);
            band.cyMinChild = ToolbarHeight();
            if (SendMessageW(rebar_, RB_INSERTBANDW, static_cast<WPARAM>(-1),
                             reinterpret_cast<LPARAM>(&band))) {
                SendMessageW(toolbar_, TB_SETPARENT, reinterpret_cast<WPARAM>(window_), 0);
                SetWindowSubclass(rebar_, RebarDispatch, 1, reinterpret_cast<DWORD_PTR>(this));
            } else {
                DestroyWindow(rebar_);
                rebar_ = nullptr;
            }
        }
    }

    void LayoutToolbar(int width) {
        if (rebar_) Arrange(rebar_, 0, 0, width, ToolbarHeight());
        RECT button = {};
        if (!SendMessageW(toolbar_, TB_GETITEMRECT, 0, reinterpret_cast<LPARAM>(&button))) return;
        const int rowHeight = button.bottom - button.top;
        const int top = (std::max)(0, (ToolbarHeight() - rowHeight) / 2 - static_cast<int>(button.top));
        RECT bounds = {};
        GetWindowRect(toolbar_, &bounds);
        MapWindowPoints(nullptr, GetParent(toolbar_), reinterpret_cast<POINT*>(&bounds), 2);
        const int left = rebar_ ? bounds.left : 0;
        Arrange(toolbar_, left, top, width - left, ToolbarHeight() - top);
    }

    void UpdateMenuBackground(bool force = false) {
        const auto menu = GetMenu(window_);
        if (!menu) return;
        RECT rect = {};
        if (!classicPane_) {
            MENUBARINFO bar = {};
            bar.cbSize = sizeof(bar);
            RECT window = {};
            if (!GetMenuBarInfo(window_, OBJID_MENU, 0, &bar) || !GetWindowRect(window_, &window)) return;
            rect = bar.rcBar;
            OffsetRect(&rect, -window.left, -window.top);
            RECT client = {};
            GetClientRect(window_, &client);
            MapWindowPoints(window_, nullptr, reinterpret_cast<POINT*>(&client), 2);
            rect.bottom = client.top - window.top + ContentTop();
        }
        if (!force && EqualRect(&rect, &menuTexture_)) return;
        if (!force && inSizeMove_ && menuBackground_ && rect.right <= menuTextureWidth_ &&
            rect.left == menuTexture_.left && rect.top == menuTexture_.top && rect.bottom == menuTexture_.bottom)
            return;

        int patternWidth = 0;
        HBRUSH background = nullptr;
        COLORREF shadow = GetSysColor(COLOR_3DSHADOW);
        COLORREF highlight = GetSysColor(COLOR_3DHIGHLIGHT);
        const auto theme = !IsRectEmpty(&rect) ? OpenThemeData(rebar_ ? rebar_ : window_, L"Rebar") : nullptr;
        if (theme) {
            const auto screen = GetDC(window_);
            if (screen) {
                const auto dc = CreateCompatibleDC(screen);
                // The native menu tiles its brush from the window origin.
                patternWidth = (std::max)(static_cast<int>(rect.right), GetSystemMetrics(SM_CXVIRTUALSCREEN));
                const RECT pattern = {0, 0, patternWidth, rect.bottom};
                const auto bitmap = CreateCompatibleBitmap(screen, pattern.right, pattern.bottom);
                if (dc && bitmap) {
                    const auto old = SelectObject(dc, bitmap);
                    if (old && old != HGDI_ERROR) {
                        FillRect(dc, &pattern, GetSysColorBrush(COLOR_MENU));
                        if (SUCCEEDED(DrawThemeBackground(theme, dc, 0, 0, &rect, nullptr)) ||
                            SUCCEEDED(DrawThemeBackground(theme, dc, RP_BACKGROUND, 0, &rect, nullptr))) {
                            if (pattern.right > rect.right) {
                                // Extend the last themed column so the existing brush covers a growing window.
                                StretchBlt(dc, rect.right, rect.top, pattern.right - rect.right, rect.bottom - rect.top,
                                           dc, rect.right - 1, rect.top, 1, rect.bottom - rect.top, SRCCOPY);
                            }
                            background = CreatePatternBrush(bitmap);
                            const int x = rect.left + (rect.right - rect.left) / 2;
                            const int y = rect.bottom - ContentTop();
                            const auto blend = [](COLORREF base, COLORREF edge, int weight, int total) {
                                if (base == CLR_INVALID) base = GetSysColor(COLOR_BTNFACE);
                                return RGB(MulDiv(GetRValue(base) * (total - weight) + GetRValue(edge) * weight, 1, total),
                                           MulDiv(GetGValue(base) * (total - weight) + GetGValue(edge) * weight, 1, total),
                                           MulDiv(GetBValue(base) * (total - weight) + GetBValue(edge) * weight, 1, total));
                            };
                            shadow = blend(GetPixel(dc, x, y), shadow, 1, 3);
                            highlight = blend(GetPixel(dc, x, y + 1), highlight, 3, 5);
                        }
                        SelectObject(dc, old);
                    }
                }
                if (bitmap) DeleteObject(bitmap);
                if (dc) DeleteDC(dc);
                ReleaseDC(window_, screen);
            }
            CloseThemeData(theme);
        }

        MENUINFO info = {};
        info.cbSize = sizeof(info);
        info.fMask = MIM_BACKGROUND;
        info.hbrBack = background;
        if (!SetMenuInfo(menu, &info)) {
            if (background) DeleteObject(background);
            return;
        }
        if (menuBackground_) DeleteObject(menuBackground_);
        menuBackground_ = background;
        toolbarDivider_[0] = shadow;
        toolbarDivider_[1] = highlight;
        menuTexture_ = rect;
        menuTextureWidth_ = background ? patternWidth : 0;
        DrawMenuBar(window_);
        PaintBufferedMenuBar();
        if (rebar_) InvalidateRect(rebar_, nullptr, FALSE);
        if (toolbar_) InvalidateRect(toolbar_, nullptr, FALSE);
        if (searchLabel_) InvalidateRect(searchLabel_, nullptr, FALSE);
        if (searchToolbar_) InvalidateRect(searchToolbar_, nullptr, FALSE);
    }

    RECT MenuFlagPanel(RECT bar) const {
        bar.left = (std::max)(bar.left, bar.right - Px(40));
        return bar;
    }

    bool IsMenuFlagPoint(LPARAM position) const {
        RECT bar = {}, window = {};
        if (!menuFlag_ || !MenuBarBounds(bar, window)) return false;
        const RECT panel = MenuFlagPanel(bar);
        const POINT point = {GET_X_LPARAM(position), GET_Y_LPARAM(position)};
        return PtInRect(&panel, point) != FALSE;
    }

    void PaintMenuFlag(HDC dc, RECT panel) const {
        FillRect(dc, &panel, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
        const RECT edge = {panel.left, panel.top, panel.left + Px(1), panel.bottom};
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        const auto color = SetDCBrushColor(dc, menuBackground_ ? toolbarDivider_[0] :
                                           GetSysColor(COLOR_3DSHADOW));
        FillRect(dc, &edge, brush);
        SetDCBrushColor(dc, color);
        if (menuLogoLunaStore_ && paneLunaStoreLogo_) {
            const int size = (std::min)({Px(16), static_cast<int>(panel.right - panel.left - Px(2)),
                                        static_cast<int>(panel.bottom - panel.top)});
            if (size > 0) {
                const int x = panel.left + (panel.right - panel.left - size) / 2;
                const int y = panel.top + (panel.bottom - panel.top - size) / 2;
                const double phase = (2 * std::acos(-1.0) * menuFlagFrame_) / MenuFlagFrames;
                const BYTE opacity = static_cast<BYTE>(215 + 40 * std::cos(phase));
                PaintBitmap(dc, paneLunaStoreLogo_, RECT{x, y, x + size, y + size}, false, opacity);
            }
            return;
        }
        const auto memory = CreateCompatibleDC(dc);
        if (memory) {
            const auto old = SelectObject(memory, menuFlag_);
            if (old && old != HGDI_ERROR) {
                const int original = Px(22);
                const int width = (std::min)(original, static_cast<int>(panel.right - panel.left - Px(2)));
                const int height = (std::min)(original, static_cast<int>(panel.bottom - panel.top));
                if (width >= Px(20) && height >= Px(19)) {
                    // Trim only the white margin when the native menu bar is shorter than the bitmap.
                    const int x = panel.left + (panel.right - panel.left - width) / 2;
                    const int y = panel.top + (panel.bottom - panel.top - height) / 2;
                    BitBlt(dc, x, y, width, height, memory,
                           (original - width) / 2, menuFlagFrame_ * original + (original - height) / 2, SRCCOPY);
                } else {
                    const int size = (std::min)(width, height);
                    if (size > 0) {
                        const int x = panel.left + (panel.right - panel.left - size) / 2;
                        const int y = panel.top + (panel.bottom - panel.top - size) / 2;
                        const int previousMode = SetStretchBltMode(dc, HALFTONE);
                        POINT previousOrigin = {};
                        SetBrushOrgEx(dc, 0, 0, &previousOrigin);
                        StretchBlt(dc, x, y, size, size, memory, 0, menuFlagFrame_ * original, original, original, SRCCOPY);
                        SetBrushOrgEx(dc, previousOrigin.x, previousOrigin.y, nullptr);
                        SetStretchBltMode(dc, previousMode);
                    }
                }
                SelectObject(memory, old);
            }
            DeleteDC(memory);
        }
    }

    bool MenuBarBounds(RECT& bar, RECT& window) const {
        if (IsIconic(window_) || !GetWindowRect(window_, &window)) return false;
        MENUBARINFO info = {};
        info.cbSize = sizeof(info);
        if (!GetMenuBarInfo(window_, OBJID_MENU, 0, &info)) return false;
        RECT client = {};
        GetClientRect(window_, &client);
        MapWindowPoints(window_, nullptr, reinterpret_cast<POINT*>(&client), 2);
        bar = {client.left, info.rcBar.top, client.right, client.top};
        return !IsRectEmpty(&bar);
    }

    void PaintMenuFlagFrame() {
        if (!menuFlag_ || paintingMenu_ || !IsWindowVisible(window_)) return;
        RECT bar = {}, window = {};
        if (!MenuBarBounds(bar, window)) return;
        OffsetRect(&bar, -window.left, -window.top);
        const RECT panel = MenuFlagPanel(bar);
        const auto screen = GetWindowDC(window_);
        if (!screen) return;
        const auto dc = mainBuffer_.Begin(screen, panel);
        PaintMenuFlag(dc, panel);
        mainBuffer_.End(screen, dc, panel);
        ReleaseDC(window_, screen);
    }

    bool MenuFlagLoading() const {
        return categoryJob_ || categoryIconJob_ || platformJob_ || browseJob_ || bannerJob_ ||
            (home_ && !detail_ && !downloadsVisible_ && (homeJob_ || homeImageJob_)) ||
            tileIconWarmupJob_ || iconBatchJob_ || entitySearchJob_ || userSearchIconJob_ ||
            profileJob_ || profileAvatarJob_ || profileIconJob_ || collectionsJob_ || collectionIconJob_ ||
            appIconJob_ || screenshotJob_ || previewJob_ || accountJob_ || accountAvatarJob_ ||
            distributionListJob_ || distributionIconJob_ || downloadIconJob_;
    }

    void UpdateMenuFlagAnimation() {
        const bool loading = menuFlag_ && MenuFlagLoading();
        if (loading == menuFlagAnimating_) return;
        if (loading) {
            menuFlagAnimating_ = SetTimer(window_, MenuFlagTimer, MenuFlagFrameTime, nullptr) != 0;
        } else {
            KillTimer(window_, MenuFlagTimer);
            menuFlagAnimating_ = false;
            menuFlagFrame_ = 0;
            PaintMenuFlagFrame();
        }
    }

    void AdvanceMenuFlag() {
        UpdateMenuFlagAnimation();
        if (!menuFlagAnimating_) return;
        menuFlagFrame_ = (menuFlagFrame_ + 1) % MenuFlagFrames;
        PaintMenuFlagFrame();
    }

    bool PaintBufferedMenuBar() {
        if (paintingMenu_ || !IsWindowVisible(window_)) return false;
        RECT bar = {}, window = {};
        if (!MenuBarBounds(bar, window)) return false;
        OffsetRect(&bar, -window.left, -window.top);
        const auto screen = GetWindowDC(window_);
        if (!screen) return false;

        // Native menu labels and the decorative flag share the window GDI buffer.
        const RECT bounds = {0, 0, bar.right, bar.bottom};
        const auto dc = mainBuffer_.Begin(screen, bounds);
        if (dc == screen) {
            ReleaseDC(window_, screen);
            return false;
        }
        paintingMenu_ = true;
        IntersectClipRect(dc, bar.left, bar.top, bar.right, bar.bottom);
        FillRect(dc, &bar, menuBackground_ ? menuBackground_ : GetSysColorBrush(COLOR_MENU));
        const int saved = SaveDC(dc);
        if (!saved) {
            mainBuffer_.Finish();
            paintingMenu_ = false;
            ReleaseDC(window_, screen);
            return false;
        }
        DefWindowProcW(window_, WM_PRINT, reinterpret_cast<WPARAM>(dc), PRF_NONCLIENT);
        RestoreDC(dc, saved);
        if (menuBackground_) {
            const RECT join = {bar.left, bar.bottom - 1, bar.right, bar.bottom};
            FillRect(dc, &join, menuBackground_);
        }
        if (menuFlag_) PaintMenuFlag(dc, MenuFlagPanel(bar));
        mainBuffer_.Finish();
        mainBuffer_.Copy(screen, bar, bar.left, bar.top);
        paintingMenu_ = false;
        ReleaseDC(window_, screen);
        return true;
    }

    LRESULT PaintNonClient(WPARAM wParam, LPARAM lParam) {
        RECT bar = {}, window = {};
        if (paintingMenu_ || !IsWindowVisible(window_) || !MenuBarBounds(bar, window))
            return DefWindowProcW(window_, WM_NCPAINT, wParam, lParam);

        const auto frame = CreateRectRgnIndirect(&window);
        const auto menu = CreateRectRgnIndirect(&bar);
        int remaining = ERROR;
        if (frame && menu && (wParam == 1 || CombineRgn(frame, reinterpret_cast<HRGN>(wParam), nullptr, RGN_COPY) != ERROR)) {
            if (RectInRegion(frame, &bar)) remaining = CombineRgn(frame, frame, menu, RGN_DIFF);
        }
        if (menu) DeleteObject(menu);
        if (remaining == ERROR) {
            if (frame) DeleteObject(frame);
            return DefWindowProcW(window_, WM_NCPAINT, wParam, lParam);
        }

        const auto result = remaining == NULLREGION ? 0 :
            DefWindowProcW(window_, WM_NCPAINT, reinterpret_cast<WPARAM>(frame), lParam);
        DeleteObject(frame);
        if (!PaintBufferedMenuBar()) return DefWindowProcW(window_, WM_NCPAINT, wParam, lParam);
        return result;
    }

    void PaintPanelBackground(HWND control, HDC dc, const RECT& rect) const {
        if (!menuBackground_) {
            FillRect(dc, &rect, GetSysColorBrush(COLOR_BTNFACE));
            return;
        }

        RECT window = {};
        GetWindowRect(window_, &window);
        POINT origin = {window.left, window.top};
        ScreenToClient(control, &origin);
        LPtoDP(dc, &origin, 1);
        POINT previous = {};
        if (SetBrushOrgEx(dc, origin.x, origin.y, &previous)) {
            FillRect(dc, &rect, menuBackground_);
            SetBrushOrgEx(dc, previous.x, previous.y, nullptr);
        } else {
            FillRect(dc, &rect, GetSysColorBrush(COLOR_BTNFACE));
        }
    }

    void PaintPanelDivider(HDC dc, const RECT& rect, int top) const {
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        for (int y = 0; y < 2; ++y) {
            if (top + y < rect.top || top + y >= rect.bottom) continue;
            const RECT divider = {rect.left, top + y, rect.right, top + y + 1};
            const auto previousColor = SetDCBrushColor(dc, menuBackground_ ? toolbarDivider_[y] :
                GetSysColor(y == 0 ? COLOR_3DSHADOW : COLOR_3DHIGHLIGHT));
            FillRect(dc, &divider, brush);
            if (previousColor != CLR_INVALID) SetDCBrushColor(dc, previousColor);
        }
    }

    void PaintTopBackground(HWND control, HDC dc, const RECT& rect) const {
        PaintPanelBackground(control, dc, rect);
        PaintPanelDivider(dc, rect, 0);
    }

    HIMAGELIST LoadSearchArrow(WORD resource) const {
        const auto bitmap = static_cast<HBITMAP>(LoadImageW(instance_, MAKEINTRESOURCEW(resource),
            IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
        if (!bitmap) return nullptr;

        auto images = ImageList_Create(SearchArrowSize, SearchArrowSize, ILC_COLOR32 | ILC_MASK, 2, 0);
        DIBSECTION image = {};
        bool ready = images && GetObjectW(bitmap, sizeof(image), &image) == sizeof(image) &&
                     image.dsBm.bmBits && ImageList_Add(images, bitmap, nullptr) == 0;
        if (ready) {
            // Reserve the toolbar's icon slot with a transparent image.
            ZeroMemory(image.dsBm.bmBits, image.dsBm.bmWidthBytes * image.dsBm.bmHeight);
            BYTE maskBits[SearchArrowSize * ((SearchArrowSize + 15) / 16) * 2];
            memset(maskBits, 0xff, sizeof(maskBits));
            const auto mask = CreateBitmap(SearchArrowSize, SearchArrowSize, 1, 1, maskBits);
            ready = mask && ImageList_Add(images, bitmap, mask) == 1;
            if (mask) DeleteObject(mask);
        }
        DeleteObject(bitmap);
        if (images && !ready) {
            ImageList_Destroy(images);
            images = nullptr;
        }
        return images;
    }

    LRESULT DrawSearchButton(const NMCUSTOMDRAW& draw) const {
        if (!searchImages_) return CDRF_DODEFAULT;
        if (draw.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYPOSTPAINT;
        RECT button = {};
        if (draw.dwDrawStage == CDDS_POSTPAINT &&
            SendMessageW(searchToolbar_, TB_GETRECT, RunCatalogSearch, reinterpret_cast<LPARAM>(&button))) {
            const bool hot = SendMessageW(searchToolbar_, TB_GETHOTITEM, 0, 0) == 0;
            const auto images = hot && hotSearchImages_ ? hotSearchImages_ : searchImages_;
            ImageList_Draw(images, 0, draw.hdc, button.left + Px(6),
                           button.top + (button.bottom - button.top - SearchArrowSize) / 2, ILD_TRANSPARENT);
        }
        return CDRF_DODEFAULT;
    }

    bool InitializeSearchToolbar() {
        searchToolbar_ = ControlWindow(TOOLBARCLASSNAMEW, L"", WS_VISIBLE | WS_TABSTOP |
            TBSTYLE_FLAT | TBSTYLE_LIST | TBSTYLE_TOOLTIPS | TBSTYLE_TRANSPARENT |
            CCS_NODIVIDER | CCS_NORESIZE | CCS_NOPARENTALIGN);
        if (!searchToolbar_) return false;

        searchImages_ = LoadSearchArrow(IDB_SEARCH_ARROW);
        if (searchImages_) hotSearchImages_ = LoadSearchArrow(IDB_SEARCH_ARROW_HOT);
        SendMessageW(searchToolbar_, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
        SendMessageW(searchToolbar_, TB_SETEXTENDEDSTYLE, 0, TBSTYLE_EX_MIXEDBUTTONS | TBSTYLE_EX_DRAWDDARROWS);
        SendMessageW(searchToolbar_, TB_SETIMAGELIST, 0, reinterpret_cast<LPARAM>(searchImages_));
        if (hotSearchImages_)
            SendMessageW(searchToolbar_, TB_SETHOTIMAGELIST, 0, reinterpret_cast<LPARAM>(hotSearchImages_));
        SendMessageW(searchToolbar_, TB_SETBITMAPSIZE, 0, MAKELPARAM(SearchArrowSize, SearchArrowSize));
        SendMessageW(searchToolbar_, TB_SETPADDING, 0, MAKELPARAM(Px(4), 0));
        SendMessageW(searchToolbar_, TB_SETBUTTONSIZE, 0, MAKELPARAM(SearchButtonWidth(), SearchButtonHeight()));
        const TBBUTTON button = {searchImages_ ? 1 : I_IMAGENONE, RunCatalogSearch, TBSTATE_ENABLED, BTNS_DROPDOWN | BTNS_SHOWTEXT,
                                 {}, 0, reinterpret_cast<INT_PTR>(Tr(L"Найти", L"Find"))};
        if (!SendMessageW(searchToolbar_, TB_ADDBUTTONSW, 1, reinterpret_cast<LPARAM>(&button))) return false;
        TBBUTTONINFOW info = {};
        info.cbSize = sizeof(info);
        info.dwMask = TBIF_SIZE;
        info.cx = SearchButtonWidth();
        return SendMessageW(searchToolbar_, TB_SETBUTTONINFOW, RunCatalogSearch,
                            reinterpret_cast<LPARAM>(&info)) != FALSE;
    }

    HIMAGELIST LoadToolbarImages(HMODULE shell, int size, bool hot) const {
        const auto bitmap = static_cast<HBITMAP>(LoadImageW(shell, MAKEINTRESOURCEW(hot ? 215 : 214),
                                                            IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
        if (!bitmap) return nullptr;
        BITMAP info = {};
        GetObjectW(bitmap, sizeof(info), &info);
        HIMAGELIST images = nullptr;
        if (info.bmWidth == 47 * size && info.bmHeight == size && info.bmBitsPixel == 32) {
            images = ImageList_Create(size, size, ILC_COLOR32 | ILC_MASK, 47, 0);
            if (images && ImageList_Add(images, bitmap, nullptr) < 0) {
                ImageList_Destroy(images);
                images = nullptr;
            }
        }
        DeleteObject(bitmap);
        return images;
    }

    void ApplyTheme() {
        HIGHCONTRASTW contrast = {sizeof(contrast), 0, nullptr};
        highContrast_ = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
                        (contrast.dwFlags & HCF_HIGHCONTRASTON) != 0;
        BOOL effects = TRUE;
        SystemParametersInfoW(SPI_GETUIEFFECTS, 0, &effects, 0);
        paneAnimation_ = effects && !highContrast_;
        if (sidebarTheme_) CloseThemeData(sidebarTheme_);
        if (treeTheme_) CloseThemeData(treeTheme_);
        const bool visualStyles = !highContrast_ && IsThemeActive();
        classicPane_ = !visualStyles;
        RefreshDownloadTheme();
        UpdateMenuBackground(true);
        detailInstallSnapshot_.Invalidate();
        detailAllAddonsSnapshot_.Invalidate();
        detailAddCollectionSnapshot_.Invalidate();
        detailPickCollectionsSnapshot_.Invalidate();
        reviewStarsSnapshot_.Invalidate();
        reviewSaveSnapshot_.Invalidate();
        reviewDeleteSnapshot_.Invalidate();
        if (accountTree_) InvalidateRect(accountTree_, nullptr, FALSE);
        for (auto& measure : paneDetailsMeasures_) measure.width = 0;
        for (auto control : {paneInstall_, paneWebsite_, paneLunaStore_, paneAddons_, detailInstall_, reviewStars_, reviewSave_, reviewDelete_}) {
            if (control) InvalidateRect(control, nullptr, FALSE);
        }
        sidebarTheme_ = pane_ && visualStyles ? OpenThemeData(pane_, L"ExplorerBar") : nullptr;
        treeTheme_ = tree_ && visualStyles ? OpenThemeData(tree_, L"TreeView") : nullptr;

        shellPane_.Load(pane_ && visualStyles, dpi_);
        panePadding_ = PaneMargins(EBP_HEADERBACKGROUND, MARGINS{Px(12), Px(12), Px(12), Px(10)});
        bodyPadding_ = classicPane_ ? MARGINS{Px(12), Px(12), Px(9), Px(9)} :
                      PaneMargins(EBP_NORMALGROUPBACKGROUND, MARGINS{Px(4), Px(4), Px(3), Px(3)});
        headerHeight_ = Px(classicPane_ ? 23 : 25);
        SIZE metrics = {};
        if (sidebarTheme_ && SUCCEEDED(GetThemePartSize(sidebarTheme_, nullptr, EBP_NORMALGROUPHEAD,
                                                       0, nullptr, TS_TRUE, &metrics)) && metrics.cy > 0)
            headerHeight_ = metrics.cy;
        if (shellPane_.hasPaneInsets)
            panePadding_ = ShellMargins(shellPane_.paneInsets, shellPane_.paneEdge);
        if (shellPane_.hasBodyInsets)
            bodyPadding_ = ShellMargins(shellPane_.bodyInsets, shellPane_.bodyEdge);
        const auto headerSize = shellPane_.header.Size();
        if (headerSize.cy > 0)
            headerHeight_ = Px(static_cast<int>(headerSize.cy));
        for (const auto& arrow : shellPane_.arrows) {
            if (arrow.Size().cy <= 0) continue;
            const auto inset = ShellMargins(shellPane_.headerInsets, shellPane_.headerEdge);
            const int height = Px(static_cast<int>(arrow.Size().cy)) + inset.cyTopHeight + inset.cyBottomHeight;
            headerHeight_ = (std::max)(headerHeight_, height);
        }
        catalogAccent_ = CatalogAccent();
        headerHeight_ = (std::max)(headerHeight_, Px(18));
        if (!paneAnimation_ && pane_) {
            accountSlide_.Finish();
            categorySlide_.Finish();
            detailSlide_.Finish();
            KillTimer(pane_, PaneTimer);
        }
        if (tree_) InvalidateRect(tree_, nullptr, FALSE);
        if (paneBar_) InvalidateRect(paneBar_, nullptr, TRUE);
        if (distributionWindow_)
            RedrawWindow(distributionWindow_, nullptr, nullptr, RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN);
    }

    void ToolState(int message, int command, bool active) const {
        const int query = message == TB_ENABLEBUTTON ? TB_ISBUTTONENABLED : TB_ISBUTTONHIDDEN;
        if ((SendMessageW(toolbar_, query, command, 0) != FALSE) != active)
            SendMessageW(toolbar_, message, command, MAKELPARAM(active, 0));
    }

    void AddColumn(HWND list, int index, const wchar_t* title, int width) const {
        LVCOLUMNW column = {};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.cx = Px(width);
        column.iSubItem = index;
        column.pszText = const_cast<wchar_t*>(title);
        ListView_InsertColumn(list, index, &column);
    }

    void FillTree() {
        Stop(categoryIconJob_);
        categoryIconCursor_ = 0;
        categoryRows_.clear();
        if (ImageList_GetImageCount(folderImages_) > 1) {
            for (int i = ImageList_GetImageCount(folderImages_) - 1; i > 0; --i)
                ImageList_Remove(folderImages_, i);
        }
        const RedrawPause redraw(tree_);
        fillingTree_ = true;
        hotCategory_ = nullptr;
        TreeView_DeleteAllItems(tree_);
        HTREEITEM selected = nullptr;
        TVINSERTSTRUCTW item = {};
        item.hParent = TVI_ROOT;
        item.hInsertAfter = TVI_LAST;
        item.item.mask = TVIF_TEXT | TVIF_PARAM | TVIF_IMAGE | TVIF_SELECTEDIMAGE;
        item.item.pszText = const_cast<wchar_t*>(Tr(L"Все приложения", L"All applications"));
        selected = TreeView_InsertItem(tree_, &item);
        for (const auto& category : categories_) {
            item.item.lParam = category.id;
            item.item.pszText = const_cast<wchar_t*>(category.name.c_str());
            const auto inserted = TreeView_InsertItem(tree_, &item);
            categoryRows_.push_back(inserted);
            if (categoryId_ == category.id) selected = inserted;
        }
        TreeView_SelectItem(tree_, selected);
        fillingTree_ = false;
        LoadNextCategoryIcon();
    }

    void Arrange(HWND control, int x, int y, int width, int height, bool visible = true) const {
        RECT old;
        GetWindowRect(control, &old);
        MapWindowPoints(nullptr, GetParent(control), reinterpret_cast<POINT*>(&old), 2);
        width = (std::max)(0, width);
        height = (std::max)(0, height);
        UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
        if (old.left == x && old.top == y) flags |= SWP_NOMOVE;
        if (old.right - old.left == width && old.bottom - old.top == height) flags |= SWP_NOSIZE;
        if (((GetWindowLongW(control, GWL_STYLE) & WS_VISIBLE) != 0) != visible)
            flags |= visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW;
        if (!(flags & SWP_NOMOVE) || !(flags & SWP_NOSIZE) || (flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW)))
            SetWindowPos(control, nullptr, x, y, width, height, flags);
    }

    int SidebarRight() const { return sidebarVisible_ ? Px(212) : 0; }
    int ContentLeft() const { return SidebarRight() + Px(17); }
    int ContentTop() const { return ToolbarHeight() + SearchPanelHeight(); }
    int ToolbarHeight() const { return Px(42); }
    static constexpr int SearchArrowSize = 20;
    int SearchPanelHeight() const { return Px(28); }
    int SearchFieldHeight() const { return Px(22); }
    int SearchButtonHeight() const { return Px(24); }
    int SearchButtonWidth() const { return Px(78); }
    int TileIconSize() const { return Px(48); }
    bool StoreCardsView() const { return catalogView_ == CatalogView::Cards; }
    static bool IsDetailsView(CatalogView view) {
        return view == CatalogView::Details || view == CatalogView::DetailsLarge;
    }
    bool UsesSmallCatalogIcons() const {
        return catalogView_ == CatalogView::List || IsDetailsView(catalogView_);
    }
    RECT CategoryHeader(int right) const {
        const auto category = ActiveCategory();
        const int height = category && !category->description.empty() ? 88 : 60;
        const int top = ContentTop();
        return RECT{SidebarRight(), top, right, top + Px(height)};
    }

    RECT HeaderRect(const RECT& group) const {
        return RECT{group.left, group.top, group.right, (std::min)(group.bottom, group.top + headerHeight_)};
    }

    bool ShowingCollectionOverview() const {
        return collectionsVisible_ && !notificationsVisible_ && !selectedCollection_.id && !downloadsVisible_;
    }

    bool ShowingEntitySearch() const { return entitySearch_ != SearchKind::Apps && !downloadsVisible_; }
    bool ShowingDetails() const { return detail_ && !downloadsVisible_; }
    bool ShowingApplication() const { return ShowingDetails() && !ShowingEntitySearch() && !profileId_ && !collectionsVisible_ && !notificationsVisible_; }

    bool ShowingProfile() const {
        return ShowingDetails() && profileId_ && !collectionsVisible_ && !notificationsVisible_;
    }

    bool ShowingPageAction(HWND link) const {
        return ShowingApplication() || (link == paneLunaStore_ && ShowingProfile());
    }

    int PageActionRows() const {
        return ShowingApplication() ? 4 : ShowingProfile() ? 1 : 0;
    }

    RECT PageActionsGroup() const {
        const int top = panePadding_.cyTopHeight - paneScroll_;
        return RECT{panePadding_.cxLeftWidth, top, paneWidth_ - panePadding_.cxRightWidth,
                    top + headerHeight_ + bodyPadding_.cyTopHeight +
                    PageActionRows() * TreeView_GetItemHeight(tree_) + bodyPadding_.cyBottomHeight};
    }

    int FirstPaneGroupTop() const {
        return PageActionRows() ? PageActionsGroup().bottom + (shellPane_.gap ? shellPane_.gap : Px(14)) :
                                  panePadding_.cyTopHeight - paneScroll_;
    }

    RECT AccountGroup(bool full = false) const {
        if (!accountSession_) return {};
        const int top = FirstPaneGroupTop();
        const int rowHeight = tree_ ? TreeView_GetItemHeight(tree_) : Px(20);
        const int body = 3 * rowHeight + bodyPadding_.cyTopHeight + bodyPadding_.cyBottomHeight;
        const int height = headerHeight_ + static_cast<int>(body * (full ? 1.0 : accountSlide_.visible) + 0.5);
        return RECT{panePadding_.cxLeftWidth, top, paneWidth_ - panePadding_.cxRightWidth, top + height};
    }

    RECT CategoryGroup(bool full = false) const {
        const int top = accountSession_ ? AccountGroup().bottom + (shellPane_.gap ? shellPane_.gap : Px(14)) :
                                          FirstPaneGroupTop();
        const int rowHeight = tree_ ? TreeView_GetItemHeight(tree_) : Px(20);
        const int body = rowHeight * static_cast<int>(categories_.size() + 1) +
                         bodyPadding_.cyTopHeight + bodyPadding_.cyBottomHeight;
        const int height = headerHeight_ + static_cast<int>(body * (full ? 1.0 : categorySlide_.visible) + 0.5);
        return RECT{panePadding_.cxLeftWidth, top, paneWidth_ - panePadding_.cxRightWidth, top + height};
    }

    RECT DetailsGroup(bool full = false) const {
        const auto group = CategoryGroup();
        const int top = static_cast<int>(group.bottom) + (shellPane_.gap ? shellPane_.gap : Px(14));
        const int height = headerHeight_ + static_cast<int>(detailBodyHeight_ * (full ? 1.0 : detailSlide_.visible) + 0.5);
        return RECT{group.left, top, group.right, top + height};
    }

    RECT BodyRect(const RECT& group) const {
        return RECT{group.left, HeaderRect(group).bottom, group.right, group.bottom};
    }

    RECT BodyContent(RECT body) const {
        body.left += bodyPadding_.cxLeftWidth;
        body.top += bodyPadding_.cyTopHeight;
        body.right -= bodyPadding_.cxRightWidth;
        body.bottom -= bodyPadding_.cyBottomHeight;
        return body;
    }

    BYTE PaneOpacity(const PaneSlide& slide) const {
        return static_cast<BYTE>(255 * slide.visible + 0.5);
    }

    void ArrangePaneTree() {
        // The native controls keep keyboard navigation and selection off the visible surface.
        for (auto link : {paneInstall_, paneWebsite_, paneLunaStore_, paneAddons_}) {
            const auto row = PageActionRect(link);
            Arrange(link, OffscreenDetailX, 0, row.right - row.left, row.bottom - row.top, ShowingPageAction(link));
        }
        for (auto tree : {accountTree_, tree_}) {
            const auto bounds = PaneTreeBounds(tree);
            const bool expanded = tree == accountTree_ ? accountSession_ && accountSlide_.expanded : categorySlide_.expanded;
            const auto viewport = tree == accountTree_ ? accountViewport_ : treeViewport_;
            Arrange(tree, 0, 0, bounds.right - bounds.left, bounds.bottom - bounds.top);
            Arrange(viewport, OffscreenDetailX, 0, bounds.right - bounds.left, bounds.bottom - bounds.top,
                    sidebarVisible_ && expanded);
        }
    }

    int MeasurePaneText(HDC dc, HFONT font, int width, const std::wstring& text) const {
        if (text.empty()) return 0;
        RECT rect = {0, 0, width, 0};
        const auto old = SelectObject(dc, font);
        DrawTextW(dc, text.c_str(), -1, &rect, PaneTextFlags | DT_CALCRECT);
        if (old && old != HGDI_ERROR) SelectObject(dc, old);
        return rect.bottom;
    }

    struct PaneDetailsMeasure {
        int width = 0;
        int title = 0, text = 0;
    };

    void MeasurePaneDetails(bool scrolling) {
        const auto content = BodyContent(DetailsGroup(true));
        const int width = (std::max)(1, static_cast<int>(content.right - content.left));
        auto& measure = paneDetailsMeasures_[scrolling ? 1 : 0];
        if (width != measure.width) {
            const auto dc = GetDC(pane_);
            if (dc) {
                measure.title = MeasurePaneText(dc, bold_, width, detailTitle_);
                measure.text = MeasurePaneText(dc, font_, width, detailDescription_);
                measure.width = width;
                ReleaseDC(pane_, dc);
            }
        }
        detailTitleHeight_ = measure.title;
        detailTextGap_ = detailDescription_.empty() ? 0 : Px(2);
        detailBodyHeight_ = bodyPadding_.cyTopHeight + detailTitleHeight_ + detailTextGap_ +
                            measure.text + bodyPadding_.cyBottomHeight;
    }

    void UpdatePaneLayout() {
        if (!sidebarVisible_ || !pane_) return;
        std::wstring title, description;
        if (downloadsVisible_) {
            title = Tr(L"Загрузки", L"Downloads");
        } else if (ShowingEntitySearch()) {
            title = entityQuery_;
        } else if (notificationsVisible_) {
            title = Tr(L"Уведомления", L"Notifications");
        } else if (collectionsVisible_) {
            title = selectedCollection_.title.empty() ? Tr(L"Коллекции", L"Collections") : selectedCollection_.title;
            if (selectedCollection_.id > 0) {
                description = Tr(L"ID коллекции: ", L"Collection ID: ") + std::to_wstring(selectedCollection_.id);
                if (selectedCollection_.ownerId > 0)
                    description += Tr(L"\nID владельца: ", L"\nOwner ID: ") + std::to_wstring(selectedCollection_.ownerId);
            }
        } else if (ShowingProfile()) {
            title = profile_.name.empty() ? Tr(L"Профиль", L"Profile") : profile_.name;
            description = Tr(L"ID профиля: ", L"Profile ID: ") + std::to_wstring(profileId_);
        } else if (ShowingApplication()) {
            title = app_.title;
            description = Tr(L"ID приложения: ", L"Application ID: ") + std::to_wstring(app_.id);
            if (!app_.version.empty()) description += Tr(L"\nВерсия: ", L"\nVersion: ") + app_.version;
            if (!app_.platforms.empty()) description += Tr(L"\nПлатформы: ", L"\nPlatforms: ") + app_.platforms;
        } else if (home_) {
            title = Tr(L"Домой", L"Home");
        } else if (addonsParent_.id) {
            title = AddonsTitle(addonsParent_);
        } else if (const auto category = ActiveCategory()) {
            title = category->name;
            description = Tr(L"ID категории: ", L"Category ID: ") + std::to_wstring(category->id);
        } else {
            title = searchQuery_.empty() ? Tr(L"Все приложения", L"All applications") :
                                          Tr(L"Результаты поиска", L"Search results");
            if (loadedCategory_ == categoryId_)
                description = Tr(L"Приложений: ", L"Applications: ") + std::to_wstring(apps_.count);
        }
        const bool changedText = detailTitle_ != title || detailDescription_ != description;
        detailTitle_ = std::move(title);
        detailDescription_ = std::move(description);

        const int previousWidth = paneWidth_;
        const int previousScroll = paneScroll_;
        const int previousContentHeight = paneContentHeight_;
        paneWidth_ = SidebarRight();
        if (changedText) {
            for (auto& measure : paneDetailsMeasures_) measure.width = 0;
        }
        MeasurePaneDetails(false);
        const int page = PaneHeight();
        const auto contentHeight = [this] {
            return static_cast<int>(DetailsGroup().bottom) + paneScroll_ + panePadding_.cyBottomHeight;
        };
        const bool needsScroll = page > 0 && contentHeight() > page;
        const bool hasScroll = (GetWindowLongPtrW(paneBar_, GWL_STYLE) & WS_VISIBLE) != 0;
        const int scrollWidth = GetSystemMetrics(SM_CXVSCROLL);
        if (needsScroll) {
            paneWidth_ = (std::max)(0, paneWidth_ - scrollWidth);
            MeasurePaneDetails(true);
        }

        paneContentHeight_ = contentHeight();
        paneScroll_ = (std::min)(paneScroll_, (std::max)(0, paneContentHeight_ - page));
        if (previousContentHeight != paneContentHeight_ || paneLayoutHeight_ != page ||
            previousScroll != paneScroll_ || needsScroll != hasScroll) {
            SCROLLINFO info = {sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS, 0,
                               (std::max)(0, paneContentHeight_ - 1), static_cast<UINT>(page), paneScroll_, 0};
            SetScrollInfo(paneBar_, SB_CTL, &info, hasScroll && needsScroll);
        }
        Arrange(paneBar_, paneWidth_, 0, scrollWidth, page, needsScroll);
        ArrangePaneTree();
        const int actionRows = PageActionRows();
        const bool changedActions = actionRows != paintedPageActionRows_;
        paintedPageActionRows_ = actionRows;
        if (changedActions || previousWidth != paneWidth_ || previousScroll != paneScroll_ || paneLayoutHeight_ != page) {
            // The backdrop is stretched to the viewport, so a change in its size can affect all of it.
            InvalidateRect(pane_, nullptr, FALSE);
        } else {
            InvalidatePaneSections(changedText);
        }
        SavePaneSections();
        paneLayoutHeight_ = page;
    }

    int ActivePaneCategory() const {
        return !home_ && !detail_ && !downloadsVisible_ && !addonsParent_.id && searchQuery_.empty() ? categoryId_ : -1;
    }

    int ActivePaneAccountCommand() const {
        if (!accountSession_ || !ShowingDetails()) return 0;
        if (notificationsVisible_) return Notifications;
        if (collectionsVisible_)
            return ShowingCollectionOverview() && !collectionsOwner_ ? Collections : 0;
        return profileId_ && profileId_ == accountProfileId_ ? MyProfile : 0;
    }

    void InvalidatePaneSections(bool changedText) const {
        const auto account = AccountGroup();
        if (!EqualRect(&account, &paintedAccount_) || ActivePaneAccountCommand() != paintedAccountCommand_) {
            RECT dirty = {};
            if (UnionRect(&dirty, &account, &paintedAccount_)) InvalidateRect(pane_, &dirty, FALSE);
        }
        const auto category = CategoryGroup();
        const auto details = DetailsGroup();
        RECT dirty = {};
        if (!EqualRect(&category, &paintedCategory_) || ActivePaneCategory() != paintedCategoryId_ ||
            PaneOpacity(categorySlide_) != categoryOpacity_ ||
            categoryAnimating_ != (categorySlide_.duration != 0)) {
            if (UnionRect(&dirty, &category, &paintedCategory_))
                InvalidateRect(pane_, &dirty, FALSE);
        }
        if (!EqualRect(&details, &paintedDetails_) || changedText || PaneOpacity(detailSlide_) != detailOpacity_) {
            if (UnionRect(&dirty, &details, &paintedDetails_))
                InvalidateRect(pane_, &dirty, FALSE);
        }
    }

    void SavePaneSections() {
        paintedAccount_ = AccountGroup();
        paintedCategory_ = CategoryGroup();
        paintedCategoryId_ = ActivePaneCategory();
        paintedAccountCommand_ = ActivePaneAccountCommand();
        paintedDetails_ = DetailsGroup();
        categoryOpacity_ = PaneOpacity(categorySlide_);
        detailOpacity_ = PaneOpacity(detailSlide_);
        categoryAnimating_ = categorySlide_.duration != 0;
    }

    void SetPaneScroll(int position) {
        const int next = (std::max)(0, (std::min)(position, paneContentHeight_ - PaneHeight()));
        if (paneScroll_ == next) return;
        paneScroll_ = next;
        SCROLLINFO info = {sizeof(info), SIF_POS, 0, 0, 0, paneScroll_, 0};
        SetScrollInfo(paneBar_, SB_CTL, &info, TRUE);
        ArrangePaneTree();
        POINT cursor = {};
        GetCursorPos(&cursor);
        const bool overPane = WindowFromPoint(cursor) == pane_;
        ScreenToClient(pane_, &cursor);
        UpdatePaneHover(overPane ? cursor : POINT{-1, -1});
        SavePaneSections();
        InvalidateRect(pane_, nullptr, FALSE);
    }

    void ScrollPane(int command) {
        const int line = TreeView_GetItemHeight(tree_);
        switch (command) {
        case SB_LINEUP: SetPaneScroll(paneScroll_ - line); break;
        case SB_LINEDOWN: SetPaneScroll(paneScroll_ + line); break;
        case SB_PAGEUP: SetPaneScroll(paneScroll_ - PaneHeight()); break;
        case SB_PAGEDOWN: SetPaneScroll(paneScroll_ + PaneHeight()); break;
        case SB_TOP: SetPaneScroll(0); break;
        case SB_BOTTOM: SetPaneScroll(paneContentHeight_); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: {
            SCROLLINFO info = {sizeof(info), SIF_TRACKPOS, 0, 0, 0, 0, 0};
            if (GetScrollInfo(paneBar_, SB_CTL, &info)) SetPaneScroll(info.nTrackPos);
            break;
        }
        }
    }

    void WheelPane(int delta) {
        paneWheel_ += delta;
        const int steps = paneWheel_ / WHEEL_DELTA;
        paneWheel_ %= WHEEL_DELTA;
        if (!steps) return;
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        const int distance = lines == WHEEL_PAGESCROLL ? PaneHeight() :
            static_cast<int>(lines) * TreeView_GetItemHeight(tree_);
        SetPaneScroll(paneScroll_ - steps * distance);
    }

    int PaneHeight() const { return (std::max)(0, contentBottom_ - ContentTop()); }
    int TileWidth() const { return Px(222); }
    int TilePitchHeight() const { return Px(StoreCardsView() ? 99 : 64); }

    void PaintLivePageHeaders() {
        // Flush each visible surface after layout, as the downloads page does.
        for (auto control : {window_, pageHeading_, pane_, detailPanel_, searchLabel_, searchEdit_, searchToolbar_}) {
            if (control && IsWindowVisible(control))
                RedrawWindow(control, nullptr, nullptr, RDW_UPDATENOW | RDW_NOERASE | RDW_NOCHILDREN);
        }
    }

    void Layout(bool liveResize = false) {
        if (!tiles_ || !placeholder_) return;
        RECT rect = {};
        GetClientRect(window_, &rect);
        const bool widthChanged = rect.right != layoutWidth_;
        const bool heightChanged = rect.bottom != layoutHeight_;
        if (widthChanged || heightChanged) {
            SendMessageW(status_, WM_SIZE, 0, 0);
            LayoutStatusProgress();
            layoutWidth_ = rect.right;
            layoutHeight_ = rect.bottom;
        }
        RECT status;
        GetWindowRect(status_, &status);
        const int bottom = rect.bottom - (status.bottom - status.top);
        contentBottom_ = bottom;
        const int x = ContentLeft();
        const int top = ContentTop();
        const int right = rect.right;
        const int width = right - x;

        if (!liveResize || widthChanged) {
            LayoutToolbar(rect.right);
            const int searchTop = ToolbarHeight() + (SearchPanelHeight() - SearchFieldHeight()) / 2;
            const int buttonLeft = right - Px(6) - SearchButtonWidth();
            Arrange(searchLabel_, Px(8), searchTop, Px(44), SearchFieldHeight());
            Arrange(searchEdit_, Px(54), searchTop, buttonLeft - Px(58), SearchFieldHeight());
            RECT searchButton = {0, 0, SearchButtonWidth(), SearchButtonHeight()};
            SendMessageW(searchToolbar_, TB_GETRECT, RunCatalogSearch, reinterpret_cast<LPARAM>(&searchButton));
            const int buttonHeight = searchButton.bottom - searchButton.top;
            const int buttonTop = ToolbarHeight() + (SearchPanelHeight() - buttonHeight) / 2 - searchButton.top;
            Arrange(searchToolbar_, buttonLeft, buttonTop, SearchButtonWidth(), searchButton.bottom);
        }
        if (!liveResize || widthChanged) UpdateMenuBackground();
        ToolState(TB_HIDEBUTTON, CancelDownload, downloadJob_ == nullptr);
        Arrange(pane_, 0, top, SidebarRight(), PaneHeight(), sidebarVisible_);
        if (!liveResize || heightChanged) UpdatePaneLayout();

        const bool showHome = home_ && !detail_ && !downloadsVisible_;
        const bool showUsers = ShowingEntitySearch() && entitySearch_ == SearchKind::Users;
        const bool showDetails = detail_ && !downloadsVisible_ && !showUsers;
        const bool showCatalog = !home_ && !detail_ && !downloadsVisible_;
        const bool showOverlay = !overlay_.empty() && showCatalog &&
                                 (apps_.items.empty() || tileIconWarmupJob_);
        const bool collectionOverview = ShowingCollectionOverview();
        const bool showAddons = showCatalog && addonsParent_.id;
        const bool fullHeading = showHome || showAddons || collectionOverview || ShowingEntitySearch();
        const bool showHeading = fullHeading || (showCatalog && StoreCardsView());
        const int headingBottom = fullHeading ? top + Px(44) : CategoryHeader(right).bottom;
        Arrange(pageHeading_, SidebarRight(), top, right - SidebarRight(), headingBottom - top, showHeading);
        if (showHeading && !liveResize) InvalidateRect(pageHeading_, nullptr, FALSE);
        const bool showCollectionApps = showDetails && !notificationsVisible_ && selectedCollection_.id && !collectionApps_.empty();
        const int detailWidth = right - SidebarRight();
        const int detailHeight = showCollectionApps ?
            (std::min)(CollectionHeaderHeight(detailWidth - GetSystemMetrics(SM_CXVSCROLL) - 2 * DetailPadding()),
                       (std::max)(Px(75), (bottom - top) / 2)) : bottom - top;
        const int detailTop = collectionOverview || ShowingEntitySearch() ? headingBottom : top;
        Arrange(userSearchList_, SidebarRight(), detailTop, detailWidth, bottom - detailTop,
                showUsers && !userSearchResults_.empty());
        if (showUsers) FitUserSearchView();
        Arrange(detailPanel_, SidebarRight(), detailTop, detailWidth, detailHeight - (detailTop - top), showDetails);
        if (showDetails) LayoutDetailPage();
        else if (distributionWindow_ && distributionForDetail_) DestroyWindow(distributionWindow_);
        if (homePanel_) {
            const int homeTop = top + Px(44);
            Arrange(homePanel_, SidebarRight(), homeTop, right - SidebarRight(), bottom - homeTop, showHome);
        }
        if (downloadsPanel_) {
            const int pageWidth = right - SidebarRight();
            const int pageHeight = bottom - top;
            if (downloadsVisible_) LayoutDownloads(pageWidth, pageHeight);
            Arrange(downloadsPanel_, SidebarRight(), top, pageWidth, pageHeight, downloadsVisible_);
        }
        const int tilesX = SidebarRight();
        const int tilesTop = showCollectionApps ? top + detailHeight :
            showCatalog && showHeading ? headingBottom : top;
        Arrange(tiles_, tilesX, tilesTop, right - tilesX,
                bottom - tilesTop, showCollectionApps || (showCatalog && !showOverlay));
        if (showCatalog || showCollectionApps) {
            UpdateCatalogDescriptionColumn();
            FitTiles();
        }
        const bool showUserMessage = showUsers && userSearchResults_.empty();
        Arrange(userSearchMessage_, x + Px(5), detailTop + Px(12), width - Px(12), Px(52), showUserMessage);
        Arrange(placeholder_, x + Px(5), tilesTop + Px(12), width - Px(12), Px(52), showOverlay);
        if (!liveResize) InvalidateRect(window_, nullptr, FALSE);
    }

    void LayoutDownloads(int width, int height) {
        const int inset = Px(16);
        const int listWidth = (std::max)(0, width - 2 * inset);
        const int actionHeight = DownloadActionsHeight(listWidth);
        const int actionTop = height - actionHeight - Px(3);
        const int tableTop = Px(53);
        const int tableHeight = (std::max)(0, actionTop - Px(58));
        RECT table = {};
        RECT actions = {};
        GetClientRect(downloadsPanel_, &table);
        const bool pageResized = table.right != width || table.bottom != height;
        GetWindowRect(downloadActions_, &actions);
        MapWindowPoints(nullptr, downloadsPanel_, reinterpret_cast<POINT*>(&actions), 2);
        if (!pageResized && actions.left == inset && actions.top == actionTop &&
            actions.right - actions.left == listWidth && actions.bottom - actions.top == actionHeight) return;

        constexpr UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
        auto layout = BeginDeferWindowPos(2);
        if (layout) layout = DeferWindowPos(layout, downloads_, nullptr, inset, tableTop, listWidth, tableHeight, flags);
        if (layout) layout = DeferWindowPos(layout, downloadActions_, nullptr, inset, actionTop,
                                            listWidth, actionHeight, flags);
        if (!layout || !EndDeferWindowPos(layout)) {
            Arrange(downloads_, inset, tableTop, listWidth, tableHeight);
            Arrange(downloadActions_, inset, actionTop, listWidth, actionHeight);
        }
    }

    void TextAt(HDC dc, HFONT font, COLORREF color, RECT rect, const std::wstring& text,
                UINT flags = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX) const {
        const auto old = font ? SelectObject(dc, font) : nullptr;
        const auto oldColor = SetTextColor(dc, color);
        DrawTextW(dc, text.c_str(), -1, &rect, flags);
        if (oldColor != CLR_INVALID) SetTextColor(dc, oldColor);
        if (old && old != HGDI_ERROR) SelectObject(dc, old);
    }

    void Paint() {
        PAINTSTRUCT paint;
        const auto screen = BeginPaint(window_, &paint);
        RECT rect;
        GetClientRect(window_, &rect);
        const RECT dirty = paint.rcPaint;
        const auto dc = mainBuffer_.Begin(screen, dirty);
        FillRect(dc, &dirty, GetSysColorBrush(COLOR_WINDOW));
        if (!rebar_) {
            const RECT toolbar = {0, 0, rect.right, ToolbarHeight()};
            PaintTopBackground(window_, dc, toolbar);
        }
        SetBkMode(dc, TRANSPARENT);
        const int top = ContentTop();
        const int right = rect.right;
        const RECT searchRow = {0, ToolbarHeight(), right, top};
        PaintPanelBackground(window_, dc, searchRow);
        PaintPanelDivider(dc, searchRow, searchRow.top);
        PaintPanelDivider(dc, searchRow, top - 2);

        mainBuffer_.End(screen, dc, dirty);
        EndPaint(window_, &paint);
    }

    static MARGINS ShellMargins(const RECT& padding, const RECT& edge) {
        return MARGINS{padding.left + edge.left, padding.right + edge.right,
                       padding.top + edge.top, padding.bottom + edge.bottom};
    }

    void PaintPaneBorder(HDC dc, const RECT& rect, const RECT& edge, COLORREF color) const {
        if (color == CLR_INVALID) return;
        const RECT sides[] = {{rect.left, rect.top, rect.left + edge.left, rect.bottom},
                              {rect.left, rect.top, rect.right, rect.top + edge.top},
                              {rect.right - edge.right, rect.top, rect.right, rect.bottom},
                              {rect.left, rect.bottom - edge.bottom, rect.right, rect.bottom}};
        SetDCBrushColor(dc, color);
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        for (const auto& side : sides)
            if (!IsRectEmpty(&side)) FillRect(dc, &side, brush);
    }

    MARGINS PaneMargins(int part, MARGINS fallback) const {
        MARGINS margins = {};
        if (sidebarTheme_ && SUCCEEDED(GetThemeMargins(sidebarTheme_, nullptr, part, 0,
                                                       TMT_CONTENTMARGINS, nullptr, &margins)))
            return margins;
        return fallback;
    }

    bool DrawSidebarPart(HDC dc, int part, int state, const RECT& rect, const RECT* clip = nullptr) const {
        return sidebarTheme_ && SUCCEEDED(DrawThemeBackground(sidebarTheme_, dc, part, state, &rect, clip));
    }

    void PaneText(HDC dc, HTHEME theme, int part, int state, HFONT font, int systemColor,
                  const RECT& rect, const std::wstring& text,
                  UINT flags = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX) const {
        const auto old = SelectObject(dc, font);
        const bool drawn = theme && SUCCEEDED(DrawThemeText(theme, dc, part, state, text.c_str(), -1,
                                                           flags, 0, &rect));
        if (old && old != HGDI_ERROR) SelectObject(dc, old);
        if (!drawn) TextAt(dc, font, GetSysColor(systemColor), rect, text, flags);
    }

    void DrawPaneBackdrop(HDC dc, const RECT& rect) const {
        FillRect(dc, &rect, sidebarTheme_ ? GetThemeSysColorBrush(sidebarTheme_, COLOR_3DFACE) :
                 GetSysColorBrush(classicPane_ ? COLOR_WINDOW : COLOR_3DFACE));
        if (!shellPane_.pane.Draw(dc, rect)) DrawSidebarPart(dc, EBP_HEADERBACKGROUND, 0, rect);
        PaintPaneBorder(dc, rect, shellPane_.paneEdge, shellPane_.paneBorder);
    }

    void DrawGroupBody(HDC dc, const RECT& full, const RECT& clip) const {
        if (clip.bottom <= clip.top || clip.right <= clip.left) return;
        const int saved = SaveDC(dc);
        if (!saved) return;
        IntersectClipRect(dc, clip.left, clip.top, clip.right, clip.bottom);
        if (!shellPane_.body.Draw(dc, full) && !DrawSidebarPart(dc, EBP_NORMALGROUPBACKGROUND, 0, full))
            FillRect(dc, &clip, GetSysColorBrush(COLOR_WINDOW));
        if (classicPane_) {
            const int edge = Px(1);
            PaintPaneBorder(dc, full, RECT{edge, 0, edge, edge}, GetSysColor(COLOR_BTNFACE));
        } else {
            PaintPaneBorder(dc, full, shellPane_.bodyEdge, shellPane_.bodyBorder);
        }
        RestoreDC(dc, saved);
    }

    HDC BeginPaneLayer(HDC target, const RECT& clip, BYTE opacity) {
        if (opacity == 255) return target;
        const auto layer = layerBuffer_.Begin(target, clip);
        if (layer != target)
            BitBlt(layer, clip.left, clip.top, clip.right - clip.left, clip.bottom - clip.top,
                   target, clip.left, clip.top, SRCCOPY);
        return layer;
    }

    COLORREF PaneLinkColor(bool hot) const {
        const auto color = hot && shellPane_.hotLink != CLR_INVALID ? shellPane_.hotLink : shellPane_.link;
        if (color != CLR_INVALID) return color;
        COLORREF themedColor;
        if (treeTheme_ && SUCCEEDED(GetThemeColor(treeTheme_, TVP_TREEITEM, hot ? TREIS_HOT : TREIS_NORMAL,
                                                  TMT_TEXTCOLOR, &themedColor))) return themedColor;
        return GetSysColor(COLOR_WINDOWTEXT);
    }

    void LoadInstallArrow() {
        wchar_t directory[MAX_PATH] = {};
        const auto length = GetSystemDirectoryW(directory, ARRAYSIZE(directory));
        if (!length || length >= ARRAYSIZE(directory)) return;
        const auto path = std::wstring(directory, length) + L"\\shell32.dll";
        const auto shell = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
        if (shell) {
            for (const WORD resource : {230, 231}) {
                const auto bitmap = static_cast<HBITMAP>(LoadImageW(shell, MAKEINTRESOURCEW(resource),
                    IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
                if (!bitmap) continue;
                BITMAP metrics = {};
                if (GetObjectW(bitmap, sizeof(metrics), &metrics) && metrics.bmWidth >= 13 &&
                    metrics.bmWidth <= 32 && metrics.bmHeight >= 13 && metrics.bmHeight <= 32) {
                    installArrow_ = bitmap;
                    installArrowSize_ = {metrics.bmWidth, metrics.bmHeight};
                    break;
                }
                DeleteObject(bitmap);
            }
            FreeLibrary(shell);
        }
        if (!installArrow_)
            ExtractIconExW(path.c_str(), 290, nullptr, &installArrowIcon_, 1);
    }

    void DrawInstallArrow(HDC dc, int x, int y, int width, int height, bool disabled) const {
        if (installArrow_) {
            const auto source = CreateCompatibleDC(dc);
            if (source) {
                const auto old = SelectObject(source, installArrow_);
                const auto key = GetPixel(source, 0, 0);
                if (key == RGB(255, 0, 255))
                    TransparentBlt(dc, x, y, width, height, source, 0, 0, installArrowSize_.cx, installArrowSize_.cy, key);
                else
                    StretchBlt(dc, x, y, width, height, source, 0, 0,
                               installArrowSize_.cx, installArrowSize_.cy, SRCCOPY);
                SelectObject(source, old);
                DeleteDC(source);
            }
        } else if (installArrowIcon_) {
            DrawStateW(dc, nullptr, nullptr, reinterpret_cast<LPARAM>(installArrowIcon_), 0, x, y,
                       width, height, DST_ICON | (disabled ? DSS_DISABLED : DSS_NORMAL));
        } else {
            RECT arrow = {x, y, x + width, y + height};
            DrawFrameControl(dc, &arrow, DFC_SCROLL, DFCS_SCROLLRIGHT | (disabled ? DFCS_INACTIVE : 0));
        }
    }

    void DrawRemoveMark(HDC dc, int x, int y, int width, int height) const {
        if (toolbarImages_ && removeIconIndex_ >= 0) {
            IMAGELISTDRAWPARAMS image = {};
            image.cbSize = IMAGELISTDRAWPARAMS_V3_SIZE;
            image.himl = toolbarImages_;
            image.i = removeIconIndex_;
            image.hdcDst = dc;
            image.x = x;
            image.y = y;
            image.cx = width;
            image.cy = height;
            image.rgbBk = CLR_NONE;
            image.rgbFg = CLR_DEFAULT;
            image.fStyle = ILD_TRANSPARENT | ILD_SCALE;
            if (ImageList_DrawIndirect(&image)) return;
        }
        const auto color = highContrast_ ? GetSysColor(COLOR_WINDOWTEXT) : RGB(210, 32, 24);
        const auto pen = CreatePen(PS_SOLID, Px(1), color);
        if (!pen) return;
        const auto oldPen = SelectObject(dc, pen);
        const int inset = Px(3);
        const int left = x + inset, right = x + width - inset - 1;
        const int top = y + inset, bottom = y + height - inset - 1;
        MoveToEx(dc, left, top, nullptr);
        LineTo(dc, right, bottom);
        MoveToEx(dc, right, top, nullptr);
        LineTo(dc, left, bottom);
        SetPixelV(dc, right, bottom, color);
        SetPixelV(dc, left, bottom, color);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
    }

    void DrawDetailAction(HDC dc, const RECT& row, UINT state, bool hot, HWND action) const {
        const bool disabled = (state & ODS_DISABLED) != 0;
        const bool pressed = !disabled && (state & ODS_SELECTED) != 0;
        const bool install = action == detailInstall_;
        const bool remove = action == reviewDelete_;
        FillRect(dc, &row, GetSysColorBrush(COLOR_WINDOW));
        const int width = !remove && installArrow_ ? installArrowSize_.cx : GetSystemMetrics(SM_CXSMICON);
        const int height = !remove && installArrow_ ? installArrowSize_.cy : GetSystemMetrics(SM_CYSMICON);
        const int shift = pressed && !install ? Px(1) : 0;
        const int x = row.left + (install ? 0 : Px(3)) + shift;
        const int y = row.top + (row.bottom - row.top - height) / 2 + shift;
        if (remove) {
            if (reviewDeleteIcon_) DrawIconEx(dc, x, y, reviewDeleteIcon_, width, height, 0, nullptr, DI_NORMAL);
            else DrawRemoveMark(dc, x, y, width, height);
        } else if (disabled && !install && installArrow_) {
            PaintBuffer buffer;
            const RECT glyph = {x, y, x + width, y + height};
            const auto target = buffer.Begin(dc, glyph);
            FillRect(target, &glyph, GetSysColorBrush(COLOR_WINDOW));
            DrawInstallArrow(target, x, y, width, height, true);
            buffer.End(dc, target, glyph, 105);
        } else {
            DrawInstallArrow(dc, x, y, width, height, disabled);
        }

        const auto color = disabled ? GetSysColor(COLOR_GRAYTEXT) :
            highContrast_ ? GetSysColor(pressed || hot ? COLOR_HOTLIGHT : COLOR_WINDOWTEXT) :
            pressed || (hot && remove) ? RGB(174, 26, 26) :
            hot ? RGB(0, 118, 42) : GetSysColor(COLOR_WINDOWTEXT);
        RECT focus = {x + width + Px(7), row.top, row.right - (install ? 0 : Px(3)), row.bottom};
        SetBkMode(dc, TRANSPARENT);
        const auto label = install ? Tr(L"Установить…", L"Install…") :
            action == detailAllAddons_ ? Tr(L"Все аддоны", L"All add-ons") :
            remove ? Tr(L"Удалить отзыв", L"Delete review") : Tr(L"Отправить отзыв", L"Submit review");
        TextAt(dc, bold_, color, focus, label);
        if ((state & (ODS_FOCUS | ODS_NOFOCUSRECT)) == ODS_FOCUS)
            DrawFocusRect(dc, &focus);
    }

    void DrawPaneLinkIcon(HDC dc, HICON icon, int x, int y, int width, int height, bool disabled) const {
        if (!icon) return;
        if (disabled) {
            Gdiplus::Bitmap image(icon);
            if (image.GetLastStatus() == Gdiplus::Ok) {
                // Keep the icon's alpha channel and lighten its grayscale colors.
                const Gdiplus::ColorMatrix gray = {{
                    {0.19f, 0.19f, 0.19f, 0, 0},
                    {0.37f, 0.37f, 0.37f, 0, 0},
                    {0.07f, 0.07f, 0.07f, 0, 0},
                    {0,     0,     0,     1, 0},
                    {0.24f, 0.24f, 0.24f, 0, 1}
                }};
                Gdiplus::ImageAttributes attributes;
                attributes.SetColorMatrix(&gray);
                Gdiplus::Graphics graphics(dc);
                if (graphics.DrawImage(&image, Gdiplus::Rect(x, y, width, height), 0, 0,
                                       image.GetWidth(), image.GetHeight(), Gdiplus::UnitPixel,
                                       &attributes) == Gdiplus::Ok) return;
            }
        }
        DrawIconEx(dc, x, y, icon, width, height, 0, nullptr, DI_NORMAL);
    }

    void ActivateAccountItem(HTREEITEM row) {
        TVITEMW item = {};
        item.mask = TVIF_PARAM;
        item.hItem = row;
        if (row && TreeView_GetItem(accountTree_, &item))
            PostMessageW(window_, WM_COMMAND, static_cast<WPARAM>(item.lParam), 0);
    }

    static const wchar_t* PaneAccountLabel(size_t i) {
        const wchar_t* labels[] = {Tr(L"Мой профиль", L"My profile"),
            Tr(L"Уведомления", L"Notifications"), Tr(L"Мои коллекции", L"My collections")};
        return labels[i];
    }

    void DrawAccountTreeIcon(HDC dc, int index, int x, int y, int width, int height) const {
        const int spriteY[] = {5, 328, 591};
        if (!paneAccountIcons_ || index < 0 || index >= static_cast<int>(ARRAYSIZE(spriteY))) return;
        const auto source = CreateCompatibleDC(dc);
        if (!source) return;
        const auto old = SelectObject(source, paneAccountIcons_);
        if (old && old != HGDI_ERROR) {
            const BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            AlphaBlend(dc, x, y, width, height, source, 4, spriteY[index], 16, 16, blend);
            SelectObject(source, old);
        }
        DeleteDC(source);
    }

    std::wstring AddonsActionLabel() const {
        if (app_.parentAppId > 0) return Tr(L"К программе", L"Back to application");
        const auto label = Tr(L"Аддоны", L"Add-ons");
        return app_.addonCount < 0 ? std::wstring(label) :
            label + (L" (" + std::to_wstring(app_.addonCount) + L")");
    }

    void PaintPaneLink(HDC dc, const RECT& row, HWND link) {
        const bool install = link == paneInstall_;
        const bool disabled = !IsWindowEnabled(link);
        const bool hot = !disabled && link == hotPaneLink_;
        const int width = GetSystemMetrics(SM_CXSMICON), height = GetSystemMetrics(SM_CYSMICON);
        const int x = row.left + Px(2);
        const int y = row.top + (row.bottom - row.top - height) / 2;
        if (link == paneLunaStore_ && paneLunaStoreLogo_)
            PaintBitmap(dc, paneLunaStoreLogo_, RECT{x, y, x + width, y + height});
        else
            DrawPaneLinkIcon(dc, install ? paneInstallIcon_ : link == paneAddons_ ? paneAddonsIcon_ : paneWebsiteIcon_,
                             x, y, width, height, disabled);
        RECT text = {row.left + width + Px(5), row.top, row.right - Px(2), row.bottom};
        const auto label = install ? Tr(L"Установить…", L"Install…") :
            link == paneAddons_ ? AddonsActionLabel() :
            link == paneWebsite_ ? Tr(L"Сайт разработчика", L"Developer website") :
                                   Tr(L"Открыть в LunaStore", L"Open in LunaStore");
        SetBkMode(dc, TRANSPARENT);
        TextAt(dc, hot ? underline_ : font_, disabled ? GetSysColor(COLOR_GRAYTEXT) : PaneLinkColor(hot), text, label);
        if (GetFocus() == link && !(SendMessageW(link, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS))
            DrawFocusRect(dc, &text);
    }

    static UINT ActionPaintState(UINT state, bool hot) {
        return (state & (ODS_DISABLED | ODS_SELECTED | ODS_FOCUS | ODS_NOFOCUSRECT)) | (hot ? 0x10000 : 0);
    }

    void DrawTreeRows(HWND tree, HDC dc, const RECT& client, HDC update = nullptr) {
        SetBkMode(dc, TRANSPARENT);
        const bool account = tree == accountTree_;
        const auto hovered = account ? hotAccountItem_ : hotCategory_;
        const auto active = account ? ActivePaneAccountCommand() : ActivePaneCategory();
        const auto current = TreeView_GetSelection(tree);
        int iconWidth = 0, iconHeight = 0;
        ImageList_GetIconSize(folderImages_, &iconWidth, &iconHeight);
        for (auto item = TreeView_GetFirstVisible(tree); item; item = TreeView_GetNextVisible(tree, item)) {
            RECT label;
            if (!TreeView_GetItemRect(tree, item, &label, TRUE) || label.top >= client.bottom) break;
            if (label.bottom <= client.top) continue;
            const RECT row = {0, label.top, client.right, label.bottom};
            if (!RectVisible(update ? update : dc, &row)) continue;
            const bool selected = item == current;
            const bool hot = item == hovered;

            wchar_t name[512] = {};
            TVITEMW content = {};
            content.hItem = item;
            content.mask = TVIF_TEXT | TVIF_IMAGE | TVIF_SELECTEDIMAGE | TVIF_PARAM;
            content.pszText = name;
            content.cchTextMax = ARRAYSIZE(name);
            if (!TreeView_GetItem(tree, &content)) continue;
            const int image = selected ? content.iSelectedImage : content.iImage;
            const int iconX = (std::max)(0, static_cast<int>(label.left) - iconWidth - Px(3));
            const int iconY = label.top + (label.bottom - label.top - iconHeight) / 2;
            if (tree == accountTree_)
                DrawAccountTreeIcon(dc, static_cast<int>(content.lParam) - MyProfile, iconX, iconY, iconWidth, iconHeight);
            else
                ImageList_Draw(folderImages_, image, dc, iconX, iconY, ILD_TRANSPARENT);
            const RECT text = {label.left, label.top, client.right - Px(2), label.bottom};
            const bool activePage = content.lParam == active;
            const auto normalFont = activePage ? bold_ : font_;
            const auto hotFont = activePage ? boldUnderline_ : underline_;
            TextAt(dc, hot && hotFont ? hotFont : normalFont, PaneLinkColor(hot), text, name);
        }
    }

    void PaintPane(HWND pane) {
        PAINTSTRUCT paint;
        const auto screen = BeginPaint(pane, &paint);
        RECT client;
        GetClientRect(pane, &client);
        if (paneWidth_ > 0) client.right = (std::min)(client.right, static_cast<LONG>(paneWidth_));
        const auto dc = paneBuffer_.Begin(screen, paint.rcPaint);
        SetBkMode(dc, TRANSPARENT);
        DrawPaneBackdrop(dc, client);
        if (PageActionRows()) {
            const auto group = PageActionsGroup();
            const auto body = BodyRect(group);
            DrawGroupBody(dc, body, body);
            const auto title = ShowingProfile() ? Tr(L"Профиль", L"Profile") :
                app_.parentAppId > 0 ? Tr(L"Аддон", L"Add-on") : Tr(L"Приложение", L"Application");
            DrawTaskGroup(dc, group, title, PaneGroup::None, true);
            for (auto link : {paneInstall_, paneWebsite_, paneLunaStore_, paneAddons_}) {
                if (ShowingPageAction(link)) PaintPaneLink(dc, PageActionRect(link), link);
            }
        }
        const auto drawTreeGroup = [&](HWND tree, const RECT& group, const RECT& full,
                                       const PaneSlide& slide, PaneGroup id, const wchar_t* title) {
            RECT body = BodyRect(group);
            if (IntersectRect(&body, &body, &paint.rcPaint)) {
                const auto opacity = PaneOpacity(slide);
                const auto layer = BeginPaneLayer(dc, body, opacity);
                const auto fullBody = BodyRect(full);
                DrawGroupBody(layer, fullBody, body);
                {
                    const auto content = BodyContent(fullBody);
                    const int saved = SaveDC(layer);
                    if (saved) {
                        IntersectClipRect(layer, content.left, content.top, content.right,
                                          (std::min)(content.bottom, BodyContent(BodyRect(group)).bottom));
                        OffsetViewportOrgEx(layer, content.left, content.top, nullptr);
                        RECT treeClient = {};
                        GetClientRect(tree, &treeClient);
                        DrawTreeRows(tree, layer, treeClient);
                        RestoreDC(layer, saved);
                    }
                }
                layerBuffer_.End(dc, layer, body, opacity);
            }
            DrawTaskGroup(dc, group, title, id, slide.expanded);
        };
        if (accountSession_)
            drawTreeGroup(accountTree_, AccountGroup(), AccountGroup(true), accountSlide_, PaneGroup::Account,
                          Tr(L"Аккаунт", L"Account"));
        drawTreeGroup(tree_, CategoryGroup(), CategoryGroup(true), categorySlide_, PaneGroup::Categories,
                      Tr(L"Категории", L"Categories"));

        const auto details = DetailsGroup();
        const auto fullDetails = BodyRect(DetailsGroup(true));
        RECT clip = BodyRect(details);
        if (IntersectRect(&clip, &clip, &paint.rcPaint)) {
            const auto opacity = PaneOpacity(detailSlide_);
            const auto layer = BeginPaneLayer(dc, clip, opacity);
            const int saved = SaveDC(layer);
            if (saved) {
                IntersectClipRect(layer, clip.left, clip.top, clip.right, clip.bottom);
                SetBkMode(layer, TRANSPARENT);
                DrawGroupBody(layer, fullDetails, clip);
                const RECT content = BodyContent(fullDetails);
                const RECT title = {content.left, content.top, content.right, content.top + detailTitleHeight_};
                const RECT text = {title.left, title.bottom + detailTextGap_, title.right, content.bottom};
                const auto color = highContrast_ ? GetSysColor(COLOR_WINDOWTEXT) : RGB(0, 0, 0);
                TextAt(layer, bold_, color, title, detailTitle_, PaneTextFlags);
                TextAt(layer, font_, color, text, detailDescription_, PaneTextFlags);
                RestoreDC(layer, saved);
            }
            layerBuffer_.End(dc, layer, clip, opacity);
        }
        DrawTaskGroup(dc, details, Tr(L"Подробности", L"Details"), PaneGroup::Details, detailSlide_.expanded);
        paneBuffer_.End(screen, dc, paint.rcPaint);
        EndPaint(pane, &paint);
    }

    void DrawClassicTaskHeader(HDC dc, const RECT& header, const wchar_t* title,
                               PaneGroup id, bool expanded) const {
        FillRect(dc, &header, GetSysColorBrush(COLOR_BTNFACE));
        const bool collapsible = id != PaneGroup::None;
        const auto color = GetSysColor(collapsible && hotGroup_ == id ? COLOR_HOTLIGHT : COLOR_BTNTEXT);
        const int centerX = header.right - Px(14);
        const int centerY = header.top + (header.bottom - header.top) / 2;
        const RECT label = {header.left + Px(10), header.top,
                            collapsible ? centerX - Px(8) : header.right - Px(10), header.bottom};
        TextAt(dc, bold_, color, label, title);
        if (!collapsible) return;

        const int offset = hotGroup_ == id && pressedGroup_ == id ? Px(1) : 0;
        const int x = centerX + offset;
        const int y = centerY - Px(4) + offset;
        SetDCBrushColor(dc, color);
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        for (int chevron = 0; chevron < 2; ++chevron) {
            for (int row = 0; row < 4; ++row) {
                const int scanline = chevron * 4 + (expanded ? row : 3 - row);
                const int top = y + Px(scanline);
                const int bottom = y + Px(scanline + 1);
                const int inner = (std::max)(0, row - 1);
                if (inner == 0) {
                    const RECT center = {x + Px(-row), top, x + Px(row + 1), bottom};
                    FillRect(dc, &center, brush);
                } else {
                    const RECT left = {x + Px(-row), top, x + Px(1 - inner), bottom};
                    const RECT right = {x + Px(inner), top, x + Px(row + 1), bottom};
                    FillRect(dc, &left, brush);
                    FillRect(dc, &right, brush);
                }
            }
        }
    }

    void DrawTaskGroup(HDC dc, const RECT& group, const wchar_t* title,
                       PaneGroup id, bool expanded) const {
        const auto header = HeaderRect(group);
        if (!RectVisible(dc, &header)) return;
        SetBkMode(dc, TRANSPARENT);
        if (classicPane_) {
            DrawClassicTaskHeader(dc, header, title, id, expanded);
            return;
        }
        DrawThemedTaskHeader(dc, header);

        const int part = expanded ? EBP_NORMALGROUPCOLLAPSE : EBP_NORMALGROUPEXPAND;
        const int normal = expanded ? static_cast<int>(EBNGC_NORMAL) : EBNGE_NORMAL;
        const int hot = expanded ? static_cast<int>(EBNGC_HOT) : EBNGE_HOT;
        const int pressed = expanded ? static_cast<int>(EBNGC_PRESSED) : EBNGE_PRESSED;
        const int state = id == PaneGroup::None || hotGroup_ != id ? normal : pressedGroup_ == id ? pressed : hot;
        RECT content = header;
        if (shellPane_.hasHeaderInsets) {
            const auto inset = ShellMargins(shellPane_.headerInsets, shellPane_.headerEdge);
            content.left += inset.cxLeftWidth;
            content.right -= inset.cxRightWidth;
            content.top += inset.cyTopHeight;
            content.bottom -= inset.cyBottomHeight;
        } else if (!sidebarTheme_ || FAILED(GetThemeBackgroundContentRect(sidebarTheme_, dc,
                EBP_NORMALGROUPHEAD, 0, &header, &content))) InflateRect(&content, -Px(8), -Px(2));
        if (content.right - content.left < Px(40) || content.bottom <= content.top) {
            content = header;
            InflateRect(&content, -Px(6), -Px(2));
        }
        if (id == PaneGroup::None) {
            DrawTaskTitle(dc, content, title, false);
            return;
        }
        SIZE size = {Px(17), Px(17)};
        SIZE themed = {};
        const size_t arrowIndex = expanded ? 2 : 0;
        const auto& hovered = shellPane_.arrows[arrowIndex + 1];
        const auto& image = state != normal && hovered.Size().cx ? hovered : shellPane_.arrows[arrowIndex];
        if (image.Size().cx)
            size = {Px(static_cast<int>(image.Size().cx)), Px(static_cast<int>(image.Size().cy))};
        else if (sidebarTheme_ && SUCCEEDED(GetThemePartSize(sidebarTheme_, dc, part, state, nullptr, TS_TRUE, &themed)) &&
            themed.cx > 0 && themed.cy > 0)
            size = themed;
        const int availableWidth = content.right - content.left;
        const int availableHeight = content.bottom - content.top;
        if (size.cx > availableWidth) {
            size.cy = (std::max)(1, MulDiv(size.cy, availableWidth, size.cx));
            size.cx = availableWidth;
        }
        if (size.cy > availableHeight) {
            size.cx = (std::max)(1, MulDiv(size.cx, availableHeight, size.cy));
            size.cy = availableHeight;
        }
        const int y = content.top + (availableHeight - size.cy) / 2;
        RECT arrow = {content.right - size.cx, y, content.right, y + size.cy};
        if (!image.Draw(dc, arrow) && !DrawSidebarPart(dc, part, state, arrow) &&
            (state == normal || !DrawSidebarPart(dc, part, normal, arrow))) {
            const UINT glyph = (expanded ? DFCS_SCROLLUP : DFCS_SCROLLDOWN) |
                               (state == pressed ? DFCS_PUSHED : 0);
            DrawFrameControl(dc, &arrow, DFC_SCROLL, glyph);
        }
        const RECT label = {content.left, content.top, arrow.left - Px(4), content.bottom};
        DrawTaskTitle(dc, label, title, state != normal);
    }

    void DrawTaskTitle(HDC dc, const RECT& label, const wchar_t* title, bool hot) const {
        const auto color = hot && shellPane_.hotTitle != CLR_INVALID ? shellPane_.hotTitle : shellPane_.title;
        if (color != CLR_INVALID) TextAt(dc, bold_, color, label, title);
        else PaneText(dc, sidebarTheme_, EBP_NORMALGROUPHEAD, 0, bold_, COLOR_BTNTEXT, label, title);
    }

    bool DrawThemedTaskHeader(HDC dc, const RECT& rect) const {
        if (shellPane_.header.Draw(dc, rect, true) || DrawSidebarPart(dc, EBP_NORMALGROUPHEAD, 0, rect))
            return true;
        FillRect(dc, &rect, GetSysColorBrush(COLOR_3DHIGHLIGHT));
        return false;
    }

    COLORREF CatalogAccent() const {
        if (classicPane_) return GetSysColor(COLOR_3DSHADOW);

        // ShellStyle can store the header palette in a bitmap rather than a theme color.
        const auto screen = GetDC(window_);
        if (!screen) return GetSysColor(COLOR_HIGHLIGHT);
        const RECT rect = {0, 0, Px(100), headerHeight_};
        const auto dc = CreateCompatibleDC(screen);
        const auto bitmap = dc ? CreateCompatibleBitmap(screen, rect.right, rect.bottom) : nullptr;
        const auto old = bitmap ? SelectObject(dc, bitmap) : nullptr;
        COLORREF color = CLR_INVALID;
        if (old && old != HGDI_ERROR) {
            FillRect(dc, &rect, GetSysColorBrush(COLOR_HIGHLIGHT));
            if (DrawThemedTaskHeader(dc, rect)) color = GetPixel(dc, rect.right / 2, rect.bottom * 2 / 3);
            SelectObject(dc, old);
        }
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
        ReleaseDC(window_, screen);
        const COLORREF candidates[] = {color, shellPane_.title, shellPane_.link, shellPane_.bodyBorder,
                                       GetSysColor(COLOR_ACTIVECAPTION), GetSysColor(COLOR_HIGHLIGHT)};
        for (const auto candidate : candidates) {
            if (candidate == CLR_INVALID) continue;
            const int red = GetRValue(candidate), green = GetGValue(candidate), blue = GetBValue(candidate);
            if ((std::max)({red, green, blue}) - (std::min)({red, green, blue}) >= 18)
                return candidate;
        }
        return GetSysColor(COLOR_3DSHADOW);
    }

    COLORREF CatalogTitleColor() const {
        const auto text = GetSysColor(COLOR_WINDOWTEXT);
        return highContrast_ || classicPane_ ? text : MixColor(text, catalogAccent_, 40);
    }

    COLORREF CatalogBannerBackground() const {
        if (highContrast_) return GetSysColor(COLOR_WINDOW);
        if (classicPane_) return GetSysColor(COLOR_BTNFACE);
        return MixColor(GetSysColor(COLOR_WINDOW), catalogAccent_, 52);
    }

    COLORREF CatalogBannerText() const {
        if (highContrast_) return GetSysColor(COLOR_WINDOWTEXT);
        if (classicPane_) return GetSysColor(COLOR_BTNTEXT);
        const auto background = CatalogBannerBackground();
        const auto linear = [](BYTE channel) {
            const double level = channel / 255.0;
            return level <= 0.04045 ? level / 12.92 : std::pow((level + 0.055) / 1.055, 2.4);
        };
        const double luminance = 0.2126 * linear(GetRValue(background)) +
                                 0.7152 * linear(GetGValue(background)) +
                                 0.0722 * linear(GetBValue(background));
        // Include the Luna header at roughly 0.397 relative luminance.
        constexpr double lightTextThreshold = 0.40;
        return luminance <= lightTextThreshold ? RGB(255, 255, 255) : RGB(0, 0, 0);
    }

    void DrawCatalogBanner(HDC dc, const RECT& rect) const {
        const auto old = SetDCBrushColor(dc, CatalogBannerBackground());
        FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        if (old != CLR_INVALID) SetDCBrushColor(dc, old);
    }

    void DrawCatalogRule(HDC dc, const RECT& rule) const {
        if (highContrast_) FillRect(dc, &rule, GetSysColorBrush(COLOR_WINDOWTEXT));
        else Gradient(dc, rule, catalogAccent_, GetSysColor(COLOR_WINDOW), false);
    }

    const Category* ActiveCategory() const {
        for (const auto& category : categories_) {
            if (category.id == categoryId_) return &category;
        }
        return nullptr;
    }

    void DrawCategoryHeader(HDC dc, const RECT& rect) const {
        const auto category = ActiveCategory();
        DrawCatalogBanner(dc, rect);
        const int width = rect.right - rect.left;
        const int height = rect.bottom - rect.top;
        const int artWidth = bannerBitmap_ && !highContrast_ ? (std::min)(width / 3, Px(244)) : 0;
        const int artLeft = rect.right - artWidth;
        if (artWidth > 0) {
            BITMAP bitmap = {};
            GetObjectW(bannerBitmap_, sizeof(bitmap), &bitmap);
            if (bitmap.bmWidth > 0 && bitmap.bmHeight > 0) {
                const double scale = (std::min)(static_cast<double>(artWidth) / bitmap.bmWidth,
                                                static_cast<double>(height) / bitmap.bmHeight);
                const int w = static_cast<int>(bitmap.bmWidth * scale);
                const int h = static_cast<int>(bitmap.bmHeight * scale);
                const int x = artLeft + (artWidth - w) / 2;
                const int y = rect.top + (height - h) / 2;
                PaintBitmap(dc, bannerBitmap_, RECT{x, y, x + w, y + h});
            }
        }
        const int x = rect.left + Px(12);
        const int right = artLeft - Px(12);
        const auto title = category ? category->name : searchQuery_.empty() ? Tr(L"Все приложения", L"All applications") : Tr(L"Результаты поиска", L"Search results");
        const auto color = CatalogBannerText();
        TextAt(dc, titleFont_, color, RECT{x, rect.top + Px(4), right, rect.top + Px(32)}, title);
        if (category && !category->description.empty()) {
            TextAt(dc, font_, color, RECT{x, rect.top + Px(34), right, rect.bottom - Px(17)},
                   category->description, DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX | DT_EDITCONTROL);
        }
        if (loadedCategory_ == categoryId_ && !apps_.items.empty())
            TextAt(dc, font_, color, RECT{x, rect.bottom - Px(20), right, rect.bottom - Px(4)},
                   (searchQuery_.empty() ? Tr(L"Всего приложений — ", L"Applications — ") : Tr(L"Найдено — ", L"Found — ")) +
                       std::to_wstring(apps_.count));
    }

    void UpdateCategoryBanner() {
        const auto category = ActiveCategory();
        const auto url = category ? category->banner : L"";
        if (url == bannerUrl_ && (url.empty() || bannerJob_ || bannerBitmap_)) return;
        Stop(bannerJob_);
        bannerUrl_ = url;
        if (bannerBitmap_) DeleteObject(bannerBitmap_);
        bannerBitmap_ = nullptr;
        if (url.empty()) return;
        Start<std::string>(bannerJob_,
            [this, url](const Transfer& transfer) { return LoadCatalogImage(url, true, transfer); },
            [this](std::string bytes, const std::wstring&) {
                bannerBitmap_ = PictureBitmap(bytes, Px(244), Px(88));
                if (pageHeading_) InvalidateRect(pageHeading_, nullptr, FALSE);
            });
    }

    RECT TileAction(const RECT& card) const {
        const int bottom = card.bottom - 1;
        return RECT{card.left + Px(8), bottom - (Px(24) - Px(5)), card.left + Px(79), bottom};
    }

    bool TileRect(HWND list, int index, int height, RECT& card) const {
        if (!ListView_GetItemRect(list, index, &card, LVIR_BOUNDS)) return false;
        card.right = card.left + TileWidth();
        card.bottom = card.top + height;
        InflateRect(&card, -Px(4), -Px(4));
        if (StoreCardsView()) OffsetRect(&card, 0, -Px(4));
        return true;
    }

    bool TileRect(int index, RECT& card) const {
        return TileRect(tiles_, index, tileHeight_, card);
    }

    void DrawExplorerTileText(HDC dc, const App& app, int x, int top, int right, bool selected) const {
        if (selected) {
            const auto oldFont = SelectObject(dc, font_);
            LONG width = 0;
            for (const auto* line : {&app.title, &app.author, &app.platforms}) {
                SIZE size = {};
                if (GetTextExtentPoint32W(dc, line->c_str(), static_cast<int>(line->size()), &size))
                    width = (std::max)(width, size.cx);
            }
            if (oldFont && oldFont != HGDI_ERROR) SelectObject(dc, oldFont);
            right = (std::min)(right, x + static_cast<int>(width) + Px(2));
            const RECT background = {x, top, right, top + Px(15) + Px(26)};
            FillRect(dc, &background, GetSysColorBrush(COLOR_HIGHLIGHT));
        }
        const RECT name = {x, top, right, top + Px(15)};
        const auto textColor = GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT);
        TextAt(dc, font_, textColor, name, app.title);
        const auto secondary = selected || highContrast_ ? textColor : GetSysColor(COLOR_GRAYTEXT);
        TextAt(dc, font_, secondary, RECT{x, name.bottom, right, name.bottom + Px(13)}, app.author);
        TextAt(dc, font_, secondary, RECT{x, name.bottom + Px(13), right, name.bottom + Px(26)}, app.platforms);
    }

    RECT CollectionRemoveRect(int row) const {
        RECT bounds = {};
        const auto view = ListView_GetView(tiles_);
        if (view == LV_VIEW_TILE ? !TileRect(row, bounds) : !ListView_GetItemRect(tiles_, row, &bounds, LVIR_BOUNDS))
            return {};
        const int size = Px(16);
        if (view == LV_VIEW_DETAILS) {
            RECT heading = {};
            if (Header_GetItemRect(ListView_GetHeader(tiles_), 0, &heading)) {
                MapWindowPoints(ListView_GetHeader(tiles_), tiles_, reinterpret_cast<POINT*>(&heading), 2);
                bounds.right = heading.right;
            }
        }
        const int right = bounds.right - Px(2);
        const int top = view == LV_VIEW_ICON || view == LV_VIEW_TILE ? bounds.top + Px(2) :
            bounds.top + (bounds.bottom - bounds.top - size) / 2;
        return {right - size, top, right, top + size};
    }

    void DrawCollectionRemove(HDC dc, int row) const {
        if (!collectionEditing_ || !CanEditCollection()) return;
        const auto bounds = CollectionRemoveRect(row);
        if (IsRectEmpty(&bounds)) return;
        FillRect(dc, &bounds, GetSysColorBrush(COLOR_WINDOW));
        DrawRemoveMark(dc, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top);
    }

    LRESULT DrawTile(const NMCUSTOMDRAW& draw) {
        const bool cards = StoreCardsView() && ListView_GetView(tiles_) == LV_VIEW_TILE;
        const bool editing = collectionEditing_ && CanEditCollection();
        if (!cards && !editing) return CDRF_DODEFAULT;
        if (draw.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (!cards) {
            if (draw.dwDrawStage == CDDS_ITEMPREPAINT) return CDRF_NOTIFYPOSTPAINT;
            if (draw.dwDrawStage == CDDS_ITEMPOSTPAINT) DrawCollectionRemove(draw.hdc, static_cast<int>(draw.dwItemSpec));
            return CDRF_DODEFAULT;
        }
        if (draw.dwDrawStage != CDDS_ITEMPREPAINT || draw.dwItemSpec >= TileApps().size())
            return CDRF_DODEFAULT;
        const auto index = static_cast<int>(draw.dwItemSpec);
        RECT card = {};
        if (!TileRect(index, card)) return CDRF_DODEFAULT;
        const auto dc = catalogCardBuffer_.Begin(draw.hdc, card);
        const int saved = SaveDC(dc);
        if (!saved) {
            if (dc != draw.hdc) catalogCardBuffer_.Finish();
            return CDRF_DODEFAULT;
        }
        IntersectClipRect(dc, card.left, card.top, card.right, card.bottom);
        SetBkMode(dc, TRANSPARENT);

        const bool selected = (ListView_GetItemState(tiles_, index, LVIS_SELECTED) & LVIS_SELECTED) != 0;
        LVITEMW item = {};
        item.mask = LVIF_IMAGE;
        item.iItem = index;
        const int icon = ListView_GetItem(tiles_, &item) ? item.iImage : -1;
        DrawStoreCard(dc, card, TileApps()[index], selected, nullptr, icon);
        DrawCollectionRemove(dc, index);
        RestoreDC(dc, saved);
        catalogCardBuffer_.End(draw.hdc, dc, card);
        return CDRF_SKIPDEFAULT;
    }

    void DrawStoreCardBackground(HDC dc, const RECT& card, bool selected) const {
        const auto highContrast = highContrast_;
        const auto surface = GetSysColor(COLOR_WINDOW);
        const auto gradientEnd = MixColor(surface, catalogAccent_, 9);
        if (selected) {
            FillRect(dc, &card, GetSysColorBrush(COLOR_HIGHLIGHT));
        } else {
            const auto border = CreateSolidBrush(highContrast ? GetSysColor(COLOR_WINDOWTEXT) : MixColor(GetSysColor(COLOR_WINDOW), catalogAccent_, 42));
            if (highContrast) FillRect(dc, &card, GetSysColorBrush(COLOR_WINDOW));
            else Gradient(dc, card, surface, gradientEnd);
            if (border) {
                FrameRect(dc, &card, border);
                DeleteObject(border);
            }
        }
    }

    void DrawStoreCardAction(HDC dc, const RECT& action) const {
        if (highContrast_) FillRect(dc, &action, GetSysColorBrush(COLOR_HIGHLIGHT));
        else DrawCatalogBanner(dc, action);
        TextAt(dc, font_, highContrast_ ? GetSysColor(COLOR_HIGHLIGHTTEXT) : CatalogBannerText(),
               action, Tr(L"Открыть", L"Open"), DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
    }

    LRESULT DrawUserSearchTile(const NMCUSTOMDRAW& draw) {
        if (!StoreCardsView() || ListView_GetView(userSearchList_) != LV_VIEW_TILE) return CDRF_DODEFAULT;
        if (draw.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (draw.dwDrawStage != CDDS_ITEMPREPAINT || draw.dwItemSpec >= userSearchResults_.size())
            return CDRF_DODEFAULT;
        const int row = static_cast<int>(draw.dwItemSpec);
        RECT tile = {};
        if (!TileRect(userSearchList_, row, TilePitchHeight(), tile)) return CDRF_DODEFAULT;
        const auto dc = catalogCardBuffer_.Begin(draw.hdc, tile);
        const int saved = SaveDC(dc);
        if (!saved) {
            if (dc != draw.hdc) catalogCardBuffer_.Finish();
            return CDRF_DODEFAULT;
        }
        IntersectClipRect(dc, tile.left, tile.top, tile.right, tile.bottom);
        SetBkMode(dc, TRANSPARENT);

        const bool selected = (ListView_GetItemState(userSearchList_, row, LVIS_SELECTED) & LVIS_SELECTED) != 0;
        DrawStoreCardBackground(dc, tile, selected);

        LVITEMW item = {};
        item.mask = LVIF_IMAGE;
        item.iItem = row;
        if (userSearchImages_ && ListView_GetItem(userSearchList_, &item))
            ImageList_Draw(userSearchImages_, item.iImage, dc, tile.left + Px(8),
                           tile.top + Px(7), ILD_TRANSPARENT);

        const auto& user = userSearchResults_[row];
        const int x = tile.left + TileIconSize() + Px(16);
        const int right = tile.right - Px(7);
        const auto color = GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT);
        TextAt(dc, bold_, selected ? color : CatalogTitleColor(),
               RECT{x, tile.top + Px(5), right, tile.top + Px(23)}, user.name);
        TextAt(dc, font_, color, RECT{x, tile.top + Px(24), right, tile.bottom - Px(27)},
               user.description, DT_WORDBREAK | DT_END_ELLIPSIS | DT_EDITCONTROL | DT_NOPREFIX);
        DrawStoreCardAction(dc, TileAction(tile));
        RestoreDC(dc, saved);
        catalogCardBuffer_.End(draw.hdc, dc, tile);
        return CDRF_SKIPDEFAULT;
    }

    void DrawStoreCard(HDC dc, const RECT& card, const App& app, bool selected,
                       HBITMAP image, int imageIndex) const {
        DrawStoreCardBackground(dc, card, selected);
        const auto highContrast = highContrast_;
        const auto surface = GetSysColor(COLOR_WINDOW);
        const auto gradientEnd = MixColor(surface, catalogAccent_, 9);

        const int iconX = card.left + Px(8), iconY = card.top + Px(7);
        const int size = TileIconSize();
        if (image)
            PaintBitmap(dc, image, RECT{iconX, iconY, iconX + size, iconY + size});
        else if (imageIndex >= 0)
            ImageList_Draw(imageList_, imageIndex, dc, iconX, iconY, ILD_TRANSPARENT);
        else
            DrawIconEx(dc, iconX + Px(8), iconY + Px(8), LoadIconW(nullptr, IDI_APPLICATION),
                       Px(32), Px(32), 0, nullptr, DI_NORMAL);

        const int x = card.left + TileIconSize() + Px(16);
        const int right = card.right - Px(7);
        TextAt(dc, bold_, selected ? GetSysColor(COLOR_HIGHLIGHTTEXT) :
               CatalogTitleColor(),
               RECT{x, card.top + Px(5), right, card.top + Px(23)}, app.title);
        const RECT summaryRect = {x, card.top + Px(24), right, card.bottom - Px(27)};
        const auto summaryColor = GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT);
        constexpr UINT summaryFlags = DT_WORDBREAK | DT_END_ELLIPSIS | DT_EDITCONTROL | DT_NOPREFIX;
        if (!app.slogan.empty() || !app.description.empty()) {
            const auto background = selected ? GetSysColor(COLOR_HIGHLIGHT) :
                                    highContrast ? surface : MixColor(surface, gradientEnd, 50);
            DrawDescriptionPreview(dc, summaryRect, app.slogan.empty() ? app.description : app.slogan,
                                   summaryColor, background, summaryFlags);
        } else
            TextAt(dc, font_, summaryColor, summaryRect, app.platforms, summaryFlags);

        const auto action = TileAction(card);
        DrawStoreCardAction(dc, action);
        const auto badge = app.demo ? Tr(L"Демо", L"Demo") : app.price == 0 ? Tr(L"Бесплатно", L"Free") : app.price > 0 ? Tr(L"Платное", L"Paid") : L"";
        TextAt(dc, bold_, selected ? GetSysColor(COLOR_HIGHLIGHTTEXT) :
               highContrast ? GetSysColor(COLOR_WINDOWTEXT) :
               app.demo ? RGB(147, 69, 16) : RGB(43, 107, 65),
               RECT{action.right + Px(4), card.bottom - Px(24), right, card.bottom - Px(5)}, badge,
               DT_SINGLELINE | DT_RIGHT | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    }

    template<class Result, class Work, class Finish>
    void Start(Job*& slot, Work work, Finish finish, HANDLE downloadRunning = nullptr) {
        Stop(slot);
        auto job = std::make_unique<Job>();
        job->downloadRunning = downloadRunning;
        const auto value = std::make_shared<Result>();
        job->run = [value, work](const Transfer& transfer) { *value = work(transfer); };
        Job** slotAddress = &slot;
        const auto identity = job.get();
        job->finish = [slotAddress, identity, value, finish](const std::wstring& error) {
            if (*slotAddress != identity) return;
            *slotAddress = nullptr;
            finish(std::move(*value), error);
        };
        if (job->stop) {
            const auto handle = _beginthreadex(nullptr, 0, RunJob, job.get(), CREATE_SUSPENDED, nullptr);
            job->thread.reset(reinterpret_cast<HANDLE>(handle));
        }
        if (!job->thread) {
            finish(Result(), Tr(L"Не удалось запустить фоновый запрос.", L"Could not start the background request."));
            return;
        }
        slot = identity;
        jobs_.push_back(std::move(job));
        ResumeThread(identity->thread.get());
        UpdateCommands();
        UpdateMenuFlagAnimation();
    }

    static void Stop(Job*& job) {
        if (!job) return;
        SetEvent(job->stop.get());
        job = nullptr;
    }

    void Poll() {
        bool changed = false;
        for (size_t i = 0; i < jobs_.size();) {
            if (WaitForSingleObject(jobs_[i]->thread.get(), 0) != WAIT_OBJECT_0) {
                ++i;
                continue;
            }
            auto job = std::move(jobs_[i]);
            jobs_.erase(jobs_.begin() + i);
            job->finish(job->error);
            changed = true;
        }
        if (!pendingUpdate_.file.empty()) {
            InstallReadyUpdate();
            if (updateClosing_) return;
        } else {
            if (!downloadJob_) StartNextDownload();
            StartNextDistribution();
        }
        if (changed || downloadJob_ || updateDownloadJob_) UpdateCommands();
        else if (downloadCompletedAt_) UpdateStatusProgress();
        MaybeLoadMoreNotifications();
        if (!appLikeLookupAttempted_) LoadAppLike();
        if (!collectionOwnerChecked_) CheckCollectionOwner();
        PrefetchIcons();
        UpdateMenuFlagAnimation();
    }

    void Status(const std::wstring& message) {
        statusText_ = message;
        UpdateCommands();
    }

    static void SetEnabled(HWND control, bool enabled) {
        if ((IsWindowEnabled(control) != FALSE) != enabled) EnableWindow(control, enabled);
    }

    struct NavigationPage {
        bool home = true;
        bool downloads = false;
        int category = 0;
        std::wstring search;
        SearchKind searchKind = SearchKind::Apps;
        App app;
        App addonsParent;
        int profile = 0;
        std::wstring profileName;
        bool collections = false;
        int collectionsOwner = 0;
        bool collectionFromOverview = false;
        UserCollection collection;
        bool notifications = false;

        bool SameContent(const NavigationPage& other) const {
            return home == other.home && category == other.category && search == other.search &&
                   searchKind == other.searchKind &&
                   addonsParent.id == other.addonsParent.id && app.id == other.app.id && profile == other.profile && collections == other.collections &&
                   collectionsOwner == other.collectionsOwner && collection.id == other.collection.id &&
                   notifications == other.notifications;
        }

        bool RequiresAccount() const {
            return notifications || (collections && !collectionsOwner &&
                                     (!collection.id || collectionFromOverview));
        }
    };

    NavigationPage CurrentNavigationPage() const {
        NavigationPage page;
        page.home = home_;
        page.downloads = downloadsVisible_;
        if (entitySearch_ != SearchKind::Apps) {
            page.searchKind = entitySearch_;
            page.search = entityQuery_;
            return page;
        }
        page.addonsParent = addonsParent_;
        page.category = home_ ? 0 : categoryId_;
        if (!home_) page.search = searchQuery_;
        page.profile = profileId_;
        page.profileName = profile_.name;
        page.collections = collectionsVisible_;
        if (page.collections) {
            page.collectionsOwner = collectionsOwner_;
            page.collection = selectedCollection_;
            page.collectionFromOverview = collectionFromOverview_;
        }
        page.notifications = notificationsVisible_;
        const bool hasDetail = page.notifications ? notificationsReturnToDetail_ : detail_;
        const bool hasApp = page.profile ? profileFromApp_ :
            page.collections ? collectionsReturnToDetail_ : hasDetail;
        if (hasApp) page.app = app_;
        return page;
    }

    class NavigationChange {
    public:
        explicit NavigationChange(Window& window) : window_(window), outermost_(!window_.navigationInProgress_) {
            if (outermost_) {
                before_ = window_.CurrentNavigationPage();
                window_.navigationInProgress_ = true;
            }
        }

        ~NavigationChange() {
            if (!outermost_) return;
            window_.navigationInProgress_ = false;
            const auto after = window_.CurrentNavigationPage();
            if (before_.downloads == after.downloads && before_.SameContent(after)) return;
            window_.backHistory_.push_back(std::move(before_));
            window_.forwardHistory_.clear();
            window_.UpdateNavigationCommands();
        }

    private:
        Window& window_;
        bool outermost_;
        NavigationPage before_;
    };

    void UpdateNavigationCommands() {
        ToolState(TB_ENABLEBUTTON, Back, !backHistory_.empty());
        ToolState(TB_ENABLEBUTTON, Forward, !forwardHistory_.empty());
    }

    void SetDownloadsVisible(bool visible) {
        downloadsVisible_ = visible;
        UpdateDownloadButtons();
        Layout();
        UpdateCommands();
        SetFocus(visible ? downloads_ : ShowingEntitySearch() && entitySearch_ == SearchKind::Users ?
                 (userSearchResults_.empty() ? searchEdit_ : userSearchList_) :
                 ShowingDetails() ? detailPanel_ : home_ ? homePanel_ : tiles_);
        if (visible) LoadNextDownloadIcon();
    }

    void RestoreNavigationPage(const NavigationPage& page) {
        if (!page.SameContent(CurrentNavigationPage())) {
            if (page.searchKind != SearchKind::Apps) {
                ShowEntitySearch(page.searchKind, page.search);
                SetDownloadsVisible(page.downloads);
                return;
            }
            if (page.home) {
                ShowHome();
            } else {
                const auto category = std::find_if(categories_.begin(), categories_.end(),
                    [&](const Category& item) { return item.id == page.category; });
                const auto row = static_cast<size_t>(category - categories_.begin());
                fillingTree_ = true;
                TreeView_SelectItem(tree_, row < categoryRows_.size() ? categoryRows_[row] : TreeView_GetRoot(tree_));
                fillingTree_ = false;
                const bool searchChanged = searchQuery_ != page.search || entitySearch_ != SearchKind::Apps;
                searchQuery_ = page.search;
                SetWindowTextW(searchEdit_, searchQuery_.c_str());
                SelectCategory(page.category);
                if (searchChanged && loadedCategory_ == page.category) ShowFilteredApps();
            }
            if (page.addonsParent.id) ShowAddons(page.addonsParent);
            if (page.app.id) OpenDetails(page.app);
            if (page.profile) ShowUserProfile(page.profile, page.profileName);
            if (page.collections && (!page.collection.id || page.collectionFromOverview))
                ShowCollections(page.collectionsOwner);
            if (page.collection.id) ShowCollection(page.collection);
            if (page.notifications) ShowNotifications();
        }
        SetDownloadsVisible(page.downloads);
    }

    void NavigateHistory(bool forward, size_t offset = 0) {
        auto& source = forward ? forwardHistory_ : backHistory_;
        auto& destination = forward ? backHistory_ : forwardHistory_;
        if (!offset) {
            while (!source.empty() && source.back().RequiresAccount() && !accountSession_) source.pop_back();
        }
        if (offset >= source.size()) {
            UpdateNavigationCommands();
            return;
        }
        const auto target = source.size() - offset - 1;
        if (source[target].RequiresAccount() && (!accountSession_ || accountJob_)) return;
        destination.push_back(CurrentNavigationPage());
        while (source.size() - 1 > target) {
            destination.push_back(std::move(source.back()));
            source.pop_back();
        }
        auto page = std::move(source.back());
        source.pop_back();
        navigationInProgress_ = true;
        RestoreNavigationPage(page);
        navigationInProgress_ = false;
        UpdateNavigationCommands();
    }

    std::wstring NavigationPageTitle(const NavigationPage& page) const {
        if (page.downloads) return Tr(L"Загрузки", L"Downloads");
        if (page.notifications) return Tr(L"Уведомления", L"Notifications");
        if (page.collections) {
            if (!page.collection.title.empty()) return page.collection.title;
            return Tr(L"Коллекции", L"Collections");
        }
        if (page.profile) return page.profileName.empty() ? Tr(L"Профиль", L"Profile") : page.profileName;
        if (page.app.id && !page.app.title.empty()) return page.app.title;
        if (page.addonsParent.id) return AddonsTitle(page.addonsParent);
        if (page.home && page.searchKind == SearchKind::Apps) return Tr(L"Домой", L"Home");
        if (!page.search.empty()) {
            const auto label = page.searchKind == SearchKind::Users ? Tr(L"Пользователи: ", L"Users: ") :
                               page.searchKind == SearchKind::Collections ? Tr(L"Коллекции: ", L"Collections: ") :
                                                                          Tr(L"Поиск: ", L"Search: ");
            return label + page.search;
        }
        const auto category = std::find_if(categories_.begin(), categories_.end(),
            [&](const Category& item) { return item.id == page.category; });
        return category == categories_.end() ? Tr(L"Все приложения", L"All applications") : category->name;
    }

    void ShowNavigationMenu(int buttonId) {
        const bool forward = buttonId == Forward;
        const auto& history = forward ? forwardHistory_ : backHistory_;
        if (history.empty()) return;

        RECT button = {};
        if (!SendMessageW(toolbar_, TB_GETRECT, buttonId, reinterpret_cast<LPARAM>(&button))) return;
        MapWindowPoints(toolbar_, nullptr, reinterpret_cast<POINT*>(&button), 2);
        const auto menu = CreatePopupMenu();
        if (!menu) return;
        constexpr size_t maxItems = 10;
        const auto count = (std::min)(history.size(), maxItems);
        for (size_t i = 0; i < count; ++i) {
            const auto& page = history[history.size() - i - 1];
            auto title = NavigationPageTitle(page);
            for (size_t pos = 0; (pos = title.find(L'&', pos)) != std::wstring::npos; pos += 2)
                title.insert(pos, 1, L'&');
            const bool available = !page.RequiresAccount() || (accountSession_ && !accountJob_);
            AppendMenuW(menu, MF_STRING | (available ? MF_ENABLED : MF_GRAYED), i + 1, title.c_str());
        }
        const auto choice = TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON |
            TPM_RETURNCMD | TPM_NONOTIFY, button.left, button.bottom, 0, window_, nullptr);
        DestroyMenu(menu);
        if (choice > 0) NavigateHistory(forward, static_cast<size_t>(choice - 1));
    }

    void UpdateCommands() {
        UpdateNavigationCommands();
        ToolState(TB_ENABLEBUTTON, Up, downloadsVisible_ || detail_ || !home_);
        const bool canOpenUser = ShowingEntitySearch() && entitySearch_ == SearchKind::Users &&
                                 ListView_GetNextItem(userSearchList_, -1, LVNI_SELECTED) >= 0;
        const bool canOpen = canOpenUser || (!downloadsVisible_ && (selectedCollection_.id && !notificationsVisible_ ?
            ListView_GetNextItem(tiles_, -1, LVNI_SELECTED) >= 0 : !detail_ && (home_
            ? homeFocus_ >= 0 && static_cast<size_t>(homeFocus_) < homeEntries_.size() && homeEntries_[homeFocus_].CanOpen()
            : ListView_GetNextItem(tiles_, -1, LVNI_SELECTED) >= 0)));
        ToolState(TB_ENABLEBUTTON, Open, canOpen);
        EnableMenuItem(GetMenu(window_), Open, MF_BYCOMMAND | (canOpen ? MF_ENABLED : MF_GRAYED));
        const auto build = SelectedDistribution();
        const bool canSave = CanUseDistributionPicker() && build && !build->url.empty();
        if (save_) SetEnabled(save_, canSave);
        if (queueDistribution_) SetEnabled(queueDistribution_, canSave);
        const bool canInstall = ShowingApplication() && std::any_of(builds_.begin(), builds_.end(),
            [](const Distribution& item) { return !item.url.empty(); });
        SetEnabled(detailInstall_, canInstall);
        SetEnabled(detailAddCollection_, ShowingApplication() && !accountJob_);
        SetEnabled(detailPickCollections_, ShowingApplication() && !accountJob_);
        UpdateReviewCommands();
        const bool canOpenWebsite = ShowingApplication() && IsWebUrl(app_.developerSite);
        const bool canOpenLunaStore = IsWebUrl(PageLunaStoreLink());
        const bool paneLinksChanged = (IsWindowEnabled(paneInstall_) != FALSE) != canInstall ||
                                      (IsWindowEnabled(paneWebsite_) != FALSE) != canOpenWebsite ||
                                      (IsWindowEnabled(paneLunaStore_) != FALSE) != canOpenLunaStore;
        SetEnabled(paneInstall_, canInstall);
        SetEnabled(paneWebsite_, canOpenWebsite);
        SetEnabled(paneLunaStore_, canOpenLunaStore);
        if (paneLinksChanged) InvalidateRect(pane_, nullptr, FALSE);
        if (downloadJob_) {
            const LONG kib = InterlockedCompareExchange(&downloadJob_->downloadedKiB, 0, 0);
            const LONG percent = InterlockedCompareExchange(&downloadJob_->downloadPercent, 0, 0);
            const bool changed = kib != shownDownloadKiB_ || percent != shownDownloadPercent_;
            shownDownloadKiB_ = kib;
            shownDownloadPercent_ = percent;
            if (activeDownload_ >= 0 && changed) UpdateDownloadRow(activeDownload_);
            if (downloadsVisible_ && activeDownload_ >= 0 && percent < 0 && !downloadCanceled_ && !downloadPaused_) {
                RECT cell = {};
                if (ListView_GetSubItemRect(downloads_, activeDownload_, 1, LVIR_BOUNDS, &cell))
                    InvalidateRect(downloads_, &cell, FALSE);
            }
            const bool stopping = WaitForSingleObject(downloadJob_->stop.get(), 0) == WAIT_OBJECT_0;
            ToolState(TB_ENABLEBUTTON, CancelDownload, !stopping);
            const auto text = stopping ? Tr(L"Отмена скачивания…", L"Cancelling download…") :
                Tr(L"Скачивание   •   ", L"Downloading   •   ") + std::to_wstring(kib) + Tr(L" КБ", L" KB");
            ShowStatus(text);
        } else if (updateDownloadJob_) {
            const auto kib = InterlockedCompareExchange(&updateDownloadJob_->downloadedKiB, 0, 0);
            ShowStatus(Tr(L"Скачивание обновления   •   ", L"Downloading update   •   ") +
                       std::to_wstring(kib) + Tr(L" КБ", L" KB"));
        } else {
            ShowStatus(statusText_);
        }
        UpdateStatusProgress();
    }

    void LayoutStatusProgress() {
        RECT client = {};
        GetClientRect(status_, &client);
        if (!statusProgressVisible_) {
            const int end = -1;
            SendMessageW(status_, SB_SETPARTS, 1, reinterpret_cast<LPARAM>(&end));
            ShowWindow(statusProgress_, SW_HIDE);
            return;
        }
        const int right = client.right - (IsZoomed(window_) ? 0 : GetSystemMetrics(SM_CXVSCROLL));
        const int parts[] = {(std::max)(0, right - Px(142)), -1};
        SendMessageW(status_, SB_SETPARTS, ARRAYSIZE(parts), reinterpret_cast<LPARAM>(parts));
        RECT rect = {};
        if (SendMessageW(status_, SB_GETRECT, 1, reinterpret_cast<LPARAM>(&rect))) {
            rect.right = (std::min)(rect.right, static_cast<LONG>(right));
            InflateRect(&rect, -Px(2), -Px(2));
            Arrange(statusProgress_, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
        }
    }

    void UpdateStatusProgress() {
        if (!statusProgress_) return;
        if (downloadCompletedAt_ && GetTickCount() - downloadCompletedAt_ >= 650) downloadCompletedAt_ = 0;
        const bool loading = browseJob_ || categoryJob_ || homeJob_ ||
                             (ShowingDetails() && (appIconJob_ || screenshotJob_ || previewJob_));
        const auto transfer = downloadJob_ ? downloadJob_ : updateDownloadJob_;
        const int percent = transfer ? InterlockedCompareExchange(&transfer->downloadPercent, 0, 0)
                                     : !loading && downloadCompletedAt_ ? 100 : -1;
        const bool visible = transfer || loading || downloadCompletedAt_;
        const bool marquee = visible && percent < 0 && !(downloadJob_ && downloadPaused_);
        if (statusProgressMarquee_ != marquee) {
            if (!marquee) SendMessageW(statusProgress_, PBM_SETMARQUEE, FALSE, 0);
            const auto style = GetWindowLongW(statusProgress_, GWL_STYLE);
            SetWindowLongW(statusProgress_, GWL_STYLE, marquee ? style | PBS_MARQUEE : style & ~PBS_MARQUEE);
            statusProgressMarquee_ = marquee;
            if (marquee) SendMessageW(statusProgress_, PBM_SETMARQUEE, TRUE, 40);
        }
        if (visible && !marquee && statusProgressPercent_ != percent)
            SendMessageW(statusProgress_, PBM_SETPOS, percent, 0);
        statusProgressPercent_ = percent;
        if (statusProgressVisible_ != visible) {
            statusProgressVisible_ = visible;
            LayoutStatusProgress();
        }
    }

    void ShowStatus(const std::wstring& text) {
        if (displayedStatus_ == text) return;
        displayedStatus_ = text;
        SendMessageW(status_, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(displayedStatus_.c_str()));
    }

    void Overlay(const std::wstring& message) {
        if (overlay_ != message) {
            overlay_ = message;
            ChangeText(placeholder_, message);
        }
        Layout();
    }

    void ShowCategories(std::vector<Category> list) {
        const bool changed = !std::equal(categories_.begin(), categories_.end(), list.begin(), list.end(),
            [](const Category& a, const Category& b) {
                return a.id == b.id && a.name == b.name && a.icon == b.icon &&
                       a.description == b.description && a.banner == b.banner;
            });
        categories_ = std::move(list);
        const bool missing = categoryId_ && std::none_of(categories_.begin(), categories_.end(),
            [this](const Category& category) { return category.id == categoryId_; });
        if (changed) {
            FillTree();
            if (!homeSections_.empty()) FillHome();
        }
        if (missing && !addonsParent_.id) SelectCategory(0);
        UpdateCategoryBanner();
        Layout();
    }

    void LoadCachedCategories() {
        Start<std::vector<Category>>(categoryJob_,
            [language = languagePreferences_.catalog](const Transfer&) { return ReadCachedCategories(language); },
            [this](std::vector<Category> list, const std::wstring& error) {
                if (error.empty() && !list.empty()) ShowCategories(std::move(list));
                LoadCategories();
            });
    }

    void LoadCategories() {
        using Update = std::pair<std::vector<Category>, std::wstring>;
        Start<Update>(categoryJob_,
            [language = languagePreferences_.catalog](const Transfer& transfer) {
                Update update;
                update.first = Store(language).Categories(transfer);
                if (WaitForSingleObject(transfer.stop, 0) != WAIT_OBJECT_0) {
                    try {
                        SaveCachedCategories(language, update.first, transfer.stop);
                    } catch (const std::wstring& error) {
                        update.second = error;
                    }
                }
                return update;
            },
            [this](Update update, const std::wstring& error) {
                if (error.empty()) ShowCategories(std::move(update.first));
                const auto& message = error.empty() ? update.second : error;
                categoryError_ = message.empty() ? L"" : Tr(L"Категории: ", L"Categories: ") + message;
                if (!browseJob_ && (!categoryError_.empty() || statusText_.find(Tr(L"Категории: ", L"Categories: ")) == 0))
                    Status(categoryError_);
            });
    }

    std::string LoadCatalogImage(const std::wstring& url, bool banner, const Transfer& transfer) const {
        const auto kind = banner ? CacheKind::Screenshots : CacheKind::Icons;
        auto bytes = ReadCachedImage(kind, url, banner ? Store::BannerLimit : Store::IconLimit);
        if (!bytes.empty()) return bytes;
        bytes = banner ? store_.Banner(url, transfer) : store_.Icon(url, transfer);
        if (WaitForSingleObject(transfer.stop, 0) != WAIT_OBJECT_0)
            SaveCachedImage(kind, url, bytes);
        return bytes;
    }

    void LoadNextCategoryIcon() {
        while (categoryIconCursor_ < categories_.size() && categories_[categoryIconCursor_].icon.empty())
            ++categoryIconCursor_;
        if (categoryIconCursor_ >= categories_.size()) return;
        const auto row = categoryRows_[categoryIconCursor_++];
        const auto url = categories_[categoryIconCursor_ - 1].icon;
        if (!row) {
            LoadNextCategoryIcon();
            return;
        }
        Start<std::string>(categoryIconJob_,
            [this, url](const Transfer& transfer) { return LoadCatalogImage(url, false, transfer); },
            [this, row](std::string bytes, const std::wstring&) {
                const int index = AddImage(folderImages_, bytes, true);
                if (index >= 0) {
                    TVITEMW item = {};
                    item.hItem = row;
                    item.mask = TVIF_IMAGE | TVIF_SELECTEDIMAGE;
                    item.iImage = item.iSelectedImage = index;
                    TreeView_SetItem(tree_, &item);
                    InvalidateRect(pane_, nullptr, FALSE);
                }
                LoadNextCategoryIcon();
            });
    }

    static int AddImage(HIMAGELIST images, const std::string& bytes, bool trimIcon = false) {
        int width = 0, height = 0;
        if (!ImageList_GetIconSize(images, &width, &height)) return -1;
        const auto bitmap = PictureBitmap(bytes, width, height, 2048, 2048, true, trimIcon);
        if (!bitmap) return -1;
        const int index = ImageList_Add(images, bitmap, nullptr);
        DeleteObject(bitmap);
        return index;
    }

    void ConfigureCatalogTiles(HWND list, int height, int lines) const {
        LVTILEVIEWINFO tile = {};
        tile.cbSize = sizeof(tile);
        tile.dwMask = LVTVIM_TILESIZE | LVTVIM_COLUMNS;
        tile.dwFlags = LVTVIF_FIXEDSIZE;
        tile.sizeTile.cx = TileWidth();
        tile.sizeTile.cy = height;
        tile.cLines = lines;
        ListView_SetTileViewInfo(list, &tile);
        ListView_Arrange(list, LVA_DEFAULT);
    }

    void FitTiles() {
        const auto view = ListView_GetView(tiles_);
        if (view == LV_VIEW_DETAILS) {
            RECT client = {};
            GetClientRect(tiles_, &client);
            if (client.right != catalogDetailsWidth_) {
                catalogDetailsWidth_ = client.right;
                const int available = client.right - ListView_GetColumnWidth(tiles_, 0) -
                                      ListView_GetColumnWidth(tiles_, 1);
                ListView_SetColumnWidth(tiles_, 2, (std::max)(Px(120), available));
            }
            return;
        }
        if (view != LV_VIEW_TILE) return;

        const int height = TilePitchHeight();
        RECT outer;
        GetWindowRect(tiles_, &outer);
        const int area = static_cast<int>(outer.right - outer.left) - GetSystemMetrics(SM_CXVSCROLL) - Px(6);
        const int columns = (std::max)(1, area / TileWidth());
        if (height != tileHeight_ || columns != tileColumns_) {
            tileHeight_ = height;
            tileColumns_ = columns;
            ConfigureCatalogTiles(tiles_, height, 2);
        }
        if (GetWindowLongW(tiles_, GWL_STYLE) & WS_HSCROLL)
            ShowScrollBar(tiles_, SB_HORZ, FALSE);
    }

    static void Lowercase(std::wstring& text) {
        if (!text.empty()) CharLowerBuffW(&text[0], static_cast<DWORD>(text.size()));
    }

    static Platform WindowsPlatform(const OSVERSIONINFOEXW& version) {
        const auto major = version.dwMajorVersion;
        const auto minor = version.dwMinorVersion;
        if (version.wProductType != VER_NT_WORKSTATION) {
            if (major == 5 && minor == 2) return {L"windows_server_2003", L"Windows Server 2003"};
            return {};
        }
        if (major == 5 && minor == 0) return {L"windows_2000", L"Windows 2000"};
        if (major == 5 && (minor == 1 || minor == 2)) return {L"windows_xp", L"Windows XP"};
        if (major == 6) {
            switch (minor) {
            case 0: return {L"windows_vista", L"Windows Vista"};
            case 1: return {L"windows_7", L"Windows 7"};
            case 2: return {L"windows_8", L"Windows 8"};
            case 3: return {L"windows_8_1", L"Windows 8.1"};
            }
        }
        if (major == 10 && minor == 0) {
            if (version.dwBuildNumber >= 22000) return {L"windows_11", L"Windows 11"};
            return {L"windows_10", L"Windows 10"};
        }
        return {};
    }

    static Platform DetectSystemPlatform() {
        OSVERSIONINFOEXW version = {};
        version.dwOSVersionInfoSize = sizeof(version);
        auto* info = reinterpret_cast<OSVERSIONINFOW*>(&version);
        using QueryVersion = LONG (WINAPI*)(OSVERSIONINFOW*);
        const auto ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto symbol = ntdll ? GetProcAddress(ntdll, "RtlGetVersion") : nullptr;
        QueryVersion query = nullptr;
        static_assert(sizeof(query) == sizeof(symbol), "Win32 function pointer size");
        memcpy(&query, &symbol, sizeof(query));
        if (query && query(info) == 0) return WindowsPlatform(version);
        return GetVersionExW(info) ? WindowsPlatform(version) : Platform{};
    }

    static std::wstring PlatformKey(std::wstring text) {
        Lowercase(text);
        text.erase(std::remove_if(text.begin(), text.end(), [](wchar_t ch) {
            return ch == L'_' || ch == L'-' || ch == L'.' || ch == L' ';
        }), text.end());
        return text;
    }

    void ResolveSystemPlatform() {
        detectedPlatformCode_.clear();
        if (systemPlatform_.code.empty()) return;
        const auto key = PlatformKey(systemPlatform_.code);
        const auto name = PlatformKey(systemPlatform_.name);
        const auto match = std::find_if(availablePlatforms_.begin(), availablePlatforms_.end(),
            [&](const Platform& platform) {
                return PlatformKey(platform.code) == key || PlatformKey(platform.name) == name;
            });
        if (match != availablePlatforms_.end()) detectedPlatformCode_ = match->code;
    }

    void ReadPlatformPreferences() {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, DownloadSettingsKey(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
            return;
        DWORD type = 0, size = 0;
        if (RegQueryValueExW(key, L"VisiblePlatforms", nullptr, &type, nullptr, &size) == ERROR_SUCCESS &&
            type == REG_SZ && size >= sizeof(wchar_t) && size <= 64 * 1024 && size % sizeof(wchar_t) == 0) {
            std::vector<wchar_t> text(size / sizeof(wchar_t) + 1, 0);
            if (RegQueryValueExW(key, L"VisiblePlatforms", nullptr, &type,
                                reinterpret_cast<BYTE*>(text.data()), &size) == ERROR_SUCCESS && type == REG_SZ) {
                const std::wstring value(text.data());
                automaticPlatforms_ = value == L"*";
                if (!automaticPlatforms_) {
                    selectedPlatforms_ = SplitPlatformCodes(value);
                    std::sort(selectedPlatforms_.begin(), selectedPlatforms_.end());
                }
            }
        }
        RegCloseKey(key);
    }

    static bool SavePlatformPreferences(bool automatic, const std::vector<std::wstring>& codes) {
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, DownloadSettingsKey(), 0, nullptr, 0, KEY_SET_VALUE,
                            nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
        const auto value = automatic ? L"*" : JoinPlatformCodes(codes);
        const auto result = RegSetValueExW(key, L"VisiblePlatforms", 0, REG_SZ,
            reinterpret_cast<const BYTE*>(value.c_str()), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(key);
        return result == ERROR_SUCCESS;
    }

    bool WaitingForPlatforms() const {
        return automaticPlatforms_ && availablePlatforms_.empty() && platformJob_;
    }

    bool MatchesPlatform(const App& app) const {
        if (automaticPlatforms_ && detectedPlatformCode_.empty()) return true;
        const auto selected = [&](const std::wstring& code) {
            return automaticPlatforms_ ? code == detectedPlatformCode_ :
                std::binary_search(selectedPlatforms_.begin(), selectedPlatforms_.end(), code);
        };
        if (!app.platformCodes.empty())
            return std::any_of(app.platformCodes.begin(), app.platformCodes.end(), selected);

        // Snapshots from older versions contain display names only.
        for (size_t start = 0; start < app.platforms.size();) {
            const auto end = app.platforms.find(L", ", start);
            const auto name = app.platforms.substr(start, end - start);
            for (const auto& platform : availablePlatforms_) {
                if (lstrcmpiW(name.c_str(), platform.name.c_str()) == 0 && selected(platform.code)) return true;
            }
            if (end == std::wstring::npos) break;
            start = end + 2;
        }
        return false;
    }

    void RefreshPlatformViews() {
        if (!homeSections_.empty() || home_) FillHome();
        if (loadedCategory_ >= 0 && loadedCategory_ == categoryId_) ShowFilteredApps();
        UpdateCommands();
    }

    void LoadPlatforms() {
        Start<std::vector<Platform>>(platformJob_,
            [language = languagePreferences_.catalog](const Transfer& transfer) {
                auto platforms = Store(language).Platforms(transfer);
                if (WaitForSingleObject(transfer.stop, 0) != WAIT_OBJECT_0) {
                    try { SaveCachedPlatforms(language, platforms, transfer.stop); }
                    catch (const std::wstring&) {
                        // The live platform list is still usable.
                    }
                }
                return platforms;
            },
            [this](std::vector<Platform> platforms, const std::wstring& error) {
                if (error.empty()) {
                    availablePlatforms_ = std::move(platforms);
                    ResolveSystemPlatform();
                }
                RefreshPlatformSettings();
                RefreshPlatformViews();
            });
    }

    std::wstring EmptyCatalogMessage() const {
        if (addonsParent_.id) return Tr(L"У этого приложения нет аддонов.", L"This application has no add-ons.");
        if (WaitingForPlatforms()) return Tr(L"Загрузка списка платформ…", L"Loading platforms…");
        if (!searchQuery_.empty()) return Tr(L"Приложения не найдены.", L"No applications found.");
        return catalogApps_.empty() ? Tr(L"В этой категории нет приложений.", L"This category has no applications.") :
                                      Tr(L"Нет приложений для выбранных платформ.", L"No applications are available for the selected platforms.");
    }

    void ClearSearch() {
        searchQuery_.clear();
        SetWindowTextW(searchEdit_, L"");
    }

    static LRESULT CALLBACK SearchEditDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                               UINT_PTR, DWORD_PTR context) {
        if (message == WM_CHAR && wParam == VK_RETURN) {
            reinterpret_cast<Window*>(context)->SubmitSearch();
            return 0;
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    void ShowSearchMenu() {
        RECT button = {};
        if (!SendMessageW(searchToolbar_, TB_GETRECT, RunCatalogSearch, reinterpret_cast<LPARAM>(&button))) return;
        MapWindowPoints(searchToolbar_, nullptr, reinterpret_cast<POINT*>(&button), 2);
        const auto menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, static_cast<UINT>(SearchKind::Users), Tr(L"Пользователи", L"Users"));
        AppendMenuW(menu, MF_STRING, static_cast<UINT>(SearchKind::Collections), Tr(L"Коллекции", L"Collections"));
        const auto choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                           button.left, button.bottom, 0, window_, nullptr);
        DestroyMenu(menu);
        if (choice > 0) SubmitSearch(static_cast<SearchKind>(choice));
    }

    void SubmitSearch(SearchKind kind = SearchKind::Apps) {
        wchar_t text[257] = {};
        GetWindowTextW(searchEdit_, text, ARRAYSIZE(text));
        std::wstring query(text);
        const auto first = query.find_first_not_of(L" \t");
        query = first == std::wstring::npos ? L"" :
            query.substr(first, query.find_last_not_of(L" \t") - first + 1);
        if (kind != SearchKind::Apps) {
            if (query.empty()) SetFocus(searchEdit_);
            else ShowEntitySearch(kind, query);
            return;
        }
        ApplySearch(std::move(query));
        if (searchQuery_.empty() || apps_.items.empty()) {
            SetFocus(searchEdit_);
        } else {
            SetFocus(tiles_);
            if (ListView_GetNextItem(tiles_, -1, LVNI_SELECTED) < 0)
                ListView_SetItemState(tiles_, 0, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
        }
    }

    void ApplySearch(std::wstring query) {
        NavigationChange navigation(*this);
        Lowercase(query);
        if (query.empty() && searchQuery_.empty() && entitySearch_ == SearchKind::Apps && !addonsParent_.id) return;

        searchQuery_ = std::move(query);
        if (categoryId_ != 0) {
            fillingTree_ = true;
            TreeView_SelectItem(tree_, TreeView_GetRoot(tree_));
            fillingTree_ = false;
        }
        SelectCategory(0);
        if (loadedCategory_ == 0) ShowFilteredApps();
        else if (!browseJob_) LoadApps();
        UpdateCommands();
    }

    void CloseEntitySearch() {
        if (entitySearch_ == SearchKind::Apps) return;
        Stop(entitySearchJob_);
        Stop(userSearchIconJob_);
        if (entitySearch_ == SearchKind::Collections) {
            ClearCollectionIcons();
            userCollections_.clear();
            collectionRects_.clear();
            collectionsLoading_ = false;
            collectionsError_.clear();
        }
        ListView_DeleteAllItems(userSearchList_);
        if (userSearchImages_) ImageList_SetImageCount(userSearchImages_, userSearchFallback_ >= 0 ? 1 : 0);
        for (auto* images : {&userSmallIcons_, &userLargeDetailsIcons_}) {
            if (images->images) ImageList_SetImageCount(images->images, 0);
            images->ready.clear();
        }
        userSearchResults_.clear();
        entitySearch_ = SearchKind::Apps;
        entityQuery_.clear();
        detail_ = false;
    }

    void OpenSearchUser(int row = -1) {
        if (!ShowingEntitySearch() || entitySearch_ != SearchKind::Users) return;
        if (row < 0) row = ListView_GetNextItem(userSearchList_, -1, LVNI_SELECTED);
        if (row < 0 || static_cast<size_t>(row) >= userSearchResults_.size()) return;
        const auto user = userSearchResults_[row];
        ShowUserProfile(user.id, user.name);
    }

    void PopulateSearchUsers(std::vector<UserSearchResult> users, const std::wstring& error) {
        userSearchResults_ = std::move(users);
        ChangeText(userSearchMessage_, error.empty() ? Tr(L"Пользователи не найдены.", L"No users found.") : error);
        std::vector<std::wstring> urls;
        for (size_t i = 0; i < userSearchResults_.size(); ++i) {
            auto& user = userSearchResults_[i];
            user.description = SummarizeDescription(user.description);
            const int row = static_cast<int>(i);
            InsertRow(userSearchList_, row, user.name, userSearchFallback_);
            urls.push_back(user.avatar);
        }
        SetUserSearchView();
        Layout();
        if (userSearchResults_.empty()) return;
        ListView_SetItemState(userSearchList_, 0, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
        if (ShowingEntitySearch() && GetFocus() == searchEdit_) {
            wchar_t query[257] = {};
            GetWindowTextW(searchEdit_, query, ARRAYSIZE(query));
            if (entityQuery_ == query) SetFocus(userSearchList_);
        }
        if (userSearchImages_) {
            Start<std::vector<std::string>>(userSearchIconJob_,
                [this, urls = std::move(urls)](const Transfer& transfer) {
                    return LoadImageBatch(CacheKind::Icons, urls, transfer);
                },
                [this](std::vector<std::string> images, const std::wstring& error) {
                    if (!error.empty()) return;
                    for (size_t i = 0; i < images.size(); ++i) {
                        if (images[i].empty()) continue;
                        const int image = AddImage(userSearchImages_, images[i]);
                        if (image < 0) continue;
                        if (UsesSmallCatalogIcons()) PrepareCompactIcon(UserCompactIcons(), userSearchImages_, image);
                        LVITEMW item = {};
                        item.mask = LVIF_IMAGE;
                        item.iItem = static_cast<int>(i);
                        item.iImage = image;
                        ListView_SetItem(userSearchList_, &item);
                    }
                });
        }
    }

    static bool SearchContains(const std::wstring& text, const std::wstring& query) {
        auto folded = text;
        Lowercase(folded);
        return folded.find(query) != std::wstring::npos;
    }

    bool MatchesAppSearch(const App& app) const {
        const auto match = [&](SearchField field, const std::wstring& text) {
            return (searchFields_ & field) && SearchContains(text, searchQuery_);
        };
        if (match(SearchAppTitle, app.title) || match(SearchAppSlogan, app.slogan) ||
            match(SearchAppDescription, app.description) || match(SearchAppRequirements, app.requirements) ||
            match(SearchAppPlatforms, app.platforms) || match(SearchAppAuthor, app.author) ||
            match(SearchAppPublisher, app.publisher) || match(SearchAppVersion, app.version)) return true;
        if ((searchFields_ & SearchAppPlatforms) &&
            std::any_of(app.platformCodes.begin(), app.platformCodes.end(),
                [&](const std::wstring& code) { return SearchContains(code, searchQuery_); })) return true;
        if (!(searchFields_ & SearchAppReviews)) return false;
        const auto reviews = searchableReviews_.find(app.id);
        return reviews != searchableReviews_.end() && reviews->second.find(searchQuery_) != std::wstring::npos;
    }

    void FilterPublicCollections(const std::vector<UserCollection>& collections) {
        auto query = entityQuery_;
        Lowercase(query);
        for (const auto& collection : collections) {
            if (((searchFields_ & SearchCollectionTitle) && SearchContains(collection.title, query)) ||
                ((searchFields_ & SearchCollectionDescription) && SearchContains(collection.description, query)) ||
                ((searchFields_ & SearchCollectionOwner) && SearchContains(collection.ownerName, query)))
                userCollections_.push_back(collection);
        }
        Layout();
        LoadCollectionIcons();
    }

    void SearchUserFields(const std::wstring& query, bool refresh) {
        const auto fields = searchFields_ & (SearchUserName | SearchUserDescription | SearchUserApps);
        if (!fields) {
            PopulateSearchUsers({}, {});
            return;
        }
        Start<UserSearchBatch>(entitySearchJob_,
            [query, fields, refresh, publishedApps = publishedSearchApps_,
             language = languagePreferences_.catalog](const Transfer& transfer) {
                UserSearchBatch result;
                Store store(language);
                const std::wstring scope = fields == SearchUserName ? query : L"";
                auto cached = refresh ? CachedList<UserSearchResult>{} : ReadCachedUsers(language, scope);
                auto users = cached.found ? std::move(cached.items) : store.SearchUsers(scope, transfer);
                if (!cached.found) SaveCachedUsers(language, scope, users, transfer.stop);
                if (fields == SearchUserName) {
                    result.matches = std::move(users);
                    return result;
                }
                result.publishedApps = publishedApps;
                auto folded = query;
                Lowercase(folded);
                std::unordered_set<int> matchingPublishers;
                if (fields & SearchUserApps) {
                    if (!result.publishedApps) {
                        auto titles = std::make_shared<std::vector<std::pair<int, std::wstring>>>();
                        auto catalog = ReadCachedApps(language, 0);
                        if (!catalog.found || catalog.needsRefresh) {
                            catalog.items = store.Apps(0, transfer);
                            try { SaveCachedApps(language, 0, catalog.items, transfer.stop); }
                            catch (const std::wstring&) {
                                // Published titles can still be searched if the cache cannot be written.
                            }
                        }
                        for (auto& app : catalog.items) {
                            if (app.publisherId > 0) {
                                Lowercase(app.title);
                                titles->emplace_back(app.publisherId, std::move(app.title));
                            }
                        }
                        result.publishedApps = std::move(titles);
                    }
                    for (const auto& app : *result.publishedApps) {
                        if (app.second.find(folded) != std::wstring::npos) matchingPublishers.insert(app.first);
                    }
                }
                for (auto& user : users) {
                    if (WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) break;
                    if (((fields & SearchUserName) && SearchContains(user.name, folded)) ||
                        ((fields & SearchUserDescription) && SearchContains(user.description, folded)) ||
                        matchingPublishers.count(user.id))
                        result.matches.push_back(std::move(user));
                }
                return result;
            },
            [this](UserSearchBatch result, const std::wstring& error) {
                if (error.empty() && result.publishedApps) publishedSearchApps_ = std::move(result.publishedApps);
                PopulateSearchUsers(std::move(result.matches), error);
            });
    }

    void ShowEntitySearch(SearchKind kind, const std::wstring& query, bool keepDownloads = false, bool refresh = false) {
        NavigationChange navigation(*this);
        CloseUserProfile();
        Stop(browseJob_);
        addonsParent_ = {};
        if (detail_) ClearDetailMedia();
        ClearSearch();
        entitySearch_ = kind;
        entityQuery_ = query;
        SetWindowTextW(searchEdit_, query.c_str());
        home_ = false;
        downloadsVisible_ = keepDownloads;
        detail_ = true;
        categoryId_ = 0;
        fillingTree_ = true;
        TreeView_SelectItem(tree_, TreeView_GetRoot(tree_));
        fillingTree_ = false;
        detailScroll_ = 0;
        if (kind == SearchKind::Users) {
            ChangeText(userSearchMessage_, Tr(L"Поиск пользователей…", L"Searching for users…"));
            SearchUserFields(query, refresh);
        } else if (searchFields_ & (SearchCollectionTitle | SearchCollectionDescription | SearchCollectionOwner)) {
            collectionsLoading_ = true;
            Start<std::vector<UserCollection>>(entitySearchJob_,
                [language = languagePreferences_.catalog, refresh](const Transfer& transfer) {
                    auto cached = refresh ? CachedList<UserCollection>{} : ReadCachedCollections(language, 0, false);
                    if (cached.found) return std::move(cached.items);
                    auto items = Store(language).PublicCollections(transfer);
                    SaveCachedCollections(language, 0, false, items, transfer.stop);
                    return items;
                },
                [this](std::vector<UserCollection> collections, const std::wstring& error) {
                    collectionsLoading_ = false;
                    collectionsError_ = error;
                    if (error.empty()) FilterPublicCollections(collections);
                    else Layout();
                });
        }
        Layout();
        UpdateCommands();
        if (!keepDownloads) SetFocus(kind == SearchKind::Users ? searchEdit_ : detailPanel_);
    }

    void ShowFilteredApps() {
        std::vector<App> results;
        if (!WaitingForPlatforms()) {
            for (const auto& app : catalogApps_) {
                if (!MatchesPlatform(app)) continue;
                if (categoryId_ == 0 && !searchQuery_.empty() && !MatchesAppSearch(app)) continue;
                results.push_back(app);
            }
        }
        ShowAppTiles(std::move(results));
    }

    void ShowApps(int category, std::vector<App> items) {
        loadedCategory_ = category;
        catalogApps_ = std::move(items);
        ShowFilteredApps();
    }

    void ShowAppTiles(std::vector<App> items) {
        const auto fields = [](const App& app) {
            return std::tie(app.id, app.title, app.author, app.version, app.platforms, app.description,
                            app.requirements, app.icon, app.slogan, app.demo, app.price, app.parentAppId, app.addonCount);
        };
        if (!std::equal(apps_.items.begin(), apps_.items.end(), items.begin(), items.end(),
                        [&](const App& a, const App& b) { return fields(a) == fields(b); })) {
            apps_.items = std::move(items);
            apps_.count = static_cast<int>(apps_.items.size());
            if (!selectedCollection_.id) RebuildTiles();
        }
        if (!detail_) {
            Overlay(apps_.items.empty() ? EmptyCatalogMessage() :
                    tileIconWarmupJob_ ? Tr(L"Подготовка иконок…", L"Preparing icons…") : L"");
            PrefetchIcons();
        }
    }

    void RefreshApps(int category) {
        Status(Tr(L"Обновление каталога…", L"Refreshing catalog…"));
        using Update = std::pair<std::vector<App>, std::wstring>;
        Start<Update>(browseJob_,
            [category, language = languagePreferences_.catalog](const Transfer& transfer) {
                Update update;
                update.first = Store(language).Apps(category, transfer);
                if (WaitForSingleObject(transfer.stop, 0) != WAIT_OBJECT_0) {
                    try {
                        SaveCachedApps(language, category, update.first, transfer.stop);
                    } catch (const std::wstring& error) {
                        update.second = error;
                    }
                }
                return update;
            },
            [this, category](Update update, const std::wstring& error) {
                if (!error.empty()) {
                    if (!detail_) {
                        if (loadedCategory_ != category) Overlay(error + Tr(L" Нажмите «Обновить».", L" Click Refresh."));
                        Status(error);
                    }
                    return;
                }
                ShowApps(category, std::move(update.first));
                if (!detail_) Status(update.second.empty() ? categoryError_ : update.second);
            });
    }

    void LoadApps(bool refresh = false) {
        const int category = categoryId_;
        if (loadedCategory_ == category) {
            ShowFilteredApps();
            if (refresh) RefreshApps(category);
            else if (!downloadJob_) Status(categoryError_);
            return;
        }
        StopIcons();
        apps_ = {};
        catalogApps_.clear();
        loadedCategory_ = -1;
        ResetTiles();
        Overlay(Tr(L"Загрузка каталога…", L"Loading catalog…"));
        Start<CachedApps>(browseJob_,
            [category, language = languagePreferences_.catalog](const Transfer&) { return ReadCachedApps(language, category); },
            [this, category, refresh](CachedApps cached, const std::wstring&) {
                if (cached.found) ShowApps(category, std::move(cached.items));
                const bool refreshLegacy = cached.needsRefresh && legacyCategoryRefreshes_.insert(category).second;
                if (refresh || !cached.found || refreshLegacy) RefreshApps(category);
                else if (!downloadJob_) Status(categoryError_);
            });
    }

    HIMAGELIST CreateTileImageList() const {
        const int size = TileIconSize();
        const auto images = ImageList_Create(size, size, ILC_COLOR32 | ILC_MASK, 1, 16);
        if (!images) return nullptr;

        const auto fallback = ShellIcon(L"program.exe", FILE_ATTRIBUTE_NORMAL, false);
        ImageList_AddIcon(images, fallback ? fallback : LoadIconW(nullptr, IDI_APPLICATION));
        if (fallback) DestroyIcon(fallback);
        return images;
    }

    size_t TileIconCacheLimit() const {
        const size_t size = TileIconSize();
        return 32u * 1024u * 1024u / (size * size * 4);
    }

    void PrepareTileIcons() {
        auto prepared = std::make_shared<PreparedTileIcons>();
        prepared->images = CreateTileImageList();
        if (!prepared->images) return;

        const auto limit = TileIconCacheLimit();
        Start<bool>(tileIconWarmupJob_,
            [prepared, limit](const Transfer& transfer) {
                ReadCachedAppIcons(transfer.stop, [&](const std::wstring& url, const std::string& bytes) {
                    const int index = AddImage(prepared->images, bytes);
                    if (index >= 0) prepared->indices.emplace(url, index);
                    return prepared->indices.size() < limit;
                });
                return true;
            },
            [this, prepared](bool, const std::wstring&) {
                imageList_ = prepared->images;
                prepared->images = nullptr;
                tileIconIndices_ = std::move(prepared->indices);
                retainedTileImages_ = ImageList_GetImageCount(imageList_);
                ResetTiles();
                AppendTiles(0);
                if (!apps_.items.empty() && !detail_) Overlay(L"");
            });
    }

    CatalogIconList& ActiveCompactIcons() {
        return catalogView_ == CatalogView::DetailsLarge ? largeDetailsIcons_ : smallCatalogIcons_;
    }

    void AttachCompactImages(HWND list, CatalogIconList& icons) {
        if (!icons.images) {
            const bool large = catalogView_ == CatalogView::DetailsLarge;
            const int width = large ? Px(24) : GetSystemMetrics(SM_CXSMICON);
            const int height = large ? Px(24) : GetSystemMetrics(SM_CYSMICON);
            icons.images = ImageList_Create(width, height, ILC_COLOR32 | ILC_MASK, 1, 16);
        }
        if (ListView_GetImageList(list, LVSIL_SMALL) != icons.images)
            ListView_SetImageList(list, icons.images, LVSIL_SMALL);
    }

    void AttachSmallCatalogImages() {
        AttachCompactImages(tiles_, ActiveCompactIcons());
    }

    static void PrepareCompactIcon(CatalogIconList& icons, HIMAGELIST source, int index) {
        if (!icons.images || !source || index < 0) return;
        const int count = ImageList_GetImageCount(source);
        if (index >= count) return;
        if (icons.ready.size() < static_cast<size_t>(count)) {
            if (!ImageList_SetImageCount(icons.images, count)) return;
            icons.ready.resize(count, false);
        }
        if (icons.ready[index]) return;
        int width = 0, height = 0;
        if (!ImageList_GetIconSize(icons.images, &width, &height)) return;
        const auto icon = ImageList_GetIcon(source, index, ILD_TRANSPARENT);
        if (!icon) return;
        const auto resized = static_cast<HICON>(CopyImage(icon, IMAGE_ICON, width, height, 0));
        icons.ready[index] = ImageList_ReplaceIcon(icons.images, index, resized ? resized : icon) >= 0;
        if (resized) DestroyIcon(resized);
        DestroyIcon(icon);
    }

    void PrepareSmallCatalogIcon(int index) {
        PrepareCompactIcon(ActiveCompactIcons(), imageList_, index);
    }

    const std::vector<App>& TileApps() const {
        return selectedCollection_.id ? collectionApps_ : apps_.items;
    }

    void RebuildTiles() {
        StopIcons();
        ResetTiles();
        if (!tileIconWarmupJob_) AppendTiles(0);
    }

    void ResetTiles() {
        const RedrawPause redraw(tiles_);
        ListView_DeleteAllItems(tiles_);
        if (!tileIconWarmupJob_) {
            if (!imageList_) {
                imageList_ = CreateTileImageList();
                retainedTileImages_ = imageList_ ? ImageList_GetImageCount(imageList_) : 0;
            }
            if (imageList_ && ImageList_GetImageCount(imageList_) > retainedTileImages_)
                ImageList_SetImageCount(imageList_, retainedTileImages_);
            for (auto* icons : {&smallCatalogIcons_, &largeDetailsIcons_}) {
                if (icons->images && icons->ready.size() > static_cast<size_t>(retainedTileImages_) &&
                    ImageList_SetImageCount(icons->images, retainedTileImages_))
                    icons->ready.resize(retainedTileImages_);
            }
            ListView_SetImageList(tiles_, imageList_, LVSIL_NORMAL);
        }
        iconCursor_ = 0;
    }

    bool ShowSearchSlogans() const {
        return categoryId_ == 0 && !searchQuery_.empty() && !selectedCollection_.id && !addonsParent_.id;
    }

    void UpdateCatalogDescriptionColumn() {
        const bool slogans = ShowSearchSlogans();
        if (catalogSloganColumn_ == slogans) return;
        catalogSloganColumn_ = slogans;
        const RedrawPause redraw(tiles_);
        LVCOLUMNW column = {};
        column.mask = LVCF_TEXT;
        column.pszText = const_cast<wchar_t*>(slogans ? Tr(L"Слоган", L"Tagline") : Tr(L"Описание", L"Description"));
        ListView_SetColumn(tiles_, 2, &column);
        if (IsDetailsView(catalogView_)) {
            const int count = ListView_GetItemCount(tiles_);
            for (int row = 0; row < count; ++row) SetCatalogSubitems(row);
        }
    }

    void SetCatalogSubitems(int row) {
        const auto& app = TileApps()[row];
        SetCell(tiles_, row, 1, app.author);
        if (IsDetailsView(catalogView_)) {
            const auto& text = ShowSearchSlogans() && !app.slogan.empty() ? app.slogan : app.description;
            SetCell(tiles_, row, 2, SummarizeDescription(text));
        } else {
            SetCell(tiles_, row, 2, app.platforms);
            UINT columns[] = {1, 2};
            LVTILEINFO tile = {};
            tile.cbSize = LVTILEINFO_V5_SIZE;
            tile.iItem = row;
            tile.cColumns = ARRAYSIZE(columns);
            tile.puColumns = columns;
            ListView_SetTileInfo(tiles_, &tile);
        }
    }

    void AppendTiles(size_t first) {
        const RedrawPause redraw(tiles_);
        const bool small = UsesSmallCatalogIcons();
        if (small) AttachSmallCatalogImages();
        for (size_t i = first; i < TileApps().size(); ++i) {
            const int row = static_cast<int>(i);
            const auto& app = TileApps()[i];
            const auto icon = tileIconIndices_.find(app.icon);
            const int index = icon == tileIconIndices_.end() ? 0 : icon->second;
            if (small) PrepareSmallCatalogIcon(index);
            InsertRow(tiles_, row, app.title, index);
            if (catalogView_ != CatalogView::Icons && catalogView_ != CatalogView::List) SetCatalogSubitems(row);
        }
        FitTiles();
    }

    static UINT NativeCatalogView(CatalogView view) {
        constexpr UINT controls[] = {LV_VIEW_ICON, LV_VIEW_LIST, LV_VIEW_DETAILS, LV_VIEW_DETAILS, LV_VIEW_TILE, LV_VIEW_TILE};
        return controls[static_cast<UINT>(view)];
    }

    CatalogIconList& UserCompactIcons() {
        return catalogView_ == CatalogView::DetailsLarge ? userLargeDetailsIcons_ : userSmallIcons_;
    }

    void FitUserSearchView() {
        RECT client = {};
        GetClientRect(userSearchList_, &client);
        if (client.right == userSearchViewWidth_) return;
        userSearchViewWidth_ = client.right;
        if (IsDetailsView(catalogView_)) {
            const int available = client.right - ListView_GetColumnWidth(userSearchList_, 0);
            ListView_SetColumnWidth(userSearchList_, 1, (std::max)(Px(120), available));
        } else if (ListView_GetView(userSearchList_) == LV_VIEW_TILE) {
            ListView_Arrange(userSearchList_, LVA_DEFAULT);
            if (GetWindowLongW(userSearchList_, GWL_STYLE) & WS_HSCROLL)
                ShowScrollBar(userSearchList_, SB_HORZ, FALSE);
        }
    }

    void SetCatalogListStyles(HWND list) const {
        const bool tiles = catalogView_ == CatalogView::Tiles || StoreCardsView();
        if (tiles) {
            if (const auto tooltip = ListView_GetToolTips(list))
                SendMessageW(tooltip, TTM_POP, 0, 0);
        }
        const DWORD styles = (IsDetailsView(catalogView_) ? LVS_EX_FULLROWSELECT : 0) |
                             (tiles ? 0 : LVS_EX_LABELTIP);
        ListView_SetExtendedListViewStyleEx(list, LVS_EX_FULLROWSELECT | LVS_EX_LABELTIP, styles);
    }

    void SetUserSearchView() {
        const RedrawPause redraw(userSearchList_);
        const auto view = NativeCatalogView(catalogView_);
        if (ListView_GetView(userSearchList_) != view &&
            ListView_SetView(userSearchList_, view) == static_cast<DWORD>(-1)) return;
        userSearchViewWidth_ = -1;
        SetCatalogListStyles(userSearchList_);
        if (view == LV_VIEW_ICON) {
            ListView_SetIconSpacing(userSearchList_, Px(96), Px(88));
            ListView_Arrange(userSearchList_, LVA_DEFAULT);
        } else if (view == LV_VIEW_TILE) {
            ConfigureCatalogTiles(userSearchList_, TilePitchHeight(), 1);
            if (!StoreCardsView()) {
                UINT column = 1;
                LVTILEINFO info = {};
                info.cbSize = LVTILEINFO_V5_SIZE;
                info.cColumns = 1;
                info.puColumns = &column;
                const int count = ListView_GetItemCount(userSearchList_);
                for (int row = 0; row < count; ++row) {
                    SetCell(userSearchList_, row, 1, userSearchResults_[row].description);
                    info.iItem = row;
                    ListView_SetTileInfo(userSearchList_, &info);
                }
            }
        } else {
            ListView_SetColumnWidth(userSearchList_, 0, Px(190));
        }
        if (UsesSmallCatalogIcons()) {
            auto& images = UserCompactIcons();
            AttachCompactImages(userSearchList_, images);
            const bool detailed = IsDetailsView(catalogView_);
            const int count = ListView_GetItemCount(userSearchList_);
            for (int row = 0; row < count; ++row) {
                if (detailed) SetCell(userSearchList_, row, 1, userSearchResults_[row].description);
                LVITEMW item = {};
                item.mask = LVIF_IMAGE;
                item.iItem = row;
                if (ListView_GetItem(userSearchList_, &item))
                    PrepareCompactIcon(images, userSearchImages_, item.iImage);
            }
        }
        FitUserSearchView();
        const int selected = ListView_GetNextItem(userSearchList_, -1, LVNI_SELECTED);
        if (selected >= 0) ListView_EnsureVisible(userSearchList_, selected, FALSE);
    }

    void SetCatalogView(CatalogView view, bool openFromHome = true) {
        const auto previous = catalogView_;
        const auto nativeView = NativeCatalogView(view);
        const auto position = static_cast<UINT>(view);
        const int selected = ListView_GetNextItem(tiles_, -1, LVNI_SELECTED);
        {
            const RedrawPause redraw(tiles_);
            if (ListView_GetView(tiles_) != nativeView &&
                ListView_SetView(tiles_, nativeView) == static_cast<DWORD>(-1)) return;

            catalogView_ = view;
            catalogListWheel_ = 0;
            catalogDetailsWidth_ = -1;
            tileHeight_ = tileColumns_ = -1;
            CheckMenuRadioItem(viewMenu_, 0, static_cast<UINT>(CatalogView::Cards), position, MF_BYPOSITION);
            SetCatalogListStyles(tiles_);

            if (view == CatalogView::Icons) {
                ListView_SetIconSpacing(tiles_, Px(96), Px(88));
                ListView_Arrange(tiles_, LVA_DEFAULT);
            } else if (view == CatalogView::List) {
                ListView_SetColumnWidth(tiles_, 0, Px(190));
            } else if (IsDetailsView(view) && !IsDetailsView(previous)) {
                ListView_SetColumnWidth(tiles_, 0, Px(190));
                ListView_SetColumnWidth(tiles_, 1, Px(120));
            }

            const bool small = UsesSmallCatalogIcons();
            if (small) AttachSmallCatalogImages();
            const bool subitems = (IsDetailsView(view) && !IsDetailsView(previous)) ||
                                  view == CatalogView::Cards || view == CatalogView::Tiles;
            const int count = ListView_GetItemCount(tiles_);
            for (int row = 0; row < count; ++row) {
                if (small) {
                    LVITEMW item = {};
                    item.mask = LVIF_IMAGE;
                    item.iItem = row;
                    if (ListView_GetItem(tiles_, &item)) PrepareSmallCatalogIcon(item.iImage);
                }
                if (subitems) SetCatalogSubitems(row);
            }
            if (selected >= 0) ListView_EnsureVisible(tiles_, selected, FALSE);
        }

        SetUserSearchView();
        if (openFromHome && home_ && !detail_ && !downloadsVisible_ && view <= CatalogView::DetailsLarge) {
            TreeView_SelectItem(tree_, TreeView_GetRoot(tree_));
            SelectCategory(0);
            SetFocus(tiles_);
        } else {
            Layout();
            LayoutHome();
        }
    }

    std::vector<std::string> LoadImageBatch(CacheKind kind, const std::vector<std::wstring>& urls,
                                            const Transfer& transfer) const {
        const auto limit = kind == CacheKind::Icons ? Store::IconLimit : Store::ScreenshotLimit;
        std::vector<std::string> images(urls.size());
        std::vector<std::wstring> missingUrls;
        std::vector<size_t> missingIndices;
        for (size_t i = 0; i < urls.size(); ++i) {
            if (WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) return images;
            images[i] = ReadCachedImage(kind, urls[i], limit);
            if (images[i].empty()) {
                missingUrls.push_back(urls[i]);
                missingIndices.push_back(i);
            }
        }
        if (missingUrls.empty()) return images;

        try {
            auto downloaded = kind == CacheKind::Icons ? store_.Icons(missingUrls, transfer) :
                                                         store_.Screenshots(missingUrls, transfer);
            if (WaitForSingleObject(transfer.stop, 0) != WAIT_OBJECT_0) {
                SaveCachedImages(kind, missingUrls, downloaded);
                for (size_t i = 0; i < downloaded.size(); ++i)
                    images[missingIndices[i]] = std::move(downloaded[i]);
            }
        } catch (const std::wstring&) {
            // Show cached images even if the request could not be started.
        }
        return images;
    }

    void StopIcons() {
        Stop(iconBatchJob_);
    }

    void PrefetchIcons() {
        if ((!selectedCollection_.id && (detail_ || home_)) || tileIconWarmupJob_ || iconBatchJob_ || !imageList_) return;

        std::vector<std::wstring> urls;
        std::unordered_map<std::wstring, size_t> urlIndices;
        std::vector<std::pair<int, size_t>> rows;
        while (iconCursor_ < TileApps().size() && urls.size() < ImageBatchSize) {
            const int row = static_cast<int>(iconCursor_++);
            const auto& url = TileApps()[row].icon;
            if (url.empty()) continue;
            const auto cached = tileIconIndices_.find(url);
            if (cached != tileIconIndices_.end()) {
                SetTileImage(row, cached->second);
                continue;
            }

            const auto entry = urlIndices.emplace(url, urls.size());
            if (entry.second) urls.push_back(url);
            rows.emplace_back(row, entry.first->second);
        }
        if (urls.empty()) return;

        Start<std::vector<std::string>>(iconBatchJob_,
            [this, urls](const Transfer& transfer) {
                return LoadImageBatch(CacheKind::Icons, urls, transfer);
            },
            [this, urls, rows](std::vector<std::string> images, const std::wstring&) {
                const RedrawPause redraw(tiles_);
                std::vector<int> indices(images.size(), -1);
                const auto limit = TileIconCacheLimit();
                for (size_t i = 0; i < images.size(); ++i) {
                    const int index = AddImage(imageList_, images[i]);
                    if (index < 0) continue;
                    if (tileIconIndices_.size() < limit) {
                        tileIconIndices_.emplace(urls[i], index);
                        retainedTileImages_ = index + 1;
                    }
                    indices[i] = index;
                }
                for (const auto& row : rows) {
                    if (row.second < indices.size() && indices[row.second] >= 0)
                        SetTileImage(row.first, indices[row.second]);
                }
            });
    }

    void SetTileImage(int row, int index) {
        if (UsesSmallCatalogIcons()) PrepareSmallCatalogIcon(index);
        LVITEMW item = {};
        item.mask = LVIF_IMAGE;
        item.iItem = row;
        item.iImage = index;
        ListView_SetItem(tiles_, &item);
    }

    void InsertRow(HWND list, int row, const std::wstring& text, int image = -1) const {
        LVITEMW item = {};
        item.mask = LVIF_TEXT | (image >= 0 ? LVIF_IMAGE : 0);
        item.iItem = row;
        item.iImage = image;
        item.pszText = const_cast<wchar_t*>(text.c_str());
        ListView_InsertItem(list, &item);
    }

    void SetCell(HWND list, int row, int column, const std::wstring& text) const {
        ListView_SetItemText(list, row, column, const_cast<wchar_t*>(text.c_str()));
    }

    static LRESULT CALLBACK HomeDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                         UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_ERASEBKGND:
            return TRUE;
        case WM_WINDOWPOSCHANGING:
            // Redraw the newly sized viewport from the same layout as the scrollbar.
            if (!(reinterpret_cast<WINDOWPOS*>(lParam)->flags & SWP_NOSIZE))
                reinterpret_cast<WINDOWPOS*>(lParam)->flags |= SWP_NOCOPYBITS;
            break;
        case WM_SIZE:
            if (self.homeScrollbar_) self.LayoutHome();
            return 0;
        case WM_PAINT:
            self.PaintHome();
            return 0;
        case WM_GETDLGCODE:
            return DLGC_WANTARROWS;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            InvalidateRect(control, nullptr, FALSE);
            return 0;
        case WM_KEYDOWN:
            if (self.HomeKey(static_cast<UINT>(wParam))) return 0;
            break;
        case WM_LBUTTONDOWN: {
            SetFocus(control);
            const int index = self.HomeHit(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            self.homeFocus_ = self.homePressed_ = index;
            if (index >= 0) SetCapture(control);
            InvalidateRect(control, nullptr, FALSE);
            self.UpdateCommands();
            return 0;
        }
        case WM_LBUTTONUP: {
            const int pressed = self.homePressed_;
            const int released = self.HomeHit(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (GetCapture() == control) ReleaseCapture();
            if (pressed >= 0 && released == pressed) {
                const auto& entry = self.homeEntries_[pressed];
                const POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) + self.homeScroll_};
                const auto action = self.TileAction(entry.bounds);
                if (entry.kind == HomeEntry::Kind::More || (self.StoreCardsView() && PtInRect(&action, point)))
                    self.OpenHomeEntry(pressed);
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            const int index = self.HomeHit(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (index >= 0 && index == self.homeFocus_ &&
                self.homeEntries_[index].kind == HomeEntry::Kind::App)
                self.OpenHomeEntry(index);
            return 0;
        }
        case WM_CAPTURECHANGED:
            self.homePressed_ = -1;
            InvalidateRect(control, nullptr, FALSE);
            return 0;
        case WM_VSCROLL: {
            if (reinterpret_cast<HWND>(lParam) != self.homeScrollbar_) break;
            RECT client = {};
            GetClientRect(control, &client);
            int next = self.homeScroll_;
            switch (LOWORD(wParam)) {
            case SB_LINEUP: next -= self.Px(35); break;
            case SB_LINEDOWN: next += self.Px(35); break;
            case SB_PAGEUP: next -= client.bottom; break;
            case SB_PAGEDOWN: next += client.bottom; break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION: {
                SCROLLINFO info = {sizeof(info), SIF_TRACKPOS, 0, 0, 0, 0, 0};
                GetScrollInfo(self.homeScrollbar_, SB_CTL, &info);
                next = LOWORD(wParam) == SB_THUMBPOSITION && self.homeHeight_ <= 65535
                    ? HIWORD(wParam) : info.nTrackPos;
                break;
            }
            case SB_TOP: next = 0; break;
            case SB_BOTTOM: next = self.homeHeight_; break;
            default: return 0;
            }
            self.ScrollHome(next);
            return 0;
        }
        case WM_MOUSEWHEEL:
            self.homeWheel_ += GET_WHEEL_DELTA_WPARAM(wParam);
            self.ScrollHome(self.homeScroll_ - self.Px(54) * (self.homeWheel_ / WHEEL_DELTA));
            self.homeWheel_ %= WHEEL_DELTA;
            return 0;
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    void ScrollHome(int top) {
        RECT client = {};
        GetClientRect(homePanel_, &client);
        const int next = (std::max)(0, (std::min)(top, homeHeight_ - static_cast<int>(client.bottom)));
        if (next == homeScroll_) return;
        homeScroll_ = next;
        SetScrollPos(homeScrollbar_, SB_CTL, homeScroll_, TRUE);
        InvalidateRect(homePanel_, nullptr, FALSE);
    }

    void LayoutHome() {
        RECT client = {};
        GetClientRect(homePanel_, &client);
        const int scrollbarWidth = GetSystemMetrics(SM_CXVSCROLL);
        const int margin = Px(5);
        const int spacing = Px(7);
        const int width = (std::max)(1, static_cast<int>(client.right) - scrollbarWidth - 2 * margin);
        const int pitch = TileWidth();
        const int columns = (std::max)(1, width / pitch);
        const int itemWidth = (std::min)(width, pitch - Px(8));
        const int rowPitch = StoreCardsView() ? TilePitchHeight() : Px(67);
        const int itemHeight = StoreCardsView() ? rowPitch - 2 * Px(4) : Px(60);
        int y = 0, column = 0;
        for (auto& entry : homeEntries_) {
            if (entry.kind == HomeEntry::Kind::App) {
                const int x = margin + column * pitch;
                entry.bounds = {x, y, x + itemWidth, y + itemHeight};
                if (++column == columns) {
                    column = 0;
                    y += rowPitch;
                }
            } else {
                if (column) {
                    y += rowPitch;
                    column = 0;
                }
                const int height = entry.kind == HomeEntry::Kind::Message ? Px(36) : Px(26);
                const int left = entry.kind == HomeEntry::Kind::Heading ? 0 : margin;
                entry.bounds = {left, y, margin + width, y + height};
                y += height + spacing;
            }
        }
        homeHeight_ = column ? y + itemHeight : (std::max)(0, y - spacing);
        homeScroll_ = (std::max)(0, (std::min)(homeScroll_, homeHeight_ - static_cast<int>(client.bottom)));
        Arrange(homeScrollbar_, client.right - scrollbarWidth, 0, scrollbarWidth, client.bottom);
        SCROLLINFO info = {sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL,
                           0, (std::max)(0, homeHeight_ - 1), static_cast<UINT>(client.bottom), homeScroll_, 0};
        SetScrollInfo(homeScrollbar_, SB_CTL, &info, TRUE);
        InvalidateRect(homePanel_, nullptr, FALSE);
    }

    int HomeHit(int x, int y) const {
        const POINT point = {x, y + homeScroll_};
        for (size_t i = 0; i < homeEntries_.size(); ++i) {
            if (homeEntries_[i].CanOpen() && PtInRect(&homeEntries_[i].bounds, point))
                return static_cast<int>(i);
        }
        return -1;
    }

    void OpenHomeEntry(int index) {
        if (index < 0 || static_cast<size_t>(index) >= homeEntries_.size()) return;
        const auto& entry = homeEntries_[index];
        if (entry.kind == HomeEntry::Kind::App) OpenDetails(entry.app);
        else if (entry.kind == HomeEntry::Kind::More) BrowseHomeCategory(entry.category);
    }

    bool HomeKey(UINT key) {
        RECT client = {};
        GetClientRect(homePanel_, &client);
        switch (key) {
        case VK_RETURN:
        case VK_SPACE:
            OpenHomeEntry(homeFocus_);
            return true;
        case VK_PRIOR: ScrollHome(homeScroll_ - client.bottom); return true;
        case VK_NEXT: ScrollHome(homeScroll_ + client.bottom); return true;
        case VK_HOME: ScrollHome(0); return true;
        case VK_END: ScrollHome(homeHeight_); return true;
        case VK_LEFT:
        case VK_UP:
        case VK_RIGHT:
        case VK_DOWN: break;
        default: return false;
        }
        const int size = static_cast<int>(homeEntries_.size());
        const int step = key == VK_LEFT || key == VK_UP ? -1 : 1;
        int next = homeFocus_ < 0 ? (step > 0 ? 0 : size - 1) : homeFocus_ + step;
        for (; next >= 0 && next < size; next += step) {
            if (!homeEntries_[next].CanOpen()) continue;
            homeFocus_ = next;
            const auto& bounds = homeEntries_[next].bounds;
            if (bounds.top < homeScroll_) ScrollHome(bounds.top);
            else if (bounds.bottom > homeScroll_ + client.bottom) ScrollHome(bounds.bottom - client.bottom);
            InvalidateRect(homePanel_, nullptr, FALSE);
            UpdateCommands();
            break;
        }
        return true;
    }

    void PaintHome() {
        PAINTSTRUCT paint = {};
        const auto screen = BeginPaint(homePanel_, &paint);
        const auto dc = homeBuffer_.Begin(screen, paint.rcPaint);
        FillRect(dc, &paint.rcPaint, GetSysColorBrush(COLOR_WINDOW));
        SetBkMode(dc, TRANSPARENT);
        for (size_t i = 0; i < homeEntries_.size(); ++i) {
            const auto& entry = homeEntries_[i];
            RECT box = entry.bounds;
            OffsetRect(&box, 0, -homeScroll_);
            RECT visible = {};
            if (!IntersectRect(&visible, &box, &paint.rcPaint)) continue;
            DrawHomeEntry(dc, entry, box, static_cast<int>(i) == homeFocus_);
        }
        homeBuffer_.End(screen, dc, paint.rcPaint);
        EndPaint(homePanel_, &paint);
    }

    void AddHomeEntry(HomeEntry::Kind kind, const std::wstring& text, int category = 0, const App& app = {}) {
        homeEntries_.push_back({kind, app, category, text});
    }

    void DrawHomeEntry(HDC dc, const HomeEntry& entry, const RECT& box, bool selected) const {
        if (entry.kind == HomeEntry::Kind::Message) {
            TextAt(dc, font_, GetSysColor(COLOR_WINDOWTEXT), box, entry.text);
            return;
        }
        if (entry.kind == HomeEntry::Kind::Heading) {
            FillRect(dc, &box, GetSysColorBrush(COLOR_WINDOW));
            const RECT rule = {box.left, box.bottom - Px(2),
                               (std::min)(box.right, box.left + Px(300)), box.bottom - Px(2) + 1};
            DrawCatalogRule(dc, rule);
            const RECT text = {box.left + Px(8), box.top + Px(7), box.right, rule.top - Px(1)};
            TextAt(dc, bold_, GetSysColor(COLOR_WINDOWTEXT), text, entry.text);
        } else if (entry.kind == HomeEntry::Kind::More) {
            FillRect(dc, &box, GetSysColorBrush(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW));
            auto text = box;
            text.left += Px(8);
            TextAt(dc, font_, selected ? GetSysColor(COLOR_HIGHLIGHTTEXT) :
                   CatalogTitleColor(), text, entry.text);
        } else if (StoreCardsView()) {
            DrawStoreCard(dc, box, entry.app, selected, entry.image, -1);
        } else {
            if (entry.image) {
                PaintBitmap(dc, entry.image,
                    RECT{box.left + Px(8), box.top + Px(9), box.left + Px(56), box.top + Px(57)}, selected);
            } else {
                DrawIconEx(dc, box.left + Px(16), box.top + Px(17), LoadIconW(nullptr, IDI_APPLICATION),
                           Px(32), Px(32), 0, nullptr, DI_NORMAL);
            }
            DrawExplorerTileText(dc, entry.app, box.left + Px(64), box.top + Px(6), box.right - Px(7), selected);
        }
    }

    void FillHome() {
        const int focus = homeFocus_;
        const int selectedId = focus >= 0 && static_cast<size_t>(focus) < homeEntries_.size()
            ? homeEntries_[focus].app.id : 0;
        Stop(homeImageJob_);
        for (auto& entry : homeEntries_) {
            if (entry.image) DeleteObject(entry.image);
        }
        homeEntries_.clear();
        homeFocus_ = homePressed_ = -1;
        nextHomeImage_ = 0;
        const bool waiting = WaitingForPlatforms();
        if (waiting || homeSections_.empty()) {
            AddHomeEntry(HomeEntry::Kind::Message, waiting ? Tr(L"Загрузка списка платформ…", L"Loading platforms…") : homeMessage_);
        }
        for (const auto& section : homeSections_) {
            if (waiting || std::none_of(section.apps.begin(), section.apps.end(),
                                        [this](const App& app) { return MatchesPlatform(app); })) continue;
            std::wstring title;
            if (section.kind == HomeSection::Kind::Editorial) title = Tr(L"Выбор редакции", L"Editor's choice");
            else if (section.kind == HomeSection::Kind::Monthly) title = Tr(L"Приложение месяца", L"App of the month");
            else if (!section.category) title = Tr(L"Приложения", L"Applications");
            else {
                const auto category = std::find_if(categories_.begin(), categories_.end(),
                    [&](const Category& item) { return item.id == section.category; });
                title = category == categories_.end() ? Tr(L"Категория ", L"Category ") + std::to_wstring(section.category) : category->name;
            }
            AddHomeEntry(HomeEntry::Kind::Heading, title);
            for (const auto& app : section.apps) {
                if (MatchesPlatform(app)) AddHomeEntry(HomeEntry::Kind::App, app.title, 0, app);
            }
            if (section.category) AddHomeEntry(HomeEntry::Kind::More, Tr(L"Все приложения раздела", L"All applications in this category"), section.category);
            else if (section.kind == HomeSection::Kind::Category)
                AddHomeEntry(HomeEntry::Kind::More, Tr(L"Все приложения", L"All applications"), 0);
        }
        if (homeEntries_.empty())
            AddHomeEntry(HomeEntry::Kind::Message, Tr(L"Нет приложений для выбранных платформ.", L"No applications are available for the selected platforms."));
        if (selectedId) {
            if (static_cast<size_t>(focus) < homeEntries_.size() && homeEntries_[focus].app.id == selectedId) {
                homeFocus_ = focus;
            } else {
                const auto found = std::find_if(homeEntries_.begin(), homeEntries_.end(),
                    [selectedId](const HomeEntry& entry) { return entry.app.id == selectedId; });
                if (found != homeEntries_.end()) homeFocus_ = static_cast<int>(found - homeEntries_.begin());
            }
        }
        Layout();
        LayoutHome();
        UpdateCommands();
        LoadHomeImage();
    }

    void LoadHomeImage() {
        while (static_cast<size_t>(nextHomeImage_) < homeEntries_.size() &&
               homeEntries_[nextHomeImage_].app.icon.empty()) ++nextHomeImage_;
        if (static_cast<size_t>(nextHomeImage_) >= homeEntries_.size()) return;
        const int index = nextHomeImage_++;
        const auto url = homeEntries_[index].app.icon;
        Start<std::string>(homeImageJob_,
            [this, url](const Transfer& transfer) { return LoadCatalogImage(url, false, transfer); },
            [this, index](std::string bytes, const std::wstring&) {
                auto& entry = homeEntries_[index];
                entry.image = PictureBitmap(bytes, Px(48), Px(48));
                auto box = entry.bounds;
                OffsetRect(&box, 0, -homeScroll_);
                InvalidateRect(homePanel_, &box, FALSE);
                LoadHomeImage();
            });
    }

    void LoadHomeFromCache() {
        homeMessage_ = Tr(L"Загрузка главной страницы…", L"Loading the home page…");
        FillHome();
        Start<std::vector<HomeSection>>(homeJob_,
            [language = languagePreferences_.catalog](const Transfer&) { return ReadCachedHome(language); },
            [this](std::vector<HomeSection> sections, const std::wstring&) {
                if (!sections.empty()) {
                    homeSections_ = std::move(sections);
                    FillHome();
                }
                LoadHome();
            });
    }

    void LoadHome() {
        if (homeSections_.empty()) {
            homeMessage_ = Tr(L"Загрузка главной страницы…", L"Loading the home page…");
            FillHome();
        }
        Start<std::vector<HomeSection>>(homeJob_,
            [language = languagePreferences_.catalog](const Transfer& transfer) {
                auto sections = Store(language).Home(transfer);
                try {
                    SaveCachedHome(language, sections, transfer.stop);
                } catch (const std::wstring&) {
                    // Show the storefront even if the cache cannot be written.
                }
                return sections;
            },
            [this](std::vector<HomeSection> sections, const std::wstring& error) {
                if (!error.empty()) {
                    if (homeSections_.empty()) {
                        homeMessage_ = error + Tr(L" Нажмите F5, чтобы повторить.", L" Press F5 to retry.");
                        FillHome();
                    }
                    if (home_ && !detail_ && !downloadsVisible_) Status(error);
                    return;
                }
                homeSections_ = std::move(sections);
                FillHome();
                if (home_ && !detail_ && !downloadsVisible_) Status(categoryError_);
            });
    }

    void ShowHome() {
        NavigationChange navigation(*this);
        CloseUserProfile();
        if (!home_ || detail_ || downloadsVisible_) Stop(browseJob_);
        addonsParent_ = {};
        if (!searchQuery_.empty()) {
            ClearSearch();
            loadedCategory_ = -1;
        }
        const bool fromCard = home_ && detail_;
        if (detail_) ClearDetailMedia();
        home_ = true;
        downloadsVisible_ = detail_ = false;
        overlay_.clear();
        if (!fromCard) ScrollHome(0);
        Layout();
        UpdateCommands();
        SetFocus(homePanel_);
        InvalidateRect(homePanel_, nullptr, FALSE);
        if (homeSections_.empty() && !homeJob_) LoadHome();
    }

    void BrowseHomeCategory(int id) {
        for (size_t i = 0; i < categories_.size(); ++i) {
            if (categories_[i].id == id && categoryRows_[i]) {
                TreeView_SelectItem(tree_, categoryRows_[i]);
                break;
            }
        }
        SelectCategory(id);
    }

    void ActivateCategoryItem(HTREEITEM row) {
        TVITEMW item = {};
        item.mask = TVIF_PARAM;
        item.hItem = row;
        if (!row || !TreeView_GetItem(tree_, &item)) return;
        const int id = static_cast<int>(item.lParam);
        NavigationChange navigation(*this);
        const bool changedPage = home_ || detail_ || downloadsVisible_ || addonsParent_.id || id != categoryId_;
        const bool clearQuery = id == 0 && (!searchQuery_.empty() || ShowingEntitySearch());
        if (clearQuery) ClearSearch();
        SelectCategory(id);
        if (id == 0 && loadedCategory_ == 0 && (changedPage || clearQuery)) ShowFilteredApps();
    }

    void SelectCategory(int id) {
        NavigationChange navigation(*this);
        if (!home_ && !downloadsVisible_ && !detail_ && !addonsParent_.id && id == categoryId_) return;
        if (addonsParent_.id) {
            Stop(browseJob_);
            addonsParent_ = {};
        }
        if (id != 0 && !searchQuery_.empty()) ClearSearch();
        CloseUserProfile();
        const bool returningFromCard = detail_ && !home_ && loadedCategory_ == id;
        if (detail_) {
            Stop(browseJob_);
            ClearDetailMedia();
        }
        home_ = false;
        downloadsVisible_ = false;
        categoryId_ = id;
        detail_ = false;
        UpdateCategoryBanner();
        if (returningFromCard) {
            Overlay(apps_.items.empty() ? EmptyCatalogMessage() : L"");
            if (!downloadJob_) Status(categoryError_);
            PrefetchIcons();
        } else {
            LoadApps();
        }
        Layout();
        UpdateCommands();
    }

    static std::wstring AddonsTitle(const App& parent) {
        auto title = std::wstring(Tr(L"Аддоны", L"Add-ons"));
        if (parent.addonCount >= 0) title += L" (" + std::to_wstring(parent.addonCount) + L")";
        return title + L" — " + parent.title;
    }

    void ShowAddons(App parent) {
        NavigationChange navigation(*this);
        CloseUserProfile();
        Stop(browseJob_);
        if (detail_) ClearDetailMedia();
        addonsParent_ = std::move(parent);
        home_ = downloadsVisible_ = detail_ = false;
        loadedCategory_ = -1;
        catalogApps_.clear();
        StopIcons();
        apps_ = {};
        ResetTiles();
        UpdateCatalogDescriptionColumn();
        Overlay(Tr(L"Загрузка аддонов…", L"Loading add-ons…"));
        if (!downloadJob_) Status(Tr(L"Загрузка аддонов…", L"Loading add-ons…"));
        SetFocus(tiles_);
        Start<std::vector<App>>(browseJob_,
            [id = addonsParent_.id, language = languagePreferences_.catalog](const Transfer& transfer) {
                return Store(language).Addons(id, transfer);
            },
            [this](std::vector<App> items, const std::wstring& error) {
                if (!error.empty()) {
                    Overlay(error + Tr(L" Нажмите «Обновить».", L" Click Refresh."));
                    Status(error);
                    return;
                }
                addonsParent_.addonCount = static_cast<int>(items.size());
                ShowAppTiles(std::move(items));
                if (!downloadJob_) Status(categoryError_);
            });
    }

    void OpenParentApplication() {
        NavigationChange navigation(*this);
        App parent;
        if (addonsParent_.id == app_.parentAppId) {
            parent = std::move(addonsParent_);
        } else {
            parent.id = app_.parentAppId;
            parent.title = Tr(L"Приложение ", L"Application ") + std::to_wstring(parent.id);
        }
        addonsParent_ = {};
        OpenDetails(parent);
    }

    void OpenApp(int row = -1) {
        if (downloadsVisible_ || notificationsVisible_ || (collectionEditing_ && CanEditCollection()) ||
            (!selectedCollection_.id && (detail_ || home_))) return;
        if (row < 0) row = ListView_GetNextItem(tiles_, -1, LVNI_SELECTED);
        if (row < 0 || static_cast<size_t>(row) >= TileApps().size()) return;
        const App app = TileApps()[row];
        OpenDetails(app);
    }

    void ShowAppContext(HWND source, LPARAM location) {
        POINT point = {GET_X_LPARAM(location), GET_Y_LPARAM(location)};
        const bool keyboard = point.x == -1 && point.y == -1;
        const App* app = nullptr;
        if (source == homePanel_ && home_ && !detail_ && !downloadsVisible_) {
            POINT hit = point;
            if (!keyboard) ScreenToClient(homePanel_, &hit);
            const int row = keyboard ? homeFocus_ : HomeHit(hit.x, hit.y);
            if (row >= 0 && static_cast<size_t>(row) < homeEntries_.size() &&
                homeEntries_[row].kind == HomeEntry::Kind::App) app = &homeEntries_[row].app;
        } else if (source == tiles_ && !downloadsVisible_ && (selectedCollection_.id || (!home_ && !detail_))) {
            LVHITTESTINFO hit = {};
            hit.pt = point;
            if (!keyboard) ScreenToClient(tiles_, &hit.pt);
            const int row = keyboard ? ListView_GetNextItem(tiles_, -1, LVNI_SELECTED) :
                                       ListView_HitTest(tiles_, &hit);
            if (row >= 0 && static_cast<size_t>(row) < TileApps().size()) app = &TileApps()[row];
        } else if (ShowingApplication() && (source == detailPanel_ || IsChild(detailPanel_, source))) {
            app = &app_;
        }
        if (!app) return;

        const App selected = *app;
        if (!appContextMenu_) return;
        if (keyboard) {
            point = {Px(12), Px(12)};
            ClientToScreen(source, &point);
        }
        const int command = TrackPopupMenu(appContextMenu_, TPM_RIGHTBUTTON | TPM_RETURNCMD,
                                           point.x, point.y, 0, window_, nullptr);
        if (command == AddToDownloads) OpenDistributionPicker(selected);
        if (command == CopyAppLink && !CopyLinkToClipboard(selected.id)) {
            MessageBoxW(window_, Tr(L"Не удалось скопировать ссылку.", L"Could not copy the link."),
                        L"LunaCatalog", MB_OK | MB_ICONWARNING);
        }
    }

    bool CopyLinkToClipboard(int appId) {
        const auto url = ApplicationLink(appId);
        const auto bytes = (url.size() + 1) * sizeof(wchar_t);
        HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (!data) return false;

        bool copied = false;
        if (auto* buffer = GlobalLock(data)) {
            CopyMemory(buffer, url.c_str(), bytes);
            GlobalUnlock(data);
            if (OpenClipboard(window_)) {
                copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data);
                CloseClipboard();
            }
        }
        // The clipboard owns the allocation after SetClipboardData succeeds.
        if (!copied) GlobalFree(data);
        return copied;
    }

    void OpenDetails(const App& app) {
        NavigationChange navigation(*this);
        CloseUserProfile();
        ClearDetailMedia();
        detail_ = true;
        detailScroll_ = 0;
        paneScroll_ = 0;
        app_ = app;
        ResetAppLike();
        reviewDraftDirty_ = false;
        reviewMessage_.clear();
        LoadDetailMedia();
        builds_ = {};
        detailNotesLoaded_ = false;
        Describe();
        LoadDetails();
        SetFocus(detailPanel_);
    }

    void ClearProfileIcons() {
        Stop(profileIconJob_);
        for (const auto bitmap : profileIcons_)
            if (bitmap) DeleteObject(bitmap);
        profileIcons_.clear();
    }

    void LoadProfileIcons() {
        ClearProfileIcons();
        std::vector<std::wstring> urls;
        std::vector<size_t> indices;
        const auto add = [&](const std::wstring& url, size_t index) {
            if (url.empty()) return;
            urls.push_back(url);
            indices.push_back(index);
        };
        const auto appCount = profile_.apps.size();
        for (size_t i = 0; i < appCount; ++i) add(profile_.apps[i].icon, i);
        for (size_t i = 0; i < profile_.collections.size(); ++i) {
            const auto& mosaic = profile_.collections[i].mosaic;
            for (size_t j = 0; j < mosaic.size(); ++j) add(mosaic[j], appCount + i * 4 + j);
        }
        if (urls.empty()) return;
        Start<std::vector<std::string>>(profileIconJob_,
            [this, urls = std::move(urls)](const Transfer& transfer) {
                return LoadImageBatch(CacheKind::Icons, urls, transfer);
            },
            [this, indices = std::move(indices)](std::vector<std::string> images, const std::wstring& error) {
                if (!error.empty()) return;
                profileIcons_.resize(profile_.apps.size() + profile_.collections.size() * 4, nullptr);
                for (size_t i = 0; i < images.size(); ++i) {
                    if (!images[i].empty()) {
                        const int size = indices[i] < profile_.apps.size() ? TileIconSize() : Px(32);
                        profileIcons_[indices[i]] = PictureBitmap(images[i], size, size);
                    }
                }
                InvalidateDetailCanvas();
            });
    }

    void CloseUserProfile() {
        CloseEntitySearch();
        CloseNotifications();
        CloseCollections();
        if (!profileId_) return;
        Stop(profileJob_);
        Stop(profileAvatarJob_);
        ClearProfileIcons();
        if (profileAvatar_) DeleteObject(profileAvatar_);
        profileAvatar_ = nullptr;
        profileId_ = 0;
        profile_ = {};
        profileError_.clear();
        profileRows_.clear();
    }

    void ShowUserProfile(int id, const std::wstring& name = {}) {
        NavigationChange navigation(*this);
        if (id <= 0) return;
        CloseEntitySearch();
        CloseNotifications();
        if (collectionsVisible_) {
            if (collectionsReturnToDetail_) detailScroll_ = collectionsReturnScroll_;
            CloseCollections();
        }
        const bool refresh = profileId_ == id;
        const bool returningToApp = profileId_ ? profileFromApp_ : ShowingApplication();
        const int returnScroll = profileId_ ? profileReturnScroll_ : detailScroll_;
        if (distributionWindow_) DestroyWindow(distributionWindow_);
        ActivateDetailInput(nullptr);
        SetDetailHover(nullptr);
        if (!refresh) {
            CloseUserProfile();
            profile_.name = name;
            detailScroll_ = 0;
        }
        profileId_ = id;
        profileFromApp_ = returningToApp;
        profileReturnScroll_ = returnScroll;
        detail_ = true;
        downloadsVisible_ = false;
        profileError_.clear();
        Start<UserProfile>(profileJob_,
            [id, language = languagePreferences_.catalog](const Transfer& transfer) {
                return Store(language).Profile(id, transfer);
            },
            [this](UserProfile profile, const std::wstring& error) {
                profileError_ = error;
                if (error.empty()) {
                    if (profile.avatar != profile_.avatar && profileAvatar_) {
                        DeleteObject(profileAvatar_);
                        profileAvatar_ = nullptr;
                    }
                    profile_ = std::move(profile);
                    LoadProfileIcons();
                    Stop(profileAvatarJob_);
                    if (!profileAvatar_ && IsServerHttpUrl(profile_.avatar, ActiveServer())) {
                        Start<std::string>(profileAvatarJob_,
                            [this, url = profile_.avatar](const Transfer& transfer) {
                                return LoadCatalogImage(url, false, transfer);
                            },
                            [this](std::string bytes, const std::wstring& error) {
                                if (error.empty()) {
                                    profileAvatar_ = PictureBitmap(bytes, Px(64), Px(64));
                                    InvalidateDetailCanvas();
                                }
                            });
                    }
                }
                Layout();
                UpdateCommands();
            });
        Layout();
        UpdateCommands();
        SetFocus(detailPanel_);
    }

    bool BackFromUserProfile() {
        if (!profileId_) return false;
        const bool application = profileFromApp_;
        const int scroll = profileReturnScroll_;
        CloseUserProfile();
        if (application) {
            detailScroll_ = scroll;
            Layout();
            UpdateCommands();
            SetFocus(detailPanel_);
        }
        return application;
    }

    void ClearCollectionIcons() {
        Stop(collectionIconJob_);
        for (const auto bitmap : collectionIcons_)
            if (bitmap) DeleteObject(bitmap);
        collectionIcons_.clear();
    }

    void LoadCollectionIcons() {
        std::vector<std::wstring> urls;
        std::vector<size_t> slots;
        for (size_t i = 0; i < userCollections_.size(); ++i) {
            const auto& mosaic = userCollections_[i].mosaic;
            for (size_t j = 0; j < mosaic.size(); ++j) {
                if (mosaic[j].empty()) continue;
                urls.push_back(mosaic[j]);
                slots.push_back(i * 4 + j);
            }
        }
        if (urls.empty()) return;
        Start<std::vector<std::string>>(collectionIconJob_,
            [this, urls = std::move(urls)](const Transfer& transfer) {
                return LoadImageBatch(CacheKind::Icons, urls, transfer);
            },
            [this, slots = std::move(slots)](std::vector<std::string> images, const std::wstring& error) {
                if (!error.empty()) return;
                collectionIcons_.resize(userCollections_.size() * 4, nullptr);
                for (size_t i = 0; i < images.size(); ++i) {
                    if (!images[i].empty()) collectionIcons_[slots[i]] = PictureBitmap(images[i], Px(32), Px(32));
                }
                InvalidateDetailCanvas();
            });
    }

    void CloseCollections() {
        if (!collectionsVisible_) return;
        Stop(collectionsJob_);
        ++collectionsGeneration_;
        collectionsVisible_ = false;
        ClearCollectionIcons();
        userCollections_.clear();
        collectionRects_.clear();
        ClearSelectedCollection();
    }

    void BackFromCollections() {
        NavigationChange navigation(*this);
        if (selectedCollection_.id && collectionFromOverview_) {
            Stop(collectionsJob_);
            ++collectionsGeneration_;
            ClearSelectedCollection();
            detailScroll_ = collectionOverviewScroll_;
            collectionsLoading_ = false;
            collectionsError_.clear();
            Layout();
            UpdateCommands();
            SetFocus(detailPanel_);
            return;
        }
        CloseCollections();
        if (collectionsReturnToDetail_) {
            detailScroll_ = collectionsReturnScroll_;
            Layout();
            UpdateCommands();
            SetFocus(detailPanel_);
        } else if (home_) {
            ShowHome();
        } else {
            SelectCategory(categoryId_);
            SetFocus(tiles_);
        }
    }

    void ClearSelectedCollection() {
        if (!selectedCollection_.id) return;
        selectedCollection_ = {};
        collectionOwned_ = collectionOwnerChecked_ = collectionEditing_ = false;
        collectionApps_.clear();
        RebuildTiles();
    }

    void ShowCollection(const UserCollection& collection) {
        NavigationChange navigation(*this);
        if (collection.id <= 0) return;
        const auto selected = collection;
        CloseEntitySearch();
        const bool own = collectionsVisible_ && !collectionsOwner_;
        if (own && (!accountSession_ || accountJob_)) return;
        if (!selectedCollection_.id) {
            collectionFromOverview_ = collectionsVisible_;
            collectionOverviewScroll_ = detailScroll_;
        }
        if (!collectionsVisible_) {
            collectionsOwner_ = profileId_;
            collectionsReturnToDetail_ = detail_;
            collectionsReturnScroll_ = detailScroll_;
        }
        const auto generation = ++collectionsGeneration_;
        collectionsVisible_ = detail_ = true;
        downloadsVisible_ = false;
        collectionsLoading_ = true;
        collectionsError_.clear();
        selectedCollection_ = selected;
        collectionOwned_ = collectionOwnerChecked_ = own;
        collectionEditing_ = false;
        collectionApps_.clear();
        RebuildTiles();
        detailScroll_ = 0;
        const auto load = [id = selected.id, language = languagePreferences_.catalog](AccountSession& session, const Transfer& transfer) {
            return Store(language).CollectionApps(id, session, transfer);
        };
        const auto finish = [this, generation](std::vector<App> apps, const std::wstring& error) {
            if (generation != collectionsGeneration_) return;
            collectionsLoading_ = false;
            collectionsError_ = error;
            collectionApps_ = std::move(apps);
            RebuildTiles();
            Layout();
            PrefetchIcons();
        };
        if (own) {
            StartAccountRead<std::vector<App>>(load, finish);
        } else {
            Start<std::vector<App>>(collectionsJob_, [load](const Transfer& transfer) {
                AccountSession anonymous;
                return load(anonymous, transfer);
            }, finish);
        }
        Layout();
        UpdateCommands();
        SetFocus(detailPanel_);
    }

    bool CanEditCollection() const {
        return selectedCollection_.id > 0 && collectionOwned_ && accountSession_ &&
               !downloadsVisible_ && !notificationsVisible_;
    }

    void CheckCollectionOwner() {
        if (!selectedCollection_.id || selectedCollection_.ownerId <= 0 ||
            !accountSession_ || accountJob_ || downloadsVisible_ || notificationsVisible_) return;
        collectionOwnerChecked_ = true;
        const auto generation = collectionsGeneration_;
        StartAccountRead<bool>(
            [owner = selectedCollection_.ownerId](AccountSession& session, const Transfer& transfer) {
                return Store().IsCollectionOwner(owner, session, transfer);
            },
            [this, generation](bool owned, const std::wstring& error) {
                if (generation != collectionsGeneration_) return;
                collectionOwned_ = error.empty() && owned;
                InvalidateDetailCanvas();
            });
    }

    void ToggleCollectionEditing() {
        if (!CanEditCollection()) return;
        collectionEditing_ = !collectionEditing_;
        InvalidateDetailCanvas();
        InvalidateRect(tiles_, nullptr, FALSE);
        UpdateCommands();
    }

    void RemoveCollectionApp(int index) {
        if (!CanEditCollection() || !collectionEditing_ || accountJob_ ||
            index < 0 || static_cast<size_t>(index) >= collectionApps_.size()) return;
        const int appId = collectionApps_[index].id;
        const int collectionId = selectedCollection_.id;
        const auto generation = collectionsGeneration_;
        StartAccountRead<bool>(
            [appId, collectionId](AccountSession& session, const Transfer& transfer) {
                Store().RemoveFromCollection(collectionId, appId, session, transfer);
                InvalidateCachedCollections();
                return true;
            },
            [this, generation, appId, collectionId](bool, const std::wstring& error) {
                if (!error.empty()) {
                    Status(error);
                    return;
                }
                if (generation != collectionsGeneration_) return;
                const auto removed = std::find_if(collectionApps_.begin(), collectionApps_.end(),
                    [appId](const App& app) { return app.id == appId; });
                if (removed == collectionApps_.end()) return;
                const int row = static_cast<int>(removed - collectionApps_.begin());
                StopIcons();
                iconCursor_ = 0;
                collectionApps_.erase(removed);
                ListView_DeleteItem(tiles_, row);
                const auto decrement = [collectionId](UserCollection& collection) {
                    if (collection.id == collectionId && collection.appCount > 0) --collection.appCount;
                };
                decrement(selectedCollection_);
                for (auto& collection : userCollections_) decrement(collection);
                for (auto& collection : profile_.collections) decrement(collection);
                Layout();
                InvalidateRect(tiles_, nullptr, FALSE);
                Status(Tr(L"Приложение удалено из коллекции.", L"Application removed from the collection."));
            });
    }

    template<class Items, class Load, class Finish>
    void StartAccountRead(Load load, Finish finish) {
        struct Result {
            AccountSession session;
            Items items;
            std::wstring error;
            bool saved = true;
        };
        Start<Result>(accountJob_,
            [session = accountSession_, load](const Transfer& transfer) {
                Result result;
                result.session = session;
                const SavedAccountLock lock(transfer.stop);
                try {
                    result.items = load(result.session, transfer);
                } catch (const std::wstring& error) {
                    result.error = error;
                } catch (const std::exception&) {
                    result.error = Tr(L"Не удалось прочитать ответ LunaStore.", L"Could not read the LunaStore response.");
                }
                result.saved = PersistUpdatedSession(session, result.session);
                return result;
            },
            [this, finish](Result result, const std::wstring& error) {
                if (error.empty()) {
                    accountSession_ = std::move(result.session);
                    if (!result.saved) accountRestoreError_ = AccountSaveError();
                    if (!accountSession_) {
                        accountProfileId_ = 0;
                        accountName_.clear();
                        ownReviews_.clear();
                        ResetReviewEditor();
                    }
                }
                finish(std::move(result.items), error.empty() ? result.error : error);
                UpdateCommands();
                if (!result.saved) Status(AccountSaveError());
            });
    }

    void CloseNotifications() {
        if (!notificationsVisible_) return;
        ++notificationsGeneration_;
        notificationsVisible_ = false;
        notificationsLoading_ = false;
        notifications_.clear();
        notificationRows_.clear();
        notificationsError_.clear();
        detail_ = notificationsReturnToDetail_;
        detailScroll_ = notificationsReturnScroll_;
    }

    void ShowNotifications() {
        NavigationChange navigation(*this);
        if (accountJob_) return;
        if (!notificationsVisible_ && !accountSession_) {
            Command(Account);
            return;
        }
        CloseEntitySearch();
        if (!notificationsVisible_) {
            notificationsReturnToDetail_ = detail_;
            notificationsReturnScroll_ = detailScroll_;
        }
        if (distributionWindow_) DestroyWindow(distributionWindow_);
        ActivateDetailInput(nullptr);
        SetDetailHover(nullptr);
        notificationsVisible_ = detail_ = true;
        downloadsVisible_ = false;
        notifications_.clear();
        notificationsError_.clear();
        notificationsNextPage_ = 1;
        detailScroll_ = 0;
        ++notificationsGeneration_;
        LoadNotificationPage();
        Layout();
        UpdateCommands();
        SetFocus(detailPanel_);
    }

    void LoadNotificationPage() {
        if (notificationsLoading_ || !notificationsNextPage_ || accountJob_) return;
        const int page = notificationsNextPage_;
        const auto generation = notificationsGeneration_;
        notificationsLoading_ = true;
        notificationsError_.clear();
        StartAccountRead<Page<AccountNotification>>(
            [page, language = languagePreferences_.catalog](AccountSession& session, const Transfer& transfer) {
                return Store(language).Notifications(page, session, transfer);
            },
            [this, generation, page](Page<AccountNotification> result, const std::wstring& error) {
                if (generation != notificationsGeneration_) return;
                notificationsLoading_ = false;
                notificationsError_ = error;
                bool markRead = false;
                if (error.empty()) {
                    markRead = std::any_of(result.items.begin(), result.items.end(),
                                           [](const AccountNotification& item) { return item.wasUnread; });
                    for (auto& item : result.items) notifications_.push_back(std::move(item));
                    notificationsNextPage_ = result.hasNext ? page + 1 : 0;
                }
                Layout();
                UpdateCommands();
                if (markRead) MarkNotificationsRead(generation);
            });
        InvalidateDetailCanvas();
    }

    void MarkNotificationsRead(unsigned generation) {
        StartAccountRead<bool>(
            [](AccountSession& session, const Transfer& transfer) {
                return Store().MarkNotificationsRead(session, transfer);
            },
            [this, generation](bool, const std::wstring& error) {
                if (generation == notificationsGeneration_ && !error.empty()) Status(error);
            });
    }

    void MaybeLoadMoreNotifications() {
        if (!notificationsVisible_ || downloadsVisible_ || notificationRows_.empty() ||
            !notificationsNextPage_ || notificationsLoading_ || !notificationsError_.empty() || accountJob_) return;
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        if (detailScroll_ + client.bottom >= notificationRows_.back().bottom) LoadNotificationPage();
    }

    static std::vector<UserCollection> LoadOwnerCollections(CatalogLanguage language, int owner, bool own, bool refresh,
                                                             AccountSession& session, const Transfer& transfer) {
        auto cached = refresh ? CachedList<UserCollection>{} : ReadCachedCollections(language, owner, own);
        if (cached.found) return std::move(cached.items);
        auto items = Store(language).Collections(owner, session, transfer);
        SaveCachedCollections(language, owner, own, items, transfer.stop);
        return items;
    }

    void ShowCollections(int owner, bool refresh = false) {
        NavigationChange navigation(*this);
        if (!owner && (!accountSession_ || accountJob_)) {
            if (!accountSession_) Command(Account);
            return;
        }
        CloseEntitySearch();
        CloseNotifications();
        if (!collectionsVisible_) {
            collectionsReturnToDetail_ = detail_;
            collectionsReturnScroll_ = detailScroll_;
        }
        if (distributionWindow_) DestroyWindow(distributionWindow_);
        ActivateDetailInput(nullptr);
        SetDetailHover(nullptr);
        Stop(collectionsJob_);
        const auto generation = ++collectionsGeneration_;
        collectionsVisible_ = detail_ = true;
        downloadsVisible_ = false;
        collectionsOwner_ = owner;
        ClearSelectedCollection();
        collectionsLoading_ = true;
        collectionsError_.clear();
        ClearCollectionIcons();
        userCollections_.clear();
        detailScroll_ = 0;
        const auto finish = [this, generation](std::vector<UserCollection> items, const std::wstring& error) {
            if (generation != collectionsGeneration_) return;
            collectionsLoading_ = false;
            collectionsError_ = error;
            userCollections_ = std::move(items);
            LoadCollectionIcons();
            Layout();
            UpdateCommands();
        };
        const auto language = languagePreferences_.catalog;
        if (owner) {
            Start<std::vector<UserCollection>>(collectionsJob_,
                [owner, language, refresh](const Transfer& transfer) {
                    AccountSession anonymous;
                    return LoadOwnerCollections(language, owner, false, refresh, anonymous, transfer);
                }, finish);
        } else {
            using Result = std::pair<int, std::vector<UserCollection>>;
            StartAccountRead<Result>(
                [language, profile = accountProfileId_, refresh](AccountSession& session, const Transfer& transfer) {
                    const Store store(language);
                    const int ownerId = profile > 0 ? profile : store.CollectionOwner(session, transfer);
                    return Result{ownerId, LoadOwnerCollections(language, ownerId, true, refresh, session, transfer)};
                },
                [this, finish](Result result, const std::wstring& error) {
                    if (error.empty() && accountSession_) accountProfileId_ = result.first;
                    finish(std::move(result.second), error);
                });
        }
        Layout();
        UpdateCommands();
        SetFocus(detailPanel_);
    }

    static LRESULT CALLBACK ReviewStarsDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                                UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        case WM_LBUTTONDOWN:
            SetFocus(control);
            return 0;
        case WM_LBUTTONUP:
            self.SelectReviewRating(GET_X_LPARAM(lParam) * 5 / self.Px(80) + 1);
            return 0;
        case WM_GETDLGCODE:
            return DLGC_WANTARROWS | DefSubclassProc(control, message, wParam, lParam);
        case WM_KEYDOWN:
            switch (wParam) {
            case VK_LEFT: case VK_DOWN: self.SelectReviewRating(self.reviewRating_ - 1); return 0;
            case VK_RIGHT: case VK_UP: self.SelectReviewRating(self.reviewRating_ + 1); return 0;
            case VK_HOME: self.SelectReviewRating(1); return 0;
            case VK_END: self.SelectReviewRating(5); return 0;
            }
            if (wParam >= '1' && wParam <= '5') {
                self.SelectReviewRating(static_cast<int>(wParam - '0'));
                return 0;
            }
            break;
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    void DrawCollectionAction(HDC dc, RECT bounds, HWND control, UINT state, bool hot) {
        FillRect(dc, &bounds, GetSysColorBrush(COLOR_WINDOW));
        const bool disabled = (state & ODS_DISABLED) != 0;
        const bool add = control == detailAddCollection_;
        const bool remove = add && appLikeKnown_ && appLiked_;
        const auto color = disabled ? GetSysColor(COLOR_GRAYTEXT) :
            add ? (highContrast_ ? GetSysColor(hot ? COLOR_HOTLIGHT : COLOR_WINDOWTEXT) :
                   hot ? (remove ? RGB(174, 26, 26) : RGB(0, 118, 42)) : GetSysColor(COLOR_WINDOWTEXT)) :
            hot ? GetSysColor(COLOR_HOTLIGHT) : CatalogTitleColor();
        SetBkMode(dc, TRANSPARENT);
        if (add) {
            const int x = bounds.left + Px(5);
            const int y = bounds.top + (bounds.bottom - bounds.top - Px(16)) / 2;
            if (remove) {
                DrawRemoveMark(dc, x, y, Px(16), Px(16));
            } else {
                DrawAccountTreeIcon(dc, 2, x, y, Px(16), Px(16));
            }
            bounds.left += Px(26);
        }
        TextAt(dc, add ? bold_ : underline_, color, bounds, ControlText(control),
               DT_SINGLELINE | DT_VCENTER | (add ? DT_LEFT : DT_CENTER) | DT_END_ELLIPSIS | DT_NOPREFIX);
        if ((state & (ODS_FOCUS | ODS_NOFOCUSRECT)) == ODS_FOCUS) {
            InflateRect(&bounds, -Px(2), -Px(2));
            DrawFocusRect(dc, &bounds);
        }
    }

    PaintSnapshot* DetailButtonSnapshot(HWND control) {
        if (control == detailInstall_) return &detailInstallSnapshot_;
        if (control == detailAllAddons_) return &detailAllAddonsSnapshot_;
        if (control == detailAddCollection_) return &detailAddCollectionSnapshot_;
        if (control == detailPickCollections_) return &detailPickCollectionsSnapshot_;
        if (control == reviewStars_) return &reviewStarsSnapshot_;
        if (control == reviewSave_) return &reviewSaveSnapshot_;
        if (control == reviewDelete_) return &reviewDeleteSnapshot_;
        return nullptr;
    }

    bool PaintDetailButton(HWND control, HDC dc, const RECT& rect, UINT state) {
        auto* snapshot = DetailButtonSnapshot(control);
        if (!snapshot) return false;
        const bool hot = detailHotControl_ == control;
        const auto render = [&](HDC target, const RECT& bounds) {
            if (control == reviewStars_) {
                FillRect(target, &bounds, GetSysColorBrush(COLOR_WINDOW));
                DrawReviewStars(target, bounds.left, bounds.top + Px(2), reviewRating_);
                if ((state & (ODS_FOCUS | ODS_NOFOCUSRECT)) == ODS_FOCUS)
                    DrawFocusRect(target, &bounds);
            } else if (control == detailAddCollection_ || control == detailPickCollections_) {
                DrawCollectionAction(target, bounds, control, state, hot);
            } else {
                DrawDetailAction(target, bounds, state, hot, control);
            }
        };
        UINT key = ActionPaintState(state, hot);
        if (control == reviewStars_) key |= static_cast<UINT>(reviewRating_) << 20;
        if (!snapshot->Draw(dc, rect, key, render)) render(dc, rect);
        return true;
    }

    UINT DetailButtonState(HWND control) const {
        UINT state = IsWindowEnabled(control) ? 0 : ODS_DISABLED;
        if (GetFocus() == control) state |= ODS_FOCUS;
        if (detailPressedControl_ == control || (SendMessageW(control, BM_GETSTATE, 0, 0) & BST_PUSHED)) state |= ODS_SELECTED;
        if (SendMessageW(control, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS) state |= ODS_NOFOCUSRECT;
        return state;
    }

    static LRESULT CALLBACK DetailChildDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                                UINT_PTR id, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_SETFOCUS:
            self.RevealDetailControl(control);
            if (self.IsDetailInput(control)) self.ActivateDetailInput(control);
            self.InvalidateDetailControl(control);
            break;
        case WM_KILLFOCUS: {
            const auto result = DefSubclassProc(control, message, wParam, lParam);
            if (self.detailInput_ == control) self.ActivateDetailInput(nullptr);
            self.InvalidateDetailControl(control);
            return result;
        }
        case WM_KEYDOWN:
            if (wParam == VK_RETURN && !self.IsDetailInput(control) && IsWindowEnabled(control)) {
                self.Command(GetDlgCtrlID(control));
                return 0;
            }
            if (self.IsDetailInput(control) && self.detailInput_ != control && wParam != VK_TAB) {
                self.RevealDetailControl(control);
                self.ActivateDetailInput(control);
            }
            break;
        case WM_CHAR:
            if (self.IsDetailInput(control) && self.detailInput_ != control) {
                self.RevealDetailControl(control);
                self.ActivateDetailInput(control);
            }
            break;
        case WM_ENABLE:
            if (!wParam && self.detailInput_ == control) self.ActivateDetailInput(nullptr);
            self.InvalidateDetailControl(control);
            break;
        case WM_NCDESTROY:
            if (self.detailInput_ == control) self.detailInput_ = nullptr;
            RemoveWindowSubclass(control, DetailChildDispatch, id);
            break;
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    static LRESULT CALLBACK DetailDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                           UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_ERASEBKGND:
            return TRUE;
        case WM_PAINT:
            self.PaintDetailPage();
            return 0;
        case WM_DRAWITEM: {
            const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (self.PaintDetailButton(item.hwndItem, item.hDC, item.rcItem, item.itemState)) return TRUE;
            break;
        }
        case WM_COMMAND:
            if (reinterpret_cast<HWND>(lParam) == self.reviewText_) {
                if (HIWORD(wParam) == EN_CHANGE && !self.settingReviewText_) self.MarkReviewEdited();
                return 0;
            }
            return SendMessageW(self.window_, message, wParam, lParam);
        case WM_CTLCOLORSTATIC: {
            const auto* block = self.FindDetailBlock(reinterpret_cast<HWND>(lParam));
            if (!block) break;
            const auto dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
            SetBkColor(dc, block->background);
            SetDCBrushColor(dc, block->background);
            return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
        }
        case WM_NOTIFY: {
            const auto& header = *reinterpret_cast<const NMHDR*>(lParam);
            if (header.code == EN_REQUESTRESIZE && header.hwndFrom == self.measuringDetail_) {
                const auto& rect = reinterpret_cast<const REQRESIZE*>(lParam)->rc;
                self.requestedDetailHeight_ = rect.bottom - rect.top;
                return 0;
            }
            auto* block = self.FindDetailBlock(header.hwndFrom);
            if (block && header.code == EN_LINK) {
                const auto& link = *reinterpret_cast<const ENLINK*>(lParam);
                if (link.msg == WM_LBUTTONUP) {
                    const auto found = std::find_if(block->links.begin(), block->links.end(),
                        [&](const DescriptionLink& item) { return item.start <= link.chrg.cpMin && link.chrg.cpMin < item.end; });
                    if (found != block->links.end()) self.OpenWebUrl(found->url);
                }
                return 0;
            }
            return SendMessageW(self.window_, message, wParam, lParam);
        }
        case WM_VSCROLL: {
            if (reinterpret_cast<HWND>(lParam) != self.detailBar_) break;
            RECT client = {};
            GetClientRect(control, &client);
            int next = self.detailScroll_;
            switch (LOWORD(wParam)) {
            case SB_LINEUP: next -= self.Px(32); break;
            case SB_LINEDOWN: next += self.Px(32); break;
            case SB_PAGEUP: next -= client.bottom; break;
            case SB_PAGEDOWN: next += client.bottom; break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION: {
                SCROLLINFO info = {sizeof(info), SIF_TRACKPOS, 0, 0, 0, 0, 0};
                GetScrollInfo(self.detailBar_, SB_CTL, &info);
                next = LOWORD(wParam) == SB_THUMBPOSITION && self.detailHeight_ <= 65535
                    ? HIWORD(wParam) : info.nTrackPos;
                break;
            }
            case SB_TOP: next = 0; break;
            case SB_BOTTOM: next = self.detailHeight_; break;
            case SB_ENDSCROLL: return 0;
            default: return 0;
            }
            self.ScrollDetail(next);
            return 0;
        }
        case WM_MOUSEWHEEL:
            self.detailWheel_ += GET_WHEEL_DELTA_WPARAM(wParam);
            self.ScrollDetail(self.detailScroll_ - self.Px(54) * (self.detailWheel_ / WHEEL_DELTA));
            self.detailWheel_ %= WHEEL_DELTA;
            return 0;
        case WM_MOUSEMOVE: {
            const HWND hit = self.HitDetailControl({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            self.SetDetailHover(hit && !self.IsDetailInput(hit) && IsWindowEnabled(hit) ? hit : nullptr);
            TRACKMOUSEEVENT tracking = {sizeof(tracking), TME_LEAVE, control, 0};
            TrackMouseEvent(&tracking);
            break;
        }
        case WM_MOUSELEAVE:
            self.SetDetailHover(nullptr);
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            const POINT hit = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const auto target = self.HitDetailControl(hit);
            if (target && IsWindowEnabled(target)) {
                if (self.IsDetailInput(target)) {
                    SetFocus(target);
                    self.ActivateDetailInput(target);
                    POINT local = hit;
                    MapWindowPoints(control, target, &local, 1);
                    // The edit owns the rest of the gesture, including text selection and its scrollbar.
                    RECT text = {};
                    GetClientRect(target, &text);
                    if (PtInRect(&text, local))
                        return SendMessageW(target, message, wParam, MAKELPARAM(local.x, local.y));
                    local = hit;
                    ClientToScreen(control, &local);
                    const auto area = SendMessageW(target, WM_NCHITTEST, 0, MAKELPARAM(local.x, local.y));
                    return SendMessageW(target, message == WM_LBUTTONDBLCLK ? WM_NCLBUTTONDBLCLK : WM_NCLBUTTONDOWN,
                                        area, MAKELPARAM(local.x, local.y));
                }
                SetFocus(target);
                self.detailPressedControl_ = target;
                SetCapture(control);
                self.InvalidateDetailControl(target);
            } else {
                SetFocus(control);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (const auto pressed = self.detailPressedControl_) {
                self.detailPressedControl_ = nullptr;
                if (GetCapture() == control) ReleaseCapture();
                self.InvalidateDetailControl(pressed);
                if (self.HitDetailControl(point) != pressed || !IsWindowEnabled(pressed)) return 0;
                if (pressed == self.reviewStars_) {
                    self.SelectReviewRating((point.x - self.reviewRatingX_) * 5 / self.Px(80) + 1);
                } else {
                    self.Command(GetDlgCtrlID(pressed));
                }
                return 0;
            }
            const POINT hit = {point.x, point.y + self.detailScroll_};
            if (self.notificationsVisible_) return 0;
            if (self.collectionsVisible_ || self.entitySearch_ == SearchKind::Collections) {
                if (self.CollectionEditAt(hit)) self.ToggleCollectionEditing();
                else if (const auto* collection = self.CollectionAt(hit)) self.ShowCollection(*collection);
                return 0;
            }
            if (const auto* row = self.ProfileRowAt(hit)) {
                if (row->collection >= 0) {
                    self.ShowCollection(self.profile_.collections[row->collection]);
                } else if (row->collections) {
                    self.ShowCollections(self.profileId_);
                } else if (row->app >= 0) {
                    const App app = self.profile_.apps[row->app];
                    self.OpenDetails(app);
                } else {
                    const auto url = row->url;
                    self.OpenWebUrl(url);
                }
                return 0;
            }
            if (self.profileId_) return 0;
            if (const auto* addon = self.DetailAddonAt(hit)) {
                const App entry = *addon;
                NavigationChange navigation(self);
                self.addonsParent_ = self.app_;
                self.OpenDetails(entry);
                return 0;
            }
            std::wstring name;
            if (const int id = self.UserLinkAt(hit, &name)) {
                self.ShowUserProfile(id, name);
                return 0;
            }
            for (size_t i = 0; i < self.screenshotRects_.size(); ++i) {
                if (PtInRect(&self.screenshotRects_[i], hit)) {
                    self.PreviewScreenshot(i);
                    break;
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (const auto pressed = self.detailPressedControl_) {
                self.detailPressedControl_ = nullptr;
                self.InvalidateDetailControl(pressed);
            }
            break;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT && reinterpret_cast<HWND>(wParam) == control) {
                POINT point = {};
                GetCursorPos(&point);
                ScreenToClient(control, &point);
                if (const auto hit = self.HitDetailControl(point)) {
                    if (IsWindowEnabled(hit)) {
                        SetCursor(LoadCursorW(nullptr, self.IsDetailInput(hit) ? IDC_IBEAM : IDC_HAND));
                        return TRUE;
                    }
                }
                if (self.notificationsVisible_) break;
                point.y += self.detailScroll_;
                if (self.collectionsVisible_ || self.entitySearch_ == SearchKind::Collections) {
                    if (self.CollectionEditAt(point) || self.CollectionAt(point)) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        return TRUE;
                    }
                    break;
                }
                if (self.ProfileRowAt(point) || self.UserLinkAt(point) || self.DetailAddonAt(point)) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
                if (self.profileId_) break;
                for (const auto& rect : self.screenshotRects_) {
                    if (PtInRect(&rect, point)) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        return TRUE;
                    }
                }
            }
            break;
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    const DetailTextBlock* FindDetailBlock(HWND control) const {
        if (!control) return nullptr;
        for (auto& section : detailText_) {
            for (auto& block : section.blocks) {
                if (block.control == control) return &block;
            }
        }
        return nullptr;
    }

    void ScrollDetail(int top) {
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        const int next = (std::max)(0, (std::min)(top, detailHeight_ - static_cast<int>(client.bottom)));
        if (next == detailScroll_) return;
        ActivateDetailInput(nullptr);
        SetDetailHover(nullptr);
        detailScroll_ = next;
        SetScrollPos(detailBar_, SB_CTL, detailScroll_, TRUE);
        UpdateReviewTooltips(client);
        InvalidateRect(detailPanel_, nullptr, FALSE);
    }

    int DetailSectionHeight() const { return Px(22); }
    int DetailPadding() const { return Px(5); }
    int AlertInset() const { return Px(8); }
    int AlertTitleHeight() const { return Px(22); }

    int DetailBlockHeight(const DetailTextBlock& block) const {
        if (block.alert == DescriptionAlert::None) return block.height;
        return AlertTitleHeight() + block.height + DetailPadding();
    }

    void DrawDescriptionAlert(HDC dc, const DetailTextBlock& block, const RECT& box) const {
        if (!RectVisible(dc, &box)) return;
        const auto style = DescribeAlert(block.alert);
        const auto textColor = GetSysColor(COLOR_WINDOWTEXT);
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        SetDCBrushColor(dc, block.background);
        FillRect(dc, &box, brush);
        SetDCBrushColor(dc, highContrast_ ? textColor : style.border);
        FrameRect(dc, &box, brush);
        TextAt(dc, bold_, textColor, RECT{box.left + AlertInset(), box.top + Px(5),
               box.right - AlertInset(), box.top + AlertTitleHeight()}, style.title);
    }

    bool DrawRichDescription(HDC dc, HWND control, const RECT& rect) const {
        // Format against the destination DC even when the RichEdit window is hidden.
        const int saved = SaveDC(dc);
        if (!saved) return false;
        IntersectClipRect(dc, rect.left, rect.top, rect.right, rect.bottom);
        POINT origin = {};
        GetViewportOrgEx(dc, &origin);
        SetViewportOrgEx(dc, 0, 0, nullptr);
        const int dpiX = GetDeviceCaps(dc, LOGPIXELSX);
        const int dpiY = GetDeviceCaps(dc, LOGPIXELSY);
        const RECT area = {MulDiv(origin.x + rect.left, 1440, dpiX),
                           MulDiv(origin.y + rect.top, 1440, dpiY),
                           MulDiv(origin.x + rect.right, 1440, dpiX),
                           MulDiv(origin.y + rect.bottom, 1440, dpiY)};
        FORMATRANGE range = {dc, dc, area, area, {0, -1}};
        const auto rendered = SendMessageW(control, EM_FORMATRANGE, TRUE, reinterpret_cast<LPARAM>(&range));
        SendMessageW(control, EM_FORMATRANGE, FALSE, 0);
        RestoreDC(dc, saved);
        return rendered > 0;
    }

    void DrawDescriptionPreview(HDC dc, const RECT& rect, const std::wstring& text,
                                COLORREF color, COLORREF background, UINT flags) const {
        if (rect.left >= rect.right || rect.top >= rect.bottom || !RectVisible(dc, &rect)) return;
        auto& block = descriptionPreview_;
        if (richEdit_ && !block.control) {
            block.control = ControlWindow(RICHEDIT_CLASSW, L"", ES_MULTILINE | ES_READONLY);
            block.rich = block.control != nullptr;
        }
        if (block.rich) {
            RenderDetailText(block, text);
            SendMessageW(block.control, EM_SETBKGNDCOLOR, 0, background);
            if (color != GetSysColor(COLOR_WINDOWTEXT) || highContrast_) {
                CHARFORMAT2W format = {};
                format.cbSize = sizeof(format);
                format.dwMask = CFM_COLOR;
                format.crTextColor = color;
                SendMessageW(block.control, EM_SETCHARFORMAT, SCF_ALL, reinterpret_cast<LPARAM>(&format));
            }
            if (DrawRichDescription(dc, block.control, rect)) return;
        }
        const auto plain = SummarizeDescription(text);
        TextAt(dc, font_, color, rect, plain, flags);
    }

    void DrawDetailText(HDC dc, const DetailTextBlock& block, int width, int height) const {
        RECT formatting = {};
        SendMessageW(block.control, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&formatting));
        if (formatting.right <= formatting.left)
            formatting = {0, 0, width, height};
        formatting.bottom = height;

        if (block.rich && DrawRichDescription(dc, block.control, formatting)) return;

        const int length = GetWindowTextLengthW(block.control);
        std::wstring plain(length + 1, L'\0');
        plain.resize(GetWindowTextW(block.control, &plain[0], length + 1));
        SetBkMode(dc, TRANSPARENT);
        TextAt(dc, font_, GetSysColor(COLOR_WINDOWTEXT), formatting, plain, DT_WORDBREAK | DT_NOPREFIX);
    }

    struct DetailPlacement {
        HWND control;
        int x, y, width, height;
        bool visible;
        const DetailTextBlock* text = nullptr;
    };

    RECT ReviewFieldRect(int viewportRight, int scroll) const {
        const int left = DetailPadding();
        const int top = reviewFormY_ + Px(18) - scroll;
        return {left, top, (std::max)(left + 3, viewportRight - left), top + Px(64)};
    }

    std::vector<DetailPlacement> DetailControlPositions(const RECT& client, int scroll) const {
        const int right = client.right - GetSystemMetrics(SM_CXVSCROLL);
        const int padding = DetailPadding();
        const int width = (std::max)(1, right - 2 * padding);
        std::vector<DetailPlacement> controls = {
            {detailInstall_, Px(90), Px(88) - scroll, Px(128), Px(24), true}
        };
        controls.push_back({detailAllAddons_, padding, detailAllAddonsY_ - scroll,
                            (std::min)(Px(152), width), Px(26), ShowsDetailAddons()});
        const int collectionX = right - padding - Px(88);
        controls.push_back({detailAddCollection_, collectionX, Px(11) - scroll, Px(88), Px(24), true});
        controls.push_back({detailPickCollections_, collectionX, Px(35) - scroll, Px(88), Px(21), true});
        const bool showRating = HasReviewSection();
        const bool canReview = showRating && static_cast<bool>(accountSession_);
        controls.push_back({reviewStars_, reviewRatingX_, reviewRatingY_ - scroll, Px(80), Px(20), showRating});
        auto field = ReviewFieldRect(right, scroll);
        InflateRect(&field, -1, -1);
        controls.push_back({reviewText_, field.left, field.top, field.right - field.left,
                            field.bottom - field.top, canReview});
        const int buttonWidth = (std::min)(Px(148), width / 2);
        controls.push_back({reviewSave_, padding, reviewFormY_ + Px(90) - scroll, buttonWidth, Px(24), canReview});
        controls.push_back({reviewDelete_, right - padding - buttonWidth, reviewFormY_ + Px(90) - scroll,
                            buttonWidth, Px(24), canReview && OwnReview()});
        controls.push_back({reviewSignIn_, padding, reviewFormY_ + Px(18) - scroll, Px(100), Px(24),
                            showRating && !canReview});
        for (const auto& section : detailText_) {
            for (const auto& block : section.blocks) {
                if (!block.control) continue;
                const bool alert = block.alert != DescriptionAlert::None;
                const int inset = alert ? AlertInset() : 0;
                const int top = block.top + (alert ? AlertTitleHeight() : 0);
                controls.push_back({block.control, padding + inset, top - scroll,
                                    (std::max)(1, width - 2 * inset), block.height, block.hasText, &block});
            }
        }

        if (profileId_ || collectionsVisible_ || notificationsVisible_ || ShowingEntitySearch())
            for (auto& item : controls) item.visible = false;
        return controls;
    }

    static RECT DetailControlRect(const DetailPlacement& item) {
        return {item.x, item.y, item.x + item.width, item.y + item.height};
    }

    bool IsDetailInput(HWND control) const {
        return control == reviewText_ || FindDetailBlock(control);
    }

    HWND HitDetailControl(POINT point) const {
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        for (const auto& item : DetailControlPositions(client, detailScroll_)) {
            const auto rect = DetailControlRect(item);
            if (item.visible && PtInRect(&rect, point)) return item.control;
        }
        return nullptr;
    }

    void InvalidateDetailCanvas(const RECT* documentRect = nullptr) {
        for (auto& band : detailBands_) {
            RECT overlap = {};
            if (!documentRect || IntersectRect(&overlap, &band.rect, documentRect))
                band.used = 0;
        }
        if (!detailPanel_) return;
        if (documentRect) {
            RECT visible = *documentRect;
            OffsetRect(&visible, 0, -detailScroll_);
            InvalidateRect(detailPanel_, &visible, FALSE);
        } else {
            InvalidateRect(detailPanel_, nullptr, FALSE);
        }
    }

    void InvalidateDetailControl(HWND control) {
        if (!detailPanel_ || !control) return;
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        for (const auto& item : DetailControlPositions(client, 0)) {
            if (item.control != control || !item.visible) continue;
            const auto rect = DetailControlRect(item);
            InvalidateDetailCanvas(&rect);
            break;
        }
    }

    void SetDetailHover(HWND control) {
        if (detailHotControl_ == control) return;
        const auto previous = detailHotControl_;
        detailHotControl_ = control;
        InvalidateDetailControl(previous);
        InvalidateDetailControl(control);
    }

    void RevealDetailControl(HWND control) {
        if (!ShowingDetails() || !IsWindowVisible(detailPanel_)) return;
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        for (const auto& item : DetailControlPositions(client, detailScroll_)) {
            if (!item.visible || item.control != control) continue;
            if (item.y + item.height <= 0 || item.y >= client.bottom)
                ScrollDetail(detailScroll_ + item.y);
            break;
        }
    }

    void ActivateDetailInput(HWND control) {
        if (detailInput_ == control || !detailPanel_) return;
        const auto previous = detailInput_;
        detailInput_ = control;
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        for (const auto& item : DetailControlPositions(client, detailScroll_)) {
            if (item.control != previous && item.control != control) continue;
            if (item.control == control) {
                Arrange(item.control, item.x, item.y, item.width, item.height, item.visible);
            } else {
                SetWindowPos(item.control, nullptr, OffscreenDetailX, item.y, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOCOPYBITS);
            }
        }
        InvalidateDetailControl(previous);
        InvalidateDetailControl(control);
    }

    void UpdateReviewTooltips(const RECT& client) const {
        if (!reviewTips_) return;
        for (const auto& item : DetailControlPositions(client, detailScroll_)) {
            if (item.control != reviewSave_ && item.control != reviewDelete_) continue;
            TTTOOLINFOW tool = {};
            tool.cbSize = TTTOOLINFOW_V2_SIZE;
            tool.hwnd = detailPanel_;
            tool.uId = item.control == reviewSave_ ? ReviewSave : ReviewDelete;
            if (item.visible && IsWindowEnabled(item.control)) {
                const auto rect = DetailControlRect(item);
                IntersectRect(&tool.rect, &client, &rect);
            }
            SendMessageW(reviewTips_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&tool));
        }
    }

    void PositionDetailControls(const RECT& client) {
        for (const auto& item : DetailControlPositions(client, detailScroll_)) {
            if (item.control == detailInput_ && !item.visible) detailInput_ = nullptr;
            Arrange(item.control, item.control == detailInput_ ? item.x : OffscreenDetailX,
                    item.y, item.width, item.height, item.visible);
        }
        UpdateReviewTooltips(client);
    }

    int MeasureDetailText(const DetailTextBlock& block, int width) {
        if (block.rich) {
            measuringDetail_ = block.control;
            requestedDetailHeight_ = 0;
            const auto mask = SendMessageW(block.control, EM_GETEVENTMASK, 0, 0);
            SendMessageW(block.control, EM_SETEVENTMASK, 0, mask | ENM_REQUESTRESIZE);
            SendMessageW(block.control, EM_REQUESTRESIZE, 0, 0);
            SendMessageW(block.control, EM_SETEVENTMASK, 0, mask);
            measuringDetail_ = nullptr;
            if (requestedDetailHeight_ > 0) return requestedDetailHeight_ + Px(2);
        }
        const auto dc = GetDC(block.control);
        if (!dc) return Px(20);
        TEXTMETRICW metrics = {};
        const auto old = SelectObject(dc, font_);
        GetTextMetricsW(dc, &metrics);
        if (old && old != HGDI_ERROR) SelectObject(dc, old);
        const int lineHeight = (std::max)(Px(12), static_cast<int>(metrics.tmHeight));
        int height = lineHeight * (std::max)(1, static_cast<int>(SendMessageW(block.control, EM_GETLINECOUNT, 0, 0)));

        if (block.rich) {
            RECT formatting = {};
            SendMessageW(block.control, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&formatting));
            const int textWidth = formatting.right > formatting.left
                ? static_cast<int>(formatting.right - formatting.left) : width;
            const GETTEXTLENGTHEX lengthInfo = {GTL_PRECISE | GTL_NUMCHARS, 1200};
            const auto length = SendMessageW(block.control, EM_GETTEXTLENGTHEX,
                                             reinterpret_cast<WPARAM>(&lengthInfo), 0);
            const int dpiX = GetDeviceCaps(dc, LOGPIXELSX);
            const int dpiY = GetDeviceCaps(dc, LOGPIXELSY);
            if (length > 0 && dpiX > 0 && dpiY > 0) {
                const auto fits = [&](int pixels) {
                    const RECT area = {0, 0, MulDiv(textWidth, 1440, dpiX), MulDiv(pixels, 1440, dpiY)};
                    FORMATRANGE range = {dc, dc, area, area, {0, -1}};
                    return SendMessageW(block.control, EM_FORMATRANGE, FALSE,
                                        reinterpret_cast<LPARAM>(&range)) >= length;
                };
                int low = 1, high = (std::min)(Px(16384), height + lineHeight);
                while (high < Px(16384) && !fits(high)) high = (std::min)(Px(16384), high * 2);
                if (fits(high)) {
                    while (low < high) {
                        const int middle = low + (high - low) / 2;
                        if (fits(middle)) high = middle;
                        else low = middle + 1;
                    }
                    height = high + (std::max)(0L, formatting.top);
                }
                SendMessageW(block.control, EM_FORMATRANGE, FALSE, 0);
            }
        }
        ReleaseDC(block.control, dc);
        return (std::max)(lineHeight, height) + Px(2);
    }

    std::wstring ReviewText(const Review& review) const {
        if (review.developerReply.empty()) return review.text;
        const auto reply = Tr(L"Ответ разработчика", L"Developer reply");
        return (review.text.empty() ? L"" : review.text + L"\r\n\r\n") +
            std::wstring(reply) + L"\r\n" + review.developerReply;
    }

    bool HasReviewSection() const {
        return app_.reviewCount >= 0 || app_.reviewsUnavailable;
    }

    void DrawReviewControlSnapshot(HDC dc, HWND control, int width, int height) const {
        RECT box = {0, 0, width, height};
        if (control == reviewText_) {
            PaintBuffer snapshot;
            const auto target = snapshot.Begin(dc, box);
            FillRect(target, &box, GetSysColorBrush(COLOR_WINDOW));
            SendMessageW(control, WM_PRINT, reinterpret_cast<WPARAM>(target),
                         PRF_CLIENT | PRF_NONCLIENT | PRF_ERASEBKGND);
            snapshot.End(dc, target, box);
        } else {
            const bool enabled = IsWindowEnabled(control) != FALSE;
            DrawFrameControl(dc, &box, DFC_BUTTON, DFCS_BUTTONPUSH | (enabled ? 0 : DFCS_INACTIVE));
            TextAt(dc, font_, GetSysColor(enabled ? COLOR_BTNTEXT : COLOR_GRAYTEXT), box, ControlText(control),
                   DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
        }
    }

    int LayoutReviews(int top, int left, int width) {
        reviewRects_.clear();
        ratingTop_ = reviewsTop_ = top;
        if (!HasReviewSection()) return top;
        const int ratingY = top + DetailSectionHeight() + Px(8);
        const bool besideScore = width >= Px(206);
        reviewRatingX_ = left + (besideScore ? Px(116) : 0);
        reviewRatingY_ = ratingY + (besideScore ? Px(46) : Px(110));
        reviewFormY_ = ratingY + (besideScore ? Px(80) : Px(142));
        reviewsTop_ = reviewFormY_ + (accountSession_ ? Px(151) : Px(54));
        int next = reviewsTop_ + DetailSectionHeight() + Px(12);
        const auto dc = GetDC(detailPanel_);
        const auto oldFont = SelectObject(dc, font_);
        for (const auto& review : app_.reviews) {
            const auto body = ReviewText(review);
            RECT measure = {0, 0, (std::max)(1, width - Px(16)), 0};
            if (!body.empty())
                DrawTextW(dc, body.c_str(), -1, &measure, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
            const int height = Px(58) + (body.empty() ? 0 : measure.bottom + Px(12));
            reviewRects_.push_back({left, next, left + width, next + height});
            next += height + Px(8);
        }
        SelectObject(dc, oldFont);
        ReleaseDC(detailPanel_, dc);
        if (app_.reviews.empty() || app_.reviewsUnavailable) next += Px(24);
        return next;
    }

    void DrawReviewStars(HDC dc, int x, int y, double rating) const {
        if (ratingStars_ && !highContrast_) {
            constexpr int frameWidth = 80, frameHeight = 16, halfSteps = 10;
            const int filled = static_cast<int>(rating * 2 + 0.5);
            const int frame = halfSteps - (std::max)(0, (std::min)(halfSteps, filled));
            const auto source = CreateCompatibleDC(dc);
            if (source) {
                const auto old = SelectObject(source, ratingStars_);
                bool painted = false;
                if (old && old != HGDI_ERROR) {
                    const BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                    painted = AlphaBlend(dc, x, y, Px(frameWidth), Px(frameHeight), source,
                                         0, frame * frameHeight, frameWidth, frameHeight, blend);
                    SelectObject(source, old);
                }
                DeleteDC(source);
                if (painted) return;
            }
        }

        const POINT shape[] = {{7, 0}, {9, 5}, {14, 5}, {10, 8}, {12, 14},
                               {7, 10}, {2, 14}, {4, 8}, {0, 5}, {5, 5}};
        const auto oldBrush = SelectObject(dc, GetStockObject(DC_BRUSH));
        const auto oldPen = SelectObject(dc, GetStockObject(DC_PEN));
        const auto outline = GetSysColor(highContrast_ ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
        for (int i = 0; i < 5; ++i) {
            POINT points[ARRAYSIZE(shape)];
            const int left = x + i * Px(16);
            for (size_t j = 0; j < ARRAYSIZE(shape); ++j)
                points[j] = {left + Px(shape[j].x), y + Px(shape[j].y)};
            SetDCPenColor(dc, outline);
            SetDCBrushColor(dc, GetSysColor(COLOR_WINDOW));
            Polygon(dc, points, ARRAYSIZE(points));

            const double fill = (std::max)(0.0, (std::min)(1.0, rating - i));
            if (fill > 0) {
                const int saved = SaveDC(dc);
                if (saved) {
                    IntersectClipRect(dc, left, y, left + static_cast<int>(fill * Px(15)), y + Px(15));
                    SetDCBrushColor(dc, highContrast_ ? outline : RGB(255, 202, 48));
                    Polygon(dc, points, ARRAYSIZE(points));
                    RestoreDC(dc, saved);
                }
            }
        }
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
    }

    bool ShowsDetailAddons() const {
        return app_.parentAppId <= 0 && app_.addonCount > 0;
    }

    const App* DetailAddonAt(POINT documentPoint) const {
        for (size_t i = 0; i < detailAddonRects_.size(); ++i)
            if (PtInRect(&detailAddonRects_[i], documentPoint)) return &detailAddons_[i];
        return nullptr;
    }

    int LayoutDetailAddons(int top, int left, int width) {
        detailAddonRects_.clear();
        if (!ShowsDetailAddons()) return top;

        detailAddonsTop_ = top;
        top += DetailSectionHeight() + Px(7);
        const int gap = Px(8);
        int rowWidth = width;
        int rowHeight = Px(28);
        switch (catalogView_) {
        case CatalogView::Icons: rowWidth = Px(92); rowHeight = Px(76); break;
        case CatalogView::List: rowWidth = Px(156); rowHeight = Px(23); break;
        case CatalogView::Details: break;
        case CatalogView::DetailsLarge: rowHeight = Px(40); break;
        case CatalogView::Tiles: rowWidth = Px(188); rowHeight = Px(54); break;
        case CatalogView::Cards: rowWidth = Px(214); rowHeight = Px(64); break;
        }
        rowWidth = (std::min)(rowWidth, width);
        const int columns = (std::max)(1, (width + gap) / (rowWidth + gap));
        for (int i = 0; i < static_cast<int>(detailAddons_.size()); ++i) {
            const int x = left + i % columns * (rowWidth + gap);
            const int y = top + i / columns * (rowHeight + gap);
            detailAddonRects_.push_back({x, y, x + rowWidth, y + rowHeight});
        }
        detailAllAddonsY_ = detailAddonRects_.empty() ? top : detailAddonRects_.back().bottom + gap;
        return detailAllAddonsY_ + Px(26) + left;
    }

    void PaintDetailAddons(HDC dc, int scroll) {
        const auto textColor = GetSysColor(highContrast_ ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
        for (size_t i = 0; i < detailAddonRects_.size(); ++i) {
            RECT box = detailAddonRects_[i];
            OffsetRect(&box, 0, -scroll);
            if (!RectVisible(dc, &box)) continue;
            const auto& addon = detailAddons_[i];
            const bool icons = catalogView_ == CatalogView::Icons;
            const bool cards = catalogView_ == CatalogView::Cards;
            const bool tiles = catalogView_ == CatalogView::Tiles;
            const bool details = IsDetailsView(catalogView_);
            if (cards || details) {
                const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                SetDCBrushColor(dc, highContrast_ ? textColor : MixColor(GetSysColor(COLOR_WINDOW), catalogAccent_, 42));
                FrameRect(dc, &box, brush);
            }
            const int iconSize = (std::min)(static_cast<int>(box.right - box.left),
                Px(icons || cards ? 48 : tiles ? 32 : catalogView_ == CatalogView::DetailsLarge ? 24 : 16));
            const int x = icons ? box.left + (box.right - box.left - iconSize) / 2 : box.left + Px(5);
            const int y = icons ? box.top + Px(3) : box.top + (box.bottom - box.top - iconSize) / 2;
            if (i < detailAddonIcons_.size() && detailAddonIcons_[i])
                PaintBitmap(dc, detailAddonIcons_[i], RECT{x, y, x + iconSize, y + iconSize});
            else
                DrawIconEx(dc, x, y, LoadIconW(nullptr, IDI_APPLICATION), iconSize, iconSize, 0, nullptr, DI_NORMAL);
            const int textLeft = icons ? box.left : x + iconSize + Px(6);
            const int textRight = box.right - Px(4);
            const int textTop = icons ? y + iconSize + Px(3) : box.top;
            const auto flags = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX;
            if (tiles || cards) {
                const int titleBottom = textTop + Px(19);
                TextAt(dc, bold_, CatalogTitleColor(), RECT{textLeft, textTop, textRight, titleBottom}, addon.title, flags);
                TextAt(dc, font_, textColor, RECT{textLeft, titleBottom, textRight, box.bottom - Px(4)},
                       SummarizeDescription(addon.description), DT_WORDBREAK | DT_END_ELLIPSIS | DT_EDITCONTROL | DT_NOPREFIX);
            } else if (details) {
                const int columnWidth = (std::max)(0, textRight - textLeft) / 3;
                TextAt(dc, font_, CatalogTitleColor(), RECT{textLeft, textTop, textLeft + columnWidth, box.bottom},
                       addon.title, flags);
                TextAt(dc, font_, textColor, RECT{textLeft + columnWidth, textTop, textLeft + 2 * columnWidth, box.bottom},
                       addon.author, flags);
                TextAt(dc, font_, textColor, RECT{textLeft + 2 * columnWidth, textTop, textRight, box.bottom},
                       SummarizeDescription(addon.description), flags);
            } else {
                TextAt(dc, font_, CatalogTitleColor(), RECT{textLeft, textTop, textRight, box.bottom}, addon.title,
                       flags | (icons ? DT_CENTER : DT_LEFT));
            }
        }
    }

    void LayoutDetailPage() {
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        const int scrollbar = GetSystemMetrics(SM_CXVSCROLL);
        const int right = client.right - scrollbar;
        const int left = DetailPadding();
        const int heading = DetailSectionHeight();
        const int width = (std::max)(1, right - 2 * left);
        const bool changedWidth = descriptionWidth_ != width;
        if (notificationsVisible_) {
            detailHeight_ = LayoutNotifications(right - left);
            PositionDetailViewport(client, right, scrollbar);
            return;
        }
        if (collectionsVisible_ || entitySearch_ == SearchKind::Collections) {
            detailHeight_ = LayoutCollections(left, width);
            PositionDetailViewport(client, right, scrollbar);
            return;
        }
        if (profileId_) {
            detailHeight_ = LayoutUserProfile(left, width);
            PositionDetailViewport(client, right, scrollbar);
            return;
        }
        LayoutPublisherLink(right - left);
        for (auto& section : detailText_) {
            for (auto& block : section.blocks) {
                const bool alert = block.alert != DescriptionAlert::None;
                const auto color = alert && !highContrast_ ? DescribeAlert(block.alert).background : GetSysColor(COLOR_WINDOW);
                if (block.background != color) {
                    block.background = color;
                    if (block.rich) SendMessageW(block.control, EM_SETBKGNDCOLOR, 0, color);
                    else if (block.control) InvalidateRect(block.control, nullptr, TRUE);
                }
                if (!changedWidth || !block.control || !block.hasText) continue;
                const int textWidth = (std::max)(1, width - (alert ? 2 * AlertInset() : 0));
                SetWindowPos(block.control, nullptr, 0, 0, textWidth, (std::max)(Px(34), block.height),
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOREDRAW | SWP_NOCOPYBITS);
                block.height = MeasureDetailText(block, textWidth);
            }
        }
        descriptionWidth_ = width;

        screenshotsTop_ = Px(133);
        badgeRects_.clear();
        if (!app_.badges.empty()) {
            const auto dc = GetDC(detailPanel_);
            for (const auto& badge : app_.badges) {
                const int textWidth = (std::max)(1, right - Px(14));
                const int textHeight = dc ? MeasurePaneText(dc, bold_, textWidth, badge.text) : Px(16);
                const int height = (std::max)(Px(26), textHeight + Px(10));
                badgeRects_.push_back({0, screenshotsTop_, right, screenshotsTop_ + height});
                screenshotsTop_ += height;
            }
            if (dc) ReleaseDC(detailPanel_, dc);
            screenshotsTop_ += left;
        }
        int nextTop = screenshotsTop_;
        screenshotRects_.clear();
        if (!screenshots_.empty()) {
            const int gap = Px(8);
            const int thumbWidth = (std::min)(width, Px(154));
            const int thumbHeight = Px(103);
            const int columns = (std::max)(1, (width + gap) / (thumbWidth + gap));
            for (size_t i = 0; i < screenshots_.size(); ++i) {
                const int x = left + static_cast<int>(i % columns) * (thumbWidth + gap);
                const int y = screenshotsTop_ + heading + left + static_cast<int>(i / columns) * (thumbHeight + gap);
                screenshotRects_.push_back({x, y, x + thumbWidth, y + thumbHeight});
            }
            nextTop = screenshotRects_.back().bottom + left;
        }
        for (auto& section : detailText_) {
            if (section.blocks.empty()) continue;
            section.top = nextTop;
            nextTop += heading + left;
            for (size_t i = 0; i < section.blocks.size(); ++i) {
                auto& block = section.blocks[i];
                if (i && (block.alert != DescriptionAlert::None ||
                          section.blocks[i - 1].alert != DescriptionAlert::None)) nextTop += Px(12);
                block.top = nextTop;
                nextTop += DetailBlockHeight(block);
            }
            nextTop += left;
        }
        nextTop = LayoutDetailAddons(nextTop, left, width);
        detailHeight_ = LayoutReviews(nextTop, left, width) + left;
        PositionDetailViewport(client, right, scrollbar);
    }

    void PositionDetailViewport(RECT client, int right, int scrollbar) {
        const int oldScroll = detailScroll_;
        detailScroll_ = (std::max)(0, (std::min)(detailScroll_, detailHeight_ - static_cast<int>(client.bottom)));
        if (oldScroll != detailScroll_) ActivateDetailInput(nullptr);
        PositionDetailControls(client);
        Arrange(detailBar_, right, 0, scrollbar, client.bottom);
        SCROLLINFO info = {sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL,
                           0, detailHeight_ - 1, static_cast<UINT>(client.bottom), detailScroll_, 0};
        SCROLLINFO current = {sizeof(current), SIF_RANGE | SIF_PAGE | SIF_POS, 0, 0, 0, 0, 0};
        if (!GetScrollInfo(detailBar_, SB_CTL, &current) || current.nMax != info.nMax ||
            current.nPage != info.nPage || current.nPos != info.nPos)
            SetScrollInfo(detailBar_, SB_CTL, &info, TRUE);
        InvalidateDetailCanvas();
    }

    void DrawDetailScene(HDC dc, const RECT& dirty, int scroll) {
        DrawDetailPage(dc, dirty, scroll);
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        for (const auto& item : DetailControlPositions(client, scroll)) {
            if (!item.visible || item.y >= dirty.bottom || item.y + item.height <= dirty.top) continue;
            const int saved = SaveDC(dc);
            if (!saved) continue;
            IntersectClipRect(dc, item.x, item.y, item.x + item.width, item.y + item.height);
            OffsetViewportOrgEx(dc, item.x, item.y, nullptr);
            if (item.text) {
                DrawDetailText(dc, *item.text, item.width, item.height);
            } else if (!PaintDetailButton(item.control, dc, RECT{0, 0, item.width, item.height},
                                          DetailButtonState(item.control))) {
                DrawReviewControlSnapshot(dc, item.control, item.width, item.height);
            }
            RestoreDC(dc, saved);
        }
    }

    void PaintDetailPage() {
        PAINTSTRUCT paint = {};
        const auto screen = BeginPaint(detailPanel_, &paint);
        RECT client = {}, visible = {};
        GetClientRect(detailPanel_, &client);
        client.right -= GetSystemMetrics(SM_CXVSCROLL);
        if (IntersectRect(&visible, &client, &paint.rcPaint)) {
            // Assemble visible strips before publishing the frame in a single blit.
            const auto frame = detailFrame_.Begin(screen, visible);
            const int bandHeight = Px(256);
            const int first = (visible.top + detailScroll_) / bandHeight * bandHeight;
            const int end = visible.bottom + detailScroll_;
            for (int top = first; top < end; top += bandHeight) {
                const RECT documentBand = {0, top, client.right, top + bandHeight};
                auto* slot = &detailBands_[0];
                for (auto& candidate : detailBands_) {
                    if (candidate.used && EqualRect(&candidate.rect, &documentBand)) {
                        slot = &candidate;
                        break;
                    }
                    if (candidate.used < slot->used) slot = &candidate;
                }
                RECT source = documentBand, destination = {};
                OffsetRect(&source, 0, -detailScroll_);
                IntersectRect(&destination, &source, &visible);
                if (!slot->used || !EqualRect(&slot->rect, &documentBand)) {
                    slot->used = 0;
                    const auto dc = slot->buffer.Begin(screen, documentBand);
                    if (dc == screen) {
                        const int saved = SaveDC(frame);
                        if (saved) {
                            IntersectClipRect(frame, destination.left, destination.top, destination.right, destination.bottom);
                            DrawDetailScene(frame, destination, detailScroll_);
                            RestoreDC(frame, saved);
                        }
                        continue;
                    }
                    DrawDetailScene(dc, documentBand, 0);
                    slot->buffer.Finish();
                    slot->rect = documentBand;
                }
                slot->used = ++detailBandUse_;
                slot->buffer.Copy(frame, destination, destination.left, destination.top - source.top);
            }
            detailFrame_.End(screen, frame, visible);
        }
        EndPaint(detailPanel_, &paint);
    }

    struct ProfileRow {
        RECT bounds;
        std::wstring text, url;
        int app = -1;
        bool heading = false;
        std::wstring label;
        bool collections = false;
        int collection = -1;
    };

    static std::wstring ProfileContactUrl(const std::wstring& value, const std::wstring& host) {
        const auto prefix = host + L"/";
        for (const auto* scheme : {L"https://", L"http://", L""}) {
            const std::wstring base = scheme + prefix;
            if (value.compare(0, base.size(), base) == 0 && value.size() > base.size())
                return L"https://" + value.substr(std::wstring(scheme).size());
        }
        const auto handle = value.substr(!value.empty() && value.front() == L'@' ? 1 : 0);
        if (handle.empty() || handle.find_first_not_of(
            L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") != std::wstring::npos ||
            handle == L"." || handle == L"..") return {};
        return L"https://" + prefix + handle;
    }

    int LayoutUserProfile(int left, int width) {
        profileRows_.clear();
        const int right = left + width;
        profileDescriptionBottom_ = Px(44);
        if (const auto dc = GetDC(detailPanel_)) {
            const auto font = SelectObject(dc, font_);
            if (!profile_.description.empty()) {
                RECT description = {0, 0, (std::max)(1, right - Px(90)), 0};
                DrawTextW(dc, profile_.description.c_str(), -1, &description, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
                profileDescriptionBottom_ += description.bottom + Px(3);
            }
            SelectObject(dc, font);
            ReleaseDC(detailPanel_, dc);
        }
        int top = (std::max)(Px(82), profileDescriptionBottom_ + (profile_.appCount >= 0 ? Px(19) : 0));
        const auto add = [&](std::wstring text, bool heading = false) {
            const int height = Px(heading ? 25 : 21);
            profileRows_.push_back({{left, top, right, top + height}, std::move(text), {}, -1, heading, {}});
            top += height;
        };
        if (profileJob_ || !profileError_.empty()) {
            add(profileJob_ ? Tr(L"Загрузка профиля…", L"Loading profile…") : profileError_);
            return top + Px(12);
        }

        add(Tr(L"Контактная информация", L"Contact information"), true);
        const auto contact = [&](const std::wstring& label, const std::wstring& value, const std::wstring& url) {
            if (value.empty()) return;
            profileRows_.push_back({{left, top, right, top + Px(22)}, value, url, -1, false, label});
            top += Px(22);
        };
        contact(Tr(L"Сайт", L"Website"), profile_.website, IsWebUrl(profile_.website) ? profile_.website : L"");
        contact(L"Telegram", profile_.telegram, ProfileContactUrl(profile_.telegram, L"t.me"));
        contact(L"Discord", profile_.discord, {});
        contact(L"OpenVK", profile_.openvk, ProfileContactUrl(profile_.openvk, L"openvk.org"));
        if (profile_.website.empty() && profile_.telegram.empty() && profile_.discord.empty() && profile_.openvk.empty())
            add(Tr(L"Контакты не указаны.", L"No contacts provided."));

        top += Px(6);
        add(Tr(L"Опубликованные приложения", L"Published applications"), true);
        if (profile_.apps.empty()) {
            add(profile_.appCount < 0 ? Tr(L"Список приложений недоступен.", L"Application list unavailable.") :
                                        Tr(L"Пока нет приложений.", L"No applications yet."));
        } else {
            const int columns = (std::max)(1, width / Px(96));
            const int tileWidth = (std::min)(width, Px(96));
            const int tileHeight = Px(88);
            for (int i = 0; i < static_cast<int>(profile_.apps.size()); ++i) {
                const int x = left + i % columns * tileWidth;
                const int y = top + i / columns * tileHeight;
                profileRows_.push_back({{x, y, x + tileWidth, y + tileHeight},
                                        profile_.apps[i].title, {}, i, false, {}});
            }
            top += ((static_cast<int>(profile_.apps.size()) + columns - 1) / columns) * tileHeight;
        }
        top += Px(6);
        add(Tr(L"Коллекции пользователя", L"User collections"), true);
        top = LayoutCollectionGrid(left, top, width, profile_.collections.size(),
            [this](size_t i, RECT bounds) {
                profileRows_.push_back({bounds, {}, {}, -1, false, {}, false, static_cast<int>(i)});
            });
        if (profile_.collectionsAvailable && profile_.collections.empty())
            add(Tr(L"Нет публичных коллекций.", L"No public collections."));
        if (!profile_.collectionsAvailable || profile_.moreCollections) {
            add(Tr(L"Все коллекции", L"All collections"));
            profileRows_.back().collections = true;
        }
        return top + Px(12);
    }

    template<class Place>
    int LayoutCollectionGrid(int left, int top, int width, size_t count, Place place) const {
        const int gap = Px(10);
        const int tileWidth = (std::min)(Px(330), width);
        const int tileHeight = Px(98);
        const size_t columns = (std::max)(1, (width + gap) / (tileWidth + gap));
        for (size_t i = 0; i < count; ++i) {
            const int x = left + static_cast<int>(i % columns) * (tileWidth + gap);
            const int y = top + static_cast<int>(i / columns) * tileHeight;
            place(i, RECT{x, y, x + tileWidth, y + tileHeight});
        }
        return top + static_cast<int>((count + columns - 1) / columns) * tileHeight;
    }

    int LayoutCollections(int left, int width) {
        collectionRects_.clear();
        if (selectedCollection_.id) {
            collectionAppsTop_ = CollectionHeaderHeight(width);
            return collectionAppsTop_ + (collectionApps_.empty() ? Px(36) : 0);
        }
        const int top = entitySearch_ == SearchKind::Apps && collectionsOwner_ && !profile_.name.empty() ? Px(26) : Px(9);
        return LayoutCollectionGrid(left, top, width, userCollections_.size(),
            [this](size_t, RECT bounds) { collectionRects_.push_back(bounds); }) + Px(36);
    }

    const UserCollection* CollectionAt(POINT point) const {
        if (!ShowingCollectionOverview() && !(ShowingEntitySearch() && entitySearch_ == SearchKind::Collections)) return nullptr;
        for (size_t i = 0; i < collectionRects_.size(); ++i)
            if (userCollections_[i].id > 0 && PtInRect(&collectionRects_[i], point)) return &userCollections_[i];
        return nullptr;
    }

    int CollectionHeaderHeight(int width) const {
        int descriptionHeight = 0;
        if (!selectedCollection_.description.empty()) {
            if (const auto dc = GetDC(detailPanel_)) {
                const auto oldFont = SelectObject(dc, font_);
                RECT bounds = {0, 0, (std::max)(1, width), 0};
                DrawTextW(dc, selectedCollection_.description.c_str(), -1, &bounds,
                          DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
                descriptionHeight = bounds.bottom + Px(6);
                SelectObject(dc, oldFont);
                ReleaseDC(detailPanel_, dc);
            }
        }
        return Px(109) + descriptionHeight;
    }

    void DrawCollectionTile(HDC dc, RECT bounds, const UserCollection& collection,
                            const std::vector<HBITMAP>& icons, size_t firstIcon) {
        const int saved = SaveDC(dc);
        if (!saved) return;
        IntersectClipRect(dc, bounds.left, bounds.top, bounds.right, bounds.bottom);
        const RECT mosaic = {bounds.left, bounds.top + Px(2), bounds.left + Px(76), bounds.top + Px(78)};
        FrameRect(dc, &mosaic, GetSysColorBrush(COLOR_ACTIVECAPTION));
        for (size_t i = 0; i < 4; ++i) {
            const size_t slot = firstIcon + i;
            if (slot >= icons.size() || !icons[slot]) continue;
            const int x = mosaic.left + Px(4) + static_cast<int>(i % 2) * Px(36);
            const int y = mosaic.top + Px(4) + static_cast<int>(i / 2) * Px(36);
            PaintBitmap(dc, icons[slot], RECT{x, y, x + Px(32), y + Px(32)});
        }
        const int x = bounds.left + Px(86);
        const int meta = bounds.bottom - Px(52);
        const auto text = GetSysColor(COLOR_WINDOWTEXT);
        const auto muted = GetSysColor(highContrast_ ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
        const auto title = collection.isPublic ? collection.title : collection.title + Tr(L" (закрытая)", L" (private)");
        TextAt(dc, bold_, text, RECT{x, bounds.top, bounds.right, bounds.top + Px(20)}, title);
        TextAt(dc, font_, muted, RECT{x, bounds.top + Px(21), bounds.right, meta},
               collection.description, DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
        TextAt(dc, font_, muted, RECT{x, meta, bounds.right, meta + Px(13)},
               Tr(L"Создана: ", L"Date created: ") + CatalogDate(collection.created));
        TextAt(dc, font_, muted, RECT{x, meta + Px(13), bounds.right, meta + Px(26)},
               Tr(L"Обновлена: ", L"Date updated: ") + CatalogDate(collection.updated));
        const auto count = Tr(L"Приложений: ", L"Apps: ") + std::to_wstring(collection.appCount);
        const auto oldFont = SelectObject(dc, bold_);
        SIZE size = {};
        GetTextExtentPoint32W(dc, count.c_str(), static_cast<int>(count.size()), &size);
        SelectObject(dc, oldFont);
        const int link = x + size.cx + Px(8);
        TextAt(dc, bold_, text, RECT{x, meta + Px(28), (std::min)(static_cast<int>(bounds.right), link), meta + Px(45)}, count);
        if (collection.id > 0)
            TextAt(dc, underline_, CatalogTitleColor(), RECT{link, meta + Px(28), bounds.right, meta + Px(45)},
                   Tr(L"Открыть", L"View"));
        RestoreDC(dc, saved);
    }

    RECT CollectionEditRect(int right, int scroll) const {
        return {right - Px(102), Px(14) - scroll, right, Px(37) - scroll};
    }

    bool CollectionEditAt(POINT point) const {
        if (!CanEditCollection()) return false;
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        const auto bounds = CollectionEditRect(client.right - GetSystemMetrics(SM_CXVSCROLL) - DetailPadding(), 0);
        return PtInRect(&bounds, point) != FALSE;
    }

    void DrawCollections(HDC dc, const RECT& dirty, int right, int scroll) {
        const int left = DetailPadding();
        const auto text = GetSysColor(COLOR_WINDOWTEXT);
        const int y = -scroll;
        if (selectedCollection_.id) {
            const int bottom = collectionAppsTop_ + y;
            const int dates = bottom - Px(64);
            const auto muted = GetSysColor(highContrast_ ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
            const auto edit = CollectionEditRect(right, scroll);
            const bool canEdit = CanEditCollection();
            TextAt(dc, titleFont_, text, RECT{left, y + Px(10), canEdit ? edit.left : right, y + Px(41)}, selectedCollection_.title);
            if (canEdit)
                TextAt(dc, underline_, CatalogTitleColor(), edit,
                       collectionEditing_ ? Tr(L"Готово", L"Done") : Tr(L"Редактировать", L"Edit"),
                       DT_SINGLELINE | DT_RIGHT | DT_VCENTER | DT_NOPREFIX);
            TextAt(dc, font_, text, RECT{left, y + Px(44), right, dates},
                   selectedCollection_.description, DT_WORDBREAK | DT_NOPREFIX);
            TextAt(dc, font_, muted, RECT{left, dates, right, dates + Px(17)},
                   Tr(L"Создана: ", L"Date created: ") + CatalogDate(selectedCollection_.created));
            TextAt(dc, font_, muted, RECT{left, dates + Px(17), right, dates + Px(34)},
                   Tr(L"Обновлена: ", L"Date updated: ") + CatalogDate(selectedCollection_.updated));
            TextAt(dc, bold_, CatalogTitleColor(), RECT{left, bottom - Px(25), right, bottom - Px(5)},
                   Tr(L"Список приложений", L"Application list"));
            DrawCatalogRule(dc, RECT{0, bottom - Px(3), (std::min)(right, Px(300)), bottom - Px(2)});
            if (collectionApps_.empty()) {
                const auto message = collectionsLoading_ ? Tr(L"Загрузка приложений…", L"Loading applications…") :
                    !collectionsError_.empty() ? collectionsError_ : Tr(L"В коллекции пока нет приложений.", L"No applications in this collection.");
                TextAt(dc, font_, text, RECT{left, bottom, right, bottom + Px(32)}, message);
            }
            return;
        }
        const bool showOwner = entitySearch_ == SearchKind::Apps && collectionsOwner_ && !profile_.name.empty();
        if (showOwner)
            TextAt(dc, font_, text, RECT{left, y + Px(5), right, y + Px(22)}, profile_.name);
        if (userCollections_.empty()) {
            const auto message = collectionsLoading_ ? Tr(L"Загрузка коллекций…", L"Loading collections…") :
                !collectionsError_.empty() ? collectionsError_ : entitySearch_ == SearchKind::Collections ?
                    Tr(L"Коллекции не найдены.", L"No collections found.") : !collectionsOwner_ ?
                    Tr(L"У вас пока нет коллекций.", L"You have no collections yet.") :
                    Tr(L"У пользователя нет публичных коллекций.", L"This user has no public collections.");
            const int top = y + Px(showOwner ? 26 : 9);
            TextAt(dc, font_, text, RECT{left, top, right, top + Px(28)}, message,
                   DT_WORDBREAK | DT_NOPREFIX);
            return;
        }
        for (size_t i = 0; i < collectionRects_.size(); ++i) {
            auto bounds = collectionRects_[i];
            OffsetRect(&bounds, 0, -scroll);
            RECT visible = {};
            if (IntersectRect(&visible, &bounds, &dirty))
                DrawCollectionTile(dc, bounds, userCollections_[i], collectionIcons_, i * 4);
        }
    }

    RECT ProfileContactValueRect(RECT bounds) const {
        bounds.left += (std::min)(Px(96), static_cast<int>(bounds.right - bounds.left) / 2);
        return bounds;
    }

    void DrawUserProfile(HDC dc, const RECT& dirty, int right, int scroll) {
        const auto text = GetSysColor(COLOR_WINDOWTEXT);
        if (profileAvatar_) PaintBitmap(dc, profileAvatar_, RECT{Px(14), Px(14) - scroll, Px(78), Px(78) - scroll});
        const int x = Px(90);
        const auto title = profile_.name.empty() ? Tr(L"Профиль пользователя", L"User profile") : profile_.name;
        TextAt(dc, titleFont_, text, RECT{x, Px(10) - scroll, right, Px(42) - scroll}, title);
        TextAt(dc, font_, text, RECT{x, Px(44) - scroll, right, profileDescriptionBottom_ - scroll},
               profile_.description, DT_WORDBREAK | DT_NOPREFIX);
        if (profile_.appCount >= 0)
            TextAt(dc, font_, text, RECT{x, profileDescriptionBottom_ - scroll, right,
                                        profileDescriptionBottom_ + Px(19) - scroll},
                   Tr(L"Опубликовано приложений: ", L"Published applications: ") + std::to_wstring(profile_.appCount));
        for (const auto& row : profileRows_) {
            RECT bounds = row.bounds, visible = {};
            OffsetRect(&bounds, 0, -scroll);
            if (!IntersectRect(&visible, &bounds, &dirty)) continue;
            if (row.collection >= 0) {
                DrawCollectionTile(dc, bounds, profile_.collections[row.collection], profileIcons_,
                                   profile_.apps.size() + static_cast<size_t>(row.collection) * 4);
            } else if (row.app >= 0) {
                const int size = (std::min)(TileIconSize(), static_cast<int>(bounds.right - bounds.left));
                const int iconX = bounds.left + (bounds.right - bounds.left - size) / 2;
                const int iconY = bounds.top + Px(4);
                const auto bitmap = static_cast<size_t>(row.app) < profileIcons_.size() ? profileIcons_[row.app] : nullptr;
                if (bitmap) PaintBitmap(dc, bitmap, RECT{iconX, iconY, iconX + size, iconY + size});
                else DrawIconEx(dc, iconX, iconY, LoadIconW(nullptr, IDI_APPLICATION), size, size, 0, nullptr, DI_NORMAL);
                TextAt(dc, font_, CatalogTitleColor(),
                       RECT{bounds.left + Px(3), iconY + TileIconSize() + Px(3), bounds.right - Px(3), bounds.bottom},
                       row.text, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
            } else if (!row.label.empty()) {
                auto value = ProfileContactValueRect(bounds);
                TextAt(dc, bold_, text, RECT{bounds.left + Px(5), bounds.top, value.left - Px(3), bounds.bottom},
                       row.label);
                value.left += Px(5);
                value.right -= Px(4);
                const bool link = !row.url.empty();
                TextAt(dc, link ? underline_ : font_, link ? CatalogTitleColor() : text, value, row.text);
            } else if (row.collections) {
                TextAt(dc, underline_, CatalogTitleColor(), bounds, row.text);
            } else {
                TextAt(dc, row.heading ? bold_ : font_, row.heading ? CatalogTitleColor() : text, bounds, row.text);
                if (row.heading)
                    DrawCatalogRule(dc, RECT{0, bounds.bottom - Px(3), (std::min)(right, Px(300)), bounds.bottom - Px(2)});
            }
        }
    }

    const ProfileRow* ProfileRowAt(POINT point) const {
        if (!profileId_) return nullptr;
        for (const auto& row : profileRows_)
            if ((row.app >= 0 || row.collections ||
                 (row.collection >= 0 && profile_.collections[row.collection].id > 0)) &&
                PtInRect(&row.bounds, point)) return &row;
            else if (!row.url.empty()) {
                const auto value = ProfileContactValueRect(row.bounds);
                if (PtInRect(&value, point)) return &row;
            }
        return nullptr;
    }

    std::wstring DetailAuthorText() const {
        return app_.author.empty() || app_.author == app_.publisher ? L"" :
            Tr(L"Автор: ", L"Author: ") + app_.author;
    }

    std::wstring DetailPublisherText() const {
        return app_.publisher.empty() ? L"" : Tr(L"Опубликовал: ", L"Published by: ") + app_.publisher;
    }

    void LayoutPublisherLink(int right) {
        const int left = Px(90);
        const int gap = Px(10);
        publisherLinkBounds_ = {left, Px(60), left, Px(77)};
        const auto publisher = DetailPublisherText();
        if (publisher.empty() || right <= left) return;
        const auto dc = GetDC(detailPanel_);
        if (!dc) return;
        const auto oldFont = SelectObject(dc, underline_);
        SIZE publisherSize = {}, authorSize = {};
        GetTextExtentPoint32W(dc, publisher.c_str(), static_cast<int>(publisher.size()), &publisherSize);
        const auto author = DetailAuthorText();
        if (!author.empty()) {
            SelectObject(dc, font_);
            GetTextExtentPoint32W(dc, author.c_str(), static_cast<int>(author.size()), &authorSize);
            const int available = right - left;
            const int publisherSpace = (std::min)(static_cast<int>(publisherSize.cx), available / 2);
            publisherLinkBounds_.left += (std::min)(static_cast<int>(authorSize.cx) + gap,
                                                    available - publisherSpace);
        }
        publisherLinkBounds_.right = (std::min)(right, static_cast<int>(publisherLinkBounds_.left + publisherSize.cx));
        SelectObject(dc, oldFont);
        ReleaseDC(detailPanel_, dc);
    }

    int UserLinkAt(POINT point, std::wstring* name = nullptr) const {
        if (profileId_) return 0;
        if (app_.publisherId > 0 && PtInRect(&publisherLinkBounds_, point)) {
            if (name) *name = app_.publisher;
            return app_.publisherId;
        }
        for (size_t i = 0; i < reviewRects_.size(); ++i) {
            auto box = reviewRects_[i];
            box.bottom = box.top + Px(20);
            if (app_.reviews[i].authorId > 0 && PtInRect(&box, point)) {
                if (name) *name = app_.reviews[i].author;
                return app_.reviews[i].authorId;
            }
        }
        return 0;
    }

    void DrawDetailHeader(HDC dc, int edge, int scroll) {
        const int left = Px(14);
        const int right = edge - DetailPadding();
        const auto textColor = GetSysColor(COLOR_WINDOWTEXT);
        const auto secondary = GetSysColor(highContrast_ ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
        if (appIcon_) PaintBitmap(dc, appIcon_, RECT{left, Px(14) - scroll, left + Px(64), Px(78) - scroll});
        else DrawIconEx(dc, left + Px(8), Px(19) - scroll, LoadIconW(nullptr, IDI_APPLICATION),
                        Px(48), Px(48), 0, nullptr, DI_NORMAL);
        const int titleX = Px(90);
        const int titleRight = (std::max)(titleX, right - Px(96));
        const int y = -scroll;
        TextAt(dc, titleFont_, textColor, RECT{titleX, y + Px(11), titleRight, y + Px(41)}, app_.title);
        const RECT slogan = {titleX, y + Px(42), titleRight, y + Px(59)};
        if (app_.slogan.empty())
            TextAt(dc, font_, textColor, slogan, app_.version);
        else
            DrawDescriptionPreview(dc, slogan, app_.slogan, textColor, GetSysColor(COLOR_WINDOW),
                                   DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        const auto author = DetailAuthorText();
        const auto publisher = DetailPublisherText();
        auto publisherRect = publisherLinkBounds_;
        OffsetRect(&publisherRect, 0, -scroll);
        if (!author.empty())
            TextAt(dc, font_, secondary, RECT{titleX, y + Px(60), publisher.empty() ? right : publisherRect.left - Px(10),
                                              y + Px(77)}, author);
        TextAt(dc, underline_, secondary, publisherRect, publisher);
        const auto price = app_.demo ? Tr(L"Демо", L"Demo") : app_.price > 0 ? Tr(L"Платное", L"Paid") : app_.price == 0 ? Tr(L"Бесплатно", L"Free") : L"";
        TextAt(dc, bold_, highContrast_ ? textColor : RGB(43, 107, 65),
               RECT{Px(222), y + Px(88), right, y + Px(112)}, price,
               DT_SINGLELINE | DT_RIGHT | DT_VCENTER | DT_NOPREFIX);
        DrawCatalogRule(dc, RECT{0, Px(123) - scroll, (std::min)(edge, Px(300)), Px(123) - scroll + 1});

    }

    struct NotificationRow {
        int top, titleHeight, contentHeight, bottom;
    };

    int LayoutNotifications(int right) {
        notificationRows_.clear();
        int top = Px(52);
        if (notifications_.empty()) return top + Px(48);
        const auto dc = GetDC(detailPanel_);
        const int width = (std::max)(1, right - Px(53));
        for (const auto& item : notifications_) {
            const int titleHeight = dc ? MeasurePaneText(dc, notificationFont_, width, item.title) : Px(22);
            const int contentHeight = dc ? MeasurePaneText(dc, font_, width, item.content) : Px(16);
            const int bottom = top + (std::max)(Px(56), titleHeight + contentHeight + Px(29));
            notificationRows_.push_back({top, titleHeight, contentHeight, bottom});
            top = bottom;
        }
        if (dc) ReleaseDC(detailPanel_, dc);
        return top + Px(notificationsNextPage_ ? 42 : 8);
    }

    void DrawNotifications(HDC dc, const RECT& dirty, int right, int scroll) {
        DrawPageHeading(dc, RECT{0, -scroll, right + DetailPadding(), Px(44) - scroll},
                        Tr(L"Уведомления", L"Notifications"));
        const auto text = GetSysColor(COLOR_WINDOWTEXT);
        const int left = Px(53);
        if (notifications_.empty()) {
            const auto message = notificationsLoading_ ? Tr(L"Загрузка уведомлений…", L"Loading notifications…") :
                !notificationsError_.empty() ? notificationsError_ : Tr(L"Уведомлений пока нет.", L"No notifications yet.");
            TextAt(dc, font_, text, RECT{DetailPadding(), Px(52) - scroll, right, Px(94) - scroll}, message,
                   PaneTextFlags);
            return;
        }
        for (size_t i = 0; i < notificationRows_.size(); ++i) {
            const auto& row = notificationRows_[i];
            const int top = row.top - scroll;
            if (top >= dirty.bottom) break;
            if (row.bottom - scroll <= dirty.top) continue;
            const auto& item = notifications_[i];
            if (item.wasUnread && !highContrast_) {
                const RECT highlight = {0, top, right + DetailPadding(), row.bottom - scroll};
                SetDCBrushColor(dc, MixColor(GetSysColor(COLOR_WINDOW), catalogAccent_, 12));
                FillRect(dc, &highlight, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
            }
            const auto icon = item.type == L"error" ? IDI_ERROR : item.type == L"warning" ? IDI_WARNING : IDI_INFORMATION;
            DrawIconEx(dc, Px(12), top + Px(2), LoadIconW(nullptr, icon), Px(30), Px(30), 0, nullptr, DI_NORMAL);
            const int titleBottom = top + row.titleHeight;
            const int contentTop = titleBottom + Px(3);
            const int contentBottom = contentTop + row.contentHeight;
            TextAt(dc, notificationFont_, text, RECT{left, top, right, titleBottom}, item.title,
                   PaneTextFlags);
            TextAt(dc, font_, text, RECT{left, contentTop, right, contentBottom}, item.content,
                   PaneTextFlags);
            const auto secondary = GetSysColor(highContrast_ ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
            TextAt(dc, font_, secondary, RECT{left, contentBottom + Px(3), right, contentBottom + Px(19)},
                   CatalogDate(item.created) + (item.wasUnread ? Tr(L"   •   Новое", L"   •   New") : L""));
        }
        if (notificationsLoading_ || !notificationsError_.empty()) {
            const int top = notificationRows_.back().bottom - scroll;
            const auto message = notificationsLoading_ ? Tr(L"Загрузка следующих уведомлений…", L"Loading more notifications…") :
                notificationsError_ + Tr(L" Нажмите F5, чтобы повторить.", L" Press F5 to retry.");
            TextAt(dc, font_, text, RECT{left, top, right, top + Px(38)}, message, PaneTextFlags);
        }
    }

    void DrawDetailPage(HDC dc, const RECT& dirty, int scroll) {
        FillRect(dc, &dirty, GetSysColorBrush(COLOR_WINDOW));
        SetBkMode(dc, TRANSPARENT);
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        const int edge = client.right - GetSystemMetrics(SM_CXVSCROLL);
        if (notificationsVisible_) {
            DrawNotifications(dc, dirty, edge - DetailPadding(), scroll);
            return;
        }
        if (collectionsVisible_ || entitySearch_ == SearchKind::Collections) {
            DrawCollections(dc, dirty, edge - DetailPadding(), scroll);
            return;
        }
        if (profileId_) {
            DrawUserProfile(dc, dirty, edge - DetailPadding(), scroll);
            return;
        }
        const int padding = DetailPadding();
        const int heading = DetailSectionHeight();
        const int right = edge - padding;
        const auto textColor = GetSysColor(COLOR_WINDOWTEXT);
        const auto secondary = GetSysColor(highContrast_ ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
        const auto line = [&](int y) {
            const RECT rule = {0, y - scroll, (std::min)(edge, Px(300)), y - scroll + 1};
            DrawCatalogRule(dc, rule);
        };
        const auto section = [&](int top, const wchar_t* name) {
            TextAt(dc, bold_, CatalogTitleColor(),
                   RECT{padding, top - scroll, right, top + heading - 1 - scroll}, name);
            line(top + heading - 1);
        };
        const RECT header = {0, -scroll, edge, Px(124) - scroll};
        RECT visible = {};
        if (IntersectRect(&visible, &dirty, &header)) DrawDetailHeader(dc, edge, scroll);

        for (size_t i = 0; i < badgeRects_.size(); ++i) {
            auto box = badgeRects_[i];
            OffsetRect(&box, 0, -scroll);
            if (!RectVisible(dc, &box)) continue;
            const auto& badge = app_.badges[i];
            const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
            SetDCBrushColor(dc, highContrast_ ? GetSysColor(COLOR_WINDOW) : badge.background);
            FillRect(dc, &box, brush);
            SetDCBrushColor(dc, highContrast_ ? textColor : badge.border);
            FrameRect(dc, &box, brush);
            InflateRect(&box, -Px(7), -Px(5));
            TextAt(dc, bold_, highContrast_ ? textColor : badge.foreground, box, badge.text, PaneTextFlags);
        }

        if (!screenshotRects_.empty()) {
            section(screenshotsTop_, Tr(L"Скриншоты", L"Screenshots"));
            for (size_t i = 0; i < screenshotRects_.size(); ++i) {
                RECT box = screenshotRects_[i];
                OffsetRect(&box, 0, -scroll);
                if (!RectVisible(dc, &box)) continue;
                SetDCBrushColor(dc, highContrast_ ? textColor : MixColor(GetSysColor(COLOR_WINDOW), catalogAccent_, 42));
                FrameRect(dc, &box, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                InflateRect(&box, -Px(2), -Px(2));
                if (screenshots_[i]) PaintBitmap(dc, screenshots_[i], box);
                else TextAt(dc, font_, secondary, box, Tr(L"Скриншот ", L"Screenshot ") + std::to_wstring(i + 1),
                            DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
            }
        }
        for (const auto& textSection : detailText_) {
            if (textSection.blocks.empty()) continue;
            section(textSection.top, textSection.title);
            for (const auto& block : textSection.blocks) {
                if (block.alert == DescriptionAlert::None) continue;
                const int top = block.top - scroll;
                DrawDescriptionAlert(dc, block, {padding, top, right, top + DetailBlockHeight(block)});
            }
        }

        if (ShowsDetailAddons()) {
            const auto title = Tr(L"Аддоны (", L"Add-ons (") + std::to_wstring(app_.addonCount) + L")";
            section(detailAddonsTop_, title.c_str());
            PaintDetailAddons(dc, scroll);
        }

        if (!HasReviewSection()) return;
        section(ratingTop_, Tr(L"Рейтинг", L"Rating"));
        const int ratingY = ratingTop_ + heading - scroll + Px(8);
        if (app_.reviewCount >= 0) {
            const int tenths = static_cast<int>(app_.rating * 10 + 0.5);
            const auto score = std::to_wstring(tenths / 10) + Tr(L",", L".") + std::to_wstring(tenths % 10);
            TextAt(dc, ratingFont_ ? ratingFont_ : titleFont_, textColor,
                   RECT{padding + Px(10), ratingY, right, ratingY + Px(51)}, score);
            DrawReviewStars(dc, padding + Px(10), ratingY + Px(53), app_.rating);
            const auto count = Tr(L"Всего оценок: ", L"Ratings: ") + std::to_wstring(app_.reviewCount);
            const bool besideScore = reviewRatingX_ != padding;
            const int countY = ratingY + (besideScore ? Px(5) : Px(73));
            TextAt(dc, font_, textColor, RECT{reviewRatingX_, countY, right, countY + Px(16)}, count);
        } else {
            TextAt(dc, font_, secondary, RECT{padding, ratingY, right, ratingY + Px(30)},
                   app_.reviewsUnavailable ? Tr(L"Рейтинг недоступен.", L"Rating unavailable.") :
                                             Tr(L"Оценок пока нет.", L"No ratings yet."));
        }

        const int ratingLabel = reviewRatingY_ - scroll - Px(16);
        TextAt(dc, font_, textColor, RECT{reviewRatingX_, ratingLabel, right, ratingLabel + Px(16)},
               Tr(L"Ваша оценка", L"Your rating"));
        const int form = reviewFormY_ - scroll;
        if (accountSession_) {
            TextAt(dc, font_, textColor, RECT{padding, form, right, form + Px(16)},
                   Tr(L"Ваш отзыв (до 2000 символов)", L"Your review (up to 2000 characters)"));
            const auto field = ReviewFieldRect(edge, scroll);
            SetDCBrushColor(dc, highContrast_ ? textColor :
                            MixColor(GetSysColor(COLOR_WINDOW), catalogAccent_, 56));
            FrameRect(dc, &field, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
            const auto* own = OwnReview();
            const auto message = !reviewMessage_.empty() ? reviewMessage_ :
                !app_.allowReviews ? Tr(L"Приём отзывов закрыт.", L"This application is closed to new reviews.") :
                own && own->pending ? Tr(L"Ваш отзыв на модерации.", L"Your review is awaiting moderation.") : L"";
            TextAt(dc, font_, secondary, RECT{padding, form + Px(118), right, form + Px(147)},
                   message, DT_WORDBREAK | DT_NOPREFIX);
        } else {
            TextAt(dc, font_, secondary, RECT{padding, form, right, form + Px(17)},
                   reviewMessage_.empty() ? Tr(L"Войдите, чтобы оставить отзыв.", L"Sign in to leave a review.") :
                                            reviewMessage_);
        }

        section(reviewsTop_, Tr(L"Отзывы пользователей", L"User ratings"));
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        int statusTop = reviewsTop_ + heading - scroll + Px(12);
        for (size_t i = 0; i < reviewRects_.size(); ++i) {
            RECT box = reviewRects_[i];
            OffsetRect(&box, 0, -scroll);
            statusTop = box.bottom + Px(8);
            if (!RectVisible(dc, &box)) continue;
            const auto& review = app_.reviews[i];
            const auto border = highContrast_ ? textColor : catalogAccent_;
            SetDCBrushColor(dc, highContrast_ ? GetSysColor(COLOR_WINDOW) :
                            MixColor(GetSysColor(COLOR_WINDOW), catalogAccent_, 14));
            FillRect(dc, &box, brush);
            SetDCBrushColor(dc, border);
            FrameRect(dc, &box, brush);

            const int x = box.left + Px(8), end = box.right - Px(8), y = box.top;
            TextAt(dc, review.authorId > 0 ? boldUnderline_ : bold_, highContrast_ ? textColor : CatalogTitleColor(),
                   RECT{x, y + Px(5), end, y + Px(20)},
                   review.author.empty() ? Tr(L"Пользователь", L"User") : review.author);
            auto date = review.date;
            if (date.size() >= 16 && date[10] == L'T')
                date = date.substr(0, 10) + L" " + date.substr(11, 5);
            TextAt(dc, font_, secondary, RECT{x, y + Px(20), end, y + Px(35)}, date);
            const RECT rule = {x, y + Px(36), end, y + Px(37)};
            FillRect(dc, &rule, brush);
            const auto body = ReviewText(review);
            const int starsY = box.bottom - Px(20);
            if (!body.empty()) {
                TextAt(dc, font_, textColor, RECT{x, y + Px(42), end, starsY - Px(5)}, body,
                       DT_WORDBREAK | DT_NOPREFIX);
                const RECT separator = {x, starsY - Px(4), end, starsY - Px(3)};
                FillRect(dc, &separator, brush);
            }
            DrawReviewStars(dc, x, starsY, review.rating);
        }
        if (app_.reviews.empty() || app_.reviewsUnavailable) {
            TextAt(dc, font_, secondary, RECT{padding, statusTop, right, statusTop + Px(20)},
                   app_.reviewsUnavailable ? Tr(L"Не удалось загрузить отзывы.", L"Could not load reviews.") :
                                             Tr(L"Отзывов пока нет.", L"No reviews yet."));
        }
    }

    static DWORD CALLBACK ReadRtf(DWORD_PTR cookie, LPBYTE buffer, LONG capacity, LONG* read) {
        auto& cursor = *reinterpret_cast<std::pair<const std::string&, size_t>*>(cookie);
        const size_t count = (std::min)(static_cast<size_t>(capacity), cursor.first.size() - cursor.second);
        memcpy(buffer, cursor.first.data() + cursor.second, count);
        cursor.second += count;
        *read = static_cast<LONG>(count);
        return 0;
    }

    void SetDetailText(DetailTextSection& section, const std::wstring& text, HWND parent = nullptr) {
        const bool interactive = !parent;
        if (!parent) parent = detailPanel_;
        const auto content = SplitDescription(text);
        for (size_t i = content.size(); i < section.blocks.size(); ++i) {
            if (section.blocks[i].control) DestroyWindow(section.blocks[i].control);
        }
        section.blocks.resize(content.size());
        for (size_t i = 0; i < content.size(); ++i) {
            auto& block = section.blocks[i];
            block.alert = content[i].alert;
            block.hasText = content[i].text.find_first_not_of(L" \t\r\n") != std::wstring::npos;
            if (!block.hasText) {
                block.height = 0;
                if (block.control) ShowWindow(block.control, SW_HIDE);
                continue;
            }
            if (!block.control) {
                if (richEdit_) {
                    block.control = ControlWindow(RICHEDIT_CLASSW, L"", WS_CLIPSIBLINGS | WS_TABSTOP | ES_MULTILINE |
                                                  ES_READONLY | ES_NOHIDESEL, 0, 0, parent);
                    block.rich = block.control != nullptr;
                }
                if (block.rich) {
                    SendMessageW(block.control, EM_SETEVENTMASK, 0, ENM_LINK);
                } else {
                    block.control = ControlWindow(L"EDIT", L"", WS_CLIPSIBLINGS | WS_TABSTOP | WS_VSCROLL | ES_MULTILINE |
                                                  ES_READONLY | ES_AUTOVSCROLL, 0, 0, parent);
                }
                block.background = CLR_INVALID;
            }
            if (block.control) {
                if (interactive)
                    SetWindowSubclass(block.control, DetailChildDispatch, 1, reinterpret_cast<DWORD_PTR>(this));
                RenderDetailText(block, content[i].text);
            }
        }
    }

    void RenderDetailText(DetailTextBlock& block, const std::wstring& text) const {
        block.links.clear();
        if (block.rich) {
            auto formatted = FormatDescription(text);
            if (!formatted.rtf.empty()) {
                std::pair<const std::string&, size_t> cursor(formatted.rtf, 0);
                EDITSTREAM stream = {reinterpret_cast<DWORD_PTR>(&cursor), 0, ReadRtf};
                SendMessageW(block.control, EM_STREAMIN, SF_RTF, reinterpret_cast<LPARAM>(&stream));
                if (!stream.dwError) {
                    block.links = std::move(formatted.links);
                    CHARFORMAT2W format = {};
                    format.cbSize = sizeof(format);
                    format.dwMask = CFM_LINK;
                    format.dwEffects = CFE_LINK;
                    for (const auto& link : block.links) {
                        if (link.start == link.end || !IsWebUrl(link.url)) continue;
                        const CHARRANGE range = {link.start, link.end};
                        SendMessageW(block.control, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&range));
                        SendMessageW(block.control, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&format));
                    }
                    const CHARRANGE start = {0, 0};
                    SendMessageW(block.control, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&start));
                    return;
                }
            }
        }
        const auto end = text.find_last_not_of(L" \t\r\n");
        ChangeText(block.control, end == std::wstring::npos ? L"" : EditLines(text.substr(0, end + 1)));
    }

    void Describe() {
        descriptionWidth_ = -1;
        ChangeText(paneAddons_, AddonsActionLabel());
        InvalidateRect(pane_, nullptr, FALSE);
        SetDetailText(detailText_[0], app_.description.empty() ? Tr(L"Описание отсутствует.", L"No description available.") : app_.description);
        SetDetailText(detailText_[1], app_.requirements);
        SetDetailText(detailText_[2], app_.platforms);
        SyncReviewEditor();
    }

    std::wstring PageLunaStoreLink() const {
        if (!PageActionRows()) return {};
        const auto website = ActiveServer().Website();
        if (website.empty()) return {};
        if (ShowingProfile()) return website + L"profile.php?id=" + std::to_wstring(profileId_);
        return app_.id > 0 ? ApplicationLink(app_.id) : std::wstring{};
    }

    void OpenWebUrl(const std::wstring& url) const {
        if (!IsWebUrl(url)) return;
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(window_, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
            MessageBoxW(window_, Tr(L"Не удалось открыть адрес в браузере.", L"Could not open the address in the browser."), L"LunaCatalog", MB_OK | MB_ICONINFORMATION);
    }

    struct DistributionRow {
        size_t build;
        int top = 0, notesTop = 0, bottom = 0, versionHeight = 0;
        DetailTextSection notes;
    };

    bool CanUseDistributionPicker() const {
        return distributionWindow_ && (!distributionForDetail_ || (ShowingApplication() && overlay_.empty()));
    }

    const App& DistributionApp() const {
        return distributionForDetail_ ? app_ : distributionApp_;
    }

    const std::vector<Distribution>& PickerBuilds() const {
        return distributionForDetail_ ? builds_ : distributionBuilds_;
    }

    const Distribution* SelectedDistribution() const {
        if (!versions_ || distributionSelection_ < 0 ||
            static_cast<size_t>(distributionSelection_) >= distributionRows_.size()) return nullptr;
        const auto build = distributionRows_[distributionSelection_].build;
        return build < PickerBuilds().size() ? &PickerBuilds()[build] : nullptr;
    }

    static std::wstring DistributionVersion(const Distribution& build) {
        return build.platforms.empty() ? build.version : build.version + L" — " + build.platforms;
    }

    static std::wstring DistributionLanguage(const Distribution& build) {
        if (build.language == L"all") return Tr(L"Все языки", L"All languages");
        auto label = build.language;
        if (!label.empty()) CharUpperBuffW(&label[0], static_cast<DWORD>(label.size()));
        return label;
    }

    static std::wstring CatalogDate(const std::wstring& date) {
        if (date.size() < 10 || date[4] != L'-' || date[7] != L'-') return date.empty() ? L"—" : date;
        auto formatted = date.substr(8, 2) + L"." + date.substr(5, 2) + L"." + date.substr(0, 4);
        if (date.size() >= 16) formatted += L" " + date.substr(11, 5);
        return formatted;
    }

    static std::wstring DistributionNotes(const Distribution& build) {
        if (build.notes.find_first_not_of(L" \t\r\n") != std::wstring::npos) return build.notes;
        return build.notesKnown ? Tr(L"Нет примечаний", L"No release notes") : Tr(L"Примечания недоступны", L"Release notes are unavailable");
    }

    void ScrollDistributions(int position) {
        SCROLLINFO info = {sizeof(info), SIF_POS, 0, 0, 0, 0, 0};
        info.nPos = position;
        SetScrollInfo(versions_, SB_VERT, &info, TRUE);
        InvalidateRect(versions_, nullptr, FALSE);
    }

    void MeasureDistributionRows() {
        RECT client = {};
        GetClientRect(versions_, &client);
        int height = distributionRows_.empty() ? 0 : distributionRows_.back().bottom;
        if (distributionMeasuredWidth_ != client.right) {
            const auto dc = GetDC(versions_);
            if (!dc) return;
            const auto oldFont = SelectObject(dc, font_);
            const auto measure = [&](const std::wstring& text, int width) {
                RECT rect = {0, 0, (std::max)(1, width - Px(16)), 0};
                DrawTextW(dc, text.c_str(), -1, &rect, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
                return static_cast<int>(rect.bottom);
            };
            height = 0;
            for (auto& row : distributionRows_) {
                const auto& build = PickerBuilds()[row.build];
                row.top = height;
                row.versionHeight = measure(DistributionVersion(build), client.right * 2 / 3);
                height += (std::max)(Px(55), row.versionHeight + Px(34));
                row.notesTop = height;
                if (row.notes.blocks.empty() && build.notes.find_first_not_of(L" \t\r\n") != std::wstring::npos)
                    SetDetailText(row.notes, build.notes, versions_);
                int notesHeight = 0;
                for (auto& block : row.notes.blocks) {
                    const bool alert = block.alert != DescriptionAlert::None;
                    block.top = notesHeight;
                    if (block.control && block.hasText) {
                        const int width = (std::max)(1, static_cast<int>(client.right) - 2 * Px(8) -
                                                         (alert ? 2 * AlertInset() : 0));
                        SetWindowPos(block.control, nullptr, 0, 0, width, Px(34),
                                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOREDRAW);
                        block.height = MeasureDetailText(block, width);
                    }
                    notesHeight += DetailBlockHeight(block);
                }
                if (row.notes.blocks.empty()) notesHeight = measure(DistributionNotes(build), client.right);
                height += (std::max)(Px(24), notesHeight + Px(10));
                row.bottom = height;
            }
            SelectObject(dc, oldFont);
            ReleaseDC(versions_, dc);
            distributionMeasuredWidth_ = client.right;
        }
        SCROLLINFO info = {sizeof(info), SIF_RANGE | SIF_PAGE | SIF_DISABLENOSCROLL, 0, 0, 0, 0, 0};
        info.nMax = (std::max)(0, height - 1);
        info.nPage = (std::max)(1L, client.bottom - Px(28));
        SetScrollInfo(versions_, SB_VERT, &info, TRUE);
        InvalidateRect(versions_, nullptr, FALSE);
    }

    void SelectDistribution(int row, bool reveal) {
        if (row < 0 || static_cast<size_t>(row) >= distributionRows_.size()) return;
        distributionSelection_ = row;
        if (reveal) {
            RECT client = {};
            GetClientRect(versions_, &client);
            const int page = client.bottom - Px(28);
            const int scroll = GetScrollPos(versions_, SB_VERT);
            const auto& selected = distributionRows_[row];
            if (selected.top < scroll) ScrollDistributions(selected.top);
            else if (selected.notesTop > scroll + page)
                ScrollDistributions((std::min)(selected.top, selected.notesTop - page));
        }
        InvalidateRect(versions_, nullptr, FALSE);
        UpdateCommands();
    }

    COLORREF DistributionGridColor() const {
        if (highContrast_) return GetSysColor(COLOR_WINDOWTEXT);
        if (classicPane_) return GetSysColor(COLOR_3DSHADOW);
        return MixColor(RGB(255, 255, 255), catalogAccent_, 48);
    }

    void PaintDistributionTable(HWND control) {
        PAINTSTRUCT paint = {};
        const auto screen = BeginPaint(control, &paint);
        const auto dc = distributionBuffer_.Begin(screen, paint.rcPaint);
        RECT client = {};
        GetClientRect(control, &client);
        SetBkMode(dc, TRANSPARENT);
        const int header = Px(28);
        const int columns[] = {0, client.right * 2 / 3, client.right};
        const auto textColor = GetSysColor(COLOR_WINDOWTEXT);
        const bool themed = !classicPane_ && !highContrast_;
        const auto surface = highContrast_ ? GetSysColor(COLOR_WINDOW) : RGB(255, 255, 255);
        const auto grid = DistributionGridColor();
        const auto linkColor = themed ? MixColor(textColor,
            shellPane_.link == CLR_INVALID ? catalogAccent_ : shellPane_.link, 55) : GetSysColor(COLOR_HOTLIGHT);
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        const auto fill = [&](RECT rect, COLORREF color) {
            SetDCBrushColor(dc, color);
            FillRect(dc, &rect, brush);
        };
        fill(paint.rcPaint, surface);
        const auto rule = [&](RECT rect) { fill(rect, grid); };
        const auto cell = [&](RECT rect, const std::wstring& text, HFONT font, COLORREF color, bool wrap) {
            InflateRect(&rect, -Px(8), -Px(2));
            if (wrap) {
                RECT measure = rect;
                const auto old = SelectObject(dc, font);
                DrawTextW(dc, text.c_str(), -1, &measure, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
                SelectObject(dc, old);
                rect.top += (std::max)(0L, (rect.bottom - measure.bottom) / 2);
            }
            TextAt(dc, font, color, rect, text, DT_NOPREFIX | DT_CENTER |
                (wrap ? DT_WORDBREAK : DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS));
        };
        const int scroll = GetScrollPos(control, SB_VERT);
        const int saved = SaveDC(dc);
        IntersectClipRect(dc, 0, header, client.right, client.bottom);
        for (size_t i = 0; i < distributionRows_.size(); ++i) {
            auto& row = distributionRows_[i];
            const int top = header + row.top - scroll, middle = header + row.notesTop - scroll;
            const int bottom = header + row.bottom - scroll;
            if (bottom <= header) continue;
            if (top >= client.bottom) break;
            const bool selected = static_cast<int>(i) == distributionSelection_;
            const auto& build = PickerBuilds()[row.build];
            const bool solidSelection = selected && !themed;
            if (selected) {
                fill({0, top, client.right, middle}, themed ? MixColor(surface, catalogAccent_, 15)
                                                             : GetSysColor(COLOR_HIGHLIGHT));
            }
            const auto rowText = solidSelection ? GetSysColor(COLOR_HIGHLIGHTTEXT) : textColor;
            const int versionTop = top + (middle - top - row.versionHeight - Px(22)) / 2;
            const int metadataTop = versionTop + row.versionHeight + Px(4);
            TextAt(dc, font_, rowText,
                   RECT{Px(8), versionTop, columns[1] - Px(8), versionTop + row.versionHeight},
                   DistributionVersion(build), DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);

            const auto number = L"#" + std::to_wstring(build.id);
            const auto language = DistributionLanguage(build);
            const auto textWidth = [&](HFONT font, const std::wstring& text) {
                SIZE size = {};
                const auto old = SelectObject(dc, font);
                GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
                SelectObject(dc, old);
                return static_cast<int>(size.cx);
            };
            const int numberWidth = textWidth(font_, number);
            const int gap = Px(6);
            const int badgeWidth = (std::min)(textWidth(bold_, language) + Px(10),
                                             columns[1] - numberWidth - gap - Px(12));
            const bool showLanguage = !language.empty() && badgeWidth >= Px(20);
            const int groupWidth = numberWidth + (showLanguage ? badgeWidth + gap : 0);
            const int groupLeft = (std::max)(Px(4), (columns[1] - groupWidth) / 2);
            int numberLeft = groupLeft;
            if (showLanguage) {
                const RECT badge = {groupLeft, metadataTop, groupLeft + badgeWidth, metadataTop + Px(18)};
                if (themed) fill(badge, MixColor(surface, catalogAccent_, 20));
                SetDCBrushColor(dc, solidSelection ? rowText : grid);
                FrameRect(dc, &badge, brush);
                TextAt(dc, bold_, themed ? linkColor : rowText, badge, language,
                       DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
                numberLeft = badge.right + gap;
            }
            TextAt(dc, font_, rowText, RECT{numberLeft, metadataTop, columns[1] - Px(3), metadataTop + Px(18)}, number,
                   DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
            cell({columns[1], top, columns[2], middle}, CatalogDate(build.published), font_, rowText, false);
            if (row.notes.blocks.empty()) {
                cell({0, middle, client.right, bottom}, DistributionNotes(build), font_, textColor, true);
            }
            for (auto& block : row.notes.blocks) {
                const int y = middle + Px(5) + block.top;
                const RECT box = {Px(8), y, client.right - Px(8), y + DetailBlockHeight(block)};
                if (!RectVisible(dc, &box)) continue;
                const bool alert = block.alert != DescriptionAlert::None;
                const auto background = alert && !highContrast_ ? DescribeAlert(block.alert).background : surface;
                if (block.background != background) {
                    block.background = background;
                    if (block.rich) SendMessageW(block.control, EM_SETBKGNDCOLOR, 0, background);
                }
                if (alert) DrawDescriptionAlert(dc, block, box);
                if (!block.control || !block.hasText) continue;
                const int inset = alert ? AlertInset() : 0;
                const int textTop = y + (alert ? AlertTitleHeight() : 0);
                const int textDc = SaveDC(dc);
                if (!textDc) continue;
                IntersectClipRect(dc, box.left + inset, textTop, box.right - inset, textTop + block.height);
                OffsetViewportOrgEx(dc, box.left + inset, textTop, nullptr);
                DrawDetailText(dc, block, box.right - box.left - 2 * inset, block.height);
                RestoreDC(dc, textDc);
            }
            rule({columns[1], top, columns[1] + 1, middle});
            rule({0, middle - 1, client.right, middle});
            rule({0, bottom - 1, client.right, bottom});
            if (selected && GetFocus() == control) {
                RECT focus = {3, top + 3, client.right - 3, middle - 3};
                DrawFocusRect(dc, &focus);
            }
        }
        RestoreDC(dc, saved);
        if (distributionRows_.empty() && !distributionMessage_.empty()) {
            const RECT message = {Px(8), header + Px(10), client.right - Px(8), client.bottom};
            TextAt(dc, font_, textColor, message, distributionMessage_, DT_WORDBREAK | DT_NOPREFIX);
        }
        const RECT heading = {0, 0, client.right, header};
        fill(heading, themed ? MixColor(surface, catalogAccent_, 24) : GetSysColor(COLOR_BTNFACE));
        rule({columns[1], 0, columns[1] + 1, header});
        rule({0, header - 1, client.right, header});
        std::wstring titles[] = {Tr(L"Версия", L"Version"), Tr(L"Дата публикации", L"Release date")};
        for (int i = 0; i < 2; ++i)
            cell({columns[i], 0, columns[i + 1], header}, titles[i], boldUnderline_,
                 themed ? linkColor : GetSysColor(COLOR_BTNTEXT), false);
        distributionBuffer_.End(screen, dc, paint.rcPaint);
        EndPaint(control, &paint);
    }

    void SortDistributions(const Distribution* selected) {
        std::stable_sort(distributionRows_.begin(), distributionRows_.end(), [&](const DistributionRow& a,
                                                                                 const DistributionRow& b) {
            const auto& left = PickerBuilds()[a.build];
            const auto& right = PickerBuilds()[b.build];
            if (distributionSortColumn_ == 0) {
                const int cmp = StrCmpLogicalW(left.version.c_str(), right.version.c_str());
                return distributionAscending_ ? cmp < 0 : cmp > 0;
            }
            return distributionAscending_ ? left.published < right.published : left.published > right.published;
        });
        distributionMeasuredWidth_ = -1;
        MeasureDistributionRows();
        ScrollDistributions(0);
        const auto row = std::find_if(distributionRows_.begin(), distributionRows_.end(),
            [&](const DistributionRow& item) { return &PickerBuilds()[item.build] == selected; });
        if (row != distributionRows_.end())
            SelectDistribution(static_cast<int>(row - distributionRows_.begin()), true);
    }

    static LRESULT CALLBACK DistributionTableDispatch(HWND control, UINT message, WPARAM wParam,
                                                      LPARAM lParam, UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_ERASEBKGND: return TRUE;
        case WM_PAINT: self.PaintDistributionTable(control); return 0;
        case WM_SIZE: self.MeasureDistributionRows(); return 0;
        case WM_SETFOCUS:
        case WM_KILLFOCUS: InvalidateRect(control, nullptr, FALSE); break;
        case WM_GETDLGCODE: return DLGC_WANTARROWS;
        case WM_KEYDOWN: {
            const int row = self.distributionSelection_;
            switch (wParam) {
            case VK_UP: self.SelectDistribution(row - 1, true); return 0;
            case VK_DOWN: self.SelectDistribution(row + 1, true); return 0;
            case VK_HOME: self.SelectDistribution(0, true); return 0;
            case VK_END: self.SelectDistribution(static_cast<int>(self.distributionRows_.size()) - 1, true); return 0;
            case VK_PRIOR:
            case VK_NEXT: {
                RECT client = {};
                GetClientRect(control, &client);
                const int page = client.bottom - self.Px(28);
                const int scroll = GetScrollPos(control, SB_VERT);
                self.ScrollDistributions(scroll + (wParam == VK_PRIOR ? -page : page));
                return 0;
            }
            }
            break;
        }
        case WM_MOUSEWHEEL:
            self.distributionWheel_ += GET_WHEEL_DELTA_WPARAM(wParam);
            self.ScrollDistributions(GetScrollPos(control, SB_VERT) -
                self.Px(54) * (self.distributionWheel_ / WHEEL_DELTA));
            self.distributionWheel_ %= WHEEL_DELTA;
            return 0;
        case WM_VSCROLL: {
            SCROLLINFO info = {sizeof(info), SIF_ALL, 0, 0, 0, 0, 0};
            GetScrollInfo(control, SB_VERT, &info);
            int position = info.nPos;
            switch (LOWORD(wParam)) {
            case SB_LINEUP: position -= self.Px(20); break;
            case SB_LINEDOWN: position += self.Px(20); break;
            case SB_PAGEUP: position -= static_cast<int>(info.nPage); break;
            case SB_PAGEDOWN: position += static_cast<int>(info.nPage); break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION: position = info.nTrackPos; break;
            case SB_TOP: position = 0; break;
            case SB_BOTTOM: position = info.nMax; break;
            }
            self.ScrollDistributions(position);
            return 0;
        }
        case WM_LBUTTONUP: {
            SetFocus(control);
            RECT client = {};
            GetClientRect(control, &client);
            const int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam) - self.Px(28);
            if (y < 0) {
                const int column = x < client.right * 2 / 3 ? 0 : 1;
                self.distributionAscending_ = column != self.distributionSortColumn_ || !self.distributionAscending_;
                self.distributionSortColumn_ = column;
                self.SortDistributions(self.SelectedDistribution());
                return 0;
            }
            const int position = y + GetScrollPos(control, SB_VERT);
            const auto& rows = self.distributionRows_;
            const auto row = std::find_if(rows.begin(), rows.end(), [&](const DistributionRow& item) {
                return position >= item.top && position < item.bottom;
            });
            if (row == rows.end()) return 0;
            self.SelectDistribution(static_cast<int>(row - rows.begin()), false);
            return 0;
        }
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    void PaintDistributionWindow(HWND control) {
        PAINTSTRUCT paint = {};
        const auto screen = BeginPaint(control, &paint);
        const auto dc = distributionWindowBuffer_.Begin(screen, paint.rcPaint);
        RECT client = {};
        GetClientRect(control, &client);
        FillRect(dc, &paint.rcPaint, highContrast_ ? GetSysColorBrush(COLOR_WINDOW)
                                                   : static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));

        const RECT header = {Px(8), Px(8), client.right - Px(8), Px(86)};
        RECT visible = {};
        if (IntersectRect(&visible, &paint.rcPaint, &header)) {
            const RECT logo = {Px(15), Px(15), Px(79), Px(79)};
            const auto icon = distributionForDetail_ ? appIcon_ : distributionIcon_;
            const auto& app = DistributionApp();
            if (icon) PaintBitmap(dc, icon, logo);
            else DrawIconEx(dc, logo.left + Px(8), logo.top + Px(8), LoadIconW(nullptr, IDI_APPLICATION),
                            Px(48), Px(48), 0, nullptr, DI_NORMAL);
            SetBkMode(dc, TRANSPARENT);
            const int right = header.right - Px(10);
            const int left = logo.right + Px(12);
            const auto color = GetSysColor(COLOR_WINDOWTEXT);
            const int titleTop = app.slogan.empty() ? Px(28) : Px(16);
            TextAt(dc, titleFont_, color, RECT{left, titleTop, right, titleTop + Px(34)}, app.title);
            if (!app.slogan.empty())
                DrawDescriptionPreview(dc, RECT{left, Px(50), right, Px(79)}, app.slogan, color,
                       highContrast_ ? GetSysColor(COLOR_WINDOW) : RGB(255, 255, 255), DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        RECT table = {};
        if (versions_ && GetWindowRect(versions_, &table)) {
            MapWindowPoints(nullptr, control, reinterpret_cast<POINT*>(&table), 2);
            InflateRect(&table, 1, 1);
            SetDCBrushColor(dc, DistributionGridColor());
            FrameRect(dc, &table, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        }
        distributionWindowBuffer_.End(screen, dc, paint.rcPaint);
        EndPaint(control, &paint);
    }

    static LRESULT CALLBACK DistributionDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                                  UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_SIZE:
            if (self.versions_ && self.save_ && self.queueDistribution_) self.LayoutDistributionWindow();
            RedrawWindow(control, nullptr, nullptr,
                         RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE | RDW_NOCHILDREN);
            return 0;
        case WM_ERASEBKGND: return TRUE;
        case WM_PAINT: self.PaintDistributionWindow(control); return 0;
        case WM_GETMINMAXINFO: {
            auto& size = *reinterpret_cast<MINMAXINFO*>(lParam);
            size.ptMinTrackSize = {self.Px(440), self.Px(280)};
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == Save || LOWORD(wParam) == QueueDistribution) {
                self.Download(LOWORD(wParam) == Save);
                return 0;
            }
            break;
        case WM_NOTIFY:
            self.Notify(*reinterpret_cast<const NMHDR*>(lParam));
            return 0;
        case WM_NCDESTROY:
            self.distributionWindow_ = self.versions_ = self.save_ = self.queueDistribution_ = nullptr;
            self.distributionRows_.clear();
            self.distributionSelection_ = -1;
            self.Stop(self.distributionListJob_);
            self.Stop(self.distributionIconJob_);
            if (self.distributionIcon_) DeleteObject(self.distributionIcon_);
            self.distributionIcon_ = nullptr;
            self.distributionApp_ = {};
            self.distributionBuilds_.clear();
            self.distributionMessage_.clear();
            self.distributionForDetail_ = false;
            break;
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    void LayoutDistributionWindow() {
        RECT client = {};
        GetClientRect(distributionWindow_, &client);
        const int margin = Px(8);
        const int buttonWidth = Px(110);
        const int buttonHeight = Px(25);
        const int width = client.right - 2 * margin;
        const int buttonTop = client.bottom - margin - buttonHeight;
        const int tableTop = Px(94);
        const int tableHeight = (std::max)(0, buttonTop - tableTop - margin);
        const int buttonLeft = client.right - margin - buttonWidth;
        constexpr UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
        const int queueWidth = Px(146);
        const int queueLeft = buttonLeft - margin - queueWidth;
        auto layout = BeginDeferWindowPos(3);
        if (layout) layout = DeferWindowPos(layout, versions_, nullptr, margin, tableTop, width, tableHeight, flags);
        if (layout) layout = DeferWindowPos(layout, save_, nullptr, buttonLeft, buttonTop, buttonWidth, buttonHeight, flags);
        if (layout) layout = DeferWindowPos(layout, queueDistribution_, nullptr, queueLeft, buttonTop,
                                            queueWidth, buttonHeight, flags);
        if (layout && EndDeferWindowPos(layout)) return;
        Arrange(queueDistribution_, queueLeft, buttonTop, queueWidth, buttonHeight);
        Arrange(versions_, margin, tableTop, width, tableHeight);
        Arrange(save_, buttonLeft, buttonTop, buttonWidth, buttonHeight);
    }

    void FillDistributions() {
        if (!versions_) return;
        for (const auto& row : distributionRows_) {
            for (const auto& block : row.notes.blocks) {
                if (block.control) DestroyWindow(block.control);
            }
        }
        distributionRows_.clear();
        distributionSelection_ = -1;
        const auto& builds = PickerBuilds();
        distributionRows_.reserve(builds.size());
        for (size_t i = 0; i < builds.size(); ++i)
            distributionRows_.push_back({i, 0, 0, 0, 0, {}});
        const auto available = std::find_if(builds.begin(), builds.end(),
            [](const Distribution& build) { return !build.url.empty(); });
        SortDistributions(available == builds.end() ? nullptr : &*available);
        UpdateCommands();
    }

    bool ShowDistributionWindow() {
        if (!distributionWindow_) {
            RECT work = {};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
            const int width = (std::min)(Px(680), static_cast<int>(work.right - work.left));
            const int height = (std::min)(Px(450), static_cast<int>(work.bottom - work.top));
            const auto title = Tr(L"Дистрибуции — ", L"Distributions — ") + DistributionApp().title;
            distributionWindow_ = CreateWindowExW(WS_EX_APPWINDOW, L"LunaCatalogHome", title.c_str(),
                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, work.left + (work.right - work.left - width) / 2,
                work.top + (work.bottom - work.top - height) / 2, width, height, window_, nullptr, instance_, nullptr);
            if (!distributionWindow_ || !SetWindowSubclass(distributionWindow_, DistributionDispatch, 1,
                                                            reinterpret_cast<DWORD_PTR>(this))) {
                if (distributionWindow_) DestroyWindow(distributionWindow_);
                distributionWindow_ = nullptr;
                Status(Tr(L"Не удалось открыть окно дистрибуций.", L"Could not open the distributions window."));
                return false;
            }
            SendMessageW(distributionWindow_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(windowIcon_));
            SendMessageW(distributionWindow_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallWindowIcon_));
            versions_ = ControlWindow(L"LunaCatalogHome", Tr(L"Дистрибуции", L"Distributions"), WS_VISIBLE | WS_TABSTOP |
                                      WS_VSCROLL, Builds, 0, distributionWindow_);
            save_ = ControlWindow(L"BUTTON", Tr(L"Скачать…", L"Download…"), WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                  Save, 0, distributionWindow_);
            queueDistribution_ = ControlWindow(L"BUTTON", Tr(L"Добавить в очередь", L"Add to queue"), WS_VISIBLE | WS_TABSTOP |
                                               BS_PUSHBUTTON, QueueDistribution, 0, distributionWindow_);
            if (!versions_ || !save_ || !queueDistribution_ ||
                !SetWindowSubclass(versions_, DistributionTableDispatch, 1,
                                                            reinterpret_cast<DWORD_PTR>(this))) {
                DestroyWindow(distributionWindow_);
                Status(Tr(L"Не удалось открыть окно дистрибуций.", L"Could not open the distributions window."));
                return false;
            }
            distributionSortColumn_ = distributionWheel_ = 0;
            distributionAscending_ = true;
            LayoutDistributionWindow();
            FillDistributions();
        }
        ShowWindow(distributionWindow_, IsIconic(distributionWindow_) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(distributionWindow_);
        SetFocus(versions_);
        return true;
    }

    void ChooseDistribution() {
        if (!ShowingApplication() || !IsWindowEnabled(detailInstall_)) return;
        if (distributionWindow_ && !distributionForDetail_) DestroyWindow(distributionWindow_);
        distributionForDetail_ = true;
        if (!ShowDistributionWindow() || distributionListJob_ || detailNotesLoaded_ ||
            std::none_of(builds_.begin(), builds_.end(), [](const Distribution& build) { return !build.notesKnown; }))
            return;

        Start<std::vector<Distribution>>(distributionListJob_,
            [id = app_.id, language = languagePreferences_.catalog, snapshot = builds_](const Transfer& transfer) {
                auto builds = snapshot;
                Store(language).LoadBuildNotes(id, builds, transfer);
                UpdateCachedDistributionNotes(language, id, builds, transfer.stop);
                return builds;
            },
            [this](std::vector<Distribution> withNotes, const std::wstring& error) {
                if (!error.empty() || !distributionForDetail_) return;
                detailNotesLoaded_ = true;
                for (auto& build : builds_) {
                    if (build.notesKnown) continue;
                    const auto from = std::find_if(withNotes.begin(), withNotes.end(), [&](const Distribution& candidate) {
                        return candidate.id == build.id && candidate.notesKnown;
                    });
                    if (from != withNotes.end()) {
                        build.notes = std::move(from->notes);
                        build.notesKnown = true;
                    }
                }
                distributionMeasuredWidth_ = -1;
                MeasureDistributionRows();
            });
    }

    void OpenDistributionPicker(const App& app) {
        if (distributionWindow_ && !distributionForDetail_ && distributionApp_.id == app.id &&
            (distributionListJob_ || !distributionBuilds_.empty())) {
            ShowDistributionWindow();
            return;
        }
        if (distributionWindow_) DestroyWindow(distributionWindow_);
        distributionForDetail_ = false;
        distributionApp_ = app;
        distributionMessage_ = Tr(L"Загрузка дистрибуций…", L"Loading distributions…");
        if (!ShowDistributionWindow()) return;

        Start<std::vector<Distribution>>(distributionListJob_,
            [id = app.id, language = languagePreferences_.catalog](const Transfer& transfer) {
                auto cached = ReadCachedDistributions(language, id);
                if (cached.found && !cached.needsRefresh) return std::move(cached.items);
                try {
                    auto builds = Store(language).Builds(id, transfer);
                    SaveCachedDistributions(language, id, builds, transfer.stop);
                    return builds;
                } catch (const std::exception&) {
                    if (!cached.found || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) throw;
                } catch (const std::wstring&) {
                    if (!cached.found || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) throw;
                }
                return std::move(cached.items);
            },
            [this](std::vector<Distribution> builds, const std::wstring& error) {
                distributionBuilds_ = std::move(builds);
                distributionMessage_ = error.empty() ? Tr(L"У приложения пока нет дистрибуций.", L"This application has no distributions yet.") : error;
                FillDistributions();
            });
        if (!app.icon.empty()) {
            Start<std::string>(distributionIconJob_,
                [this, url = app.icon](const Transfer& transfer) { return LoadCatalogImage(url, false, transfer); },
                [this](std::string bytes, const std::wstring&) {
                    distributionIcon_ = PictureBitmap(bytes, Px(64), Px(64));
                    const RECT logo = {Px(8), Px(8), Px(86), Px(86)};
                    InvalidateRect(distributionWindow_, &logo, FALSE);
                });
        }
    }

    void ClearDetailMedia() {
        if (distributionWindow_ && distributionForDetail_) DestroyWindow(distributionWindow_);
        ActivateDetailInput(nullptr);
        SetDetailHover(nullptr);
        detailPressedControl_ = nullptr;
        if (detailPanel_ && GetCapture() == detailPanel_) ReleaseCapture();
        InvalidateDetailCanvas();
        Stop(appIconJob_);
        Stop(detailAddonIconsJob_);
        for (auto image : detailAddonIcons_) if (image) DeleteObject(image);
        detailAddonIcons_.clear();
        detailAddons_.clear();
        detailAddonRects_.clear();
        Stop(screenshotJob_);
        Stop(previewJob_);
        if (preview_) DestroyWindow(preview_);
        if (appIcon_) DeleteObject(appIcon_);
        appIcon_ = nullptr;
        for (auto image : screenshots_) if (image) DeleteObject(image);
        screenshots_.clear();
        screenshotRects_.clear();
        nextScreenshot_ = 0;
    }

    void LoadDetailMedia() {
        if (!app_.icon.empty()) {
            const auto url = app_.icon;
            Start<std::string>(appIconJob_,
                [this, url](const Transfer& transfer) { return LoadCatalogImage(url, false, transfer); },
                [this](std::string bytes, const std::wstring&) {
                    appIcon_ = PictureBitmap(bytes, Px(64), Px(64));
                    const RECT header = {0, 0, (std::max)(layoutWidth_, 1), Px(124)};
                    InvalidateDetailCanvas(&header);
                    if (distributionWindow_ && distributionForDetail_) {
                        RECT header = {Px(8), Px(8), Px(86), Px(86)};
                        InvalidateRect(distributionWindow_, &header, FALSE);
                    }
                });
        }
        if (!detailAddons_.empty()) {
            std::vector<std::wstring> urls;
            for (const auto& addon : detailAddons_) urls.push_back(addon.icon);
            Start<std::vector<std::string>>(detailAddonIconsJob_,
                [this, urls = std::move(urls)](const Transfer& transfer) {
                    return LoadImageBatch(CacheKind::Icons, urls, transfer);
                },
                [this](std::vector<std::string> images, const std::wstring& error) {
                    if (!error.empty()) return;
                    for (const auto& image : images)
                        detailAddonIcons_.push_back(image.empty() ? nullptr : PictureBitmap(image, Px(48), Px(48)));
                    InvalidateDetailCanvas();
                });
        }
        screenshots_.assign(app_.screenshots.size(), nullptr);
        LoadScreenshotBatch();
    }

    std::string LoadScreenshot(const std::wstring& url, const Transfer& transfer) const {
        auto bytes = ReadCachedImage(CacheKind::Screenshots, url, Store::ScreenshotLimit);
        if (!bytes.empty()) return bytes;
        bytes = store_.Screenshot(url, transfer);
        if (WaitForSingleObject(transfer.stop, 0) != WAIT_OBJECT_0) SaveCachedImage(CacheKind::Screenshots, url, bytes);
        return bytes;
    }

    void LoadScreenshotBatch() {
        const auto first = nextScreenshot_;
        const auto count = (std::min)(ImageBatchSize, screenshots_.size() - first);
        if (!count) return;
        nextScreenshot_ += count;
        const auto begin = app_.screenshots.begin() + first;
        std::vector<std::wstring> urls(begin, begin + count);

        Start<std::vector<std::string>>(screenshotJob_,
            [this, urls = std::move(urls)](const Transfer& transfer) {
                return LoadImageBatch(CacheKind::Screenshots, urls, transfer);
            },
            [this, first](std::vector<std::string> images, const std::wstring&) {
                RECT dirty = {};
                for (size_t i = 0; i < images.size(); ++i) {
                    const auto index = first + i;
                    screenshots_[index] = PictureBitmap(images[i], Px(150), Px(99), 1.0, 4096);
                    if (screenshots_[index] && index < screenshotRects_.size())
                        UnionRect(&dirty, &dirty, &screenshotRects_[index]);
                }
                if (!IsRectEmpty(&dirty)) InvalidateDetailCanvas(&dirty);
                LoadScreenshotBatch();
            });
    }

    static LRESULT CALLBACK PreviewDispatch(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
                                            UINT_PTR, DWORD_PTR context) {
        auto& self = *reinterpret_cast<Window*>(context);
        switch (message) {
        case WM_ERASEBKGND: return TRUE;
        case WM_SIZE:
            InvalidateRect(control, nullptr, FALSE);
            return 0;
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                DestroyWindow(control);
                return 0;
            }
            break;
        case WM_PAINT: {
            PAINTSTRUCT paint = {};
            const auto dc = BeginPaint(control, &paint);
            RECT client = {};
            GetClientRect(control, &client);
            FillRect(dc, &paint.rcPaint, GetSysColorBrush(COLOR_WINDOW));
            BITMAP bitmap = {};
            if (GetObjectW(self.previewImage_, sizeof(bitmap), &bitmap) && bitmap.bmWidth > 0 && bitmap.bmHeight > 0) {
                const double scale = (std::min)({static_cast<double>(client.right) / bitmap.bmWidth,
                                                static_cast<double>(client.bottom) / bitmap.bmHeight, 1.0});
                const int width = static_cast<int>(bitmap.bmWidth * scale);
                const int height = static_cast<int>(bitmap.bmHeight * scale);
                const int x = (client.right - width) / 2, y = (client.bottom - height) / 2;
                PaintBitmap(dc, self.previewImage_, RECT{x, y, x + width, y + height});
            }
            EndPaint(control, &paint);
            return 0;
        }
        case WM_NCDESTROY:
            self.preview_ = nullptr;
            if (self.previewImage_) DeleteObject(self.previewImage_);
            self.previewImage_ = nullptr;
            break;
        }
        return DefSubclassProc(control, message, wParam, lParam);
    }

    void PreviewScreenshot(size_t index) {
        if (index >= app_.screenshots.size()) return;
        const auto url = app_.screenshots[index];
        Status(Tr(L"Загрузка скриншота…", L"Loading screenshot…"));
        Start<std::string>(previewJob_,
            [this, url](const Transfer& transfer) { return LoadScreenshot(url, transfer); },
            [this](std::string bytes, const std::wstring& error) {
                if (!ShowingApplication()) return;
                if (!error.empty()) {
                    Status(error);
                    return;
                }
                RECT work = {};
                SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
                const int width = (std::min)(Px(1100), static_cast<int>(work.right - work.left) - Px(42));
                const int height = (std::min)(Px(770), static_cast<int>(work.bottom - work.top) - Px(70));
                const auto image = PictureBitmap(bytes, width, height, 1.0, 4096, false);
                if (!image) {
                    Status(Tr(L"Не удалось показать скриншот.", L"Could not display the screenshot."));
                    return;
                }
                if (!preview_) {
                    const auto title = Tr(L"Скриншот — ", L"Screenshot — ") + app_.title;
                    preview_ = CreateWindowExW(WS_EX_TOOLWINDOW, L"LunaCatalogHome", title.c_str(),
                                               WS_OVERLAPPEDWINDOW, work.left + (work.right - work.left - width) / 2,
                                               work.top + (work.bottom - work.top - height) / 2, width, height,
                                               window_, nullptr, instance_, nullptr);
                    if (!preview_ || !SetWindowSubclass(preview_, PreviewDispatch, 1, reinterpret_cast<DWORD_PTR>(this))) {
                        if (preview_) DestroyWindow(preview_);
                        preview_ = nullptr;
                        DeleteObject(image);
                        Status(Tr(L"Не удалось открыть окно скриншота.", L"Could not open the screenshot window."));
                        return;
                    }
                }
                if (previewImage_) DeleteObject(previewImage_);
                previewImage_ = image;
                InvalidateRect(preview_, nullptr, FALSE);
                ShowWindow(preview_, SW_SHOW);
                SetFocus(preview_);
                Status(L"");
            });
    }

    void LoadDetails(bool refresh = false) {
        const int id = app_.id;
        Overlay(Tr(L"Загрузка дистрибуций…", L"Loading distributions…"));
        Status(Tr(L"Получение карточки приложения…", L"Loading application details…"));
        Start<AppDetails>(browseJob_,
            [id, language = languagePreferences_.catalog, refresh](const Transfer& transfer) {
                auto cached = ReadCachedDistributions(language, id);
                const bool useCache = cached.found && !cached.needsRefresh && !refresh;
                AppDetails result;
                try {
                    result = Store(language).Details(id, transfer, useCache ? &cached.items : nullptr);
                } catch (const std::wstring& error) {
                    if (!cached.found || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) throw;
                    result.detailsError = error;
                    result.builds = std::move(cached.items);
                    return result;
                }
                if (!useCache) {
                    if (result.buildsError.empty()) SaveCachedDistributions(language, id, result.builds, transfer.stop);
                    else if (cached.found) {
                        result.builds = std::move(cached.items);
                        result.buildsError.clear();
                    }
                }
                return result;
            },
            [this](AppDetails result, const std::wstring& error) {
                if (error.empty() && result.detailsError.empty()) {
                    ClearDetailMedia();
                    if (result.app.parentAppId <= 0) result.app.parentAppId = app_.parentAppId;
                    if (result.app.addonCount < 0) result.app.addonCount = app_.addonCount;
                    app_ = std::move(result.app);
                    detailAddons_ = std::move(result.addonPreview);
                    if (!app_.reviewsUnavailable) {
                        if (app_.reviews.empty()) {
                            searchableReviews_.erase(app_.id);
                        } else {
                            auto& text = searchableReviews_[app_.id];
                            text.clear();
                            for (const auto& review : app_.reviews)
                                text += review.text + L"\n" + review.developerReply + L"\n";
                            Lowercase(text);
                        }
                    }
                    Describe();
                    LoadDetailMedia();
                }
                const auto& buildsError = error.empty() ? result.buildsError : error;
                if (!buildsError.empty()) {
                    Overlay(builds_.empty() ? buildsError + Tr(L" Нажмите «Обновить».", L" Click Refresh.") : L"");
                    Status(buildsError);
                    return;
                }
                builds_ = std::move(result.builds);
                detailNotesLoaded_ = false;
                Overlay(builds_.empty() ? Tr(L"У приложения пока нет дистрибуций.", L"This application has no distributions yet.") : L"");
                if (distributionForDetail_) FillDistributions();
                Status(result.detailsError.empty() ? (builds_.empty() ? overlay_ : L"") :
                       Tr(L"Карточка приложения: ", L"Application details: ") + result.detailsError);
            });
    }

    int SelectedDownload() const {
        return ListView_GetNextItem(downloads_, -1, LVNI_SELECTED);
    }

    std::wstring DownloadStateText(const DownloadEntry& entry) const {
        switch (entry.state) {
        case DownloadEntry::State::Queued: return entry.launchRequested ? Tr(L"В очереди", L"Queued") : Tr(L"Ожидает запуска", L"Waiting to start");
        case DownloadEntry::State::Active:
            if (downloadCanceled_) return Tr(L"Отмена…", L"Cancelling…");
            if (downloadPaused_) return Tr(L"Пауза", L"Pause");
            return Tr(L"Скачивание · ", L"Downloading · ") + std::to_wstring((std::max)(0L, shownDownloadKiB_)) + Tr(L" КБ", L" KB");
        case DownloadEntry::State::Complete: return Tr(L"Сохранено", L"Saved");
        case DownloadEntry::State::Failed: return Tr(L"Ошибка", L"Error");
        case DownloadEntry::State::Canceled: return Tr(L"Отменено", L"Cancelled");
        }
        return {};
    }

    static bool IsWaitingDownload(const DownloadEntry& entry) {
        return entry.state == DownloadEntry::State::Queued && !entry.launchRequested && !entry.build.url.empty();
    }

    void RequestQueuedDownloads() {
        if (std::none_of(downloadEntries_.begin(), downloadEntries_.end(), IsWaitingDownload) ||
            !CheckDownloadFolder(downloadFolderPath_, window_)) return;

        for (size_t i = 0; i < downloadEntries_.size(); ++i) {
            auto& entry = downloadEntries_[i];
            if (!IsWaitingDownload(entry)) continue;
            entry.folder = downloadFolderPath_;
            entry.launchRequested = true;
            UpdateDownloadRow(static_cast<int>(i));
        }
        StartNextDownload();
        UpdateDownloadButtons();
    }

    void UpdateDownloadButtons() {
        const int row = SelectedDownload();
        const auto* entry = row >= 0 && static_cast<size_t>(row) < downloadEntries_.size()
            ? &downloadEntries_[row] : nullptr;
        const auto enable = [&](int command, bool enabled) {
            if ((SendMessageW(downloadActions_, TB_ISBUTTONENABLED, command, 0) != FALSE) != enabled)
                SendMessageW(downloadActions_, TB_ENABLEBUTTON, command, MAKELPARAM(enabled, 0));
        };
        enable(DownloadPause, downloadRunning_ && (downloadPaused_ || (downloadJob_ && !downloadCanceled_)));
        enable(DownloadStart, std::any_of(downloadEntries_.begin(), downloadEntries_.end(), IsWaitingDownload));
        enable(DownloadStop, entry && (entry->state == DownloadEntry::State::Queued ||
                   (entry->state == DownloadEntry::State::Active && !downloadCanceled_)));
        enable(DownloadRetry, entry && (entry->state == DownloadEntry::State::Failed ||
                   entry->state == DownloadEntry::State::Canceled));
        enable(DownloadFolder, !downloadFolderPath_.empty() || (entry && !entry->folder.empty()));
    }

    LRESULT DrawDownloadProgress(const NMLVCUSTOMDRAW& draw) const {
        const auto stage = draw.nmcd.dwDrawStage;
        if (stage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (stage == CDDS_ITEMPREPAINT) return CDRF_NOTIFYSUBITEMDRAW;
        if (stage != (CDDS_ITEMPREPAINT | CDDS_SUBITEM) || draw.iSubItem != 1 ||
            draw.nmcd.dwItemSpec >= downloadEntries_.size()) return CDRF_DODEFAULT;
        const int row = static_cast<int>(draw.nmcd.dwItemSpec);
        const auto& entry = downloadEntries_[row];
        const bool active = entry.state == DownloadEntry::State::Active && !downloadCanceled_ && !downloadPaused_;
        const bool done = entry.state == DownloadEntry::State::Complete;
        if (!active && !done) return CDRF_DODEFAULT;

        RECT cell = {};
        if (!ListView_GetSubItemRect(downloads_, row, 1, LVIR_BOUNDS, &cell) ||
            cell.right - cell.left < Px(55)) return CDRF_DODEFAULT;
        const auto dc = draw.nmcd.hdc;
        const int saved = SaveDC(dc);
        if (!saved) return CDRF_DODEFAULT;
        IntersectClipRect(dc, cell.left, cell.top, cell.right, cell.bottom);
        const bool selected = (ListView_GetItemState(downloads_, row, LVIS_SELECTED) & LVIS_SELECTED) != 0;
        const bool focused = GetFocus() == downloads_;
        const bool highlight = selected && focused;
        FillRect(dc, &cell, GetSysColorBrush(highlight ? COLOR_HIGHLIGHT : selected ? COLOR_BTNFACE : COLOR_WINDOW));

        const int percent = done ? 100 : shownDownloadPercent_;
        const int labelWidth = Px(42);
        const int middle = cell.top + (cell.bottom - cell.top) / 2;
        RECT track = {cell.left + Px(5), middle - Px(6), cell.right - labelWidth, middle + Px(6)};
        if (!downloadProgressTheme_ || FAILED(DrawThemeBackground(downloadProgressTheme_, dc, PP_BAR, 0, &track, nullptr))) {
            FillRect(dc, &track, GetSysColorBrush(COLOR_WINDOW));
            FrameRect(dc, &track, GetSysColorBrush(COLOR_3DSHADOW));
        }
        InflateRect(&track, -Px(2), -Px(2));
        const int width = track.right - track.left;
        if (width > 0) {
            RECT fill = track;
            if (percent >= 0) {
                fill.right = fill.left + MulDiv(width, percent, 100);
            } else {
                const int stripe = (std::max)(1, width / 4);
                const int position = static_cast<int>(GetTickCount() / 22 % (width + stripe)) - stripe;
                fill.left += (std::max)(0, position);
                fill.right = track.left + (std::min)(width, position + stripe);
            }
            if (fill.right > fill.left && (!downloadProgressTheme_ ||
                FAILED(DrawThemeBackground(downloadProgressTheme_, dc, PP_CHUNK, 0, &fill, nullptr))))
                FillRect(dc, &fill, GetSysColorBrush(COLOR_HIGHLIGHT));
        }
        const RECT label = {cell.right - labelWidth, cell.top, cell.right - Px(4), cell.bottom};
        SetBkMode(dc, TRANSPARENT);
        TextAt(dc, font_, GetSysColor(highlight ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT), label,
               percent < 0 ? L"…" : std::to_wstring(percent) + L"%",
               DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX);
        RestoreDC(dc, saved);
        return CDRF_SKIPDEFAULT;
    }

    void UpdateDownloadRow(int row) {
        const auto& entry = downloadEntries_[row];
        const auto state = DownloadStateText(entry);
        SetCell(downloads_, row, 1, entry.state == DownloadEntry::State::Active &&
                !downloadCanceled_ && shownDownloadPercent_ >= 0
                ? state + L" · " + std::to_wstring(shownDownloadPercent_) + L"%" : state);
    }

    void LoadNextDownloadIcon() {
        if (downloadIconJob_ || !downloadsVisible_) return;
        const auto pending = std::find_if(downloadEntries_.begin(), downloadEntries_.end(),
            [](const DownloadEntry& entry) { return !entry.iconRequested && !entry.iconUrl.empty(); });
        if (pending == downloadEntries_.end()) return;
        const auto url = pending->iconUrl;
        bool fetch = false;
        for (auto& entry : downloadEntries_) {
            if (entry.iconUrl != url) continue;
            entry.iconRequested = true;
            fetch = fetch || !entry.restored;
        }
        Start<std::string>(downloadIconJob_,
            [this, url, fetch](const Transfer& transfer) {
                return fetch ? LoadCatalogImage(url, false, transfer) : ReadCachedImage(CacheKind::Icons, url, Store::IconLimit);
            },
            [this, url](std::string bytes, const std::wstring&) {
                const auto matching = std::find_if(downloadEntries_.begin(), downloadEntries_.end(),
                    [&](const DownloadEntry& entry) { return entry.iconUrl == url; });
                if (matching != downloadEntries_.end()) {
                    const int icon = AddImage(downloadImages_, bytes);
                    if (icon >= 0) {
                        for (size_t row = 0; row < downloadEntries_.size(); ++row) {
                            if (downloadEntries_[row].iconUrl != url) continue;
                            downloadEntries_[row].icon = icon;
                            downloadEntries_[row].iconRequested = true;
                            LVITEMW item = {};
                            item.mask = LVIF_IMAGE;
                            item.iItem = static_cast<int>(row);
                            item.iImage = icon;
                            ListView_SetItem(downloads_, &item);
                        }
                    }
                }
                LoadNextDownloadIcon();
            });
    }

    static bool IsDownloadHistory(const DownloadEntry& entry) {
        return entry.state != DownloadEntry::State::Queued && entry.state != DownloadEntry::State::Active;
    }

    bool SaveDownloadEntry(DownloadEntry& entry) {
        try {
            SaveDownloadHistory(entry);
            return true;
        } catch (const std::wstring&) {
            return false;
        }
    }

    void InsertDownloadRow(int row) {
        const auto& entry = downloadEntries_[row];
        InsertRow(downloads_, row, entry.name, entry.icon);
        SetCell(downloads_, row, 2, entry.build.version.empty() ? L"—" : entry.build.version);
        SetCell(downloads_, row, 3, entry.date.empty() ? L"—" : entry.date);
        UpdateDownloadRow(row);
    }

    void RestoreDownloadHistory() {
        try {
            for (auto& record : ReadDownloadHistory()) {
                downloadEntries_.emplace_back(std::move(record));
                downloadEntries_.back().restored = true;
                InsertDownloadRow(static_cast<int>(downloadEntries_.size() - 1));
            }
        } catch (const std::wstring&) {
            Status(Tr(L"Не удалось прочитать историю загрузок.", L"Could not read download history."));
        }
    }

    void ShowDownloadHistoryMenu(POINT point) {
        const int row = SelectedDownload();
        const bool removable = row >= 0 && static_cast<size_t>(row) < downloadEntries_.size() &&
                               IsDownloadHistory(downloadEntries_[row]);
        const bool hasHistory = std::any_of(downloadEntries_.begin(), downloadEntries_.end(), IsDownloadHistory);
        if (!historyContextMenu_) return;
        EnableMenuItem(historyContextMenu_, DownloadHistoryRemove, MF_BYCOMMAND | (removable ? MF_ENABLED : MF_GRAYED));
        EnableMenuItem(historyContextMenu_, DownloadHistoryClear, MF_BYCOMMAND | (hasHistory ? MF_ENABLED : MF_GRAYED));
        TrackPopupMenu(historyContextMenu_, TPM_RIGHTBUTTON, point.x, point.y, 0, window_, nullptr);
    }

    void ShowDownloadHistoryContext(LPARAM location) {
        POINT point = {GET_X_LPARAM(location), GET_Y_LPARAM(location)};
        if (point.x == -1 && point.y == -1) {
            RECT row = {};
            ListView_GetItemRect(downloads_, SelectedDownload(), &row, LVIR_BOUNDS);
            point = {row.left + Px(10), row.bottom};
            ClientToScreen(downloads_, &point);
        } else {
            LVHITTESTINFO hit = {};
            hit.pt = point;
            ScreenToClient(downloads_, &hit.pt);
            const int row = ListView_SubItemHitTest(downloads_, &hit);
            if (row >= 0)
                ListView_SetItemState(downloads_, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
        ShowDownloadHistoryMenu(point);
    }

    void RemoveDownloadHistory(bool clear) {
        if (clear) {
            if (!std::any_of(downloadEntries_.begin(), downloadEntries_.end(), IsDownloadHistory)) return;
            if (MessageBoxW(window_, Tr(L"Очистить историю загрузок?", L"Clear download history?"), L"LunaCatalog",
                            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
        }
        const int selected = SelectedDownload();
        const auto remove = [&](int row) {
            return (clear || row == selected) && IsDownloadHistory(downloadEntries_[row]);
        };
        std::vector<LONGLONG> ids;
        int removed = 0, beforeActive = 0, beforeSelected = 0;
        for (int row = 0; row < static_cast<int>(downloadEntries_.size()); ++row) {
            if (!remove(row)) continue;
            const auto id = downloadEntries_[row].historyId;
            if (id) ids.push_back(id);
            ++removed;
            if (row < activeDownload_) ++beforeActive;
            if (row < selected) ++beforeSelected;
        }
        if (!removed) return;
        try {
            DeleteDownloadHistory(ids);
        } catch (const std::wstring&) {
            MessageBoxW(window_, Tr(L"Не удалось удалить записи истории.", L"Could not remove history entries."), L"LunaCatalog", MB_OK | MB_ICONWARNING);
            return;
        }

        const RedrawPause redraw(downloads_);
        for (int row = static_cast<int>(downloadEntries_.size()) - 1; row >= 0; --row) {
            if (!remove(row)) continue;
            downloadEntries_.erase(downloadEntries_.begin() + row);
            ListView_DeleteItem(downloads_, row);
        }
        if (activeDownload_ >= 0) activeDownload_ -= beforeActive;
        if (downloadEntries_.empty()) {
            for (int icon = ImageList_GetImageCount(downloadImages_) - 1; icon > 0; --icon)
                ImageList_Remove(downloadImages_, icon);
        } else if (selected >= 0) {
            const int row = (std::min)(selected - beforeSelected, static_cast<int>(downloadEntries_.size()) - 1);
            ListView_SetItemState(downloads_, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
        UpdateDownloadButtons();
    }

    static std::wstring DownloadDate() {
        SYSTEMTIME now = {};
        GetLocalTime(&now);
        wchar_t date[64] = {}, time[64] = {};
        GetDateFormatW(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &now, nullptr, date, ARRAYSIZE(date));
        GetTimeFormatW(LOCALE_USER_DEFAULT, TIME_NOSECONDS, &now, nullptr, time, ARRAYSIZE(time));
        return std::wstring(date) + L" " + time;
    }

    void ToggleDownloadPause() {
        if (!downloadRunning_ || (!downloadPaused_ && (!downloadJob_ || downloadCanceled_))) return;
        const bool changed = downloadPaused_ ? SetEvent(downloadRunning_.get()) : ResetEvent(downloadRunning_.get());
        if (!changed) return;
        downloadPaused_ = !downloadPaused_;

        TBBUTTONINFOW button = {};
        button.cbSize = sizeof(button);
        button.dwMask = TBIF_TEXT | TBIF_IMAGE;
        button.iImage = downloadPaused_ ? downloadResumeIcon_ : downloadPauseIcon_;
        const auto pause = Tr(L"Пауза", L"Pause");
        const auto resume = Tr(L"Продолжить", L"Resume");
        button.pszText = const_cast<wchar_t*>(downloadPaused_ ? resume : pause);
        SendMessageW(downloadActions_, TB_SETBUTTONINFOW, DownloadPause, reinterpret_cast<LPARAM>(&button));
        SendMessageW(downloadActions_, TB_AUTOSIZE, 0, 0);
        downloadActionsWidth_ = -1;
        if (activeDownload_ >= 0) UpdateDownloadRow(activeDownload_);
        if (!downloadPaused_) StartNextDownload();
        Layout();
        UpdateDownloadButtons();
        UpdateCommands();
    }

    void CancelActiveDownload() {
        if (!downloadJob_) return;
        downloadCanceled_ = true;
        SetEvent(downloadJob_->stop.get());
        UpdateDownloadRow(activeDownload_);
        UpdateDownloadButtons();
        UpdateCommands();
    }

    void OpenDownloadDirectory() {
        const int row = SelectedDownload();
        const bool selected = row >= 0 && static_cast<size_t>(row) < downloadEntries_.size() &&
                              !downloadEntries_[row].folder.empty();
        const auto& folder = selected ? downloadEntries_[row].folder : downloadFolderPath_;
        if (!selected && !CheckDownloadFolder(folder, window_)) return;
        const auto directory = GetFileAttributesW(folder.c_str());
        if (directory == INVALID_FILE_ATTRIBUTES || !(directory & FILE_ATTRIBUTE_DIRECTORY) ||
            reinterpret_cast<INT_PTR>(ShellExecuteW(window_, L"open", folder.c_str(), nullptr, nullptr,
                                                     SW_SHOWNORMAL)) <= 32) {
            MessageBoxW(window_, Tr(L"Не удалось открыть папку загрузок.", L"Could not open the downloads folder."), L"LunaCatalog", MB_OK | MB_ICONINFORMATION);
        }
    }

    void ManageDownload(int command) {
        const int row = SelectedDownload();
        if (row < 0 || static_cast<size_t>(row) >= downloadEntries_.size()) return;
        auto& entry = downloadEntries_[row];
        if (command == DownloadStop && entry.state == DownloadEntry::State::Active) {
            CancelActiveDownload();
        } else if (command == DownloadStop && entry.state == DownloadEntry::State::Queued) {
            entry.state = DownloadEntry::State::Canceled;
            entry.launchRequested = false;
            if (!SaveDownloadEntry(entry)) Status(Tr(L"Не удалось сохранить историю загрузок.", L"Could not save download history."));
            UpdateDownloadRow(row);
        } else if (command == DownloadRetry &&
                   (entry.state == DownloadEntry::State::Failed || entry.state == DownloadEntry::State::Canceled)) {
            if (entry.build.url.empty() || !CheckDownloadFolder(downloadFolderPath_, window_)) return;
            entry.folder = downloadFolderPath_;
            entry.state = DownloadEntry::State::Queued;
            entry.launchRequested = true;
            entry.error.clear();
            entry.date.clear();
            SetCell(downloads_, row, 3, L"—");
            if (!SaveDownloadEntry(entry)) Status(Tr(L"Не удалось сохранить историю загрузок.", L"Could not save download history."));
            UpdateDownloadRow(row);
            StartNextDownload();
        }
        UpdateDownloadButtons();
    }

    void StartNextDownload() {
        if (downloadJob_ || downloadPaused_ || updateClosing_ || !pendingUpdate_.file.empty()) return;
        const auto queued = std::find_if(downloadEntries_.begin(), downloadEntries_.end(),
            [](const DownloadEntry& entry) {
                return entry.state == DownloadEntry::State::Queued && entry.launchRequested;
            });
        if (queued == downloadEntries_.end()) return;
        const int row = static_cast<int>(queued - downloadEntries_.begin());
        const auto build = queued->build;
        const auto folder = queued->folder;
        const auto action = distributionAction_;
        activeDownload_ = row;
        downloadCanceled_ = false;
        shownDownloadKiB_ = 0;
        shownDownloadPercent_ = -1;
        queued->date = DownloadDate();
        SetCell(downloads_, row, 3, queued->date);
        downloadCompletedAt_ = 0;
        queued->state = DownloadEntry::State::Active;
        queued->launchRequested = false;
        if (!SaveDownloadEntry(*queued)) Status(Tr(L"Не удалось сохранить историю загрузок.", L"Could not save download history."));
        UpdateDownloadRow(row);
        Start<std::wstring>(downloadJob_,
            [this, build, folder](const Transfer& transfer) { return store_.Download(build, folder, transfer); },
            [this, action](const std::wstring& file, const std::wstring& error) {
                const int row = activeDownload_;
                auto& entry = downloadEntries_[row];
                entry.state = error.empty() ? DownloadEntry::State::Complete :
                    downloadCanceled_ ? DownloadEntry::State::Canceled : DownloadEntry::State::Failed;
                entry.file = file;
                if (error.empty()) downloadCompletedAt_ = GetTickCount();
                entry.error = entry.state == DownloadEntry::State::Failed ? error : L"";
                activeDownload_ = -1;
                UpdateDownloadRow(row);
                UpdateDownloadButtons();
                const auto name = file.substr(file.find_last_of(L'\\') + 1);
                auto message = error.empty() ? Tr(L"Сохранено: ", L"Saved: ") + name :
                               entry.state == DownloadEntry::State::Canceled ? Tr(L"Скачивание отменено.", L"Download cancelled.") : error;
                if (!SaveDownloadEntry(entry)) message += Tr(L" Не удалось сохранить историю загрузок.", L" Could not save download history.");
                if (error.empty() && action == DistributionAction::UseType &&
                    entry.build.type != DistributionType::File)
                    distributionLaunches_.push_back({entry.build.type, file, entry.build.archivePath});
                if (error.empty() && action == DistributionAction::OpenFolder) {
                    const auto folder = entry.folder;
                    if (reinterpret_cast<INT_PTR>(ShellExecuteW(window_, L"open", folder.c_str(), nullptr,
                                                                nullptr, SW_SHOWNORMAL)) <= 32)
                        message += Tr(L" Не удалось открыть папку загрузок.", L" Could not open the downloads folder.");
                }
                Status(message);
                Layout();
            }, downloadRunning_.get());
        UpdateDownloadButtons();
        Layout();
    }

    static bool ReadInstallerIdentity(const std::wstring& file, BY_HANDLE_FILE_INFORMATION& identity) {
        Handle handle(CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        return handle && GetFileInformationByHandle(handle.get(), &identity) &&
               !(identity.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
    }

    bool FinishDistribution() {
        if (!distributionProcess_) return true;
        if (WaitForSingleObject(distributionProcess_.get(), 0) != WAIT_OBJECT_0) return false;

        DWORD code = 0;
        const bool finished = GetExitCodeProcess(distributionProcess_.get(), &code) != FALSE;
        distributionProcess_.reset();
        auto cleanup = std::move(installerCleanup_);
        installerCleanup_ = {};
        if (cleanup.file.empty() || !deleteInstaller_) return true;
        const bool success = finished && (code == ERROR_SUCCESS ||
            (cleanup.msi && (code == ERROR_SUCCESS_REBOOT_REQUIRED || code == ERROR_SUCCESS_REBOOT_INITIATED)));
        if (!success) {
            Status(Tr(L"Установка не подтвердила успешное завершение. Скачанный файл сохранён.", L"The installer did not report success. The downloaded file was kept."));
            return true;
        }

        BY_HANDLE_FILE_INFORMATION current = {};
        const auto& original = cleanup.identity;
        if (!ReadInstallerIdentity(cleanup.file, current) ||
            current.dwVolumeSerialNumber != original.dwVolumeSerialNumber ||
            current.nFileIndexHigh != original.nFileIndexHigh || current.nFileIndexLow != original.nFileIndexLow ||
            current.nFileSizeHigh != original.nFileSizeHigh || current.nFileSizeLow != original.nFileSizeLow ||
            CompareFileTime(&current.ftLastWriteTime, &original.ftLastWriteTime) != 0 ||
            !DeleteFileW(cleanup.file.c_str())) {
            Status(Tr(L"Установка завершена. Не удалось удалить скачанный файл.", L"Installation finished. Could not delete the downloaded file."));
            return true;
        }

        const auto entry = std::find_if(downloadEntries_.begin(), downloadEntries_.end(),
            [&](const DownloadEntry& item) { return item.file == cleanup.file; });
        if (entry != downloadEntries_.end()) {
            entry->file.clear();
            if (!SaveDownloadEntry(*entry)) {
                Status(Tr(L"Скачанный файл удалён. Не удалось обновить историю загрузок.", L"The downloaded file was deleted. Could not update download history."));
                return true;
            }
        }
        Status(Tr(L"Установка завершена. Скачанный файл удалён.", L"Installation finished. The downloaded file was deleted."));
        return true;
    }

    void StartNextDistribution() {
        if (updateClosing_ || !pendingUpdate_.file.empty() || distributionJob_ || launchingDistribution_ || !FinishDistribution()) return;
        if (distributionLaunches_.empty()) return;
        auto launch = std::move(distributionLaunches_.front());
        distributionLaunches_.pop_front();
        InstallerCleanup cleanup;
        if (deleteInstaller_ && launch.type == DistributionType::Installer &&
            ReadInstallerIdentity(launch.file, cleanup.identity)) cleanup.file = launch.file;
        if (launch.archivePath.empty()) {
            LaunchDistribution(launch.type, launch.file, std::move(cleanup));
            return;
        }
        Start<std::wstring>(distributionJob_,
            [launch](const Transfer& transfer) {
                return ExtractDistribution(launch.file, launch.archivePath, transfer.stop);
            },
            [this, type = launch.type, cleanup = std::move(cleanup)](const std::wstring& file,
                                                                   const std::wstring& error) {
                if (error.empty()) LaunchDistribution(type, file, cleanup);
                else Status(error);
            });
    }

    void LaunchDistribution(DistributionType type, const std::wstring& file, InstallerCleanup cleanup) {
        const auto extension = PathFindExtensionW(file.c_str());
        const bool msi = type == DistributionType::Installer && lstrcmpiW(extension, L".msi") == 0;
        if (!msi && lstrcmpiW(extension, L".exe") != 0 && lstrcmpiW(extension, L".com") != 0) {
            Status(Tr(L"Файл сохранён. Этот формат запуска не поддерживается.", L"The file was saved. This format cannot be launched."));
            return;
        }

        const auto directory = file.substr(0, file.find_last_of(L'\\') + 1);
        std::wstring executable = file;
        std::wstring parameters;
        if (msi) {
            wchar_t system[MAX_PATH] = {};
            const auto length = GetSystemDirectoryW(system, ARRAYSIZE(system));
            if (!length || length >= ARRAYSIZE(system)) {
                Status(Tr(L"Не удалось найти установщик Windows.", L"Could not find Windows Installer."));
                return;
            }
            executable = std::wstring(system) + L"\\msiexec.exe";
            parameters = L"/i \"" + file + L"\"";
        }

        SHELLEXECUTEINFOW launch = {};
        launch.cbSize = sizeof(launch);
        launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        launch.hwnd = window_;
        launch.lpVerb = L"open";
        launch.lpFile = executable.c_str();
        launch.lpParameters = parameters.empty() ? nullptr : parameters.c_str();
        launch.lpDirectory = directory.c_str();
        launch.nShow = SW_SHOWNORMAL;
        cleanup.msi = msi;
        launchingDistribution_ = true;
        const bool started = ShellExecuteExW(&launch) != FALSE;
        distributionProcess_.reset(launch.hProcess);
        if (started && distributionProcess_) installerCleanup_ = std::move(cleanup);
        launchingDistribution_ = false;
        if (!started) Status(Tr(L"Не удалось запустить: ", L"Could not launch: ") + file);
        else if (!distributionProcess_) Status(Tr(L"Не удалось отследить запуск: ", L"Could not monitor: ") + file);
        else Status(Tr(L"Запущено: ", L"Launched: ") + file.substr(directory.size()));
    }

    static std::wstring DefaultDownloadFolder() {
        wchar_t documents[MAX_PATH] = {};
        if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL | CSIDL_FLAG_CREATE, nullptr, SHGFP_TYPE_CURRENT, documents)))
            return {};
        const std::wstring folder = documents;
        if (folder.empty()) return {};
        return folder + (folder.back() == L'\\' ? L"" : L"\\") + L"LunaStore";
    }

    static const wchar_t* DownloadSettingsKey() { return L"Software\\LunaCatalog"; }

    static const std::wstring& SavedRefreshTokenValue() {
        static const auto name = L"AccountRefreshToken" + ServerNamespace();
        return name;
    }

    static DATA_BLOB RefreshTokenEntropy() {
        if (ServerNamespace().empty()) return {};
        const auto& base = ActiveServer().api;
        return {static_cast<DWORD>(base.size() * sizeof(wchar_t)),
                reinterpret_cast<BYTE*>(const_cast<wchar_t*>(base.data()))};
    }

    class SavedAccountLock {
    public:
        explicit SavedAccountLock(HANDLE stop) : mutex_(CreateMutexW(nullptr, FALSE, (L"Local\\LunaCatalog.Account" + ServerNamespace()).c_str())) {
            if (mutex_) {
                const HANDLE handles[] = {stop, mutex_.get()};
                const auto wait = WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, 30000);
                if (wait == WAIT_OBJECT_0 + 1 || wait == WAIT_ABANDONED_0 + 1) return;
            }
            throw std::wstring(Tr(L"Не удалось открыть сохранённую сессию LunaStore.",
                                  L"Could not open the saved LunaStore session."));
        }

        ~SavedAccountLock() { ReleaseMutex(mutex_.get()); }

    private:
        Handle mutex_;
    };

    static std::string ReadSavedRefreshToken() {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, DownloadSettingsKey(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
            return {};
        BYTE encrypted[16 * 1024];
        DWORD size = sizeof(encrypted), type = 0;
        const auto read = RegQueryValueExW(key, SavedRefreshTokenValue().c_str(), nullptr, &type, encrypted, &size);
        RegCloseKey(key);
        if (read != ERROR_SUCCESS || type != REG_BINARY || !size) return {};

        DATA_BLOB input = {size, encrypted}, plain = {};
        auto entropy = RefreshTokenEntropy();
        if (!CryptUnprotectData(&input, nullptr, entropy.cbData ? &entropy : nullptr,
                                nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &plain))
            return {};
        std::string token;
        if (plain.cbData) {
            token.assign(reinterpret_cast<const char*>(plain.pbData), plain.cbData);
            SecureZeroMemory(plain.pbData, plain.cbData);
        }
        LocalFree(plain.pbData);
        return token;
    }

    static bool DeleteSavedRefreshToken() {
        HKEY key = nullptr;
        const auto opened = RegOpenKeyExW(HKEY_CURRENT_USER, DownloadSettingsKey(), 0, KEY_SET_VALUE, &key);
        if (opened == ERROR_FILE_NOT_FOUND) return true;
        if (opened != ERROR_SUCCESS) return false;
        const auto removed = RegDeleteValueW(key, SavedRefreshTokenValue().c_str());
        RegCloseKey(key);
        return removed == ERROR_SUCCESS || removed == ERROR_FILE_NOT_FOUND;
    }

    static bool SaveRefreshToken(const std::string& token) {
        DATA_BLOB input = {static_cast<DWORD>(token.size()), reinterpret_cast<BYTE*>(const_cast<char*>(token.data()))};
        DATA_BLOB encrypted = {};
        auto entropy = RefreshTokenEntropy();
        if (!CryptProtectData(&input, L"LunaCatalog", entropy.cbData ? &entropy : nullptr, nullptr, nullptr,
                              CRYPTPROTECT_UI_FORBIDDEN, &encrypted))
            return false;
        HKEY key = nullptr;
        auto result = RegCreateKeyExW(HKEY_CURRENT_USER, DownloadSettingsKey(), 0, nullptr, 0,
                                      KEY_SET_VALUE, nullptr, &key, nullptr);
        if (result == ERROR_SUCCESS) {
            result = RegSetValueExW(key, SavedRefreshTokenValue().c_str(), 0, REG_BINARY, encrypted.pbData, encrypted.cbData);
            RegCloseKey(key);
        }
        LocalFree(encrypted.pbData);
        return result == ERROR_SUCCESS;
    }

    static const wchar_t* AccountSaveError() {
        return Tr(L"Не удалось сохранить вход для следующего запуска.",
                  L"Could not save your sign-in for the next launch.");
    }

    static bool ReadDwordSetting(const wchar_t* name, DWORD& value) {
        DWORD size = sizeof(value), type = 0;
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, DownloadSettingsKey(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
            return false;
        const auto result = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(&value), &size);
        RegCloseKey(key);
        return result == ERROR_SUCCESS && type == REG_DWORD && size == sizeof(value);
    }

    static bool SaveDwordSetting(const wchar_t* name, DWORD value) {
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, DownloadSettingsKey(), 0, nullptr, 0,
                            KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
            return false;
        const auto result = RegSetValueExW(key, name, 0, REG_DWORD,
                                          reinterpret_cast<const BYTE*>(&value), sizeof(value));
        RegCloseKey(key);
        return result == ERROR_SUCCESS;
    }

    static DistributionAction ReadDistributionAction() {
        DWORD mode = 0;
        if (ReadDwordSetting(L"DistributionAction", mode) &&
            mode <= static_cast<DWORD>(DistributionAction::OpenFolder))
            return static_cast<DistributionAction>(mode);
        return DistributionAction::UseType;
    }

    static std::wstring ReadDownloadFolder() {
        wchar_t folder[MAX_PATH] = {};
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, DownloadSettingsKey(), 0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
            DWORD size = sizeof(folder), type = 0;
            const auto result = RegQueryValueExW(key, L"DownloadFolder", nullptr, &type,
                                                reinterpret_cast<BYTE*>(folder), &size);
            RegCloseKey(key);
            folder[ARRAYSIZE(folder) - 1] = L'\0';
            if (result == ERROR_SUCCESS && type == REG_SZ && folder[0]) return folder;
        }
        return DefaultDownloadFolder();
    }

    static bool EnsureDownloadFolder(const std::wstring& folder) {
        if (folder.empty()) return false;
        auto attributes = GetFileAttributesW(folder.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
            attributes = GetFileAttributesW(folder.c_str());
        }
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    }

    static int CALLBACK SelectFolderStart(HWND dialog, UINT message, LPARAM, LPARAM context) {
        if (message == BFFM_INITIALIZED && context)
            SendMessageW(dialog, BFFM_SETSELECTIONW, TRUE, context);
        return 0;
    }

    void ReloadCatalog() {
        CloseUserProfile();
        legacyCategoryRefreshes_.clear();
        publishedSearchApps_.reset();
        searchableReviews_.clear();
        for (auto** job : {&browseJob_, &homeJob_, &categoryJob_, &platformJob_, &bannerJob_}) Stop(*job);
        if (distributionWindow_) DestroyWindow(distributionWindow_);
        if (detail_) ClearDetailMedia();
        detail_ = false;
        paneScroll_ = 0;
        overlay_.clear();
        backHistory_.clear();
        forwardHistory_.clear();
        StopIcons();

        if (bannerBitmap_) DeleteObject(bannerBitmap_);
        bannerBitmap_ = nullptr;
        bannerUrl_.clear();
        categoryError_.clear();
        categories_.clear();
        FillTree();
        catalogApps_.clear();
        apps_ = {};
        loadedCategory_ = -1;
        ResetTiles();

        availablePlatforms_.clear();
        try { availablePlatforms_ = ReadCachedPlatforms(languagePreferences_.catalog); }
        catch (const std::wstring&) {
            // The refresh can still obtain the platform list.
        }
        ResolveSystemPlatform();
        LoadPlatforms();
        RefreshPlatformSettings();
        LoadCachedCategories();

        homeSections_.clear();
        LoadHomeFromCache();
        if (addonsParent_.id) ShowAddons(addonsParent_);
        else if (!home_) LoadApps();
        UpdateCommands();
    }

    static CatalogLanguage SelectedLanguage(HWND page, int control, CatalogLanguage fallback) {
        const auto combo = GetDlgItem(page, control);
        const auto index = SendMessageW(combo, CB_GETCURSEL, 0, 0);
        if (index == CB_ERR) return fallback;
        const auto value = SendMessageW(combo, CB_GETITEMDATA, index, 0);
        return value == CB_ERR ? fallback : static_cast<CatalogLanguage>(value);
    }

    static LanguagePreferences SelectedLanguages(HWND page, const LanguagePreferences& current) {
        return {SelectedLanguage(page, IDC_UI_LANGUAGE, current.ui),
                SelectedLanguage(page, IDC_CATALOG_LANGUAGE, current.catalog)};
    }

    static bool SelectedLunaStoreMenuLogo(HWND page, bool current) {
        const auto selected = SendDlgItemMessageW(page, IDC_MENU_LOGO, CB_GETCURSEL, 0, 0);
        return selected == CB_ERR ? current : selected == 1;
    }

    static bool LanguageSettingsChanged(const LanguagePreferences& selected, const LanguagePreferences& current) {
        return selected.ui != current.ui || selected.catalog != current.catalog;
    }

    void FillCatalogLanguages(CatalogLanguage desired) {
        if (!languageSettingsPage_) return;
        const auto combo = GetDlgItem(languageSettingsPage_, IDC_CATALOG_LANGUAGE);
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        int selected = CB_ERR, active = CB_ERR;
        for (const auto& locale : CatalogLocales()) {
            if (!verifiedCatalogLanguages_.empty() && locale.language != languagePreferences_.catalog &&
                std::find(verifiedCatalogLanguages_.begin(), verifiedCatalogLanguages_.end(), locale.language) ==
                    verifiedCatalogLanguages_.end()) continue;
            const auto row = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(locale.name));
            if (row < 0) continue;
            SendMessageW(combo, CB_SETITEMDATA, row, static_cast<LPARAM>(locale.language));
            if (locale.language == desired) selected = row;
            if (locale.language == languagePreferences_.catalog) active = row;
        }
        SendMessageW(combo, CB_SETCURSEL, selected == CB_ERR ? active : selected, 0);

        const wchar_t* status = L"";
        if (languagesJob_) status = Tr(L"Проверка языков через API LunaStore…", L"Checking languages with the LunaStore API…");
        else if (verifiedCatalogLanguages_.empty())
            status = Tr(L"Показаны языки из документации LunaStore.", L"Showing languages listed in the LunaStore documentation.");
        SetDlgItemTextW(languageSettingsPage_, IDC_LANGUAGE_STATUS, status);
    }

    void DiscoverCatalogLanguages() {
        if (languagesJob_ || !verifiedCatalogLanguages_.empty()) return;
        Start<std::vector<CatalogLanguage>>(languagesJob_,
            [](const Transfer& transfer) { return Store::Languages(transfer); },
            [this](std::vector<CatalogLanguage> languages, const std::wstring&) {
                verifiedCatalogLanguages_ = std::move(languages);
                if (!languageSettingsPage_) return;
                const auto desired = SelectedLanguage(languageSettingsPage_, IDC_CATALOG_LANGUAGE, languagePreferences_.catalog);
                FillCatalogLanguages(desired);
                const auto dialog = GetParent(languageSettingsPage_);
                auto* settings = reinterpret_cast<SettingsDialog*>(GetWindowLongPtrW(dialog, DWLP_USER));
                if (settings) UpdateSettingsApply(dialog, *settings);
            });
    }

    static constexpr DWORD UpdateGitHub = 1;
    static constexpr DWORD UpdateAutomatic = 2;

    static DWORD SelectedUpdateSettings(HWND page) {
        const auto source = SendDlgItemMessageW(page, IDC_UPDATE_SOURCE, CB_GETCURSEL, 0, 0);
        return (source == 1 ? UpdateGitHub : 0) |
               (IsDlgButtonChecked(page, IDC_UPDATE_AUTO) == BST_CHECKED ? UpdateAutomatic : 0);
    }

    void DownloadUpdate(const ClientUpdate& update) {
        if (updateDownloadJob_ || !pendingUpdate_.file.empty()) return;
        const auto owner = GetLastActivePopup(window_);
        if (!CheckDownloadFolder(downloadFolderPath_, owner)) return;
        Start<DownloadedClientUpdate>(updateDownloadJob_,
            [update, folder = downloadFolderPath_](const Transfer& transfer) {
                return DownloadClientUpdate(update, folder, transfer);
            },
            [this](DownloadedClientUpdate result, const std::wstring& error) {
                if (!error.empty()) {
                    Status(error);
                    MessageBoxW(GetLastActivePopup(window_), error.c_str(),
                                Tr(L"Обновление LunaCatalog", L"LunaCatalog update"), MB_OK | MB_ICONWARNING);
                    return;
                }
                pendingUpdate_ = std::move(result);
                Status(Tr(L"Обновление скачано. Ожидание запуска установщика…",
                          L"Update downloaded. Waiting to start the installer…"));
            });
    }

    void InstallReadyUpdate() {
        if (updateClosing_ || downloadJob_ || distributionJob_ || launchingDistribution_ || accountJob_ ||
            GetLastActivePopup(window_) != window_ || !FinishDistribution()) return;
        // Hold the verified file open until Windows has opened the installer.
        auto update = std::move(pendingUpdate_);
        pendingUpdate_ = {};
        wchar_t module[MAX_PATH] = {};
        const auto length = GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
        std::wstring parameters;
        if (length && length < ARRAYSIZE(module)) {
            const std::wstring path(module, length);
            const auto directory = path.substr(0, path.find_last_of(L'\\'));
            if (!directory.empty()) parameters = L"/DIR=\"" + directory + L"\"";
        }

        SHELLEXECUTEINFOW launch = {};
        launch.cbSize = sizeof(launch);
        launch.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        launch.hwnd = window_;
        launch.lpVerb = L"open";
        launch.lpFile = update.file.c_str();
        launch.lpParameters = parameters.empty() ? nullptr : parameters.c_str();
        launch.nShow = SW_SHOWNORMAL;
        updateClosing_ = true;
        if (ShellExecuteExW(&launch)) {
            PostMessageW(window_, WM_CLOSE, 0, 0);
            return;
        }
        updateClosing_ = false;
        const auto message = Tr(L"Не удалось запустить установщик. Файл сохранён: ",
                                L"Could not start the installer. The file was saved at: ") + update.file;
        Status(message);
        MessageBoxW(window_, message.c_str(), Tr(L"Обновление LunaCatalog", L"LunaCatalog update"),
                    MB_OK | MB_ICONWARNING);
    }

    void CheckForClientUpdate(bool manual) {
        if (updateDownloadJob_ || !pendingUpdate_.file.empty() || updateClosing_) return;
        if (manual) {
            updateManual_ = true;
            Status(Tr(L"Проверка обновлений…", L"Checking for updates…"));
        }
        if (clientUpdateJob_) return;
        const auto source = updateSettings_ & UpdateGitHub ? UpdateSource::GitHub : UpdateSource::LunaStore;
        Start<ClientUpdate>(clientUpdateJob_,
            [source](const Transfer& transfer) { return CheckClientUpdate(source, transfer); },
            [this](ClientUpdate result, const std::wstring& error) {
                const bool showResult = updateManual_;
                updateManual_ = false;
                const auto dialog = GetLastActivePopup(window_);
                const auto caption = Tr(L"Обновление LunaCatalog", L"LunaCatalog update");
                if (!error.empty()) {
                    if (showResult) {
                        Status(error);
                        MessageBoxW(dialog, error.c_str(), caption, MB_OK | MB_ICONWARNING);
                    }
                    return;
                }
                if (!result.newer) {
                    if (showResult) {
                        const auto message = Tr(L"Обновлений нет. Текущая версия: ", L"No update is available. Current version: ") +
                                             std::wstring(LUNACATALOG_VERSION_TEXT);
                        Status(message);
                        MessageBoxW(dialog, message.c_str(), caption, MB_OK | MB_ICONINFORMATION);
                    }
                    return;
                }
                const auto available = Tr(L"Доступна версия ", L"Version ") + result.version +
                    Tr(L". Текущая версия: ", L" is available. Current version: ") + LUNACATALOG_VERSION_TEXT + L".";
                Status(available);
                const auto message = available + Tr(L"\nСкачать и запустить установщик? LunaCatalog закроется перед установкой.",
                    L"\nDownload and launch the installer? LunaCatalog will close for installation.");
                if (MessageBoxW(dialog, message.c_str(), caption, MB_YESNO | MB_ICONINFORMATION | MB_DEFBUTTON2) == IDYES)
                    DownloadUpdate(result);
            });
    }

    struct SettingsDialog {
        explicit SettingsDialog(Window& owner) : window(owner) {}

        Window& window;
        HWND pages[7] = {};
        ServerConfig server = ReadServerConfig();
        bool automaticPlatforms = true;
        bool updatingPlatformList = false;
        std::vector<std::wstring> manualPlatforms;
        std::vector<std::wstring> platformRows;
    };

    static bool PlatformSettingsChanged(const SettingsDialog& settings) {
        return settings.automaticPlatforms != settings.window.automaticPlatforms_ ||
               (!settings.automaticPlatforms && settings.manualPlatforms != settings.window.selectedPlatforms_);
    }

    static void FillPlatformSettings(SettingsDialog& settings) {
        const auto page = settings.pages[3];
        const auto list = GetDlgItem(page, IDC_PLATFORM_CHECKLIST);
        auto& self = settings.window;
        settings.updatingPlatformList = true;
        ListView_DeleteAllItems(list);
        settings.platformRows.clear();
        for (const auto& platform : self.availablePlatforms_) {
            const int row = static_cast<int>(settings.platformRows.size());
            self.InsertRow(list, row, platform.name);
            settings.platformRows.push_back(platform.code);
            const bool checked = settings.automaticPlatforms ? platform.code == self.detectedPlatformCode_ :
                std::binary_search(settings.manualPlatforms.begin(), settings.manualPlatforms.end(), platform.code);
            ListView_SetCheckState(list, row, checked);
        }
        settings.updatingPlatformList = false;
        SetEnabled(list, !settings.automaticPlatforms && !settings.platformRows.empty());

        std::wstring caption = self.systemPlatform_.name.empty() ? Tr(L"Платформа Windows не определена.", L"Could not detect the Windows platform.") :
            Tr(L"Система: ", L"System: ") + self.systemPlatform_.name;
        if (self.availablePlatforms_.empty())
            caption += self.platformJob_ ? Tr(L" • Загрузка платформ…", L" • Loading platforms…") : Tr(L" • Список платформ недоступен.", L" • The platform list is unavailable.");
        else if (settings.automaticPlatforms && self.detectedPlatformCode_.empty())
            caption += Tr(L" • Показываются все платформы.", L" • Showing all platforms.");
        SetDlgItemTextW(page, IDC_PLATFORM_SYSTEM, caption.c_str());
    }

    void RefreshPlatformSettings() {
        if (!platformSettingsDialog_) return;
        auto* settings = reinterpret_cast<SettingsDialog*>(GetWindowLongPtrW(platformSettingsDialog_, DWLP_USER));
        if (!settings || !settings->pages[3]) return;
        FillPlatformSettings(*settings);
        UpdateSettingsApply(platformSettingsDialog_, *settings);
    }

    struct CacheOption {
        CacheLifetime lifetime;
        const wchar_t* label;
    };

    static const CacheOption (&CacheOptions())[5] {
        static const CacheOption options[] = {
            {CacheLifetime::Session, Tr(L"Сбросить после закрытия", L"Clear on exit")},
            {CacheLifetime::Day, Tr(L"1 день", L"1 day")},
            {CacheLifetime::Week, Tr(L"Неделю", L"1 week")},
            {CacheLifetime::Month, Tr(L"30 дней", L"30 days")},
            {CacheLifetime::Forever, Tr(L"Всегда", L"Forever")}
        };
        return options;
    }

    static void FillCacheLifetime(HWND page, int control, CacheLifetime lifetime) {
        const auto combo = GetDlgItem(page, control);
        const auto& options = CacheOptions();
        int selected = static_cast<int>(ARRAYSIZE(options)) - 1;
        for (int i = 0; i < static_cast<int>(ARRAYSIZE(options)); ++i) {
            const auto& option = options[i];
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(option.label));
            if (option.lifetime == lifetime) selected = i;
        }
        SendMessageW(combo, CB_SETCURSEL, selected, 0);
    }

    static CacheLifetime SelectedCacheLifetime(HWND page, int control) {
        const auto selected = SendDlgItemMessageW(page, control, CB_GETCURSEL, 0, 0);
        const auto& options = CacheOptions();
        return selected >= 0 && selected < static_cast<LRESULT>(ARRAYSIZE(options)) ?
            options[selected].lifetime : CacheLifetime::Forever;
    }

    static CacheSettings SelectedCacheSettings(HWND page) {
        return {SelectedCacheLifetime(page, IDC_CACHE_CATALOG), SelectedCacheLifetime(page, IDC_CACHE_ICONS),
                SelectedCacheLifetime(page, IDC_CACHE_SCREENSHOTS), SelectedCacheLifetime(page, IDC_CACHE_DISTRIBUTIONS),
                SelectedCacheLifetime(page, IDC_CACHE_COLLECTIONS), SelectedCacheLifetime(page, IDC_CACHE_USERS)};
    }

    static bool CacheSettingsChanged(const CacheSettings& selected, const CacheSettings& current) {
        return selected.catalog != current.catalog || selected.icons != current.icons ||
               selected.screenshots != current.screenshots || selected.distributions != current.distributions ||
               selected.collections != current.collections || selected.users != current.users;
    }

    void UpdateCacheOptimization() {
        if (!cacheSettingsPage_) return;
        SetEnabled(GetDlgItem(cacheSettingsPage_, IDC_CACHE_OPTIMIZE), !cacheOptimizeJob_);
        std::wstring status = cacheOptimizationMessage_;
        if (cacheOptimizeJob_) {
            const std::lock_guard<std::mutex> lock(cacheOptimizationMutex_);
            status = cacheOptimizationProgress_;
        }
        ChangeText(GetDlgItem(cacheSettingsPage_, IDC_CACHE_STATUS), status);
    }

    void MaintainCache() {
        if (!cacheOpened_ || cacheOptimizeJob_ || cacheMaintenanceJob_) return;
        const auto timed = [](CacheLifetime lifetime) { return static_cast<int>(lifetime) > 0; };
        if (!timed(cacheSettings_.catalog) && !timed(cacheSettings_.icons) && !timed(cacheSettings_.screenshots) &&
            !timed(cacheSettings_.distributions) && !timed(cacheSettings_.collections) && !timed(cacheSettings_.users))
            return;

        Start<bool>(cacheMaintenanceJob_,
            [](const Transfer&) {
                PruneCache(false);
                return true;
            },
            [](bool, const std::wstring&) {});
    }

    void OptimizeCatalogCache() {
        if (cacheOptimizeJob_) return;
        {
            const std::lock_guard<std::mutex> lock(cacheOptimizationMutex_);
            cacheOptimizationProgress_ = Tr(L"Подготовка баз…", L"Preparing databases…");
        }
        Start<bool>(cacheOptimizeJob_,
            [this](const Transfer& transfer) {
                OptimizeCache(transfer.stop, [this](const std::wstring& progress) {
                    const std::lock_guard<std::mutex> lock(cacheOptimizationMutex_);
                    cacheOptimizationProgress_ = progress;
                });
                return true;
            },
            [this](bool, const std::wstring& error) {
                cacheOptimizationMessage_ = error.empty() ? Tr(L"База данных оптимизирована.", L"Database optimized.") : error;
                UpdateCacheOptimization();
                if (!cacheSettingsPage_) Status(cacheOptimizationMessage_);
            });
        UpdateCacheOptimization();
    }

    static ProxyType SelectedProxyType(HWND page) {
        return static_cast<ProxyType>(SendDlgItemMessageW(page, IDC_SERVER_PROXY_TYPE, CB_GETCURSEL, 0, 0));
    }

    static void UpdateServerControls(HWND page) {
        const bool customCa = IsDlgButtonChecked(page, IDC_SERVER_NATIVE_CA) != BST_CHECKED;
        for (const int control : {IDC_SERVER_CA_LABEL, IDC_SERVER_CA_FILE, IDC_SERVER_CA_BROWSE})
            SetEnabled(GetDlgItem(page, control), customCa);
        const auto type = SelectedProxyType(page);
        SetEnabled(GetDlgItem(page, IDC_SERVER_PROXY_ADDRESS), type == ProxyType::Http || type == ProxyType::Socks5);
    }

    static bool ReadServerFields(HWND page, ServerConfig& config) {
        config.nativeCa = IsDlgButtonChecked(page, IDC_SERVER_NATIVE_CA) == BST_CHECKED;
        config.caFile = ControlText(GetDlgItem(page, IDC_SERVER_CA_FILE));
        return config.caFile.find_first_of(L"\r\n") == std::wstring::npos &&
            ParseServerConfig(ControlText(GetDlgItem(page, IDC_SERVER_API)),
                              ControlText(GetDlgItem(page, IDC_SERVER_WEBSITE)), config) &&
            ParseProxyConfig(SelectedProxyType(page), ControlText(GetDlgItem(page, IDC_SERVER_PROXY_ADDRESS)), config);
    }

    void CheckSettingsServer(HWND page) {
        ServerConfig candidate;
        if (!ReadServerFields(page, candidate)) {
            SetDlgItemTextW(page, IDC_SERVER_STATUS,
                            Tr(L"Проверьте адреса сервера, сертификаты и прокси (хост:порт).", L"Check server addresses, certificates and proxy (host:port)."));
            SetFocus(GetDlgItem(page, IDC_SERVER_API));
            return;
        }
        SetEnabled(GetDlgItem(page, IDC_SERVER_CHECK), false);
        SetDlgItemTextW(page, IDC_SERVER_STATUS, Tr(L"Проверка API…", L"Checking API…"));
        Start<bool>(serverCheckJob_,
            [candidate](const Transfer& transfer) {
                Store::CheckHealth(candidate, transfer);
                return true;
            },
            [this, page](bool, const std::wstring& error) {
                if (serverSettingsPage_ != page) return;
                SetEnabled(GetDlgItem(page, IDC_SERVER_CHECK), true);
                SetDlgItemTextW(page, IDC_SERVER_STATUS, error.empty()
                    ? Tr(L"Сервер доступен. API LunaStore V3 отвечает.", L"The server is reachable. LunaStore API V3 responded.")
                    : error.c_str());
            });
    }

    static void SetServerFields(HWND page, const ServerConfig& config) {
        SetDlgItemTextW(page, IDC_SERVER_API, config.api.c_str());
        SetDlgItemTextW(page, IDC_SERVER_WEBSITE, config.website.c_str());
        CheckDlgButton(page, IDC_SERVER_NATIVE_CA, config.nativeCa ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemTextW(page, IDC_SERVER_CA_FILE, config.caFile.c_str());
        SendDlgItemMessageW(page, IDC_SERVER_PROXY_TYPE, CB_SETCURSEL, static_cast<WPARAM>(config.proxyType), 0);
        SetDlgItemTextW(page, IDC_SERVER_PROXY_ADDRESS, config.proxyAddress.c_str());
        UpdateServerControls(page);
    }

    static DWORD SelectedSearchFields(HWND page) {
        DWORD fields = 0;
        for (const auto& option : SearchOptions) {
            if (IsDlgButtonChecked(page, option.control) == BST_CHECKED) fields |= option.field;
        }
        return fields;
    }

    static INT_PTR CALLBACK SettingsPageDispatch(HWND page, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_INITDIALOG) {
            EnableThemeDialogTexture(page, ETDT_ENABLETAB);
            return TRUE;
        }
        if (message == WM_NOTIFY) {
            const auto& notification = *reinterpret_cast<const NMHDR*>(lParam);
            if (notification.idFrom == IDC_PLATFORM_CHECKLIST && notification.code == LVN_ITEMCHANGED)
                return SendMessageW(GetParent(page), message, wParam, lParam);
        }
        if (message == WM_COMMAND) {
            const auto command = LOWORD(wParam);
            if (command >= IDC_SEARCH_APP_TITLE && command <= IDC_SEARCH_USER_APPS && HIWORD(wParam) == BN_CLICKED)
                return SendMessageW(GetParent(page), message, wParam, lParam);
            switch (command) {
            case IDC_BROWSE_FOLDER:
            case IDC_DEFAULT_FOLDER:
            case IDC_CACHE_OPTIMIZE:
            case IDC_SERVER_CHECK:
            case IDC_SERVER_DEFAULT:
            case IDC_SERVER_NATIVE_CA:
            case IDC_SERVER_CA_BROWSE:
            case IDC_DELETE_INSTALLER:
            case IDC_UPDATE_AUTO:
            case IDC_PLATFORM_AUTO:
                return SendMessageW(GetParent(page), message, wParam, lParam);
            case IDC_SERVER_API:
            case IDC_SERVER_WEBSITE:
            case IDC_SERVER_CA_FILE:
            case IDC_SERVER_PROXY_ADDRESS:
                if (HIWORD(wParam) == EN_CHANGE)
                    return SendMessageW(GetParent(page), message, wParam, lParam);
                break;
            case IDC_DISTRIBUTION_ACTION:
            case IDC_UI_LANGUAGE:
            case IDC_MENU_LOGO:
            case IDC_CATALOG_LANGUAGE:
            case IDC_CACHE_CATALOG:
            case IDC_CACHE_ICONS:
            case IDC_CACHE_SCREENSHOTS:
            case IDC_CACHE_DISTRIBUTIONS:
            case IDC_CACHE_COLLECTIONS:
            case IDC_CACHE_USERS:
            case IDC_UPDATE_SOURCE:
            case IDC_SERVER_PROXY_TYPE:
                if (HIWORD(wParam) == CBN_SELCHANGE)
                    return SendMessageW(GetParent(page), message, wParam, lParam);
                break;
            }
        }
        return FALSE;
    }

    static void LocalizeSettings(HWND dialog, const SettingsDialog& settings) {
        SetWindowTextW(dialog, Tr(L"Настройки программы", L"Settings"));
        SetDlgItemTextW(dialog, IDOK, Tr(L"ОК", L"OK"));
        SetDlgItemTextW(dialog, IDCANCEL, Tr(L"Отмена", L"Cancel"));
        SetDlgItemTextW(dialog, IDC_SETTINGS_APPLY, Tr(L"Применить", L"Apply"));
        const auto language = settings.pages[0];
        SetDlgItemTextW(language, IDC_UI_LANGUAGE_GROUP, Tr(L"Язык интерфейса", L"Interface language"));
        SetDlgItemTextW(language, IDC_CATALOG_LANGUAGE_GROUP, Tr(L"Язык каталога", L"Catalog language"));
        SetDlgItemTextW(language, IDC_MENU_LOGO_GROUP, Tr(L"Значок индикатора загрузки", L"Loading indicator icon"));
        SetDlgItemTextW(language, IDC_UI_LANGUAGE_NOTE, Tr(L"Язык интерфейса меняется после перезапуска.", L"The interface language changes after restarting."));
        const auto distributions = settings.pages[1];
        SetDlgItemTextW(distributions, IDC_DOWNLOAD_FOLDER_GROUP, Tr(L"Папка загрузок", L"Downloads folder"));
        SetDlgItemTextW(distributions, IDC_BROWSE_FOLDER, Tr(L"Обзор…", L"Browse…"));
        SetDlgItemTextW(distributions, IDC_DEFAULT_FOLDER, Tr(L"По умолчанию", L"Default"));
        SetDlgItemTextW(distributions, IDC_DISTRIBUTION_ACTION_GROUP, Tr(L"После скачивания", L"After downloading"));
        SetDlgItemTextW(distributions, IDC_DELETE_INSTALLER, Tr(L"Удалять скачанный файл после успешной установки", L"Delete the downloaded file after a successful installation"));
        const auto cache = settings.pages[2];
        SetDlgItemTextW(cache, IDC_CACHE_LIFETIME_GROUP, Tr(L"Срок хранения кэша", L"Cache retention"));
        SetDlgItemTextW(cache, IDC_CACHE_CATALOG_LABEL, Tr(L"Список приложений", L"Application list"));
        SetDlgItemTextW(cache, IDC_CACHE_ICONS_LABEL, Tr(L"Иконки", L"Icons"));
        SetDlgItemTextW(cache, IDC_CACHE_SCREENSHOTS_LABEL, Tr(L"Скриншоты и баннеры", L"Screenshots and banners"));
        SetDlgItemTextW(cache, IDC_CACHE_DISTRIBUTIONS_LABEL, Tr(L"Дистрибуции", L"Distributions"));
        SetDlgItemTextW(cache, IDC_CACHE_COLLECTIONS_LABEL, Tr(L"Коллекции", L"Collections"));
        SetDlgItemTextW(cache, IDC_CACHE_USERS_LABEL, Tr(L"Пользователи", L"Users"));
        SetDlgItemTextW(cache, IDC_CACHE_DATABASE_GROUP, Tr(L"База данных", L"Database"));
        SetDlgItemTextW(cache, IDC_CACHE_OPTIMIZE, Tr(L"Оптимизировать базы", L"Optimize database"));
        SetDlgItemTextW(settings.pages[3], IDC_PLATFORM_AUTO, Tr(L"Определять платформу автоматически", L"Detect the platform automatically"));
        const auto server = settings.pages[4];
        SetDlgItemTextW(server, IDC_SERVER_API_LABEL, Tr(L"Адрес API (HTTP/HTTPS)", L"API address (HTTP/HTTPS)"));
        SetDlgItemTextW(server, IDC_SERVER_WEBSITE_LABEL, Tr(L"Адрес сайта (необязательно)", L"Website address (optional)"));
        SetDlgItemTextW(server, IDC_SERVER_NATIVE_CA, Tr(L"Также использовать доверенные сертификаты Windows", L"Also use Windows trusted root certificates"));
        SetDlgItemTextW(server, IDC_SERVER_CA_LABEL, Tr(L"Файл корневых сертификатов (PEM, необязательно)", L"Root certificate file (PEM, optional)"));
        SetDlgItemTextW(server, IDC_SERVER_CA_BROWSE, Tr(L"Обзор…", L"Browse…"));
        SetDlgItemTextW(server, IDC_SERVER_PROXY_TYPE_LABEL, Tr(L"Тип прокси", L"Proxy type"));
        SetDlgItemTextW(server, IDC_SERVER_PROXY_ADDRESS_LABEL, Tr(L"Адрес прокси (хост:порт)", L"Proxy address (host:port)"));
        SetDlgItemTextW(server, IDC_SERVER_CHECK, Tr(L"Проверить API", L"Check API"));
        SetDlgItemTextW(server, IDC_SERVER_DEFAULT, Tr(L"По умолчанию", L"Restore defaults"));
        SetDlgItemTextW(server, IDC_SERVER_RESTART, Tr(L"Настройки сервера действуют после перезапуска.", L"Server changes take effect after restart."));
        const auto updates = settings.pages[5];
        SetDlgItemTextW(updates, IDC_UPDATE_AUTO, Tr(L"Проверять обновления при запуске", L"Check for updates at startup"));
        SetDlgItemTextW(updates, IDC_UPDATE_SOURCE_LABEL, Tr(L"Источник обновлений", L"Update source"));
        SetDlgItemTextW(updates, IDC_UPDATE_NOTE, Tr(L"Ручная проверка доступна в меню «Инструменты».", L"Use the Tools menu to check manually."));
        const auto search = settings.pages[6];
        SetDlgItemTextW(search, IDC_SEARCH_APPS_GROUP, Tr(L"Приложения", L"Applications"));
        SetDlgItemTextW(search, IDC_SEARCH_COLLECTIONS_GROUP, Tr(L"Коллекции", L"Collections"));
        SetDlgItemTextW(search, IDC_SEARCH_USERS_GROUP, Tr(L"Пользователи", L"Users"));
        SetDlgItemTextW(search, IDC_SEARCH_REVIEWS_NOTE,
                        Tr(L"Отзывы доступны для поиска после открытия карточки приложения в текущем сеансе.", L"Reviews become searchable after opening the application's page in the current session."));
        for (const auto& option : SearchOptions)
            SetDlgItemTextW(search, option.control, Tr(option.russian, option.english));
    }

    static void ShowSettingsPage(HWND dialog, const SettingsDialog& settings) {
        const int selected = TabCtrl_GetCurSel(GetDlgItem(dialog, IDC_SETTINGS_TABS));
        for (int i = 0; i < static_cast<int>(ARRAYSIZE(settings.pages)); ++i)
            ShowWindow(settings.pages[i], i == selected ? SW_SHOWNA : SW_HIDE);
    }

    static void UpdateSettingsApply(HWND dialog, const SettingsDialog& settings) {
        const auto page = settings.pages[1];
        wchar_t folder[MAX_PATH] = {};
        GetDlgItemTextW(page, IDC_DOWNLOAD_FOLDER, folder, ARRAYSIZE(folder));
        const auto mode = SendDlgItemMessageW(page, IDC_DISTRIBUTION_ACTION, CB_GETCURSEL, 0, 0);
        SetEnabled(GetDlgItem(dialog, IDC_SETTINGS_APPLY), folder != settings.window.downloadFolderPath_ ||
                   mode != static_cast<LRESULT>(settings.window.distributionAction_) ||
                   (IsDlgButtonChecked(page, IDC_DELETE_INSTALLER) == BST_CHECKED) != settings.window.deleteInstaller_ ||
                   CacheSettingsChanged(SelectedCacheSettings(settings.pages[2]), settings.window.cacheSettings_) ||
                   PlatformSettingsChanged(settings) ||
                   SelectedUpdateSettings(settings.pages[5]) != settings.window.updateSettings_ ||
                   SelectedSearchFields(settings.pages[6]) != settings.window.searchFields_ ||
                   ControlText(GetDlgItem(settings.pages[4], IDC_SERVER_API)) != settings.server.api ||
                   ControlText(GetDlgItem(settings.pages[4], IDC_SERVER_WEBSITE)) != settings.server.website ||
                   ControlText(GetDlgItem(settings.pages[4], IDC_SERVER_CA_FILE)) != settings.server.caFile ||
                   (IsDlgButtonChecked(settings.pages[4], IDC_SERVER_NATIVE_CA) == BST_CHECKED) != settings.server.nativeCa ||
                   SelectedProxyType(settings.pages[4]) != settings.server.proxyType ||
                   ((SelectedProxyType(settings.pages[4]) == ProxyType::Http || SelectedProxyType(settings.pages[4]) == ProxyType::Socks5) &&
                    ControlText(GetDlgItem(settings.pages[4], IDC_SERVER_PROXY_ADDRESS)) != settings.server.proxyAddress) ||
                   SelectedLunaStoreMenuLogo(settings.pages[0], settings.window.menuLogoLunaStore_) != settings.window.menuLogoLunaStore_ ||
                   LanguageSettingsChanged(SelectedLanguages(settings.pages[0], settings.window.languagePreferences_),
                                           settings.window.languagePreferences_));
    }

    static void SetSettingsFolder(HWND dialog, const SettingsDialog& settings, const std::wstring& folder) {
        SetDlgItemTextW(settings.pages[1], IDC_DOWNLOAD_FOLDER, folder.c_str());
        UpdateSettingsApply(dialog, settings);
    }

    static INT_PTR CALLBACK SettingsDispatch(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_INITDIALOG) {
            auto& settings = *reinterpret_cast<SettingsDialog*>(lParam);
            SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(&settings));
            const auto tabs = GetDlgItem(dialog, IDC_SETTINGS_TABS);
            const int resources[] = {IDD_SETTINGS_LANGUAGE, IDD_SETTINGS_DISTRIBUTIONS, IDD_SETTINGS_CACHE,
                                     IDD_SETTINGS_PLATFORMS, IDD_SETTINGS_SERVER, IDD_SETTINGS_UPDATES, IDD_SETTINGS_SEARCH};
            const wchar_t* labels[] = {Tr(L"Общие", L"General"), Tr(L"Дистрибуции", L"Distributions"),
                Tr(L"Кэш", L"Cache"), Tr(L"Платформы", L"Platforms"), Tr(L"Сервер", L"Server"),
                Tr(L"Обновления", L"Updates"), Tr(L"Поиск", L"Search")};
            RECT pageBounds = {};
            GetClientRect(tabs, &pageBounds);
            for (int i = 0; i < static_cast<int>(ARRAYSIZE(resources)); ++i) {
                TCITEMW tab = {};
                tab.mask = TCIF_TEXT;
                tab.pszText = const_cast<wchar_t*>(labels[i]);
                if (TabCtrl_InsertItem(tabs, i, &tab) < 0) {
                    EndDialog(dialog, -1);
                    return TRUE;
                }
            }
            TabCtrl_AdjustRect(tabs, FALSE, &pageBounds);
            MapWindowPoints(tabs, dialog, reinterpret_cast<POINT*>(&pageBounds), 2);
            for (int i = 0; i < static_cast<int>(ARRAYSIZE(resources)); ++i) {
                const auto page = CreateDialogParamW(settings.window.instance_, MAKEINTRESOURCEW(resources[i]),
                                                     dialog, SettingsPageDispatch, 0);
                if (!page) {
                    EndDialog(dialog, -1);
                    return TRUE;
                }
                settings.pages[i] = page;
                SetWindowPos(page, HWND_TOP, pageBounds.left, pageBounds.top, pageBounds.right - pageBounds.left,
                             pageBounds.bottom - pageBounds.top, SWP_NOACTIVATE);
            }
            const auto combo = GetDlgItem(settings.pages[1], IDC_DISTRIBUTION_ACTION);
            for (const auto label : {Tr(L"Обрабатывать по типу дистрибуции", L"Use the distribution type"), Tr(L"Только скачать файл", L"Only download the file"),
                                     Tr(L"Скачать файл и открыть папку", L"Download the file and open its folder")})
                SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
            SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(settings.window.distributionAction_), 0);
            auto& self = settings.window;
            LocalizeSettings(dialog, settings);
            for (const auto& option : SearchOptions)
                CheckDlgButton(settings.pages[6], option.control,
                               self.searchFields_ & option.field ? BST_CHECKED : BST_UNCHECKED);
            self.languageSettingsPage_ = settings.pages[0];
            const auto uiLanguage = GetDlgItem(self.languageSettingsPage_, IDC_UI_LANGUAGE);
            for (const auto& locale : CatalogLocales()) {
                const auto row = SendMessageW(uiLanguage, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(locale.name));
                if (row < 0) continue;
                SendMessageW(uiLanguage, CB_SETITEMDATA, row, static_cast<LPARAM>(locale.language));
                if (locale.language == self.languagePreferences_.ui)
                    SendMessageW(uiLanguage, CB_SETCURSEL, row, 0);
            }
            const auto menuLogo = GetDlgItem(self.languageSettingsPage_, IDC_MENU_LOGO);
            for (const auto* label : {L"Windows XP", L"LunaStore"})
                SendMessageW(menuLogo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
            SendMessageW(menuLogo, CB_SETCURSEL, self.menuLogoLunaStore_ ? 1 : 0, 0);
            self.DiscoverCatalogLanguages();
            self.FillCatalogLanguages(self.languagePreferences_.catalog);
            CheckDlgButton(settings.pages[1], IDC_DELETE_INSTALLER, self.deleteInstaller_ ? BST_CHECKED : BST_UNCHECKED);
            self.cacheSettingsPage_ = settings.pages[2];
            FillCacheLifetime(self.cacheSettingsPage_, IDC_CACHE_CATALOG, self.cacheSettings_.catalog);
            FillCacheLifetime(self.cacheSettingsPage_, IDC_CACHE_ICONS, self.cacheSettings_.icons);
            FillCacheLifetime(self.cacheSettingsPage_, IDC_CACHE_SCREENSHOTS, self.cacheSettings_.screenshots);
            FillCacheLifetime(self.cacheSettingsPage_, IDC_CACHE_DISTRIBUTIONS, self.cacheSettings_.distributions);
            FillCacheLifetime(self.cacheSettingsPage_, IDC_CACHE_COLLECTIONS, self.cacheSettings_.collections);
            FillCacheLifetime(self.cacheSettingsPage_, IDC_CACHE_USERS, self.cacheSettings_.users);
            self.UpdateCacheOptimization();
            self.platformSettingsDialog_ = dialog;
            settings.automaticPlatforms = self.automaticPlatforms_;
            settings.manualPlatforms = self.selectedPlatforms_;
            if (settings.automaticPlatforms && settings.manualPlatforms.empty() && !self.detectedPlatformCode_.empty())
                settings.manualPlatforms.push_back(self.detectedPlatformCode_);
            CheckDlgButton(settings.pages[3], IDC_PLATFORM_AUTO,
                           settings.automaticPlatforms ? BST_CHECKED : BST_UNCHECKED);
            const auto platformList = GetDlgItem(settings.pages[3], IDC_PLATFORM_CHECKLIST);
            ListView_SetExtendedListViewStyle(platformList, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT);
            RECT listBounds = {};
            GetClientRect(platformList, &listBounds);
            self.AddColumn(platformList, 0, Tr(L"Платформа", L"Platform"), MulDiv(listBounds.right - GetSystemMetrics(SM_CXVSCROLL),
                                                               96, self.dpi_));
            FillPlatformSettings(settings);
            self.serverSettingsPage_ = settings.pages[4];
            for (const int field : {IDC_SERVER_API, IDC_SERVER_WEBSITE})
                SendDlgItemMessageW(self.serverSettingsPage_, field, EM_SETLIMITTEXT, 512, 0);
            SendDlgItemMessageW(self.serverSettingsPage_, IDC_SERVER_CA_FILE, EM_SETLIMITTEXT, 2048, 0);
            SendDlgItemMessageW(self.serverSettingsPage_, IDC_SERVER_PROXY_ADDRESS, EM_SETLIMITTEXT, 500, 0);
            for (const auto* label : {Tr(L"Автоматически", L"Automatic"), Tr(L"Без прокси", L"No proxy"), L"HTTP", L"SOCKS5"})
                SendDlgItemMessageW(self.serverSettingsPage_, IDC_SERVER_PROXY_TYPE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
            SetServerFields(self.serverSettingsPage_, settings.server);
            const auto updatePage = settings.pages[5];
            const auto updateSource = GetDlgItem(updatePage, IDC_UPDATE_SOURCE);
            for (const auto* label : {L"LunaStore", L"GitHub"})
                SendMessageW(updateSource, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
            SendMessageW(updateSource, CB_SETCURSEL, self.updateSettings_ & UpdateGitHub ? 1 : 0, 0);
            CheckDlgButton(updatePage, IDC_UPDATE_AUTO, self.updateSettings_ & UpdateAutomatic ? BST_CHECKED : BST_UNCHECKED);
            const auto version = Tr(L"Текущая версия: ", L"Current version: ") + std::wstring(LUNACATALOG_VERSION_TEXT);
            SetDlgItemTextW(updatePage, IDC_UPDATE_VERSION, version.c_str());
            SetSettingsFolder(dialog, settings, self.downloadFolderPath_);
            TabCtrl_SetCurSel(tabs, 0);
            ShowSettingsPage(dialog, settings);
            return TRUE;
        }
        auto* settings = reinterpret_cast<SettingsDialog*>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (!settings) return FALSE;
        if (message == WM_DESTROY) {
            settings->window.languageSettingsPage_ = nullptr;
            settings->window.cacheSettingsPage_ = nullptr;
            settings->window.platformSettingsDialog_ = nullptr;
            settings->window.serverSettingsPage_ = nullptr;
            Stop(settings->window.serverCheckJob_);
        }
        if (message == WM_NOTIFY) {
            const auto& notification = *reinterpret_cast<const NMHDR*>(lParam);
            if (notification.idFrom == IDC_PLATFORM_CHECKLIST && notification.code == LVN_ITEMCHANGED) {
                const auto& item = *reinterpret_cast<const NMLISTVIEW*>(lParam);
                if (!settings->updatingPlatformList && !settings->automaticPlatforms &&
                    ((item.uOldState ^ item.uNewState) & LVIS_STATEIMAGEMASK) && item.iItem >= 0 &&
                    static_cast<size_t>(item.iItem) < settings->platformRows.size()) {
                    auto& codes = settings->manualPlatforms;
                    const auto& code = settings->platformRows[item.iItem];
                    const auto found = std::lower_bound(codes.begin(), codes.end(), code);
                    if (ListView_GetCheckState(notification.hwndFrom, item.iItem)) {
                        if (found == codes.end() || *found != code) codes.insert(found, code);
                    } else if (found != codes.end() && *found == code) {
                        codes.erase(found);
                    }
                    UpdateSettingsApply(dialog, *settings);
                }
                return TRUE;
            }
            if (notification.idFrom == IDC_SETTINGS_TABS && notification.code == TCN_SELCHANGE) {
                ShowSettingsPage(dialog, *settings);
                return TRUE;
            }
        }
        if (message != WM_COMMAND) return FALSE;
        const auto page = settings->pages[1];
        const auto command = LOWORD(wParam);
        if (command >= IDC_SEARCH_APP_TITLE && command <= IDC_SEARCH_USER_APPS && HIWORD(wParam) == BN_CLICKED) {
            UpdateSettingsApply(dialog, *settings);
            return TRUE;
        }
        const bool closeAfterSaving = command == IDOK;
        switch (command) {
        case IDC_BROWSE_FOLDER: {
            wchar_t folder[MAX_PATH] = {};
            GetDlgItemTextW(page, IDC_DOWNLOAD_FOLDER, folder, ARRAYSIZE(folder));
            BROWSEINFOW options = {};
            options.hwndOwner = dialog;
            options.lpszTitle = Tr(L"Выберите папку для загрузок LunaCatalog", L"Choose the LunaCatalog downloads folder");
            options.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
            options.lpfn = SelectFolderStart;
            options.lParam = reinterpret_cast<LPARAM>(folder);
            const auto selection = SHBrowseForFolderW(&options);
            if (selection) {
                if (SHGetPathFromIDListW(selection, folder))
                    SetSettingsFolder(dialog, *settings, folder);
                CoTaskMemFree(selection);
            }
            return TRUE;
        }
        case IDC_PLATFORM_AUTO:
            settings->automaticPlatforms = IsDlgButtonChecked(settings->pages[3], IDC_PLATFORM_AUTO) == BST_CHECKED;
            FillPlatformSettings(*settings);
            UpdateSettingsApply(dialog, *settings);
            return TRUE;
        case IDC_CACHE_OPTIMIZE:
            settings->window.OptimizeCatalogCache();
            return TRUE;
        case IDC_DISTRIBUTION_ACTION:
        case IDC_UI_LANGUAGE:
        case IDC_MENU_LOGO:
        case IDC_CATALOG_LANGUAGE:
        case IDC_DELETE_INSTALLER:
        case IDC_CACHE_CATALOG:
        case IDC_CACHE_ICONS:
        case IDC_CACHE_SCREENSHOTS:
        case IDC_CACHE_DISTRIBUTIONS:
        case IDC_CACHE_COLLECTIONS:
        case IDC_CACHE_USERS:
        case IDC_UPDATE_SOURCE:
        case IDC_UPDATE_AUTO:
            UpdateSettingsApply(dialog, *settings);
            return TRUE;
        case IDC_SERVER_API:
        case IDC_SERVER_WEBSITE:
        case IDC_SERVER_CA_FILE:
        case IDC_SERVER_NATIVE_CA:
        case IDC_SERVER_PROXY_TYPE:
        case IDC_SERVER_PROXY_ADDRESS:
            Stop(settings->window.serverCheckJob_);
            UpdateServerControls(settings->pages[4]);
            SetEnabled(GetDlgItem(settings->pages[4], IDC_SERVER_CHECK), true);
            SetDlgItemTextW(settings->pages[4], IDC_SERVER_STATUS, L"");
            UpdateSettingsApply(dialog, *settings);
            return TRUE;
        case IDC_SERVER_CA_BROWSE: {
            if (IsDlgButtonChecked(settings->pages[4], IDC_SERVER_NATIVE_CA) == BST_CHECKED) return TRUE;
            wchar_t path[2049] = {};
            OPENFILENAMEW options{};
            options.lStructSize = sizeof(options);
            options.hwndOwner = dialog;
            constexpr wchar_t pemFilter[] = L"PEM (*.pem;*.crt;*.cer)\0*.pem;*.crt;*.cer\0";
            constexpr wchar_t allFilesPattern[] = L"\0*.*\0";
            std::wstring filters(pemFilter, ARRAYSIZE(pemFilter) - 1);
            filters += Tr(L"Все файлы (*.*)", L"All files (*.*)");
            filters.append(allFilesPattern, ARRAYSIZE(allFilesPattern) - 1);
            options.lpstrFilter = filters.c_str();
            options.lpstrFile = path;
            options.nMaxFile = ARRAYSIZE(path);
            options.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
            if (GetOpenFileNameW(&options)) SetDlgItemTextW(settings->pages[4], IDC_SERVER_CA_FILE, path);
            return TRUE;
        }
        case IDC_SERVER_CHECK:
            settings->window.CheckSettingsServer(settings->pages[4]);
            return TRUE;
        case IDC_SERVER_DEFAULT:
            SetServerFields(settings->pages[4], ServerConfig{});
            UpdateSettingsApply(dialog, *settings);
            return TRUE;
        case IDC_DEFAULT_FOLDER:
            SetSettingsFolder(dialog, *settings, DefaultDownloadFolder());
            return TRUE;
        case IDOK:
        case IDC_SETTINGS_APPLY: {
            const auto serverPage = settings->pages[4];
            ServerConfig server;
            if (!ReadServerFields(serverPage, server)) {
                TabCtrl_SetCurSel(GetDlgItem(dialog, IDC_SETTINGS_TABS), 4);
                ShowSettingsPage(dialog, *settings);
                SetDlgItemTextW(serverPage, IDC_SERVER_STATUS,
                                Tr(L"Проверьте адреса сервера, сертификаты и прокси (хост:порт).", L"Check server addresses, certificates and proxy (host:port)."));
                return TRUE;
            }
            wchar_t path[MAX_PATH] = {};
            GetDlgItemTextW(page, IDC_DOWNLOAD_FOLDER, path, ARRAYSIZE(path));
            const std::wstring folder = path;
            auto& self = settings->window;
            const auto selected = SendDlgItemMessageW(page, IDC_DISTRIBUTION_ACTION, CB_GETCURSEL, 0, 0);
            if (selected == CB_ERR) return TRUE;
            const auto mode = static_cast<DWORD>(selected);
            const auto action = static_cast<DistributionAction>(mode);
            if (folder != self.downloadFolderPath_) {
                if (!EnsureDownloadFolder(folder)) {
                    MessageBoxW(dialog, Tr(L"Папка загрузок недоступна.", L"The downloads folder is unavailable."), L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                HKEY key = nullptr;
                auto result = RegCreateKeyExW(HKEY_CURRENT_USER, DownloadSettingsKey(), 0, nullptr, 0,
                                              KEY_SET_VALUE, nullptr, &key, nullptr);
                if (result == ERROR_SUCCESS) {
                    result = RegSetValueExW(key, L"DownloadFolder", 0, REG_SZ, reinterpret_cast<const BYTE*>(path),
                                            static_cast<DWORD>((folder.size() + 1) * sizeof(wchar_t)));
                    RegCloseKey(key);
                }
                if (result != ERROR_SUCCESS) {
                    MessageBoxW(dialog, Tr(L"Не удалось сохранить папку загрузок.", L"Could not save the downloads folder."), L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                self.downloadFolderPath_ = folder;
                self.UpdateDownloadButtons();
            }
            if (action != self.distributionAction_) {
                if (!SaveDwordSetting(L"DistributionAction", mode)) {
                    MessageBoxW(dialog, Tr(L"Не удалось сохранить режим обработки дистрибуций.", L"Could not save the distribution handling mode."),
                                L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                self.distributionAction_ = action;
            }
            const bool deleteInstaller = IsDlgButtonChecked(page, IDC_DELETE_INSTALLER) == BST_CHECKED;
            if (deleteInstaller != self.deleteInstaller_) {
                if (!SaveDwordSetting(L"DeleteInstaller", deleteInstaller ? 1 : 0)) {
                    MessageBoxW(dialog, Tr(L"Не удалось сохранить настройку удаления установщика.", L"Could not save the installer cleanup setting."),
                                L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                self.deleteInstaller_ = deleteInstaller;
            }
            const auto cache = SelectedCacheSettings(settings->pages[2]);
            if (CacheSettingsChanged(cache, self.cacheSettings_)) {
                try {
                    SaveCacheSettings(cache);
                    self.cacheSettings_ = cache;
                    self.cacheOpened_ = true;
                } catch (const std::wstring& error) {
                    MessageBoxW(dialog, error.c_str(), L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
            }
            if (PlatformSettingsChanged(*settings)) {
                if (!SavePlatformPreferences(settings->automaticPlatforms, settings->manualPlatforms)) {
                    MessageBoxW(dialog, Tr(L"Не удалось сохранить выбор платформ.", L"Could not save the platform selection."), L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                self.automaticPlatforms_ = settings->automaticPlatforms;
                self.selectedPlatforms_ = self.automaticPlatforms_ ? std::vector<std::wstring>{} :
                                                                      settings->manualPlatforms;
                self.RefreshPlatformViews();
            }
            const bool lunaStoreLogo = SelectedLunaStoreMenuLogo(settings->pages[0], self.menuLogoLunaStore_);
            if (lunaStoreLogo != self.menuLogoLunaStore_) {
                if (!SaveDwordSetting(L"MenuLogo", lunaStoreLogo ? 1 : 0)) {
                    MessageBoxW(dialog, Tr(L"Не удалось сохранить значок индикатора загрузки.", L"Could not save the loading indicator icon."),
                                L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                self.menuLogoLunaStore_ = lunaStoreLogo;
                self.PaintMenuFlagFrame();
            }
            const auto languages = SelectedLanguages(settings->pages[0], self.languagePreferences_);
            if (LanguageSettingsChanged(languages, self.languagePreferences_)) {
                if (!SaveLanguagePreferences(languages)) {
                    MessageBoxW(dialog, Tr(L"Не удалось сохранить языковые настройки.", L"Could not save the language settings."),
                                L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                const bool catalogChanged = languages.catalog != self.languagePreferences_.catalog;
                self.languagePreferences_ = languages;
                if (catalogChanged) self.ReloadCatalog();
            }
            if (!(server == settings->server)) {
                if (!SaveServerConfig(server)) {
                    MessageBoxW(dialog, Tr(L"Не удалось сохранить адрес сервера.", L"Could not save the server address."),
                                L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                settings->server = server;
                SetServerFields(serverPage, server);
                const auto message = server == ActiveServer() ? Tr(L"Настройки сервера сохранены.", L"Server settings saved.") :
                    Tr(L"Настройки сохранены. Перезапустите LunaCatalog.",
                       L"Settings saved. Restart LunaCatalog.");
                SetDlgItemTextW(serverPage, IDC_SERVER_STATUS, message);
                self.Status(message);
            }
            const auto updates = SelectedUpdateSettings(settings->pages[5]);
            if (updates != self.updateSettings_) {
                if (!SaveDwordSetting(L"ClientUpdates", updates)) {
                    MessageBoxW(dialog, Tr(L"Не удалось сохранить настройки обновления.", L"Could not save update settings."),
                                L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                const bool checkNow = (updates & UpdateAutomatic) &&
                    (!(self.updateSettings_ & UpdateAutomatic) || (updates & UpdateGitHub) != (self.updateSettings_ & UpdateGitHub));
                Stop(self.clientUpdateJob_);
                self.updateManual_ = false;
                self.updateSettings_ = updates;
                if (checkNow) PostMessageW(self.window_, WM_COMMAND, CheckUpdatesOnStartup, 0);
            }
            const auto searchFields = SelectedSearchFields(settings->pages[6]);
            if (searchFields != self.searchFields_) {
                if (!SaveDwordSetting(L"SearchFields", searchFields)) {
                    MessageBoxW(dialog, Tr(L"Не удалось сохранить настройки поиска.", L"Could not save search settings."),
                                L"LunaCatalog", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                self.searchFields_ = searchFields;
                if (self.entitySearch_ != SearchKind::Apps) {
                    const auto query = self.entityQuery_;
                    self.ShowEntitySearch(self.entitySearch_, query, self.downloadsVisible_);
                } else if (!self.searchQuery_.empty() && self.loadedCategory_ == 0) {
                    self.ShowFilteredApps();
                }
            }
            UpdateSettingsApply(dialog, *settings);
            if (closeAfterSaving) EndDialog(dialog, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        return FALSE;
    }

    static bool CheckDownloadFolder(const std::wstring& folder, HWND owner) {
        if (!folder.empty() && EnsureDownloadFolder(folder)) return true;
        MessageBoxW(owner, Tr(L"Папка загрузок недоступна. Выберите другую папку в настройках программы.", L"The downloads folder is unavailable. Choose a different folder in Settings."),
                    L"LunaCatalog", MB_OK | MB_ICONWARNING);
        return false;
    }

    void Download(bool startNow = true) {
        if (!CanUseDistributionPicker()) return;
        const auto selected = SelectedDistribution();
        if (!selected || selected->url.empty()) return;
        const auto build = *selected;

        const auto folder = downloadFolderPath_;
        if (startNow && !CheckDownloadFolder(folder, distributionWindow_)) return;

        const int rowIndex = static_cast<int>(downloadEntries_.size());
        DownloadRecord record;
        record.build = build;
        record.name = DistributionApp().title;
        record.folder = folder;
        record.iconUrl = DistributionApp().icon;
        const auto previous = std::find_if(downloadEntries_.begin(), downloadEntries_.end(),
            [&](const DownloadEntry& entry) { return entry.iconUrl == record.iconUrl && entry.icon > 0; });
        const int icon = previous == downloadEntries_.end() ? 0 : previous->icon;
        downloadEntries_.emplace_back(std::move(record));
        downloadEntries_.back().launchRequested = startNow;
        downloadEntries_.back().icon = icon;
        downloadEntries_.back().iconRequested = icon > 0;
        if (!SaveDownloadEntry(downloadEntries_.back())) Status(Tr(L"Не удалось сохранить историю загрузок.", L"Could not save download history."));
        InsertDownloadRow(rowIndex);
        ListView_SetItemState(downloads_, rowIndex, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        DestroyWindow(distributionWindow_);
        if (!downloadsVisible_) Command(Downloads);
        else SetFocus(downloads_);
        ListView_EnsureVisible(downloads_, rowIndex, FALSE);
        if (startNow) StartNextDownload();
    }

    void Notify(const NMHDR& header) {
        if (header.hwndFrom == searchToolbar_ && header.code == TBN_DROPDOWN)
            ShowSearchMenu();
        if (header.hwndFrom == userSearchList_) {
            if (header.code == LVN_ITEMACTIVATE) {
                const auto& activation = reinterpret_cast<const NMITEMACTIVATE&>(header);
                if (activation.iItem >= 0) OpenSearchUser(activation.iItem);
            } else if (header.code == NM_RETURN) {
                OpenSearchUser();
            } else if (header.code == NM_CLICK && StoreCardsView()) {
                const auto& click = reinterpret_cast<const NMITEMACTIVATE&>(header);
                RECT card = {};
                if (click.iItem >= 0 && TileRect(userSearchList_, click.iItem, TilePitchHeight(), card)) {
                    const auto action = TileAction(card);
                    if (PtInRect(&action, click.ptAction)) OpenSearchUser(click.iItem);
                }
            } else if (header.code == LVN_ITEMCHANGED) {
                UpdateCommands();
            }
        }
        if (header.hwndFrom == toolbar_ && header.code == TBN_DROPDOWN) {
            const auto& drop = reinterpret_cast<const NMTOOLBARW&>(header);
            if (drop.iItem == ViewMenu) ShowViewMenu();
            else if (drop.iItem == Back || drop.iItem == Forward) ShowNavigationMenu(drop.iItem);
        }
        if (header.hwndFrom == downloads_) {
            if (header.code == LVN_ITEMCHANGED) UpdateDownloadButtons();
            if (header.code == LVN_ITEMACTIVATE) OpenDownloadDirectory();
            if (header.code == LVN_KEYDOWN && reinterpret_cast<const NMLVKEYDOWN&>(header).wVKey == VK_DELETE)
                RemoveDownloadHistory(false);
            if (header.code == LVN_GETINFOTIPW) {
                auto& tip = reinterpret_cast<NMLVGETINFOTIPW&>(const_cast<NMHDR&>(header));
                if (tip.iItem >= 0 && static_cast<size_t>(tip.iItem) < downloadEntries_.size()) {
                    const auto& entry = downloadEntries_[tip.iItem];
                    const auto& text = !entry.error.empty() ? entry.error : entry.file.empty() ? entry.folder : entry.file;
                    lstrcpynW(tip.pszText, text.c_str(), tip.cchTextMax);
                }
            }
        }
        if (header.hwndFrom == accountTree_ && header.code == TVN_SELCHANGEDW)
            InvalidateRect(pane_, nullptr, FALSE);
        if (header.hwndFrom == tree_ && header.code == TVN_SELCHANGEDW && !fillingTree_) {
            const auto& notification = reinterpret_cast<const NMTREEVIEWW&>(header);
            ActivateCategoryItem(notification.itemNew.hItem);
            RECT row = {};
            if (notification.action == TVC_BYKEYBOARD &&
                TreeView_GetItemRect(tree_, notification.itemNew.hItem, &row, FALSE)) {
                const auto bounds = PaneTreeBounds(tree_);
                OffsetRect(&row, bounds.left, bounds.top);
                if (row.top < 0) SetPaneScroll(paneScroll_ + row.top);
                else if (row.bottom > PaneHeight()) SetPaneScroll(paneScroll_ + row.bottom - PaneHeight());
            }
            InvalidateRect(pane_, nullptr, FALSE);
        }
        if (header.hwndFrom == tiles_ && header.code == NM_CLICK && collectionEditing_ && CanEditCollection()) {
            const auto& click = reinterpret_cast<const NMITEMACTIVATE&>(header);
            for (int i = 0; i < static_cast<int>(collectionApps_.size()); ++i) {
                const auto bounds = CollectionRemoveRect(i);
                if (PtInRect(&bounds, click.ptAction)) {
                    RemoveCollectionApp(i);
                    break;
                }
            }
            return;
        }
        if (header.hwndFrom == tiles_ && header.code == NM_CLICK && StoreCardsView() && ListView_GetView(tiles_) == LV_VIEW_TILE) {
            const auto& click = reinterpret_cast<const NMITEMACTIVATE&>(header);
            RECT card;
            if (click.iItem >= 0 && TileRect(click.iItem, card)) {
                const auto action = TileAction(card);
                if (PtInRect(&action, click.ptAction)) OpenApp(click.iItem);
            }
        }
        if (header.hwndFrom == tiles_ && header.code == LVN_ITEMACTIVATE) {
            const auto& activation = reinterpret_cast<const NMITEMACTIVATE&>(header);
            if (activation.iItem >= 0) OpenApp(activation.iItem);
        }
        if (header.hwndFrom == tiles_ && header.code == LVN_ITEMCHANGED)
            UpdateCommands();
    }

    void ShowViewMenu() {
        RECT button;
        if (!SendMessageW(toolbar_, TB_GETRECT, ViewMenu, reinterpret_cast<LPARAM>(&button))) return;
        MapWindowPoints(toolbar_, nullptr, reinterpret_cast<POINT*>(&button), 2);
        TrackPopupMenu(viewMenu_, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
                       button.left, button.bottom, 0, window_, nullptr);
    }

    void LayoutLoginDialog(HWND dialog) const {
        RECT client = {}, window = {};
        GetClientRect(dialog, &client);
        GetWindowRect(dialog, &window);
        SetWindowPos(dialog, nullptr, 0, 0,
                     window.right - window.left - client.right + Px(230),
                     window.bottom - window.top - client.bottom + Px(194),
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

        const auto place = [&](int id, int x, int y, int width, int height) {
            SetWindowPos(GetDlgItem(dialog, id), nullptr, Px(x), Px(y), Px(width), Px(height),
                         SWP_NOZORDER | SWP_NOACTIVATE);
        };
        place(IDC_ACCOUNT_LOGIN_HEADER, 0, 0, 230, 75);
        place(IDC_ACCOUNT_USERNAME_LABEL, 8, 88, 110, 16);
        place(IDC_ACCOUNT_PASSWORD_LABEL, 8, 113, 110, 16);
        place(IDC_ACCOUNT_CODE_LABEL, 8, 138, 110, 16);
        place(IDC_ACCOUNT_USERNAME, 120, 84, 102, 21);
        place(IDC_ACCOUNT_PASSWORD, 120, 109, 102, 21);
        place(IDC_ACCOUNT_CODE, 120, 134, 62, 21);
        place(IDC_ACCOUNT_STATUS, 8, 158, 214, 1);
        place(IDOK, 68, 164, 74, 22);
        place(IDCANCEL, 148, 164, 74, 22);
    }

    void DrawLoginHeader(HWND dialog, HDC dc, const RECT& bounds) {
        FillRect(dc, &bounds, GetSysColorBrush(COLOR_ACTIVECAPTION));
        const auto resource = FindResourceW(instance_, MAKEINTRESOURCEW(IDR_ACCOUNT_LOGIN_BANNER), RT_RCDATA);
        if (resource) {
            const auto loaded = LoadResource(instance_, resource);
            if (const auto* bytes = static_cast<const char*>(LockResource(loaded))) {
                const auto bitmap = PictureBitmap(std::string(bytes, SizeofResource(instance_, resource)),
                                                  bounds.right - bounds.left, bounds.bottom - bounds.top);
                if (bitmap) {
                    PaintBitmap(dc, bitmap, bounds);
                    DeleteObject(bitmap);
                }
            }
        }

        const auto dialogFont = reinterpret_cast<HFONT>(SendMessageW(dialog, WM_GETFONT, 0, 0));
        LOGFONTW face = {};
        GetObjectW(dialogFont ? dialogFont : GetStockObject(DEFAULT_GUI_FONT), sizeof(face), &face);
        face.lfHeight = -Px(12);
        face.lfWeight = FW_NORMAL;
        const auto subtitleFont = CreateFontIndirectW(&face);
        face.lfHeight = -Px(22);
        face.lfWeight = FW_BOLD;
        const auto titleFont = CreateFontIndirectW(&face);
        const RECT subtitle = {bounds.left + Px(12), bounds.top + Px(15),
                               bounds.left + Px(136), bounds.top + Px(31)};
        const RECT title = {subtitle.left, subtitle.bottom, subtitle.right, bounds.top + Px(58)};
        const auto previousMode = SetBkMode(dc, TRANSPARENT);
        const auto drawLabel = [&](HFONT font, RECT area, const wchar_t* label) {
            RECT shadow = area;
            OffsetRect(&shadow, Px(1), Px(1));
            TextAt(dc, font ? font : dialogFont, RGB(44, 37, 68), shadow, label);
            TextAt(dc, font ? font : dialogFont, RGB(255, 255, 255), area, label);
        };
        drawLabel(subtitleFont, subtitle, Tr(L"Вход в", L"Login to"));
        drawLabel(titleFont, title, L"LunaStore");
        SetBkMode(dc, previousMode);
        if (subtitleFont) DeleteObject(subtitleFont);
        if (titleFont) DeleteObject(titleFont);
    }

    static void SetLoginStatus(HWND dialog, const wchar_t* message) {
        const auto status = GetDlgItem(dialog, IDC_ACCOUNT_STATUS);
        RECT bounds = {};
        GetWindowRect(status, &bounds);
        MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&bounds), 2);

        // Grow the dialog only when a status message needs space.
        RECT text = {0, 0, bounds.right - bounds.left, 0};
        if (*message) {
            const auto dc = GetDC(status);
            if (dc) {
                const auto font = reinterpret_cast<HFONT>(SendMessageW(status, WM_GETFONT, 0, 0));
                const auto previous = font ? SelectObject(dc, font) : nullptr;
                DrawTextW(dc, message, -1, &text, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
                if (previous && previous != HGDI_ERROR) SelectObject(dc, previous);
                ReleaseDC(status, dc);
            }
        }
        const int height = (std::max)(1L, text.bottom - text.top);
        const int change = height - (bounds.bottom - bounds.top);
        if (change) {
            for (const int id : {IDOK, IDCANCEL}) {
                const auto button = GetDlgItem(dialog, id);
                RECT buttonBounds = {};
                GetWindowRect(button, &buttonBounds);
                MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&buttonBounds), 2);
                SetWindowPos(button, nullptr, buttonBounds.left, buttonBounds.top + change, 0, 0,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSIZE);
            }
            RECT windowBounds = {};
            GetWindowRect(dialog, &windowBounds);
            SetWindowPos(dialog, nullptr, 0, 0, windowBounds.right - windowBounds.left,
                         windowBounds.bottom - windowBounds.top + change,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
            SetWindowPos(status, nullptr, 0, 0, bounds.right - bounds.left, height,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
        }
        SetWindowTextW(status, message);
        ShowWindow(status, *message ? SW_SHOWNA : SW_HIDE);
    }

    void DrawAccountHeader(HWND dialog, HDC dc, const RECT& bounds) {
        const auto target = accountHeaderBuffer_.Begin(dc, bounds);
        DrawCatalogBanner(target, bounds);
        SetBkMode(target, TRANSPARENT);

        const int maxSize = (std::min)(Px(72), static_cast<int>(bounds.bottom - bounds.top) - Px(16));
        const int size = MulDiv(maxSize, 95, 100);
        const int avatarX = bounds.left + Px(24);
        const int avatarY = bounds.top + (bounds.bottom - bounds.top - size) / 2;
        const RECT avatar = {avatarX, avatarY, avatarX + size, avatarY + size};
        FillRect(target, &avatar, GetSysColorBrush(COLOR_WINDOW));
        if (accountDialogAvatar_) PaintBitmap(target, accountDialogAvatar_, avatar);

        const int labelX = avatar.right + Px(14);
        const int right = bounds.right - Px(14);
        const auto color = CatalogBannerText();
        const auto dialogFont = reinterpret_cast<HFONT>(SendMessageW(dialog, WM_GETFONT, 0, 0));
        LOGFONTW face = {};
        GetObjectW(dialogFont ? dialogFont : GetStockObject(DEFAULT_GUI_FONT), sizeof(face), &face);
        face.lfHeight = -Px(18);
        const auto labelFont = CreateFontIndirectW(&face);
        face.lfHeight = -Px(30);
        face.lfWeight = FW_BOLD;
        const auto nameFont = CreateFontIndirectW(&face);
        TextAt(target, labelFont ? labelFont : dialogFont, color,
               RECT{labelX, avatarY, right, avatarY + Px(25)}, Tr(L"Вы вошли как", L"Signed in as"));
        const auto name = accountName_.empty() ? Tr(L"Аккаунт LunaStore", L"LunaStore account") : accountName_;
        TextAt(target, nameFont ? nameFont : dialogFont, color,
               RECT{labelX, avatarY + Px(23), right, avatar.bottom + Px(4)}, name);
        if (labelFont) DeleteObject(labelFont);
        if (nameFont) DeleteObject(nameFont);
        accountHeaderBuffer_.End(dc, target, bounds, 255);
    }

    void LoadAccountHeader(HWND dialog) {
        accountHeaderDialog_ = dialog;
        EnableWindow(GetDlgItem(dialog, IDOK), FALSE);
        StartAccountRead<AccountIdentity>(
            [](AccountSession& session, const Transfer& transfer) {
                return Store().Identity(session, transfer);
            },
            [this, dialog](AccountIdentity identity, const std::wstring& error) {
                if (!identity.name.empty()) accountName_ = std::move(identity.name);
                if (accountHeaderDialog_ != dialog) return;
                EnableWindow(GetDlgItem(dialog, IDOK), accountSession_ ? TRUE : FALSE);
                const auto header = GetDlgItem(dialog, IDC_ACCOUNT_HEADER);
                InvalidateRect(header, nullptr, FALSE);
                if (!error.empty()) {
                    if (!accountSession_) SetDlgItemTextW(dialog, IDC_ACCOUNT_STATUS, error.c_str());
                    return;
                }
                if (!IsServerHttpUrl(identity.avatar, ActiveServer())) return;
                Start<std::string>(accountAvatarJob_,
                    [this, url = std::move(identity.avatar)](const Transfer& transfer) {
                        return LoadCatalogImage(url, false, transfer);
                    },
                    [this, dialog, header](std::string bytes, const std::wstring& imageError) {
                        if (accountHeaderDialog_ != dialog || !imageError.empty() || bytes.empty()) return;
                        accountDialogAvatar_ = PictureBitmap(bytes, Px(72), Px(72));
                        InvalidateRect(header, nullptr, FALSE);
                    });
            });
    }

    void ClearAccountHeader() {
        accountHeaderDialog_ = nullptr;
        Stop(accountAvatarJob_);
        if (accountDialogAvatar_) DeleteObject(accountDialogAvatar_);
        accountDialogAvatar_ = nullptr;
    }

    static INT_PTR CALLBACK AccountDispatch(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_INITDIALOG) {
            auto& self = *reinterpret_cast<Window*>(lParam);
            SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(&self));
            if (GetDlgItem(dialog, IDC_ACCOUNT_HEADER)) {
                SetWindowTextW(dialog, Tr(L"Аккаунт LunaStore", L"LunaStore account"));
                SetDlgItemTextW(dialog, IDOK, Tr(L"Выйти", L"Sign out"));
                SetDlgItemTextW(dialog, IDCANCEL, Tr(L"Закрыть", L"Close"));
                SetDlgItemTextW(dialog, IDC_ACCOUNT_STATUS, self.accountRestoreError_.c_str());
                self.LoadAccountHeader(dialog);
            } else if (!self.accountSession_.refresh.empty()) {
                SetWindowTextW(dialog, Tr(L"Аккаунт LunaStore", L"LunaStore account"));
                const std::wstring title = self.accountSession_
                    ? (self.accountName_.empty() ? std::wstring(Tr(L"Вход выполнен", L"Signed in")) :
                       Tr(L"Вы вошли как ", L"Signed in as ") + self.accountName_)
                    : Tr(L"Сохранённая сессия LunaStore", L"Saved LunaStore session");
                SetDlgItemTextW(dialog, IDC_ACCOUNT_NAME, title.c_str());
                SetDlgItemTextW(dialog, IDC_ACCOUNT_RETRY, Tr(L"Повторить вход", L"Restore sign-in"));
                ShowWindow(GetDlgItem(dialog, IDC_ACCOUNT_RETRY), self.accountSession_ ? SW_HIDE : SW_SHOW);
                SetDlgItemTextW(dialog, IDC_ACCOUNT_STATUS, self.accountRestoreError_.c_str());
                SetDlgItemTextW(dialog, IDOK, Tr(L"Выйти", L"Sign out"));
                SetDlgItemTextW(dialog, IDCANCEL, Tr(L"Закрыть", L"Close"));
            } else {
                SetWindowTextW(dialog, Tr(L"Вход в LunaStore", L"Sign in to LunaStore"));
                SetDlgItemTextW(dialog, IDC_ACCOUNT_USERNAME_LABEL, Tr(L"Имя пользователя", L"Username"));
                SetDlgItemTextW(dialog, IDC_ACCOUNT_PASSWORD_LABEL, Tr(L"Пароль", L"Password"));
                SetDlgItemTextW(dialog, IDC_ACCOUNT_CODE_LABEL, Tr(L"Код 2FA (если есть)", L"2FA code (if enabled)"));
                SetDlgItemTextW(dialog, IDOK, Tr(L"Войти", L"Sign in"));
                SetDlgItemTextW(dialog, IDCANCEL, Tr(L"Отмена", L"Cancel"));
                SendDlgItemMessageW(dialog, IDC_ACCOUNT_USERNAME, EM_SETLIMITTEXT, 256, 0);
                SendDlgItemMessageW(dialog, IDC_ACCOUNT_PASSWORD, EM_SETLIMITTEXT, 1024, 0);
                SendDlgItemMessageW(dialog, IDC_ACCOUNT_CODE, EM_SETLIMITTEXT, 6, 0);
                self.LayoutLoginDialog(dialog);
                ShowWindow(GetDlgItem(dialog, IDC_ACCOUNT_STATUS), SW_HIDE);
            }
            return TRUE;
        }
        auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (!self) return FALSE;
        if (message == WM_DRAWITEM && wParam == IDC_ACCOUNT_LOGIN_HEADER) {
            const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            self->DrawLoginHeader(dialog, item.hDC, item.rcItem);
            return TRUE;
        }
        if (message == WM_DRAWITEM && wParam == IDC_ACCOUNT_HEADER) {
            const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            self->DrawAccountHeader(dialog, item.hDC, item.rcItem);
            return TRUE;
        }
        if (message == WM_DESTROY && self->accountHeaderDialog_ == dialog) {
            self->ClearAccountHeader();
            return FALSE;
        }
        if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wParam) == IDCANCEL)) {
            if (!self->accountJob_ || (self->accountHeaderDialog_ == dialog &&
                                      IsWindowEnabled(GetDlgItem(dialog, IDCANCEL))))
                EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        if (message != WM_COMMAND) return FALSE;
        const int command = LOWORD(wParam);
        if (command != IDOK && command != IDC_ACCOUNT_RETRY) return FALSE;
        if (!self->accountJob_) {
            if (command == IDC_ACCOUNT_RETRY) self->RestoreAccount(dialog);
            else if (self->accountHeaderDialog_ == dialog) {
                if (self->accountSession_) self->SignOut(dialog);
            } else if (!self->accountSession_.refresh.empty()) self->SignOut(dialog);
            else self->SignIn(dialog);
        }
        return TRUE;
    }

    static void SetAccountBusy(HWND dialog, bool busy) {
        for (const int id : {IDOK, IDCANCEL, IDC_ACCOUNT_USERNAME, IDC_ACCOUNT_PASSWORD, IDC_ACCOUNT_CODE, IDC_ACCOUNT_RETRY}) {
            if (const auto control = GetDlgItem(dialog, id)) SetEnabled(control, !busy);
        }
    }

    static std::wstring ControlText(HWND control) {
        std::wstring text(GetWindowTextLengthW(control) + 1, L'\0');
        const auto length = GetWindowTextW(control, &text[0], static_cast<int>(text.size()));
        text.resize(length);
        return text;
    }

    void RestoreAccount(HWND dialog = nullptr) {
        struct Result {
            AccountSession session;
            std::wstring name, message;
        };
        if (dialog) {
            SetAccountBusy(dialog, true);
            SetDlgItemTextW(dialog, IDC_ACCOUNT_STATUS, Tr(L"Восстановление входа…", L"Restoring sign-in…"));
        }
        Start<Result>(accountJob_,
            [](const Transfer& transfer) {
                Result result;
                {
                    const SavedAccountLock lock(transfer.stop);
                    const auto refresh = ReadSavedRefreshToken();
                    if (refresh.empty()) return result;
                    result.session.refresh = refresh;
                    try {
                        result.session = Store().RefreshSession(refresh, transfer);
                    } catch (const std::wstring& error) {
                        result.message = error;
                        return result;
                    }
                    if (!result.session) {
                        result.message = Tr(L"Сессия истекла. Войдите в аккаунт снова.",
                                            L"Your session expired. Sign in again.");
                        if (!DeleteSavedRefreshToken()) result.message = AccountSaveError();
                        return result;
                    }
                    if (!SaveRefreshToken(result.session.refresh)) {
                        DeleteSavedRefreshToken();
                        result.message = AccountSaveError();
                    }
                }
                try {
                    result.name = Store().AccountName(result.session, transfer);
                } catch (const std::wstring&) {
                    // The restored tokens can still be used if the profile request failed.
                }
                return result;
            },
            [this, dialog](Result result, const std::wstring& error) {
                if (error.empty()) {
                    accountSession_ = std::move(result.session);
                    accountProfileId_ = 0;
                    accountName_ = std::move(result.name);
                    ResetReviewEditor();
                }
                accountRestoreError_ = error.empty() ? std::move(result.message) : error;
                if (dialog) {
                    if (accountSession_ || accountSession_.refresh.empty()) EndDialog(dialog, IDOK);
                    else {
                        SetAccountBusy(dialog, false);
                        SetDlgItemTextW(dialog, IDC_ACCOUNT_STATUS, accountRestoreError_.c_str());
                        SetFocus(GetDlgItem(dialog, IDC_ACCOUNT_RETRY));
                    }
                }
                if (!accountRestoreError_.empty()) Status(accountRestoreError_);
            });
    }

    void SignIn(HWND dialog) {
        const auto username = ControlText(GetDlgItem(dialog, IDC_ACCOUNT_USERNAME));
        auto password = ControlText(GetDlgItem(dialog, IDC_ACCOUNT_PASSWORD));
        auto code = ControlText(GetDlgItem(dialog, IDC_ACCOUNT_CODE));
        if (username.empty() || password.empty()) {
            SetLoginStatus(dialog, Tr(L"Введите имя пользователя и пароль.", L"Enter your username and password."));
            SetFocus(GetDlgItem(dialog, username.empty() ? IDC_ACCOUNT_USERNAME : IDC_ACCOUNT_PASSWORD));
            return;
        }
        if (!code.empty() && (code.size() != 6 || code.find_first_not_of(L"0123456789") != std::wstring::npos)) {
            SetLoginStatus(dialog, Tr(L"Код должен состоять из шести цифр.", L"Enter a six-digit code."));
            SetFocus(GetDlgItem(dialog, IDC_ACCOUNT_CODE));
            return;
        }

        SetAccountBusy(dialog, true);
        SetLoginStatus(dialog, Tr(L"Вход в аккаунт…", L"Signing in…"));
        using Attempt = std::pair<LoginResult, bool>;
        Start<Attempt>(accountJob_,
            [username, password = std::move(password), code = std::move(code)](const Transfer& transfer) {
                const SavedAccountLock lock(transfer.stop);
                auto result = Store().SignIn(username, password, code, transfer);
                const bool saved = !result.session || SaveRefreshToken(result.session.refresh);
                return Attempt{std::move(result), saved};
            },
            [this, dialog, username](Attempt attempt, const std::wstring& error) {
                auto& result = attempt.first;
                const bool saved = attempt.second;
                using State = LoginResult::State;
                if (error.empty() && result.state == State::SignedIn) {
                    accountSession_ = std::move(result.session);
                    accountProfileId_ = 0;
                    accountName_ = username;
                    ResetReviewEditor();
                    accountRestoreError_ = saved ? L"" : AccountSaveError();
                    SetDlgItemTextW(dialog, IDC_ACCOUNT_PASSWORD, L"");
                    SetDlgItemTextW(dialog, IDC_ACCOUNT_CODE, L"");
                    EndDialog(dialog, IDOK);
                    Status(saved ? Tr(L"Выполнен вход в LunaStore.", L"Signed in to LunaStore.") :
                                   AccountSaveError());
                    return;
                }
                SetAccountBusy(dialog, false);
                const wchar_t* message = error.c_str();
                int focus = IDC_ACCOUNT_PASSWORD;
                if (error.empty()) {
                    switch (result.state) {
                    case State::CodeRequired:
                        message = Tr(L"Введите код из приложения 2FA.", L"Enter the code from your authenticator app.");
                        focus = IDC_ACCOUNT_CODE;
                        break;
                    case State::InvalidCredentials:
                        message = Tr(L"Проверьте имя пользователя, пароль и код 2FA.",
                                     L"Check your username, password and 2FA code.");
                        if (GetWindowTextLengthW(GetDlgItem(dialog, IDC_ACCOUNT_CODE))) focus = IDC_ACCOUNT_CODE;
                        break;
                    case State::RateLimited:
                        message = Tr(L"Слишком много попыток. Попробуйте позже.", L"Too many attempts. Try again later.");
                        break;
                    default:
                        message = Tr(L"Не удалось войти в LunaStore.", L"Could not sign in to LunaStore.");
                        break;
                    }
                }
                SetLoginStatus(dialog, message);
                const auto edit = GetDlgItem(dialog, focus);
                SetFocus(edit);
                SendMessageW(edit, EM_SETSEL, 0, -1);
            });
    }

    void SignOut(HWND dialog) {
        SetAccountBusy(dialog, true);
        SetDlgItemTextW(dialog, IDC_ACCOUNT_STATUS, Tr(L"Выход из аккаунта…", L"Signing out…"));
        Start<std::wstring>(accountJob_,
            [refresh = accountSession_.refresh](const Transfer& transfer) {
                {
                    const SavedAccountLock lock(transfer.stop);
                    if (!DeleteSavedRefreshToken())
                        throw std::wstring(Tr(L"Не удалось удалить сохранённый токен. Попробуйте снова.",
                                              L"Could not delete the saved token. Try again."));
                }
                try {
                    Store().SignOut(refresh, transfer);
                } catch (const std::wstring&) {
                    return std::wstring(Tr(L"Вход на этом компьютере удалён. Сервер не подтвердил выход.",
                                           L"Sign-in was cleared on this computer. The server did not confirm sign-out."));
                }
                return std::wstring{};
            },
            [this, dialog](std::wstring warning, const std::wstring& error) {
                if (!error.empty()) {
                    SetAccountBusy(dialog, false);
                    SetDlgItemTextW(dialog, IDC_ACCOUNT_STATUS, error.c_str());
                    SetFocus(GetDlgItem(dialog, IDOK));
                    return;
                }
                accountSession_ = {};
                const bool wasShowingNotifications = notificationsVisible_;
                CloseNotifications();
                if (collectionsVisible_ && !collectionsOwner_) {
                    collectionFromOverview_ = false;
                    BackFromCollections();
                }
                accountProfileId_ = 0;
                accountName_.clear();
                accountRestoreError_.clear();
                ownReviews_.clear();
                ResetReviewEditor();
                if (wasShowingNotifications) Layout();
                EndDialog(dialog, IDOK);
                Status(warning.empty() ? Tr(L"Выполнен выход из LunaStore.", L"Signed out of LunaStore.") : warning);
            });
    }

    const Review* OwnReview() const {
        const auto published = std::find_if(app_.reviews.begin(), app_.reviews.end(), [this](const Review& review) {
            return !accountName_.empty() && _wcsicmp(review.author.c_str(), accountName_.c_str()) == 0;
        });
        const auto saved = ownReviews_.find(app_.id);
        if (saved != ownReviews_.end() && (published == app_.reviews.end() ||
            (saved->second.pending && (saved->second.rating != published->rating ||
                                       saved->second.text != published->text))))
            return &saved->second;
        return published == app_.reviews.end() ? nullptr : &*published;
    }

    void ResetReviewEditor() {
        ResetAppLike();
        if (!accountSession_ && collectionOwnerChecked_) {
            collectionOwned_ = collectionOwnerChecked_ = collectionEditing_ = false;
            InvalidateRect(tiles_, nullptr, FALSE);
        }
        reviewDraftDirty_ = false;
        reviewMessage_.clear();
        SyncReviewEditor();
        UpdatePaneLayout();
        if (home_ && !detail_ && !downloadsVisible_) InvalidateRect(pageHeading_, nullptr, FALSE);
        if (ShowingDetails()) LayoutDetailPage();
    }

    void SyncReviewEditor() {
        if (!reviewText_) return;
        if (!reviewDraftDirty_) {
            const auto* review = accountSession_ ? OwnReview() : nullptr;
            reviewRating_ = review ? review->rating : 0;
            settingReviewText_ = true;
            ChangeText(reviewText_, review ? EditLines(review->text) : std::wstring{});
            settingReviewText_ = false;
            InvalidateDetailControl(reviewStars_);
            InvalidateDetailControl(reviewText_);
        }
        UpdateReviewCommands();
    }

    void UpdateReviewCommands() {
        if (!reviewStars_) return;
        const bool editing = accountSession_ && !accountJob_;
        const bool canSave = editing && app_.allowReviews;
        SetEnabled(reviewStars_, canSave);
        SetEnabled(reviewText_, canSave);
        SetEnabled(reviewSave_, canSave && reviewRating_ > 0);
        SetEnabled(reviewDelete_, editing && OwnReview());
        SetEnabled(reviewSignIn_, !accountJob_);
    }

    void MarkReviewEdited() {
        reviewDraftDirty_ = true;
        reviewMessage_.clear();
        InvalidateReviewForm();
    }

    void InvalidateReviewForm() {
        RECT client = {};
        GetClientRect(detailPanel_, &client);
        const RECT region = {0, ratingTop_, client.right, reviewsTop_};
        InvalidateDetailCanvas(&region);
    }

    void SelectReviewRating(int rating) {
        if (!IsWindowEnabled(reviewStars_)) return;
        reviewRating_ = (std::max)(1, (std::min)(5, rating));
        MarkReviewEdited();
        SyncReviewEditor();
        InvalidateDetailControl(reviewStars_);
    }

    void SubmitReview(bool remove) {
        if (!ShowingApplication() || !HasReviewSection() || !accountSession_ || accountJob_) return;
        const int id = app_.id;
        const int rating = reviewRating_;
        if (remove) {
            if (!OwnReview()) return;
            if (MessageBoxW(window_, Tr(L"Удалить ваш отзыв об этом приложении?", L"Delete your review of this application?"),
                            Tr(L"Удаление отзыва", L"Delete review"), MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES)
                return;
        } else if (!app_.allowReviews || rating < 1 || rating > 5) {
            return;
        }

        struct Result {
            AccountSession session;
            Review review;
            bool deleted = false, saved = true;
            std::wstring error;
        };
        reviewMessage_ = remove ? Tr(L"Удаление отзыва…", L"Deleting your review…") :
                                  Tr(L"Сохранение отзыва…", L"Saving your review…");
        Start<Result>(accountJob_,
            [id, rating, remove, text = ControlText(reviewText_),
             session = accountSession_](const Transfer& transfer) {
                Result result;
                result.session = session;
                const SavedAccountLock lock(transfer.stop);
                try {
                    const Store store;
                    if (remove) result.deleted = store.DeleteReview(id, result.session, transfer);
                    else result.review = store.SaveReview(id, rating, text, result.session, transfer);
                } catch (const std::wstring& error) {
                    result.error = error;
                } catch (const std::exception&) {
                    result.error = Tr(L"Не удалось прочитать ответ LunaStore.", L"Could not read the LunaStore response.");
                }
                result.saved = PersistUpdatedSession(session, result.session);
                return result;
            },
            [this, id, remove](Result result, const std::wstring& error) {
                if (error.empty()) {
                    accountSession_ = std::move(result.session);
                    if (!result.saved) accountRestoreError_ = AccountSaveError();
                    if (!accountSession_) {
                        accountProfileId_ = 0;
                        accountName_.clear();
                        ownReviews_.clear();
                        ResetReviewEditor();
                    }
                }
                const bool current = ShowingApplication() && app_.id == id;
                if (!error.empty() || !result.error.empty()) {
                    const auto& message = error.empty() ? result.error : error;
                    if (current) reviewMessage_ = message;
                    else Status(message);
                    SyncReviewEditor();
                    if (current) InvalidateReviewForm();
                    return;
                }
                const bool pending = result.review.pending;
                if (remove) {
                    ownReviews_.erase(id);
                    if (current && !accountName_.empty()) {
                        const auto own = [&](const Review& review) {
                            return _wcsicmp(review.author.c_str(), accountName_.c_str()) == 0;
                        };
                        app_.reviews.erase(std::remove_if(app_.reviews.begin(), app_.reviews.end(), own),
                                           app_.reviews.end());
                    }
                } else {
                    ownReviews_[id] = std::move(result.review);
                }
                if (current) {
                    reviewDraftDirty_ = false;
                    if (remove)
                        reviewMessage_ = result.deleted ? Tr(L"Отзыв удалён.", L"Review deleted.") :
                                                         Tr(L"У вас нет отзыва об этом приложении.", L"You have no review for this application.");
                    else
                        reviewMessage_ = pending ? Tr(L"Отзыв сохранён и ожидает модерации.", L"Your review was saved and is awaiting moderation.") :
                                                   Tr(L"Отзыв сохранён.", L"Review saved.");
                    SyncReviewEditor();
                    LoadDetails();
                } else {
                    SyncReviewEditor();
                }
                if (!result.saved) Status(AccountSaveError());
            });
        SyncReviewEditor();
        InvalidateReviewForm();
    }


    static bool PersistUpdatedSession(const AccountSession& oldSession, const AccountSession& session) {
        if (session.refresh == oldSession.refresh || ReadSavedRefreshToken() != oldSession.refresh) return true;
        if (session.refresh.empty()) return DeleteSavedRefreshToken();
        if (SaveRefreshToken(session.refresh)) return true;
        DeleteSavedRefreshToken();
        return false;
    }

    struct CollectionPicker {
        Window& window;
        int app;
        std::vector<UserCollection> collections;
        std::vector<int> savedIds;
        bool busy = false;

        bool IsSaved(int row) const {
            if (row < 0 || static_cast<size_t>(row) >= collections.size()) return false;
            return std::find(savedIds.begin(), savedIds.end(), collections[row].id) != savedIds.end();
        }
    };

    static INT_PTR CALLBACK CollectionPickerDispatch(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_INITDIALOG) {
            auto* picker = reinterpret_cast<CollectionPicker*>(lParam);
            SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(picker));
            picker->window.LoadCollectionPicker(dialog, *picker);
            return TRUE;
        }
        auto* picker = reinterpret_cast<CollectionPicker*>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (!picker) return FALSE;
        if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wParam) == IDCANCEL)) {
            if (!picker->busy) EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        if (message == WM_COMMAND && LOWORD(wParam) == IDOK) {
            if (!picker->busy) picker->window.SaveCollectionPicker(dialog, *picker);
            return TRUE;
        }
        return FALSE;
    }

    void LoadCollectionPicker(HWND dialog, CollectionPicker& picker) {
        SetWindowTextW(dialog, Tr(L"Добавить в коллекции", L"Add to collections"));
        SetDlgItemTextW(dialog, IDOK, Tr(L"Сохранить", L"Save"));
        SetDlgItemTextW(dialog, IDCANCEL, Tr(L"Отмена", L"Cancel"));
        SetDlgItemTextW(dialog, IDC_COLLECTION_STATUS, Tr(L"Загрузка коллекций…", L"Loading collections…"));
        const auto list = GetDlgItem(dialog, IDC_COLLECTION_LIST);
        ListView_SetExtendedListViewStyle(list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        RECT client = {};
        GetClientRect(list, &client);
        AddColumn(list, 0, L"", 1);
        ListView_SetColumnWidth(list, 0, client.right - GetSystemMetrics(SM_CXVSCROLL));
        EnableWindow(GetDlgItem(dialog, IDOK), FALSE);
        picker.busy = true;
        struct PickerData {
            std::vector<UserCollection> collections;
            AppCollectionMembership membership;
            int owner = 0;
        };
        StartAccountRead<PickerData>(
            [app = picker.app, language = languagePreferences_.catalog, profile = accountProfileId_]
            (AccountSession& session, const Transfer& transfer) {
                const Store store(language);
                const int owner = profile > 0 ? profile : store.CollectionOwner(session, transfer);
                auto collections = LoadOwnerCollections(language, owner, true, false, session, transfer);
                auto membership = store.CollectionMembership(app, session, transfer);
                return PickerData{std::move(collections), std::move(membership), owner};
            },
            [this, dialog, list, &picker](PickerData result, const std::wstring& error) {
                if (!IsWindow(dialog)) return;
                if (error.empty() && accountSession_) accountProfileId_ = result.owner;
                picker.busy = false;
                picker.collections = std::move(result.collections);
                picker.savedIds = std::move(result.membership.collectionIds);
                for (const auto& item : picker.collections) {
                    if (item.isSystem && result.membership.liked &&
                        std::find(picker.savedIds.begin(), picker.savedIds.end(), item.id) == picker.savedIds.end())
                        picker.savedIds.push_back(item.id);
                }
                for (int i = 0; i < static_cast<int>(picker.collections.size()); ++i) {
                    const auto& item = picker.collections[i];
                    InsertRow(list, i, item.isPublic ? item.title : item.title + Tr(L" (закрытая)", L" (private)"));
                    if (picker.IsSaved(i)) ListView_SetCheckState(list, i, TRUE);
                }
                SetDlgItemTextW(dialog, IDC_COLLECTION_STATUS, !error.empty() ? error.c_str() :
                    picker.collections.empty() ? Tr(L"У вас пока нет коллекций.", L"You have no collections yet.") :
                    Tr(L"Отметьте коллекции, в которых должно быть приложение.",
                       L"Check the collections that should contain this application."));
                EnableWindow(GetDlgItem(dialog, IDOK), !picker.collections.empty());
            });
    }

    void SaveCollectionPicker(HWND dialog, CollectionPicker& picker) {
        const auto list = GetDlgItem(dialog, IDC_COLLECTION_LIST);
        struct Change {
            int id;
            bool add, isSystem;
        };
        std::vector<Change> changes;
        for (int i = 0; i < static_cast<int>(picker.collections.size()); ++i) {
            const bool checked = ListView_GetCheckState(list, i) != FALSE;
            const auto& collection = picker.collections[i];
            if (checked != picker.IsSaved(i)) changes.push_back({collection.id, checked, collection.isSystem});
        }
        if (changes.empty()) {
            EndDialog(dialog, IDCANCEL);
            return;
        }
        struct Result {
            std::vector<Change> applied;
            std::wstring error;
        };
        picker.busy = true;
        EnableWindow(list, FALSE);
        EnableWindow(GetDlgItem(dialog, IDOK), FALSE);
        EnableWindow(GetDlgItem(dialog, IDCANCEL), FALSE);
        SetDlgItemTextW(dialog, IDC_COLLECTION_STATUS, Tr(L"Сохранение…", L"Saving…"));
        StartAccountRead<Result>(
            [app = picker.app, changes = std::move(changes)](AccountSession& session, const Transfer& transfer) {
                Result result;
                const Store store;
                for (const auto& change : changes) {
                    try {
                        if (change.add) store.AddToCollection(app, change.isSystem ? 0 : change.id, session, transfer);
                        else if (change.isSystem) store.RemoveAppLike(app, session, transfer);
                        else store.RemoveFromCollection(change.id, app, session, transfer);
                        result.applied.push_back(change);
                    } catch (const std::wstring& error) {
                        result.error = error;
                        break;
                    }
                }
                if (!result.applied.empty()) InvalidateCachedCollections();
                return result;
            },
            [dialog, list, &picker](Result result, const std::wstring& error) {
                if (!IsWindow(dialog)) return;
                picker.busy = false;
                const auto& message = error.empty() ? result.error : error;
                if (message.empty()) {
                    EndDialog(dialog, IDOK);
                    return;
                }
                for (const auto& change : result.applied) {
                    if (change.add) picker.savedIds.push_back(change.id);
                    else picker.savedIds.erase(std::remove(picker.savedIds.begin(), picker.savedIds.end(), change.id),
                                               picker.savedIds.end());
                }
                EnableWindow(list, TRUE);
                EnableWindow(GetDlgItem(dialog, IDOK), TRUE);
                EnableWindow(GetDlgItem(dialog, IDCANCEL), TRUE);
                SetDlgItemTextW(dialog, IDC_COLLECTION_STATUS, message.c_str());
            });
    }

    void UpdateAppLikeButton() {
        ChangeText(detailAddCollection_, appLikeKnown_ && appLiked_ ? Tr(L"Убрать", L"Remove") :
                                                                   Tr(L"Добавить", L"Add"));
        detailAddCollectionSnapshot_.Invalidate();
        InvalidateDetailControl(detailAddCollection_);
    }

    void ResetAppLike() {
        ++appLikeGeneration_;
        appLikeLookupAttempted_ = appLikeKnown_ = appLiked_ = false;
        UpdateAppLikeButton();
    }

    void LoadAppLike() {
        if (!ShowingApplication() || app_.id <= 0 || !accountSession_ || accountJob_) return;
        appLikeLookupAttempted_ = true;
        const auto generation = appLikeGeneration_;
        StartAccountRead<bool>(
            [app = app_.id](AccountSession& session, const Transfer& transfer) {
                return Store().CollectionMembership(app, session, transfer).liked;
            },
            [this, generation](bool liked, const std::wstring& error) {
                if (generation != appLikeGeneration_) return;
                if (error.empty()) {
                    appLiked_ = liked;
                    appLikeKnown_ = true;
                    UpdateAppLikeButton();
                } else if (ShowingApplication()) {
                    Status(error);
                }
            });
    }

    void AddAppToCollections(bool choose) {
        if (!ShowingApplication() || app_.id <= 0 || accountJob_) return;
        if (!accountSession_) Command(Account);
        if (!accountSession_ || accountJob_ || !ShowingApplication()) return;
        if (choose) {
            CollectionPicker picker{*this, app_.id, {}, {}, false};
            const auto outcome = DialogBoxParamW(instance_, MAKEINTRESOURCEW(IDD_COLLECTION_PICKER), window_,
                                                CollectionPickerDispatch, reinterpret_cast<LPARAM>(&picker));
            ResetAppLike();
            if (outcome == IDOK)
                Status(Tr(L"Изменения в коллекциях сохранены.", L"Collection changes saved."));
            return;
        }
        if (!appLikeKnown_) {
            LoadAppLike();
            return;
        }
        const bool remove = appLiked_;
        const auto generation = appLikeGeneration_;
        StartAccountRead<bool>(
            [app = app_.id, remove](AccountSession& session, const Transfer& transfer) {
                const Store store;
                if (remove) store.RemoveAppLike(app, session, transfer);
                else store.AddToCollection(app, 0, session, transfer);
                InvalidateCachedCollections();
                return true;
            },
            [this, generation, remove](bool, const std::wstring& error) {
                if (error.empty() && generation == appLikeGeneration_) {
                    appLiked_ = !remove;
                    UpdateAppLikeButton();
                }
                Status(!error.empty() ? error : remove ?
                    Tr(L"Приложение убрано из «Понравившихся».", L"Application removed from Liked apps.") :
                    Tr(L"Приложение добавлено в «Понравившиеся».", L"Application added to Liked apps."));
            });
    }

    void OpenMyProfile() {
        if (!accountSession_) Command(Account);
        if (!accountSession_ || accountJob_) return;
        Start<int>(accountJob_,
            [session = accountSession_](const Transfer& transfer) {
                return Store().AccountProfileId(session, transfer);
            },
            [this](int id, const std::wstring& error) {
                if (!error.empty()) Status(error);
                else if (id > 0) {
                    accountProfileId_ = id;
                    ShowUserProfile(id, accountName_);
                }
            });
    }

    void OpenHelp() {
        wchar_t module[MAX_PATH] = {};
        const auto length = GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
        if (length && length < ARRAYSIZE(module)) {
            std::wstring path(module, length);
            path.resize(path.find_last_of(L'\\') + 1);
            const auto directory = path;
            path += std::wstring(L"LunaCatalog-") + Locale(InterfaceLanguage()).code + L".chm";
            if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
                path = directory + L"LunaCatalog-en.chm";
            if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                if (!htmlHelp_) {
                    wchar_t systemDirectory[MAX_PATH] = {};
                    const auto size = GetSystemDirectoryW(systemDirectory, ARRAYSIZE(systemDirectory));
                    if (size && size < ARRAYSIZE(systemDirectory)) {
                        const auto libraryPath = std::wstring(systemDirectory, size) + L"\\hhctrl.ocx";
                        const auto library = LoadLibraryW(libraryPath.c_str());
                        if (library) {
                            const auto symbol = GetProcAddress(library, "HtmlHelpW");
                            static_assert(sizeof(htmlHelp_) == sizeof(symbol), "Win32 function pointer size");
                            memcpy(&htmlHelp_, &symbol, sizeof(htmlHelp_));
                            if (!htmlHelp_) FreeLibrary(library);
                        }
                    }
                }
                if (htmlHelp_ && htmlHelp_(window_, path.c_str(), HH_DISPLAY_TOC, 0)) return;
            }
        }
        MessageBoxW(window_,
                    Tr(L"Не удалось открыть справку. Проверьте наличие файла справки рядом с LunaCatalog.exe и компонентов HTML Help в Windows.",
                       L"Could not open Help. Check that the help file is next to LunaCatalog.exe and Windows HTML Help is available."),
                    L"LunaCatalog", MB_OK | MB_ICONWARNING);
    }

    void Command(int command) {
        switch (command) {
        case Home:
            ShowHome();
            break;
        case Downloads: {
            NavigationChange navigation(*this);
            SetDownloadsVisible(!downloadsVisible_);
            break;
        }
        case DownloadHistoryMenu: {
            RECT button = {};
            SendMessageW(downloadActions_, TB_GETRECT, DownloadHistoryMenu, reinterpret_cast<LPARAM>(&button));
            POINT point = {button.left, button.top};
            ClientToScreen(downloadActions_, &point);
            ShowDownloadHistoryMenu(point);
            break;
        }
        case DownloadHistoryRemove:
        case DownloadHistoryClear:
            RemoveDownloadHistory(command == DownloadHistoryClear);
            break;
        case CheckUpdates:
        case CheckUpdatesOnStartup:
            CheckForClientUpdate(command == CheckUpdates);
            break;
        case Settings: {
            SettingsDialog settings{*this};
            if (DialogBoxParamW(instance_, MAKEINTRESOURCEW(IDD_SETTINGS), window_, SettingsDispatch,
                                reinterpret_cast<LPARAM>(&settings)) == -1)
                Status(Tr(L"Не удалось открыть настройки программы.", L"Could not open Settings."));
            break;
        }
        case DownloadPause:
            ToggleDownloadPause();
            break;
        case DownloadStart:
            RequestQueuedDownloads();
            break;
        case DownloadFolder:
            OpenDownloadDirectory();
            break;
        case DownloadStop:
        case DownloadRetry:
            ManageDownload(command);
            break;
        case Back:
            NavigateHistory(false);
            break;
        case Forward:
            NavigateHistory(true);
            break;
        case Up: {
            NavigationChange navigation(*this);
            if (downloadsVisible_) {
                Command(Downloads);
            } else if (ShowingEntitySearch()) {
                ShowHome();
            } else if (notificationsVisible_) {
                CloseNotifications();
                Layout();
                UpdateCommands();
                SetFocus(ShowingDetails() ? detailPanel_ : home_ ? homePanel_ : tiles_);
            } else if (collectionsVisible_) {
                BackFromCollections();
            } else if (profileId_) {
                if (!BackFromUserProfile()) {
                    if (home_) ShowHome();
                    else SelectCategory(categoryId_);
                }
            } else if (addonsParent_.id) {
                if (detail_) {
                    ShowAddons(addonsParent_);
                } else {
                    auto parent = std::move(addonsParent_);
                    addonsParent_ = {};
                    OpenDetails(parent);
                }
            } else if (home_) {
                ShowHome();
            } else if (detail_) {
                SelectCategory(categoryId_);
                SetFocus(tiles_);
            } else if (categoryId_) {
                TreeView_SelectItem(tree_, TreeView_GetRoot(tree_));
            } else {
                ShowHome();
            }
            break;
        }
        case CatalogIcons: SetCatalogView(CatalogView::Icons); break;
        case CatalogList: SetCatalogView(CatalogView::List); break;
        case CatalogDetails: SetCatalogView(CatalogView::Details); break;
        case CatalogDetailsLarge: SetCatalogView(CatalogView::DetailsLarge); break;
        case ExplorerTiles: SetCatalogView(CatalogView::Tiles); break;
        case StoreCards: SetCatalogView(CatalogView::Cards); break;
        case ViewMenu:
            ShowViewMenu();
            break;
        case Refresh:
            if (!platformJob_) LoadPlatforms();
            LoadCategories();
            if (downloadsVisible_) {
                InvalidateRect(downloads_, nullptr, FALSE);
                UpdateDownloadButtons();
            }
            else if (ShowingEntitySearch()) {
                if (entitySearch_ == SearchKind::Users) publishedSearchApps_.reset();
                const auto query = entityQuery_;
                ShowEntitySearch(entitySearch_, query, false, true);
            }
            else if (notificationsVisible_) {
                if (!notificationsError_.empty()) LoadNotificationPage();
                else ShowNotifications();
            }
            else if (selectedCollection_.id) {
                if (!collectionEditing_ || !accountJob_) ShowCollection(selectedCollection_);
            }
            else if (collectionsVisible_) ShowCollections(collectionsOwner_, true);
            else if (profileId_) ShowUserProfile(profileId_, profile_.name);
            else if (detail_) {
                ResetAppLike();
                LoadDetails(true);
            }
            else if (addonsParent_.id) ShowAddons(addonsParent_);
            else if (home_) LoadHome();
            else LoadApps(true);
            break;
        case Open:
            if (ShowingEntitySearch()) OpenSearchUser();
            else if (home_ && !detail_ && !downloadsVisible_) OpenHomeEntry(homeFocus_);
            else OpenApp();
            break;
        case AppAddons:
            if (ShowingApplication()) {
                if (app_.parentAppId > 0) OpenParentApplication();
                else ShowAddons(app_);
            }
            break;
        case Install:
            ChooseDistribution();
            break;
        case OpenInLunaStore:
            OpenWebUrl(PageLunaStoreLink());
            break;
        case DeveloperSite:
            if (ShowingApplication()) OpenWebUrl(app_.developerSite);
            break;
        case Save:
            Download();
            break;
        case CancelDownload:
            CancelActiveDownload();
            break;
        case ToggleCategories:
            sidebarVisible_ = !sidebarVisible_;
            CheckMenuItem(viewMenu_, ToggleCategories, MF_BYCOMMAND | (sidebarVisible_ ? MF_CHECKED : MF_UNCHECKED));
            SendMessageW(toolbar_, TB_CHECKBUTTON, ToggleCategories, MAKELPARAM(sidebarVisible_, 0));
            Layout();
            break;
        case ReviewStars:
            SelectReviewRating(reviewRating_ ? reviewRating_ : 1);
            break;
        case ReviewSave:
            SubmitReview(false);
            break;
        case ReviewDelete:
            SubmitReview(true);
            break;
        case ReviewSignIn:
            Command(Account);
            break;
        case MyProfile:
            OpenMyProfile();
            break;
        case Notifications:
            ShowNotifications();
            break;
        case Collections:
            ShowCollections(0);
            break;
        case AddDefaultCollection:
        case PickCollections:
            AddAppToCollections(command == PickCollections);
            break;
        case Account:
            if (accountJob_) {
                Status(Tr(L"Восстановление входа…", L"Restoring sign-in…"));
                break;
            }
            DialogBoxParamW(instance_, MAKEINTRESOURCEW(accountSession_ ? IDD_ACCOUNT_ACTIVE :
                                accountSession_.refresh.empty() ? IDD_ACCOUNT_LOGIN : IDD_ACCOUNT_SESSION),
                            window_, AccountDispatch, reinterpret_cast<LPARAM>(this));
            break;
        case HelpContents:
            OpenHelp();
            break;
        case About:
            ShellAboutW(window_, L"LunaCatalog " LUNACATALOG_VERSION_TEXT,
                        Tr(L"Клиент каталога LunaStore для Windows XP", L"LunaStore catalog client for Windows XP"),
                        windowIcon_);
            break;
        case Exit:
            SendMessageW(window_, WM_CLOSE, 0, 0);
            break;
        }
    }

    HINSTANCE instance_;
    decltype(&HtmlHelpW) htmlHelp_ = nullptr;
    LanguagePreferences languagePreferences_;
    HWND languageSettingsPage_ = nullptr;
    Job* languagesJob_ = nullptr;
    std::vector<CatalogLanguage> verifiedCatalogLanguages_;
    HWND window_ = nullptr, pane_ = nullptr, paneBar_ = nullptr, treeViewport_ = nullptr;
    PaintBuffer mainBuffer_, paneBuffer_, layerBuffer_, homeBuffer_, distributionBuffer_, distributionWindowBuffer_;
    PaintBuffer downloadActionsBuffer_;
    std::vector<std::vector<RGBQUAD>> disabledDownloadIcons_;
    ShellPane shellPane_;
    COLORREF catalogAccent_ = CLR_INVALID;
    HMENU viewMenu_ = nullptr, appContextMenu_ = nullptr, historyContextMenu_ = nullptr;
    HBRUSH menuBackground_ = nullptr;
    HBITMAP menuFlag_ = nullptr;
    int menuFlagFrame_ = 0;
    bool menuLogoLunaStore_ = false, menuFlagAnimating_ = false, paintingMenu_ = false;
    RECT menuTexture_ = {};
    int menuTextureWidth_ = 0;
    COLORREF toolbarDivider_[2] = {};
    HICON windowIcon_ = nullptr, smallWindowIcon_ = nullptr;
    HWND toolbar_ = nullptr, rebar_ = nullptr;
    HWND searchLabel_ = nullptr, searchEdit_ = nullptr, searchToolbar_ = nullptr;
    PaintBuffer catalogCardBuffer_;
    HWND userSearchList_ = nullptr, userSearchMessage_ = nullptr;
    HIMAGELIST userSearchImages_ = nullptr;
    int userSearchFallback_ = -1, userSearchViewWidth_ = -1;
    CatalogIconList userSmallIcons_, userLargeDetailsIcons_;
    SearchKind entitySearch_ = SearchKind::Apps;
    std::wstring entityQuery_;
    Job* entitySearchJob_ = nullptr;
    Job* userSearchIconJob_ = nullptr;
    std::vector<UserSearchResult> userSearchResults_;
    HWND queueDistribution_ = nullptr;
    HWND save_ = nullptr, status_ = nullptr, tree_ = nullptr, tiles_ = nullptr;
    HWND statusProgress_ = nullptr;
    bool statusProgressVisible_ = false, statusProgressMarquee_ = false;
    int statusProgressPercent_ = -1;
    DWORD downloadCompletedAt_ = 0;
    HWND distributionWindow_ = nullptr, versions_ = nullptr, placeholder_ = nullptr;
    unsigned appLikeGeneration_ = 0;
    bool appLikeLookupAttempted_ = false, appLikeKnown_ = false, appLiked_ = false;
    HWND detailAddCollection_ = nullptr, detailPickCollections_ = nullptr;
    PaintSnapshot detailAddCollectionSnapshot_, detailPickCollectionsSnapshot_;
    HWND detailPanel_ = nullptr, detailBar_ = nullptr, detailInstall_ = nullptr;
    HWND reviewStars_ = nullptr, reviewText_ = nullptr, reviewSave_ = nullptr, reviewDelete_ = nullptr, reviewSignIn_ = nullptr;
    HWND paneInstall_ = nullptr, paneWebsite_ = nullptr, paneLunaStore_ = nullptr, paneAddons_ = nullptr, preview_ = nullptr;
    HWND hotActionLink_ = nullptr;
    HBITMAP paneLunaStoreLogo_ = nullptr;
    HICON paneInstallIcon_ = nullptr, paneWebsiteIcon_ = nullptr, paneAddonsIcon_ = nullptr;
    PaintSnapshot detailInstallSnapshot_, detailAllAddonsSnapshot_;
    HWND hotPaneLink_ = nullptr;
    PaintSnapshot reviewStarsSnapshot_, reviewSaveSnapshot_, reviewDeleteSnapshot_;
    PaneDetailsMeasure paneDetailsMeasures_[2];
    HBITMAP installArrow_ = nullptr;
    SIZE installArrowSize_ = {};
    HICON installArrowIcon_ = nullptr, reviewDeleteIcon_ = nullptr;
    int removeIconIndex_ = -1;
    HMODULE richEdit_ = nullptr;
    mutable DetailTextBlock descriptionPreview_;
    HBITMAP appIcon_ = nullptr, previewImage_ = nullptr;
    std::vector<HBITMAP> screenshots_;
    std::vector<RECT> screenshotRects_;
    DetailTextSection detailText_[3] = {
        {Tr(L"Дополнительная информация", L"Additional information"), 0, {}},
        {Tr(L"Системные требования", L"System requirements"), 0, {}},
        {Tr(L"Платформы", L"Platforms"), 0, {}}
    };
    Job* appIconJob_ = nullptr;
    HWND detailAllAddons_ = nullptr;
    Job* detailAddonIconsJob_ = nullptr;
    std::vector<App> detailAddons_;
    std::vector<HBITMAP> detailAddonIcons_;
    std::vector<RECT> detailAddonRects_;
    int detailAddonsTop_ = 0, detailAllAddonsY_ = 0;
    Job* screenshotJob_ = nullptr;
    Job* previewJob_ = nullptr;
    struct DetailBand {
        PaintBuffer buffer;
        RECT rect = {};
        ULONGLONG used = 0;
    };
    DetailBand detailBands_[8];
    PaintBuffer detailFrame_;
    ULONGLONG detailBandUse_ = 0;
    HWND detailInput_ = nullptr, detailHotControl_ = nullptr, detailPressedControl_ = nullptr;
    HWND reviewTips_ = nullptr;
    HWND measuringDetail_ = nullptr;
    int requestedDetailHeight_ = 0;
    int detailScroll_ = 0, detailHeight_ = 0, detailWheel_ = 0;
    int descriptionWidth_ = -1;
    int screenshotsTop_ = 0, ratingTop_ = 0, reviewsTop_ = 0;
    std::vector<RECT> badgeRects_;
    std::vector<RECT> reviewRects_;
    int reviewRating_ = 0, reviewRatingX_ = 0, reviewRatingY_ = 0, reviewFormY_ = 0;
    bool reviewDraftDirty_ = false, settingReviewText_ = false;
    std::wstring reviewMessage_;
    size_t nextScreenshot_ = 0;
    int paintedPageActionRows_ = 0;
    int paintedCategoryId_ = -1, paintedAccountCommand_ = 0;
    HFONT font_ = nullptr, bold_ = nullptr, titleFont_ = nullptr;
    HFONT notificationFont_ = nullptr;
    HFONT underline_ = nullptr, boldUnderline_ = nullptr, ratingFont_ = nullptr;
    HBITMAP ratingStars_ = nullptr;
    HTREEITEM hotCategory_ = nullptr;
    HTHEME sidebarTheme_ = nullptr, treeTheme_ = nullptr;
    HBITMAP bannerBitmap_ = nullptr;
    PaneSlide accountSlide_, categorySlide_, detailSlide_;
    RECT paintedAccount_ = {};
    HWND accountViewport_ = nullptr, accountTree_ = nullptr;
    HTREEITEM hotAccountItem_ = nullptr;
    HBITMAP paneAccountIcons_ = nullptr;
    PaneGroup hotGroup_ = PaneGroup::None, pressedGroup_ = PaneGroup::None;
    MARGINS panePadding_ = {}, bodyPadding_ = {};
    int headerHeight_ = 25;
    HIMAGELIST searchImages_ = nullptr, hotSearchImages_ = nullptr;
    CatalogView catalogView_ = CatalogView::Tiles;
    int catalogListWheel_ = 0, catalogDetailsWidth_ = -1;
    CatalogIconList smallCatalogIcons_, largeDetailsIcons_;
    HIMAGELIST imageList_ = nullptr, folderImages_ = nullptr, toolbarImages_ = nullptr, hotToolbarImages_ = nullptr;
    int dpi_ = 96;
    int layoutWidth_ = -1, layoutHeight_ = -1;
    int contentBottom_ = 0, paneWidth_ = 0;
    int paneContentHeight_ = 0, paneScroll_ = 0, paneWheel_ = 0, paneLayoutHeight_ = 0;
    RECT paintedCategory_ = {}, paintedDetails_ = {};
    BYTE categoryOpacity_ = 255, detailOpacity_ = 255;
    bool categoryAnimating_ = false;
    int detailTitleHeight_ = 0, detailTextGap_ = 0, detailBodyHeight_ = 0;
    std::wstring detailTitle_, detailDescription_;
    Store store_;
    std::vector<std::unique_ptr<Job>> jobs_;
    Job* categoryJob_ = nullptr;
    Job* browseJob_ = nullptr;
    Job* clientUpdateJob_ = nullptr;
    Job* updateDownloadJob_ = nullptr;
    DownloadedClientUpdate pendingUpdate_;
    bool updateClosing_ = false;
    DWORD updateSettings_ = 0;
    bool updateManual_ = false;
    Job* accountJob_ = nullptr;
    Job* accountAvatarJob_ = nullptr;
    HWND accountHeaderDialog_ = nullptr;
    HBITMAP accountDialogAvatar_ = nullptr;
    PaintBuffer accountHeaderBuffer_;
    AccountSession accountSession_;
    std::wstring accountName_, accountRestoreError_;
    int accountProfileId_ = 0;
    std::unordered_map<int, Review> ownReviews_;
    Job* platformJob_ = nullptr;
    HWND platformSettingsDialog_ = nullptr, serverSettingsPage_ = nullptr;
    Job* serverCheckJob_ = nullptr;
    bool automaticPlatforms_ = true;
    Platform systemPlatform_;
    std::wstring detectedPlatformCode_;
    std::vector<Platform> availablePlatforms_;
    std::vector<std::wstring> selectedPlatforms_;
    Job* tileIconWarmupJob_ = nullptr;
    Job* cacheOptimizeJob_ = nullptr;
    Job* cacheMaintenanceJob_ = nullptr;
    HWND cacheSettingsPage_ = nullptr;
    CacheSettings cacheSettings_;
    std::wstring cacheOptimizationMessage_, cacheOptimizationProgress_;
    std::mutex cacheOptimizationMutex_;
    bool cacheOpened_ = false;
    Job* iconBatchJob_ = nullptr;
    Job* categoryIconJob_ = nullptr;
    Job* bannerJob_ = nullptr;
    Handle downloadRunning_{CreateEventW(nullptr, TRUE, TRUE, nullptr)};
    bool downloadPaused_ = false;
    int downloadPauseIcon_ = I_IMAGENONE, downloadResumeIcon_ = I_IMAGENONE;
    Job* downloadJob_ = nullptr;
    Job* distributionJob_ = nullptr;
    Handle distributionProcess_;
    InstallerCleanup installerCleanup_;
    std::deque<DistributionLaunch> distributionLaunches_;
    bool launchingDistribution_ = false;
    DistributionAction distributionAction_ = DistributionAction::UseType;
    bool deleteInstaller_ = false;
    Job* homeJob_ = nullptr;
    Job* homeImageJob_ = nullptr;
    HWND pageHeading_ = nullptr;
    HWND homePanel_ = nullptr, homeScrollbar_ = nullptr;
    HWND downloadsPanel_ = nullptr, downloads_ = nullptr;
    HWND downloadActions_ = nullptr;
    HIMAGELIST downloadImages_ = nullptr;
    HTHEME downloadProgressTheme_ = nullptr, downloadActionsTheme_ = nullptr;
    Job* downloadIconJob_ = nullptr;
    LONG shownDownloadPercent_ = -1;
    std::wstring downloadFolderPath_;
    std::vector<HomeSection> homeSections_;
    std::vector<HomeEntry> homeEntries_;
    std::vector<DownloadEntry> downloadEntries_;
    std::wstring homeMessage_;
    int homeFocus_ = -1, homePressed_ = -1;
    int homeScroll_ = 0, homeHeight_ = 0, homeWheel_ = 0, nextHomeImage_ = 0, activeDownload_ = -1;
    LONG shownDownloadKiB_ = -1;
    bool inSizeMove_ = false, resizedInSizeMove_ = false;
    int downloadActionsWidth_ = -1;
    bool home_ = true, downloadsVisible_ = false;
    std::vector<Category> categories_;
    Page<App> apps_;
    std::vector<App> catalogApps_;
    std::unordered_set<int> legacyCategoryRefreshes_;
    DWORD searchFields_ = DefaultSearchFields;
    std::shared_ptr<const std::vector<std::pair<int, std::wstring>>> publishedSearchApps_;
    std::unordered_map<int, std::wstring> searchableReviews_;
    std::wstring searchQuery_;
    bool catalogSloganColumn_ = false;
    std::vector<Distribution> builds_, distributionBuilds_;
    bool detailNotesLoaded_ = false;
    App distributionApp_;
    std::wstring distributionMessage_;
    Job* distributionListJob_ = nullptr;
    Job* distributionIconJob_ = nullptr;
    HBITMAP distributionIcon_ = nullptr;
    bool distributionForDetail_ = false;
    std::vector<DistributionRow> distributionRows_;
    int distributionSelection_ = -1, distributionSortColumn_ = 0, distributionWheel_ = 0;
    int distributionMeasuredWidth_ = -1;
    bool distributionAscending_ = true;
    std::vector<HTREEITEM> categoryRows_;
    App app_;
    bool notificationsVisible_ = false, notificationsLoading_ = false, notificationsReturnToDetail_ = false;
    unsigned notificationsGeneration_ = 0;
    int notificationsReturnScroll_ = 0, notificationsNextPage_ = 0;
    std::vector<AccountNotification> notifications_;
    std::vector<NotificationRow> notificationRows_;
    std::wstring notificationsError_;
    bool collectionsVisible_ = false, collectionsLoading_ = false, collectionsReturnToDetail_ = false;
    unsigned collectionsGeneration_ = 0;
    int collectionsOwner_ = 0, collectionsReturnScroll_ = 0;
    std::wstring collectionsError_;
    std::vector<UserCollection> userCollections_;
    UserCollection selectedCollection_;
    bool collectionOwned_ = false, collectionOwnerChecked_ = false, collectionEditing_ = false;
    std::vector<App> collectionApps_;
    int collectionAppsTop_ = 0;
    std::vector<RECT> collectionRects_;
    Job* collectionsJob_ = nullptr;
    Job* collectionIconJob_ = nullptr;
    std::vector<HBITMAP> collectionIcons_;
    bool collectionFromOverview_ = false;
    int collectionOverviewScroll_ = 0;
    int profileId_ = 0, profileDescriptionBottom_ = 0, profileReturnScroll_ = 0;
    bool profileFromApp_ = false;
    UserProfile profile_;
    std::wstring profileError_;
    std::vector<ProfileRow> profileRows_;
    HBITMAP profileAvatar_ = nullptr;
    Job* profileJob_ = nullptr;
    Job* profileAvatarJob_ = nullptr;
    Job* profileIconJob_ = nullptr;
    std::vector<HBITMAP> profileIcons_;
    RECT publisherLinkBounds_ = {};
    App addonsParent_;
    int categoryId_ = 0, loadedCategory_ = -1, tileHeight_ = -1;
    int tileColumns_ = -1;
    std::vector<NavigationPage> backHistory_, forwardHistory_;
    bool navigationInProgress_ = false;
    size_t iconCursor_ = 0, categoryIconCursor_ = 0;
    std::unordered_map<std::wstring, int> tileIconIndices_;
    int retainedTileImages_ = 0;
    bool fillingTree_ = false, detail_ = false, downloadCanceled_ = false;
    bool sidebarVisible_ = true;
    bool paneAnimation_ = true;
    bool highContrast_ = false, classicPane_ = false;
    std::wstring overlay_, statusText_, displayedStatus_, categoryError_, bannerUrl_;
};


}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    const INITCOMMONCONTROLSEX controls = {sizeof(controls), ICC_TREEVIEW_CLASSES |
                                           ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_COOL_CLASSES | ICC_PROGRESS_CLASS | ICC_TAB_CLASSES};
    InitCommonControlsEx(&controls);
    const auto ole = OleInitialize(nullptr);
    Gdiplus::GdiplusStartupInput graphics;
    ULONG_PTR token = 0;
    Gdiplus::GdiplusStartup(&token, &graphics, nullptr);

    int result = 1;
    try {
        const auto languages = ReadLanguagePreferences();
        SetInterfaceLanguage(languages.ui);
        ActiveServer();
        Window client(instance, languages);
        const auto window = client.Create(show);
        if (window) {
            ACCEL keys[] = {{FVIRTKEY, VK_F1, HelpContents}, {FVIRTKEY, VK_F5, Refresh}, {FVIRTKEY | FALT, VK_LEFT, Back},
                            {FVIRTKEY | FALT, VK_RIGHT, Forward}};
            const auto accelerators = CreateAcceleratorTableW(keys, ARRAYSIZE(keys));
            MSG message = {};
            BOOL received;
            while ((received = GetMessageW(&message, nullptr, 0, 0)) > 0) {
                if (client.RouteContentWheel(message) || client.RouteDistributionKeys(message)) continue;
                if (TranslateAcceleratorW(window, accelerators, &message)) continue;
                if (message.message == WM_KEYDOWN && message.wParam == VK_TAB &&
                    IsDialogMessageW(window, &message)) continue;
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            result = received == 0 ? static_cast<int>(message.wParam) : 1;
            DestroyAcceleratorTable(accelerators);
        }
    } catch (const std::wstring& message) {
        MessageBoxW(nullptr, message.c_str(), L"LunaCatalog", MB_OK | MB_ICONERROR);
    }
    if (token) Gdiplus::GdiplusShutdown(token);
    if (SUCCEEDED(ole)) OleUninitialize();
    return result;
}
