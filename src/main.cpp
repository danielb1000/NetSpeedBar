#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <shellapi.h>
#include <commctrl.h>
#include <uiautomation.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kAppName[]        = L"NetSpeedBar";
constexpr wchar_t kHostClass[]      = L"NetSpeedBarHost";
constexpr wchar_t kWidgetClass[]    = L"NetSpeedBarWidget";
constexpr wchar_t kCardClass[]      = L"NetSpeedBarCard";
constexpr wchar_t kRegKey[]         = L"Software\\NetSpeedBar";
constexpr wchar_t kRunRegKey[]      = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kMutexName[]      = L"Local\\NetSpeedBar_SingleInstance";

constexpr size_t kHistoryMax        = 120;
constexpr UINT WM_TRAYICON          = WM_APP + 10;
constexpr UINT WM_REFRESH_LAYOUT    = WM_APP + 11;
constexpr UINT_PTR kTimerSample     = 1;
constexpr UINT_PTR kTimerLayout     = 2;
constexpr UINT kTrayIconId          = 1;

enum MenuCmd : UINT {
    IDM_UNIT_BYTES = 1001,
    IDM_UNIT_BITS,
    IDM_SHOW_RAM,
    IDM_RAM_PERCENT,
    IDM_RAM_GB,
    IDM_POS_LEFT_BATTERY,
    IDM_POS_NEXT_TRAY,
    IDM_ALL_MONITORS,
    IDM_COLORED_ARROWS,
    IDM_SHOW_TRAY,
    IDM_AUTOSTART,
    IDM_RESET_TOTALS,
    IDM_EXIT,
};

enum class PosMode : DWORD {
    LeftOfBatteryHub = 0,
    NextToTray       = 1,
};

enum class RamMode : DWORD {
    Percent = 0,
    UsedGB  = 1,
};

struct Settings {
    bool unitBits       = false;
    bool showRam        = true;
    RamMode ramMode     = RamMode::Percent;
    PosMode posMode     = PosMode::LeftOfBatteryHub;
    bool allMonitors    = true;
    bool coloredArrows  = true;
    bool showTrayIcon   = true;
};

struct NetStats {
    double downBps         = 0.0;
    double upBps           = 0.0;
    uint64_t totalDown     = 0;
    uint64_t totalUp       = 0;
    std::wstring adapter;
    bool hasData           = false;
    DWORD ramPercent       = 0;
    uint64_t ramUsedBytes  = 0;
    uint64_t ramTotalBytes = 0;
    bool hasRam            = false;
};

struct PrevSample {
    ULONG64 inOctets  = 0;
    ULONG64 outOctets = 0;
    bool seen         = false;
};

struct HistorySample {
    double downBps = 0.0;
    double upBps   = 0.0;
    double ramPct  = 0.0;
};

struct BarWidget {
    HWND bar          = nullptr;
    HWND wnd          = nullptr;
    HWND tooltip      = nullptr;
    bool primary      = false;
    int dpi           = 96;
    SIZE size         = {};
    SIZE lastPlacedSz = {};
    POINT lastPos     = { INT_MIN, INT_MIN };
    int lastBarH      = 0;
    bool visible      = false;
    bool hover        = false;
};

struct SecondarySpan {
    HWND bar          = nullptr;
    bool measured     = false;
    bool rtl          = false;
    bool hasClock     = false;
    int clockLeft     = 0;
    int clockRight    = 0;
    bool hasWidgets   = false;
    RECT widgets      = {};
    bool hasTasks     = false;
    int tasksRight    = 0;
    bool hasRtlTasks  = false;
    int rtlTasksLeft  = 0;
};

HINSTANCE g_inst                 = nullptr;
HWND g_hostWnd                   = nullptr;
HWND g_cardWnd                   = nullptr;
HWND g_cardAnchorWnd             = nullptr;
UINT g_taskbarCreatedMsg         = 0;
bool g_lightTheme                = false;
bool g_trayAdded                 = false;
bool g_cardVisible               = false;
ULONGLONG g_cardClosedTick       = 0;
std::vector<BarWidget> g_widgets;

SRWLOCK g_spanLock               = SRWLOCK_INIT;
std::vector<SecondarySpan> g_secSpans;
HANDLE g_uiaThread               = nullptr;
HANDLE g_uiaWake                 = nullptr;
volatile LONG g_uiaStop          = 0;

Settings g_settings;
NetStats g_stats;
std::deque<HistorySample> g_history;
std::unordered_map<UINT64, PrevSample> g_prevIf;
LARGE_INTEGER g_qpcFreq          = {};
LARGE_INTEGER g_lastQpc          = {};
bool g_hasLastQpc                = false;

ComPtr<ID2D1Factory> g_d2dFactory;
ComPtr<IDWriteFactory> g_dwFactory;
ComPtr<ID2D1DCRenderTarget> g_dcTarget;
ComPtr<IDWriteTextFormat> g_textFmt;
ComPtr<IDWriteTextFormat> g_cardTitleFmt;
ComPtr<IDWriteTextFormat> g_cardSmallFmt;
ComPtr<IDWriteTypography> g_tabularTypo;
int g_cachedFmtDpi               = 0;

int Px(int dp, int dpi = 96) {
    return MulDiv(dp, dpi > 0 ? dpi : 96, 96);
}

DWORD ReadRegDword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD fallback) {
    DWORD val = 0;
    DWORD sz = sizeof(val);
    if (RegGetValueW(root, subkey, name, RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val;
    }
    return fallback;
}

void WriteRegDword(const wchar_t* name, DWORD val) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, name, REG_DWORD, &val, sizeof(val));
}

void LoadSettings() {
    g_settings.unitBits      = ReadRegDword(HKEY_CURRENT_USER, kRegKey, L"UnitBits", 0) != 0;
    g_settings.showRam       = ReadRegDword(HKEY_CURRENT_USER, kRegKey, L"ShowRam", 1) != 0;
    DWORD rm                 = ReadRegDword(HKEY_CURRENT_USER, kRegKey, L"RamMode", 0);
    g_settings.ramMode       = (rm == 1) ? RamMode::UsedGB : RamMode::Percent;
    DWORD pm                 = ReadRegDword(HKEY_CURRENT_USER, kRegKey, L"PosMode", 0);
    g_settings.posMode       = (pm == 1) ? PosMode::NextToTray : PosMode::LeftOfBatteryHub;
    g_settings.allMonitors   = ReadRegDword(HKEY_CURRENT_USER, kRegKey, L"AllMonitors", 1) != 0;
    g_settings.coloredArrows = ReadRegDword(HKEY_CURRENT_USER, kRegKey, L"ColoredArrows", 1) != 0;
    g_settings.showTrayIcon  = ReadRegDword(HKEY_CURRENT_USER, kRegKey, L"ShowTrayIcon", 1) != 0;
}

bool IsAutostartEnabled() {
    wchar_t buf[MAX_PATH] = {};
    DWORD sz = sizeof(buf);
    return RegGetValueW(HKEY_CURRENT_USER, kRunRegKey, kAppName, RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS;
}

void SetAutostart(bool enable) {
    if (enable) {
        wchar_t exePath[MAX_PATH] = {};
        DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::wstring quoted = L"\"" + std::wstring(exePath) + L"\"";
            RegSetKeyValueW(HKEY_CURRENT_USER, kRunRegKey, kAppName, REG_SZ,
                            quoted.c_str(), static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunRegKey, kAppName);
    }
}

void RefreshTheme() {
    DWORD light = ReadRegDword(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"SystemUsesLightTheme",
        0);
    g_lightTheme = (light != 0);
}

std::wstring FormatRate(double bytesPerSec, bool bitsMode) {
    wchar_t buf[32] = {};
    if (bitsMode) {
        double bps = std::max(0.0, bytesPerSec * 8.0);
        double kbps = bps / 1000.0;
        if (kbps < 10.0)       swprintf_s(buf, L"%.1f Kbps", kbps);
        else if (kbps < 1000.0) swprintf_s(buf, L"%.0f Kbps", kbps);
        else {
            double mbps = kbps / 1000.0;
            if (mbps < 100.0)       swprintf_s(buf, L"%.1f Mbps", mbps);
            else if (mbps < 1000.0) swprintf_s(buf, L"%.0f Mbps", mbps);
            else                    swprintf_s(buf, L"%.2f Gbps", mbps / 1000.0);
        }
    } else {
        double b = std::max(0.0, bytesPerSec);
        double kb = b / 1024.0;
        if (kb < 10.0)         swprintf_s(buf, L"%.1f KB/s", kb);
        else if (kb < 1000.0)  swprintf_s(buf, L"%.0f KB/s", kb);
        else {
            double mb = kb / 1024.0;
            if (mb < 100.0)        swprintf_s(buf, L"%.1f MB/s", mb);
            else if (mb < 1000.0)  swprintf_s(buf, L"%.0f MB/s", mb);
            else                   swprintf_s(buf, L"%.2f GB/s", mb / 1024.0);
        }
    }
    return buf;
}

std::wstring FormatTotalBytes(uint64_t bytes) {
    wchar_t buf[32] = {};
    double d = static_cast<double>(bytes);
    if (d < 1024.0) {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (d < 1024.0 * 1024.0) {
        swprintf_s(buf, L"%.1f KB", d / 1024.0);
    } else if (d < 1024.0 * 1024.0 * 1024.0) {
        swprintf_s(buf, L"%.1f MB", d / (1024.0 * 1024.0));
    } else {
        swprintf_s(buf, L"%.2f GB", d / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

void SampleNetwork() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    double elapsed = 1.0;
    if (g_hasLastQpc && g_qpcFreq.QuadPart > 0) {
        elapsed = static_cast<double>(now.QuadPart - g_lastQpc.QuadPart) / static_cast<double>(g_qpcFreq.QuadPart);
        if (elapsed < 0.1) elapsed = 0.1;
    }
    g_lastQpc = now;
    g_hasLastQpc = true;

    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR || !table) return;

    auto collect = [&](bool requireConnector) {
        ULONG64 dInTotal = 0, dOutTotal = 0, bestT = 0;
        std::wstring bestName;
        std::unordered_map<UINT64, PrevSample> mapOut;
        mapOut.reserve(table->NumEntries);
        size_t matched = 0;

        for (ULONG i = 0; i < table->NumEntries; ++i) {
            const MIB_IF_ROW2& row = table->Table[i];
            if (row.OperStatus != IfOperStatusUp) continue;
            if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK || row.Type == IF_TYPE_TUNNEL) continue;
            if (row.InterfaceAndOperStatusFlags.FilterInterface) continue;
            if (requireConnector && !row.InterfaceAndOperStatusFlags.ConnectorPresent) continue;

            ++matched;
            UINT64 luid = row.InterfaceLuid.Value;
            mapOut[luid] = PrevSample{ row.InOctets, row.OutOctets, true };

            auto it = g_prevIf.find(luid);
            if (it != g_prevIf.end() && it->second.seen) {
                ULONG64 dIn  = (row.InOctets  >= it->second.inOctets)  ? (row.InOctets  - it->second.inOctets)  : 0;
                ULONG64 dOut = (row.OutOctets >= it->second.outOctets) ? (row.OutOctets - it->second.outOctets) : 0;
                dInTotal  += dIn;
                dOutTotal += dOut;
                if (dIn + dOut >= bestT) {
                    bestT = dIn + dOut;
                    bestName = row.Alias;
                }
            } else if (bestName.empty()) {
                bestName = row.Alias;
            }
        }
        return std::tuple<size_t, ULONG64, ULONG64, std::wstring, std::unordered_map<UINT64, PrevSample>>(
            matched, dInTotal, dOutTotal, std::move(bestName), std::move(mapOut));
    };

    auto [matched, deltaIn, deltaOut, bestAdapter, nextMap] = collect(true);
    if (matched == 0) {
        std::tie(matched, deltaIn, deltaOut, bestAdapter, nextMap) = collect(false);
    }

    FreeMibTable(table);
    g_prevIf = std::move(nextMap);

    if (g_stats.hasData) {
        g_stats.downBps = static_cast<double>(deltaIn) / elapsed;
        g_stats.upBps   = static_cast<double>(deltaOut) / elapsed;
        g_stats.totalDown += deltaIn;
        g_stats.totalUp   += deltaOut;
    } else {
        g_stats.downBps = 0.0;
        g_stats.upBps   = 0.0;
        g_stats.hasData = true;
    }
    if (!bestAdapter.empty()) {
        g_stats.adapter = bestAdapter;
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        g_stats.ramPercent    = ms.dwMemoryLoad;
        g_stats.ramTotalBytes = ms.ullTotalPhys;
        g_stats.ramUsedBytes  = (ms.ullTotalPhys >= ms.ullAvailPhys) ? (ms.ullTotalPhys - ms.ullAvailPhys) : 0;
        g_stats.hasRam        = true;
    }

    HistorySample hs{};
    hs.downBps = g_stats.downBps;
    hs.upBps   = g_stats.upBps;
    hs.ramPct  = g_stats.hasRam ? static_cast<double>(g_stats.ramPercent) : 0.0;
    g_history.push_back(hs);
    while (g_history.size() > kHistoryMax) {
        g_history.pop_front();
    }
}

std::wstring FormatRamValue() {
    if (!g_stats.hasRam) return L"--";
    wchar_t buf[32] = {};
    if (g_settings.ramMode == RamMode::UsedGB) {
        double gb = static_cast<double>(g_stats.ramUsedBytes) / (1024.0 * 1024.0 * 1024.0);
        swprintf_s(buf, gb >= 100.0 ? L"%.0f GB" : L"%.1f GB", gb);
    } else {
        swprintf_s(buf, L"%lu%%", static_cast<unsigned long>(g_stats.ramPercent));
    }
    return buf;
}

bool EnsureD2DResources(int dpi) {
    if (!g_d2dFactory) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2dFactory.GetAddressOf()))) return false;
    }
    if (!g_dwFactory) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(g_dwFactory.GetAddressOf())))) return false;
    }
    if (!g_dcTarget) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(g_d2dFactory->CreateDCRenderTarget(&props, g_dcTarget.GetAddressOf()))) return false;
        g_dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    }
    if (!g_tabularTypo) {
        if (SUCCEEDED(g_dwFactory->CreateTypography(g_tabularTypo.GetAddressOf()))) {
            DWRITE_FONT_FEATURE feat{ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1 };
            g_tabularTypo->AddFontFeature(feat);
        }
    }
    if (!g_textFmt || !g_cardTitleFmt || !g_cardSmallFmt || g_cachedFmtDpi != dpi) {
        g_textFmt.Reset();
        g_cardTitleFmt.Reset();
        g_cardSmallFmt.Reset();
        const wchar_t* chosenFont = L"Segoe UI";
        ComPtr<IDWriteFontCollection> sysFonts;
        if (SUCCEEDED(g_dwFactory->GetSystemFontCollection(sysFonts.GetAddressOf()))) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(sysFonts->FindFamilyName(L"Segoe UI Variable Text", &idx, &exists)) && exists) {
                chosenFont = L"Segoe UI Variable Text";
            }
        }
        if (FAILED(g_dwFactory->CreateTextFormat(
                chosenFont, nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                static_cast<float>(Px(11, dpi)), L"", g_textFmt.GetAddressOf()))) {
            return false;
        }
        if (FAILED(g_dwFactory->CreateTextFormat(
                chosenFont, nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                static_cast<float>(Px(13, dpi)), L"", g_cardTitleFmt.GetAddressOf()))) {
            return false;
        }
        if (FAILED(g_dwFactory->CreateTextFormat(
                chosenFont, nullptr,
                DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                static_cast<float>(Px(10, dpi)), L"", g_cardSmallFmt.GetAddressOf()))) {
            return false;
        }
        g_cachedFmtDpi = dpi;
    }
    return true;
}

float MeasureStringWidth(const std::wstring& s, int dpi) {
    if (!EnsureD2DResources(dpi) || !g_textFmt) return static_cast<float>(Px(64, dpi));
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(g_dwFactory->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()),
                                             g_textFmt.Get(), 1000.0f, 100.0f, layout.GetAddressOf()))) {
        return static_cast<float>(Px(64, dpi));
    }
    if (g_tabularTypo) {
        layout->SetTypography(g_tabularTypo.Get(), DWRITE_TEXT_RANGE{ 0, static_cast<UINT32>(s.size()) });
    }
    DWRITE_TEXT_METRICS tm{};
    layout->GetMetrics(&tm);
    return tm.widthIncludingTrailingWhitespace;
}

struct LayoutMetrics {
    SIZE total{};
    float ramLeft   = 0.0f;
    float ramRight  = 0.0f;
    float sepX      = 0.0f;
    float netLeft   = 0.0f;
    float netRight  = 0.0f;
    float arrowW    = 0.0f;
    float arrowGap  = 0.0f;
};

LayoutMetrics ComputeLayoutMetrics(int barHeight, int dpi) {
    LayoutMetrics lm{};
    float padX = static_cast<float>(Px(7, dpi));

    float netValW = g_settings.unitBits
        ? std::max({ MeasureStringWidth(L"99.9 Mbps", dpi), MeasureStringWidth(L"999 Kbps", dpi), MeasureStringWidth(L"1.00 Gbps", dpi) })
        : std::max({ MeasureStringWidth(L"99.9 MB/s", dpi), MeasureStringWidth(L"999 KB/s", dpi), MeasureStringWidth(L"1.00 GB/s", dpi) });
    lm.arrowW   = std::max(MeasureStringWidth(L"↓", dpi), MeasureStringWidth(L"↑", dpi));
    lm.arrowGap = static_cast<float>(Px(3, dpi));
    float netW  = std::ceil(netValW + lm.arrowGap + lm.arrowW);

    float curX = padX;
    if (g_settings.showRam) {
        const wchar_t* worstRam = (g_settings.ramMode == RamMode::UsedGB) ? L"99.9 GB" : L"100%";
        float ramW = std::ceil(std::max(MeasureStringWidth(L"RAM", dpi), MeasureStringWidth(worstRam, dpi)));
        lm.ramLeft  = curX;
        lm.ramRight = curX + ramW;
        curX        = lm.ramRight + static_cast<float>(Px(6, dpi));
        lm.sepX     = curX;
        curX       += static_cast<float>(Px(7, dpi));
    }

    lm.netLeft  = curX;
    lm.netRight = curX + netW;
    curX        = lm.netRight + padX;

    lm.total.cx = static_cast<int>(std::ceil(curX));
    lm.total.cy = std::max(barHeight, Px(30, dpi));
    return lm;
}

void DrawCenteredLine(const std::wstring& text, float xLeft, float xRight, float yTop, float rowH,
                      DWRITE_TEXT_ALIGNMENT align, ID2D1SolidColorBrush* brush) {
    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(g_dwFactory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                                g_textFmt.Get(), std::max(1.0f, xRight - xLeft), rowH,
                                                layout.GetAddressOf()))) {
        if (g_tabularTypo) {
            layout->SetTypography(g_tabularTypo.Get(), DWRITE_TEXT_RANGE{ 0, static_cast<UINT32>(text.size()) });
        }
        layout->SetTextAlignment(align);
        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        g_dcTarget->DrawTextLayout(D2D1::Point2F(xLeft, yTop), layout.Get(), brush);
    }
}

void DrawNetRow(const wchar_t* arrow, const std::wstring& value, const LayoutMetrics& lm, float yTop, float rowH,
                ID2D1SolidColorBrush* arrowBrush, ID2D1SolidColorBrush* textBrush) {
    float valRight = lm.netRight - lm.arrowW - lm.arrowGap;
    DrawCenteredLine(value, lm.netLeft, valRight, yTop, rowH, DWRITE_TEXT_ALIGNMENT_TRAILING, textBrush);
    DrawCenteredLine(arrow, valRight + lm.arrowGap, lm.netRight, yTop, rowH, DWRITE_TEXT_ALIGNMENT_CENTER, arrowBrush);
}

void PaintBarWidget(BarWidget& w) {
    if (!w.wnd || !w.bar) return;
    RECT barRect{};
    if (!GetWindowRect(w.bar, &barRect)) return;
    int barH = std::max(1, static_cast<int>(barRect.bottom - barRect.top));

    UINT barDpi = GetDpiForWindow(w.bar);
    int dpi = barDpi > 0 ? static_cast<int>(barDpi) : 96;
    w.dpi = dpi;
    if (!EnsureD2DResources(dpi)) return;

    LayoutMetrics lm = ComputeLayoutMetrics(barH, dpi);
    SIZE sz = lm.total;
    if (sz.cx <= 0 || sz.cy <= 0) return;

    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return;
    HDC memDC = CreateCompatibleDC(screenDC);
    if (!memDC) {
        ReleaseDC(nullptr, screenDC);
        return;
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = sz.cx;
    bi.bmiHeader.biHeight      = -sz.cy;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDC, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) {
        DeleteDC(memDC);
        ReleaseDC(nullptr, screenDC);
        return;
    }
    HGDIOBJ oldBmp = SelectObject(memDC, bmp);

    RECT bindRc{ 0, 0, sz.cx, sz.cy };
    if (SUCCEEDED(g_dcTarget->BindDC(memDC, &bindRc))) {
        g_dcTarget->BeginDraw();
        // Alpha = 1/255 keeps the entire rectangle hit-testable for hover and right-click while visually invisible.
        g_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f / 255.0f));

        if (w.hover) {
            ComPtr<ID2D1SolidColorBrush> hoverBrush;
            D2D1_COLOR_F hc = g_lightTheme
                ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f)
                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f);
            if (SUCCEEDED(g_dcTarget->CreateSolidColorBrush(hc, hoverBrush.GetAddressOf()))) {
                float marginX = static_cast<float>(Px(1, dpi));
                float marginY = static_cast<float>(Px(4, dpi));
                D2D1_ROUNDED_RECT rr{
                    D2D1::RectF(marginX, marginY, static_cast<float>(sz.cx) - marginX, static_cast<float>(sz.cy) - marginY),
                    static_cast<float>(Px(5, dpi)), static_cast<float>(Px(5, dpi))
                };
                g_dcTarget->FillRoundedRectangle(rr, hoverBrush.Get());
            }
        }

        D2D1_COLOR_F textCol = g_lightTheme
            ? D2D1::ColorF(0.10f, 0.10f, 0.10f, 0.94f)
            : D2D1::ColorF(0.96f, 0.96f, 0.96f, 0.95f);

        D2D1_COLOR_F downCol = textCol;
        D2D1_COLOR_F upCol   = textCol;
        D2D1_COLOR_F ramLblCol = g_lightTheme
            ? D2D1::ColorF(0.10f, 0.10f, 0.10f, 0.65f)
            : D2D1::ColorF(0.96f, 0.96f, 0.96f, 0.65f);
        D2D1_COLOR_F ramValCol = textCol;
        if (g_settings.coloredArrows) {
            downCol = g_lightTheme
                ? D2D1::ColorF(0.00f, 0.37f, 0.72f, 0.98f)
                : D2D1::ColorF(0.38f, 0.80f, 1.00f, 0.98f);
            upCol = g_lightTheme
                ? D2D1::ColorF(0.06f, 0.48f, 0.06f, 0.98f)
                : D2D1::ColorF(0.42f, 0.80f, 0.37f, 0.98f);
            ramLblCol = g_lightTheme
                ? D2D1::ColorF(0.42f, 0.24f, 0.68f, 0.95f)
                : D2D1::ColorF(0.75f, 0.62f, 1.00f, 0.95f);
            if (g_stats.hasRam && g_stats.ramPercent >= 85) {
                ramValCol = g_lightTheme
                    ? D2D1::ColorF(0.77f, 0.17f, 0.11f, 0.98f)
                    : D2D1::ColorF(1.00f, 0.50f, 0.42f, 0.98f);
            }
        }
        D2D1_COLOR_F sepCol = g_lightTheme
            ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.14f)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f);

        ComPtr<ID2D1SolidColorBrush> textBrush, downBrush, upBrush, ramLblBrush, ramValBrush, sepBrush;
        if (SUCCEEDED(g_dcTarget->CreateSolidColorBrush(textCol, textBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(downCol, downBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(upCol, upBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(ramLblCol, ramLblBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(ramValCol, ramValBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(sepCol, sepBrush.GetAddressOf()))) {
            float rowH = static_cast<float>(Px(14, dpi));
            float totalH = rowH * 2.0f;
            float yStart = (static_cast<float>(sz.cy) - totalH) * 0.5f;

            if (g_settings.showRam) {
                DrawCenteredLine(L"RAM", lm.ramLeft, lm.ramRight, yStart, rowH, DWRITE_TEXT_ALIGNMENT_CENTER, ramLblBrush.Get());
                DrawCenteredLine(FormatRamValue(), lm.ramLeft, lm.ramRight, yStart + rowH, rowH,
                                 DWRITE_TEXT_ALIGNMENT_CENTER, ramValBrush.Get());

                float sepTop = yStart + static_cast<float>(Px(4, dpi));
                float sepBot = yStart + totalH - static_cast<float>(Px(4, dpi));
                g_dcTarget->DrawLine(D2D1::Point2F(lm.sepX, sepTop), D2D1::Point2F(lm.sepX, sepBot),
                                     sepBrush.Get(), 1.0f);
            }

            std::wstring downStr = FormatRate(g_stats.downBps, g_settings.unitBits);
            std::wstring upStr   = FormatRate(g_stats.upBps, g_settings.unitBits);

            DrawNetRow(L"↓", downStr, lm, yStart, rowH, downBrush.Get(), textBrush.Get());
            DrawNetRow(L"↑", upStr, lm, yStart + rowH, rowH, upBrush.Get(), textBrush.Get());
        }

        HRESULT hr = g_dcTarget->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            g_dcTarget.Reset();
        }
    }

    SIZE wndSz{ sz.cx, sz.cy };
    POINT src{ 0, 0 };
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    if (UpdateLayeredWindow(w.wnd, screenDC, nullptr, &wndSz, memDC, &src, 0, &bf, ULW_ALPHA)) {
        w.size = sz;
    }

    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
}

void PaintAllWidgets() {
    for (auto& w : g_widgets) {
        PaintBarWidget(w);
    }
}

std::wstring BuildTooltipString() {
    std::wstring adapterLine = g_stats.adapter.empty() ? L"No active adapter" : g_stats.adapter;
    std::wstring text = adapterLine +
        L"\r\nDown: " + FormatRate(g_stats.downBps, g_settings.unitBits) +
        L"  (Session: " + FormatTotalBytes(g_stats.totalDown) + L")" +
        L"\r\nUp:   " + FormatRate(g_stats.upBps, g_settings.unitBits) +
        L"  (Session: " + FormatTotalBytes(g_stats.totalUp) + L")";
    if (g_stats.hasRam) {
        double usedGb  = static_cast<double>(g_stats.ramUsedBytes)  / (1024.0 * 1024.0 * 1024.0);
        double totalGb = static_cast<double>(g_stats.ramTotalBytes) / (1024.0 * 1024.0 * 1024.0);
        wchar_t ramBuf[64] = {};
        swprintf_s(ramBuf, L"\r\nRAM:  %lu%% (%.1f / %.1f GB)",
                   static_cast<unsigned long>(g_stats.ramPercent), usedGb, totalGb);
        text += ramBuf;
    }
    return text;
}

void UpdateBarTooltip(BarWidget& w, const std::wstring& text) {
    if (!w.tooltip || !w.wnd) return;
    TOOLINFOW ti{};
    ti.cbSize   = sizeof(ti);
    ti.uFlags   = TTF_IDISHWND;
    ti.hwnd     = w.wnd;
    ti.uId      = reinterpret_cast<UINT_PTR>(w.wnd);
    ti.lpszText = const_cast<wchar_t*>(text.c_str());
    SendMessageW(w.tooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
}

void UpdateAllTooltips() {
    std::wstring text = BuildTooltipString();
    for (auto& w : g_widgets) {
        UpdateBarTooltip(w, text);
    }
}

void DrawTextBox(IDWriteTextFormat* fmt, const std::wstring& text, float x, float y, float w, float h,
                 DWRITE_TEXT_ALIGNMENT align, ID2D1SolidColorBrush* brush) {
    if (!fmt || text.empty()) return;
    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(g_dwFactory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                                fmt, std::max(1.0f, w), std::max(1.0f, h), layout.GetAddressOf()))) {
        if (g_tabularTypo) {
            layout->SetTypography(g_tabularTypo.Get(), DWRITE_TEXT_RANGE{ 0, static_cast<UINT32>(text.size()) });
        }
        layout->SetTextAlignment(align);
        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        g_dcTarget->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), brush);
    }
}

template <typename Fn>
void DrawSeries(const D2D1_RECT_F& plot, double maxVal, Fn getVal,
                D2D1_COLOR_F lineCol, float fillAlpha, int dpi) {
    const size_t n = g_history.size();
    if (n == 0 || maxVal <= 0.0) return;

    float plotW = plot.right - plot.left;
    float plotH = plot.bottom - plot.top;
    if (plotW <= 2.0f || plotH <= 2.0f) return;

    float stepX = plotW / static_cast<float>(kHistoryMax > 1 ? (kHistoryMax - 1) : 1);
    auto ptAt = [&](size_t idx) -> D2D1_POINT_2F {
        float x = plot.right - static_cast<float>(n - 1 - idx) * stepX;
        double norm = std::clamp(getVal(g_history[idx]) / maxVal, 0.0, 1.0);
        float y = plot.bottom - static_cast<float>(norm) * (plotH - 2.0f) - 1.0f;
        return D2D1::Point2F(x, y);
    };

    ComPtr<ID2D1SolidColorBrush> lineBrush, fillBrush;
    D2D1_COLOR_F fillCol = lineCol;
    fillCol.a = fillAlpha;
    if (FAILED(g_dcTarget->CreateSolidColorBrush(lineCol, lineBrush.GetAddressOf()))) return;
    if (FAILED(g_dcTarget->CreateSolidColorBrush(fillCol, fillBrush.GetAddressOf()))) return;

    if (n == 1) {
        D2D1_POINT_2F p = ptAt(0);
        g_dcTarget->FillEllipse(D2D1::Ellipse(p, 2.0f, 2.0f), lineBrush.Get());
        return;
    }

    ComPtr<ID2D1PathGeometry> fillGeo, lineGeo;
    if (FAILED(g_d2dFactory->CreatePathGeometry(fillGeo.GetAddressOf()))) return;
    if (FAILED(g_d2dFactory->CreatePathGeometry(lineGeo.GetAddressOf()))) return;

    ComPtr<ID2D1GeometrySink> fillSink, lineSink;
    if (SUCCEEDED(fillGeo->Open(fillSink.GetAddressOf())) &&
        SUCCEEDED(lineGeo->Open(lineSink.GetAddressOf()))) {
        D2D1_POINT_2F p0 = ptAt(0);
        fillSink->BeginFigure(D2D1::Point2F(p0.x, plot.bottom), D2D1_FIGURE_BEGIN_FILLED);
        fillSink->AddLine(p0);
        lineSink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);

        for (size_t i = 1; i < n; ++i) {
            D2D1_POINT_2F p = ptAt(i);
            fillSink->AddLine(p);
            lineSink->AddLine(p);
        }

        D2D1_POINT_2F pLast = ptAt(n - 1);
        fillSink->AddLine(D2D1::Point2F(pLast.x, plot.bottom));
        fillSink->EndFigure(D2D1_FIGURE_END_CLOSED);
        lineSink->EndFigure(D2D1_FIGURE_END_OPEN);

        fillSink->Close();
        lineSink->Close();

        g_dcTarget->FillGeometry(fillGeo.Get(), fillBrush.Get());
        g_dcTarget->DrawGeometry(lineGeo.Get(), lineBrush.Get(), static_cast<float>(Px(15, dpi)) / 10.0f);
    }
}

void HideCard() {
    if (g_cardWnd && g_cardVisible) {
        ShowWindow(g_cardWnd, SW_HIDE);
        g_cardVisible = false;
        g_cardClosedTick = GetTickCount64();
    }
}

double NiceRateCeiling(double peakBps, bool bitsMode) {
    double target = peakBps * 1.05;
    if (bitsMode) {
        // Steps in bytes/sec matching clean Mbps / Gbps numbers (125000 B/s = 1 Mbps).
        static constexpr double kStepsMbps[] = { 1, 2, 5, 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000 };
        for (double m : kStepsMbps) {
            double bps = m * 125000.0;
            if (bps >= target) return bps;
        }
        return target;
    }
    static constexpr double kStepsKB[] = { 100, 200, 500, 1024, 2048, 5120, 10240, 20480, 51200,
                                           102400, 204800, 512000, 1048576, 2097152, 5242880, 10485760 };
    for (double kb : kStepsKB) {
        double bps = kb * 1024.0;
        if (bps >= target) return bps;
    }
    return target;
}

void DrawPlotGrid(const D2D1_RECT_F& plot, ID2D1SolidColorBrush* gridBrush) {
    float w = plot.right - plot.left;
    float h = plot.bottom - plot.top;
    // Horizontal 50% line
    g_dcTarget->DrawLine(D2D1::Point2F(plot.left, plot.top + h * 0.5f),
                         D2D1::Point2F(plot.right, plot.top + h * 0.5f), gridBrush, 1.0f);
    // Vertical 30s interval lines (-90s, -60s, -30s)
    for (int i = 1; i <= 3; ++i) {
        float x = plot.left + w * (static_cast<float>(i) * 0.25f);
        g_dcTarget->DrawLine(D2D1::Point2F(x, plot.top), D2D1::Point2F(x, plot.bottom), gridBrush, 1.0f);
    }
}

void PaintCard() {
    if (!g_cardWnd || !g_cardVisible) return;
    HWND anchor = g_cardAnchorWnd;
    if ((!anchor || !IsWindow(anchor) || !IsWindowVisible(anchor)) && !g_widgets.empty()) {
        for (const auto& w : g_widgets) {
            if (w.wnd && IsWindowVisible(w.wnd)) {
                anchor = w.wnd;
                break;
            }
        }
    }
    int dpi = 96;
    if (anchor && IsWindow(anchor)) {
        UINT d = GetDpiForWindow(anchor);
        if (d > 0) dpi = static_cast<int>(d);
    } else if (!g_widgets.empty() && g_widgets[0].bar) {
        UINT d = GetDpiForWindow(g_widgets[0].bar);
        if (d > 0) dpi = static_cast<int>(d);
    }
    if (!EnsureD2DResources(dpi)) return;

    int W = Px(364, dpi);
    int H = Px(274, dpi);

    POINT dstPt{ 100, 100 };
    if (anchor && IsWindowVisible(anchor)) {
        RECT wr{};
        GetWindowRect(anchor, &wr);
        HMONITOR mon = MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(mon, &mi)) {
            int gap = Px(8, dpi);
            int x = (wr.left + wr.right - W) / 2;
            x = std::clamp(x, static_cast<int>(mi.rcWork.left + Px(8, dpi)),
                           static_cast<int>(mi.rcWork.right - W - Px(8, dpi)));
            bool taskbarTop = (wr.top - mi.rcMonitor.top) < (mi.rcMonitor.bottom - wr.bottom);
            int y = taskbarTop ? (wr.bottom + gap) : (wr.top - H - gap);
            y = std::clamp(y, static_cast<int>(mi.rcWork.top + Px(8, dpi)),
                           static_cast<int>(mi.rcWork.bottom - H - Px(8, dpi)));
            dstPt = POINT{ x, y };
        }
    }

    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return;
    HDC memDC = CreateCompatibleDC(screenDC);
    if (!memDC) {
        ReleaseDC(nullptr, screenDC);
        return;
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = W;
    bi.bmiHeader.biHeight      = -H;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDC, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) {
        DeleteDC(memDC);
        ReleaseDC(nullptr, screenDC);
        return;
    }
    HGDIOBJ oldBmp = SelectObject(memDC, bmp);

    RECT bindRc{ 0, 0, W, H };
    if (SUCCEEDED(g_dcTarget->BindDC(memDC, &bindRc))) {
        g_dcTarget->BeginDraw();
        g_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        D2D1_COLOR_F bgCol     = g_lightTheme ? D2D1::ColorF(0.97f, 0.97f, 0.97f, 0.97f) : D2D1::ColorF(0.13f, 0.13f, 0.13f, 0.96f);
        D2D1_COLOR_F borderCol = g_lightTheme ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.12f)    : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f);
        D2D1_COLOR_F boxCol    = g_lightTheme ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.035f)   : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.04f);
        D2D1_COLOR_F gridCol   = g_lightTheme ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f)    : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f);
        D2D1_COLOR_F textCol   = g_lightTheme ? D2D1::ColorF(0.10f, 0.10f, 0.10f, 0.95f) : D2D1::ColorF(0.96f, 0.96f, 0.96f, 0.96f);
        D2D1_COLOR_F mutedCol  = g_lightTheme ? D2D1::ColorF(0.10f, 0.10f, 0.10f, 0.58f) : D2D1::ColorF(0.96f, 0.96f, 0.96f, 0.58f);
        D2D1_COLOR_F downCol   = g_lightTheme ? D2D1::ColorF(0.00f, 0.37f, 0.72f, 0.98f) : D2D1::ColorF(0.38f, 0.80f, 1.00f, 0.98f);
        D2D1_COLOR_F upCol     = g_lightTheme ? D2D1::ColorF(0.06f, 0.48f, 0.06f, 0.98f) : D2D1::ColorF(0.42f, 0.80f, 0.37f, 0.98f);
        D2D1_COLOR_F ramCol    = g_lightTheme ? D2D1::ColorF(0.42f, 0.24f, 0.68f, 0.98f) : D2D1::ColorF(0.75f, 0.62f, 1.00f, 0.98f);
        if (g_stats.hasRam && g_stats.ramPercent >= 85) {
            ramCol = g_lightTheme ? D2D1::ColorF(0.77f, 0.17f, 0.11f, 0.98f) : D2D1::ColorF(1.00f, 0.50f, 0.42f, 0.98f);
        }

        ComPtr<ID2D1SolidColorBrush> bgBrush, borderBrush, boxBrush, gridBrush, textBrush, mutedBrush, downBrush, upBrush, ramBrush;
        if (SUCCEEDED(g_dcTarget->CreateSolidColorBrush(bgCol, bgBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(borderCol, borderBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(boxCol, boxBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(gridCol, gridBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(textCol, textBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(mutedCol, mutedBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(downCol, downBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(upCol, upBrush.GetAddressOf())) &&
            SUCCEEDED(g_dcTarget->CreateSolidColorBrush(ramCol, ramBrush.GetAddressOf()))) {

            float pad = static_cast<float>(Px(14, dpi));
            float radius = static_cast<float>(Px(10, dpi));
            D2D1_ROUNDED_RECT cardRR{
                D2D1::RectF(0.5f, 0.5f, static_cast<float>(W) - 0.5f, static_cast<float>(H) - 0.5f),
                radius, radius
            };
            g_dcTarget->FillRoundedRectangle(cardRR, bgBrush.Get());
            g_dcTarget->DrawRoundedRectangle(cardRR, borderBrush.Get(), 1.0f);

            float innerW = static_cast<float>(W) - pad * 2.0f;
            float yAxisW = static_cast<float>(Px(56, dpi));
            float axisGap = static_cast<float>(Px(6, dpi));
            float plotX = pad + yAxisW + axisGap;
            float plotW = static_cast<float>(W) - pad - plotX;
            float y = static_cast<float>(Px(11, dpi));

            // Header: Adapter name + window span
            std::wstring title = g_stats.adapter.empty() ? L"Network & Memory" : g_stats.adapter;
            DrawTextBox(g_cardTitleFmt.Get(), title, pad, y, innerW * 0.72f, static_cast<float>(Px(20, dpi)),
                        DWRITE_TEXT_ALIGNMENT_LEADING, textBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), L"Last 120s", pad, y, innerW, static_cast<float>(Px(20, dpi)),
                        DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());
            y += static_cast<float>(Px(22, dpi));

            // Network speed subheader
            double rawPeak = 0.0;
            for (const auto& s : g_history) {
                rawPeak = std::max({ rawPeak, s.downBps, s.upBps });
            }
            double scaleMax = NiceRateCeiling(rawPeak, g_settings.unitBits);

            std::wstring downTxt = L"↓ " + FormatRate(g_stats.downBps, g_settings.unitBits);
            std::wstring upTxt   = L"↑ " + FormatRate(g_stats.upBps, g_settings.unitBits);
            std::wstring peakTxt = L"Peak: " + FormatRate(rawPeak, g_settings.unitBits);
            DrawTextBox(g_textFmt.Get(), downTxt, pad, y, innerW * 0.34f, static_cast<float>(Px(16, dpi)),
                        DWRITE_TEXT_ALIGNMENT_LEADING, downBrush.Get());
            DrawTextBox(g_textFmt.Get(), upTxt, pad + innerW * 0.34f, y, innerW * 0.34f, static_cast<float>(Px(16, dpi)),
                        DWRITE_TEXT_ALIGNMENT_LEADING, upBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), peakTxt, pad, y, innerW, static_cast<float>(Px(16, dpi)),
                        DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());
            y += static_cast<float>(Px(19, dpi));

            // Network plot box + Y-axis labels
            float netPlotH = static_cast<float>(Px(76, dpi));
            D2D1_RECT_F netPlot = D2D1::RectF(plotX, y, plotX + plotW, y + netPlotH);
            D2D1_ROUNDED_RECT netBox{ netPlot, static_cast<float>(Px(6, dpi)), static_cast<float>(Px(6, dpi)) };
            g_dcTarget->FillRoundedRectangle(netBox, boxBrush.Get());
            DrawPlotGrid(netPlot, gridBrush.Get());

            float lblH = static_cast<float>(Px(13, dpi));
            DrawTextBox(g_cardSmallFmt.Get(), FormatRate(scaleMax, g_settings.unitBits),
                        pad, netPlot.top - Px(2, dpi), yAxisW, lblH, DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), FormatRate(scaleMax * 0.5, g_settings.unitBits),
                        pad, netPlot.top + netPlotH * 0.5f - lblH * 0.5f, yAxisW, lblH,
                        DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), L"0",
                        pad, netPlot.bottom - lblH + Px(2, dpi), yAxisW, lblH, DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());

            D2D1_RECT_F netDraw = D2D1::RectF(netPlot.left + 2.0f, netPlot.top + 3.0f,
                                              netPlot.right - 2.0f, netPlot.bottom - 2.0f);
            g_dcTarget->PushAxisAlignedClip(netPlot, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            DrawSeries(netDraw, scaleMax, [](const HistorySample& s) { return s.downBps; }, downCol, 0.18f, dpi);
            DrawSeries(netDraw, scaleMax, [](const HistorySample& s) { return s.upBps; }, upCol, 0.14f, dpi);
            g_dcTarget->PopAxisAlignedClip();
            g_dcTarget->DrawRoundedRectangle(netBox, gridBrush.Get(), 1.0f);
            y += netPlotH + static_cast<float>(Px(4, dpi));

            // Session totals line
            std::wstring sessTxt = L"Session:  ↓ " + FormatTotalBytes(g_stats.totalDown) +
                                   L"   ↑ " + FormatTotalBytes(g_stats.totalUp);
            DrawTextBox(g_cardSmallFmt.Get(), sessTxt, plotX, y, plotW, static_cast<float>(Px(14, dpi)),
                        DWRITE_TEXT_ALIGNMENT_LEADING, mutedBrush.Get());
            y += static_cast<float>(Px(22, dpi));

            // RAM subheader
            wchar_t ramLeft[48] = {};
            wchar_t ramRight[48] = {};
            if (g_stats.hasRam) {
                double usedGb  = static_cast<double>(g_stats.ramUsedBytes)  / (1024.0 * 1024.0 * 1024.0);
                double totalGb = static_cast<double>(g_stats.ramTotalBytes) / (1024.0 * 1024.0 * 1024.0);
                swprintf_s(ramLeft, L"RAM  %lu%%", static_cast<unsigned long>(g_stats.ramPercent));
                swprintf_s(ramRight, L"%.1f / %.1f GB", usedGb, totalGb);
            } else {
                wcscpy_s(ramLeft, L"RAM  --");
            }
            DrawTextBox(g_textFmt.Get(), ramLeft, pad, y, innerW * 0.5f, static_cast<float>(Px(16, dpi)),
                        DWRITE_TEXT_ALIGNMENT_LEADING, ramBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), ramRight, pad, y, innerW, static_cast<float>(Px(16, dpi)),
                        DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());
            y += static_cast<float>(Px(19, dpi));

            // RAM plot box + Y-axis labels
            float ramPlotH = static_cast<float>(Px(56, dpi));
            D2D1_RECT_F ramPlot = D2D1::RectF(plotX, y, plotX + plotW, y + ramPlotH);
            D2D1_ROUNDED_RECT ramBox{ ramPlot, static_cast<float>(Px(6, dpi)), static_cast<float>(Px(6, dpi)) };
            g_dcTarget->FillRoundedRectangle(ramBox, boxBrush.Get());
            DrawPlotGrid(ramPlot, gridBrush.Get());

            DrawTextBox(g_cardSmallFmt.Get(), L"100%",
                        pad, ramPlot.top - Px(2, dpi), yAxisW, lblH, DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), L"50%",
                        pad, ramPlot.top + ramPlotH * 0.5f - lblH * 0.5f, yAxisW, lblH,
                        DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), L"0%",
                        pad, ramPlot.bottom - lblH + Px(2, dpi), yAxisW, lblH, DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());

            D2D1_RECT_F ramDraw = D2D1::RectF(ramPlot.left + 2.0f, ramPlot.top + 3.0f,
                                              ramPlot.right - 2.0f, ramPlot.bottom - 2.0f);
            g_dcTarget->PushAxisAlignedClip(ramPlot, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            DrawSeries(ramDraw, 100.0, [](const HistorySample& s) { return s.ramPct; }, ramCol, 0.22f, dpi);
            g_dcTarget->PopAxisAlignedClip();
            g_dcTarget->DrawRoundedRectangle(ramBox, gridBrush.Get(), 1.0f);
            y += ramPlotH + static_cast<float>(Px(4, dpi));

            // Shared X-axis time ticks (-120s, -90s, -60s, -30s, Now)
            float tickH = static_cast<float>(Px(14, dpi));
            float tickW = static_cast<float>(Px(36, dpi));
            DrawTextBox(g_cardSmallFmt.Get(), L"-120s", plotX, y, tickW, tickH,
                        DWRITE_TEXT_ALIGNMENT_LEADING, mutedBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), L"-90s", plotX + plotW * 0.25f - tickW * 0.5f, y, tickW, tickH,
                        DWRITE_TEXT_ALIGNMENT_CENTER, mutedBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), L"-60s", plotX + plotW * 0.50f - tickW * 0.5f, y, tickW, tickH,
                        DWRITE_TEXT_ALIGNMENT_CENTER, mutedBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), L"-30s", plotX + plotW * 0.75f - tickW * 0.5f, y, tickW, tickH,
                        DWRITE_TEXT_ALIGNMENT_CENTER, mutedBrush.Get());
            DrawTextBox(g_cardSmallFmt.Get(), L"Now", plotX + plotW - tickW, y, tickW, tickH,
                        DWRITE_TEXT_ALIGNMENT_TRAILING, mutedBrush.Get());
        }

        HRESULT hr = g_dcTarget->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            g_dcTarget.Reset();
        }
    }

    SIZE wndSz{ W, H };
    POINT src{ 0, 0 };
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_cardWnd, screenDC, &dstPt, &wndSz, memDC, &src, 0, &bf, ULW_ALPHA);

    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
}

void ShowCard(HWND anchorWnd) {
    if (!g_cardWnd) {
        g_cardWnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kCardClass, L"NetSpeedBarCard",
            WS_POPUP,
            0, 0, 1, 1,
            g_hostWnd, nullptr, g_inst, nullptr);
        if (!g_cardWnd) return;
    }
    g_cardAnchorWnd = anchorWnd;
    for (const auto& w : g_widgets) {
        if (w.tooltip) SendMessageW(w.tooltip, TTM_POP, 0, 0);
    }
    g_cardVisible = true;
    PaintCard();
    ShowWindow(g_cardWnd, SW_SHOW);
    SetForegroundWindow(g_cardWnd);
}

void ToggleCard(HWND anchorWnd) {
    if (g_cardVisible) {
        bool sameAnchor = (anchorWnd && anchorWnd == g_cardAnchorWnd);
        HideCard();
        if (sameAnchor) return;
    }
    if (GetTickCount64() - g_cardClosedTick < 250 && (!anchorWnd || anchorWnd == g_cardAnchorWnd)) {
        return;
    }
    ShowCard(anchorWnd);
}

bool CoveredByOtherSibling(HWND w) {
    DWORD selfPid = GetCurrentProcessId();
    for (HWND prev = GetWindow(w, GW_HWNDPREV); prev; prev = GetWindow(prev, GW_HWNDPREV)) {
        if (!IsWindowVisible(prev)) continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(prev, &pid);
        if (pid == selfPid) continue;
        RECT rw{}, rp{}, inter{};
        if (GetWindowRect(w, &rw) && GetWindowRect(prev, &rp) && IntersectRect(&inter, &rw, &rp)) {
            return true;
        }
    }
    return false;
}

bool IsXamlTaskbar(HWND bar) {
    return FindWindowExW(bar, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr) != nullptr;
}

IUIAutomationCondition* MakeStringCondition(IUIAutomation* uia, PROPERTYID prop, const wchar_t* value) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(value);
    IUIAutomationCondition* cond = nullptr;
    if (v.bstrVal) {
        uia->CreatePropertyCondition(prop, v, &cond);
    }
    VariantClear(&v);
    return cond;
}

SecondarySpan MeasureSecondarySpan(IUIAutomation* uia, HWND bar) {
    SecondarySpan s{};
    s.bar = bar;
    RECT br{};
    ComPtr<IUIAutomationElement> root;
    if (!GetWindowRect(bar, &br) || FAILED(uia->ElementFromHandle(bar, root.GetAddressOf())) || !root) {
        return s;
    }
    s.measured = true;
    s.rtl = (GetWindowLongW(bar, GWL_EXSTYLE) & WS_EX_LAYOUTRTL) != 0;
    auto inBar = [&](const RECT& r) {
        return r.right > r.left && r.left >= br.left && r.right <= br.right;
    };

    ComPtr<IUIAutomationCondition> clockCond;
    clockCond.Attach(MakeStringCondition(uia, UIA_AutomationIdPropertyId, L"SystemTrayIcon"));
    if (clockCond) {
        ComPtr<IUIAutomationElementArray> all;
        int n = 0;
        if (SUCCEEDED(root->FindAll(TreeScope_Descendants, clockCond.Get(), all.GetAddressOf())) &&
            all && SUCCEEDED(all->get_Length(&n))) {
            for (int i = 0; i < n; ++i) {
                ComPtr<IUIAutomationElement> el;
                RECT r{};
                if (SUCCEEDED(all->GetElement(i, el.GetAddressOf())) && el &&
                    SUCCEEDED(el->get_CurrentBoundingRectangle(&r)) && inBar(r)) {
                    if (!s.hasClock || r.left < s.clockLeft) s.clockLeft = r.left;
                    if (!s.hasClock || r.right > s.clockRight) s.clockRight = r.right;
                    s.hasClock = true;
                }
            }
        }
    }

    ComPtr<IUIAutomationCondition> wbCond;
    wbCond.Attach(MakeStringCondition(uia, UIA_AutomationIdPropertyId, L"WidgetsButton"));
    if (wbCond) {
        ComPtr<IUIAutomationElement> wbEl;
        RECT r{};
        if (SUCCEEDED(root->FindFirst(TreeScope_Descendants, wbCond.Get(), wbEl.GetAddressOf())) && wbEl &&
            SUCCEEDED(wbEl->get_CurrentBoundingRectangle(&r)) && inBar(r)) {
            s.widgets = r;
            s.hasWidgets = true;
        }
    }

    ComPtr<IUIAutomationCondition> taskCond;
    taskCond.Attach(MakeStringCondition(uia, UIA_ClassNamePropertyId, L"Taskbar.TaskListButtonAutomationPeer"));
    if (taskCond) {
        ComPtr<IUIAutomationElementArray> all;
        int n = 0;
        if (SUCCEEDED(root->FindAll(TreeScope_Descendants, taskCond.Get(), all.GetAddressOf())) &&
            all && SUCCEEDED(all->get_Length(&n))) {
            for (int i = 0; i < n; ++i) {
                ComPtr<IUIAutomationElement> el;
                RECT r{};
                if (SUCCEEDED(all->GetElement(i, el.GetAddressOf())) && el &&
                    SUCCEEDED(el->get_CurrentBoundingRectangle(&r)) && inBar(r)) {
                    if ((!s.hasClock || r.right <= s.clockLeft) &&
                        (!s.hasWidgets || r.right <= s.widgets.left) &&
                        (!s.hasTasks || r.right > s.tasksRight)) {
                        s.tasksRight = r.right;
                        s.hasTasks = true;
                    }
                    if (s.rtl && (!s.hasClock || r.left >= s.clockRight) &&
                        (!s.hasWidgets || r.left >= s.widgets.right) &&
                        (!s.hasRtlTasks || r.left < s.rtlTasksLeft)) {
                        s.rtlTasksLeft = r.left;
                        s.hasRtlTasks = true;
                    }
                }
            }
        }
    }

    return s;
}

bool SpansDiffer(const std::vector<SecondarySpan>& a, const std::vector<SecondarySpan>& b) {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].bar != b[i].bar || a[i].measured != b[i].measured ||
            a[i].hasClock != b[i].hasClock || a[i].clockLeft != b[i].clockLeft || a[i].clockRight != b[i].clockRight ||
            a[i].hasWidgets != b[i].hasWidgets || memcmp(&a[i].widgets, &b[i].widgets, sizeof(RECT)) != 0 ||
            a[i].hasTasks != b[i].hasTasks || a[i].tasksRight != b[i].tasksRight ||
            a[i].hasRtlTasks != b[i].hasRtlTasks || a[i].rtlTasksLeft != b[i].rtlTasksLeft) {
            return true;
        }
    }
    return false;
}

DWORD WINAPI UiaThreadProc(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IUIAutomation> uia;
    CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()));

    while (!InterlockedCompareExchange(&g_uiaStop, 0, 0)) {
        std::vector<SecondarySpan> measured;
        if (uia && g_settings.allMonitors) {
            for (HWND tb = FindWindowExW(nullptr, nullptr, L"Shell_SecondaryTrayWnd", nullptr); tb;
                 tb = FindWindowExW(nullptr, tb, L"Shell_SecondaryTrayWnd", nullptr)) {
                if (IsWindowVisible(tb) && IsXamlTaskbar(tb)) {
                    measured.push_back(MeasureSecondarySpan(uia.Get(), tb));
                }
            }
        }

        bool changed = false;
        AcquireSRWLockExclusive(&g_spanLock);
        changed = SpansDiffer(g_secSpans, measured);
        g_secSpans = std::move(measured);
        ReleaseSRWLockExclusive(&g_spanLock);

        if (changed && g_hostWnd) {
            PostMessageW(g_hostWnd, WM_REFRESH_LAYOUT, 0, 0);
        }
        WaitForSingleObject(g_uiaWake, 1500);
    }

    uia.Reset();
    CoUninitialize();
    return 0;
}

HWND FindPrimaryTaskbar() {
    // Prefer the visible Explorer Shell_TrayWnd (same rule as BatteryHub when docks create secondary Shell_TrayWnd).
    for (HWND t = FindWindowExW(nullptr, nullptr, L"Shell_TrayWnd", nullptr); t;
         t = FindWindowExW(nullptr, t, L"Shell_TrayWnd", nullptr)) {
        if (IsWindowVisible(t)) return t;
    }
    return FindWindowW(L"Shell_TrayWnd", nullptr);
}

BarWidget* FindWidgetByHwnd(HWND hwnd) {
    for (auto& w : g_widgets) {
        if (w.wnd == hwnd) return &w;
    }
    return nullptr;
}

void DestroyBarWidget(BarWidget& w) {
    if (g_cardAnchorWnd == w.wnd) {
        HideCard();
        g_cardAnchorWnd = nullptr;
    }
    if (w.tooltip) {
        DestroyWindow(w.tooltip);
        w.tooltip = nullptr;
    }
    if (w.wnd) {
        DestroyWindow(w.wnd);
        w.wnd = nullptr;
    }
}

void DestroyAllWidgets() {
    for (auto& w : g_widgets) {
        DestroyBarWidget(w);
    }
    g_widgets.clear();
}

bool CreateBarWidget(HWND bar, bool primary, BarWidget& out) {
    out = BarWidget{};
    out.bar     = bar;
    out.primary = primary;
    UINT barDpi = GetDpiForWindow(bar);
    out.dpi     = barDpi > 0 ? static_cast<int>(barDpi) : 96;

    out.wnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_NOACTIVATE,
        kWidgetClass, L"NetSpeedBar",
        WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 1, 1,
        bar, nullptr, g_inst, nullptr);
    if (!out.wnd) return false;

    out.tooltip = CreateWindowExW(
        WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        out.wnd, nullptr, g_inst, nullptr);
    if (out.tooltip) {
        SendMessageW(out.tooltip, TTM_SETMAXTIPWIDTH, 0, 400);
        TOOLINFOW ti{};
        ti.cbSize   = sizeof(ti);
        ti.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd     = out.wnd;
        ti.uId      = reinterpret_cast<UINT_PTR>(out.wnd);
        ti.lpszText = const_cast<wchar_t*>(L"NetSpeedBar");
        SendMessageW(out.tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    }

    PaintBarWidget(out);
    UpdateBarTooltip(out, BuildTooltipString());
    return true;
}

void SyncAllWidgets() {
    struct Target {
        HWND bar;
        bool primary;
    };
    std::vector<Target> targets;
    HWND primary = FindPrimaryTaskbar();
    if (primary && IsWindow(primary)) {
        targets.push_back({ primary, true });
    }
    if (g_settings.allMonitors) {
        for (HWND tb = FindWindowExW(nullptr, nullptr, L"Shell_SecondaryTrayWnd", nullptr); tb;
             tb = FindWindowExW(nullptr, tb, L"Shell_SecondaryTrayWnd", nullptr)) {
            if (IsWindow(tb)) {
                targets.push_back({ tb, false });
            }
        }
    }

    // Remove widgets whose taskbar vanished or is no longer wanted.
    for (size_t i = g_widgets.size(); i-- > 0;) {
        bool keep = false;
        for (const auto& t : targets) {
            if (g_widgets[i].bar == t.bar && g_widgets[i].primary == t.primary &&
                g_widgets[i].wnd && IsWindow(g_widgets[i].wnd)) {
                keep = true;
                break;
            }
        }
        if (!keep) {
            DestroyBarWidget(g_widgets[i]);
            g_widgets.erase(g_widgets.begin() + static_cast<ptrdiff_t>(i));
        }
    }

    // Add newly appeared taskbars.
    bool addedSecondary = false;
    for (const auto& t : targets) {
        bool exists = false;
        for (const auto& w : g_widgets) {
            if (w.bar == t.bar) { exists = true; break; }
        }
        if (!exists) {
            BarWidget bw;
            if (CreateBarWidget(t.bar, t.primary, bw)) {
                g_widgets.push_back(bw);
                if (!t.primary) addedSecondary = true;
            }
        }
    }
    if (addedSecondary && g_uiaWake) {
        SetEvent(g_uiaWake);
    }
}

void HideBarWidget(BarWidget& w) {
    if (w.visible) {
        ShowWindow(w.wnd, SW_HIDE);
        w.visible = false;
    }
}

void RepositionBarWidget(BarWidget& w) {
    if (!w.wnd || !w.bar || !IsWindow(w.bar)) return;

    RECT bar{};
    if (!GetWindowRect(w.bar, &bar) || bar.right <= bar.left || bar.bottom <= bar.top) {
        HideBarWidget(w);
        return;
    }

    // Only support horizontal taskbars (bottom/top); hide cleanly if docked vertically.
    if ((bar.bottom - bar.top) > (bar.right - bar.left)) {
        HideBarWidget(w);
        return;
    }

    int barH = static_cast<int>(bar.bottom - bar.top);
    UINT barDpi = GetDpiForWindow(w.bar);
    int newDpi = barDpi > 0 ? static_cast<int>(barDpi) : 96;
    if (newDpi != w.dpi || barH != w.lastBarH || w.size.cx <= 0) {
        w.dpi = newDpi;
        w.lastBarH = barH;
        PaintBarWidget(w);
    }
    if (w.size.cx <= 0 || w.size.cy <= 0) return;

    bool rtl = (GetWindowLongW(w.bar, GWL_EXSTYLE) & WS_EX_LAYOUTRTL) != 0;
    int edge = 0;
    int trayEdge = 0;
    bool known = false;
    int minLeft = bar.left + Px(48, w.dpi);
    int maxRight = bar.right;

    HWND tray = FindWindowExW(w.bar, nullptr, L"TrayNotifyWnd", nullptr);
    RECT tr{};
    if (tray && IsWindowVisible(tray) && GetWindowRect(tray, &tr) && tr.right > tr.left) {
        edge = trayEdge = rtl ? tr.right : tr.left;
        known = true;
    } else if (!w.primary) {
        if (!IsXamlTaskbar(w.bar)) {
            HWND clock = FindWindowExW(w.bar, nullptr, L"ClockButton", nullptr);
            RECT cr{};
            edge = (clock && IsWindowVisible(clock) && GetWindowRect(clock, &cr))
                ? (rtl ? cr.right : cr.left)
                : (rtl ? bar.left + Px(8, w.dpi) : bar.right - Px(8, w.dpi));
            trayEdge = edge;
            known = true;
        } else {
            AcquireSRWLockShared(&g_spanLock);
            for (const auto& s : g_secSpans) {
                if (s.bar == w.bar && s.measured) {
                    edge = s.hasClock ? (rtl ? s.clockRight : s.clockLeft)
                                      : (rtl ? bar.left + Px(8, w.dpi) : bar.right - Px(8, w.dpi));
                    trayEdge = edge;
                    if (s.hasWidgets) {
                        if (!rtl && s.widgets.left < edge && s.widgets.right > edge - w.size.cx - Px(8, w.dpi)) {
                            edge = s.widgets.left;
                        } else if (rtl && s.widgets.right > edge && s.widgets.left < edge + w.size.cx + Px(8, w.dpi)) {
                            edge = s.widgets.right;
                        }
                    }
                    if (!rtl && s.hasTasks) minLeft = std::max(minLeft, s.tasksRight + Px(4, w.dpi));
                    if (rtl && s.hasRtlTasks) maxRight = std::min(maxRight, s.rtlTasksLeft - Px(4, w.dpi));
                    known = true;
                    break;
                }
            }
            ReleaseSRWLockShared(&g_spanLock);
        }
    }

    if (!known) {
        HideBarWidget(w);
        return;
    }

    // Step past Windows 10 News & Interests / Weather if present.
    if (!rtl) {
        for (const wchar_t* cls : { L"ShellFeedsTaskbarViewWindow", L"DynamicContent2" }) {
            HWND feeds = FindWindowExW(w.bar, nullptr, cls, nullptr);
            RECT fr{};
            if (feeds && IsWindowVisible(feeds) && GetWindowRect(feeds, &fr) && fr.right > fr.left && fr.left < edge) {
                edge = fr.left;
            }
        }
    }

    // Dock left of BatteryHub when configured, and always on secondary taskbars (BatteryHub mirrors don't yield to other widgets).
    if (g_settings.posMode == PosMode::LeftOfBatteryHub || !w.primary) {
        for (const wchar_t* bhCls : { L"WirelessBatteryWidget", L"WirelessBatteryNowPlaying" }) {
            for (HWND bh = FindWindowExW(w.bar, nullptr, bhCls, nullptr); bh;
                 bh = FindWindowExW(w.bar, bh, bhCls, nullptr)) {
                if (!IsWindowVisible(bh)) continue;
                RECT br{};
                if (!GetWindowRect(bh, &br) || br.right <= br.left) continue;
                if (!rtl) {
                    if (br.left < edge && br.right <= trayEdge + Px(8, w.dpi) &&
                        br.left > bar.left + (bar.right - bar.left) / 2) {
                        edge = br.left;
                    }
                } else {
                    if (br.right > edge && br.left >= trayEdge - Px(8, w.dpi) &&
                        br.right < bar.right - (bar.right - bar.left) / 2) {
                        edge = br.right;
                    }
                }
            }
        }
    }

    int gap = Px(4, w.dpi);
    int screenLeft = rtl ? (edge + gap) : (edge - w.size.cx - gap);

    // Avoid overlapping Start button / task buttons / far edge.
    if (screenLeft < minLeft || screenLeft + w.size.cx > maxRight) {
        HideBarWidget(w);
        return;
    }

    POINT clientPt{ rtl ? (screenLeft + w.size.cx) : screenLeft, bar.top };
    ScreenToClient(w.bar, &clientPt);

    bool needRaise = CoveredByOtherSibling(w.wnd);
    if (w.visible && clientPt.x == w.lastPos.x && clientPt.y == w.lastPos.y &&
        w.size.cx == w.lastPlacedSz.cx && w.size.cy == w.lastPlacedSz.cy && !needRaise) {
        return;
    }

    w.lastPos = clientPt;
    w.lastPlacedSz = w.size;
    w.visible = true;
    SetWindowPos(w.wnd, HWND_TOP, clientPt.x, clientPt.y, w.size.cx, w.size.cy,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void RepositionAllWidgets() {
    SyncAllWidgets();
    for (auto& w : g_widgets) {
        RepositionBarWidget(w);
    }
}

HICON CreateTrayIcon() {
    // Simple 16x16 up/down arrows icon drawn into an icon bitmap.
    int s = GetSystemMetrics(SM_CXSMICON);
    if (s <= 0) s = 16;
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = s;
    bi.bmiHeader.biHeight      = -s;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    DWORD* px = nullptr;
    HBITMAP colorBmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&px), nullptr, 0);
    HBITMAP maskBmp  = CreateBitmap(s, s, 1, 1, nullptr);
    if (colorBmp && px) {
        std::fill(px, px + s * s, 0x00000000);
        auto put = [&](int x, int y, DWORD argb) {
            if (x >= 0 && x < s && y >= 0 && y < s) px[y * s + x] = argb;
        };
        const DWORD blue  = 0xFF60CDFF;
        const DWORD green = 0xFF6CCB5F;
        int lx = s / 4 + 1;
        int rx = (s * 3) / 4 - 1;
        // Down arrow on left
        for (int y = s / 6; y <= (s * 5) / 6; ++y) { put(lx, y, blue); put(lx - 1, y, blue); }
        for (int d = 1; d <= s / 5; ++d) {
            int y = (s * 5) / 6 - d;
            put(lx - d - 1, y, blue);
            put(lx + d, y, blue);
        }
        // Up arrow on right
        for (int y = s / 6; y <= (s * 5) / 6; ++y) { put(rx, y, green); put(rx + 1, y, green); }
        for (int d = 1; d <= s / 5; ++d) {
            int y = s / 6 + d;
            put(rx - d, y, green);
            put(rx + d + 1, y, green);
        }
    }
    ICONINFO ii{};
    ii.fIcon    = TRUE;
    ii.hbmColor = colorBmp;
    ii.hbmMask  = maskBmp;
    HICON icon = CreateIconIndirect(&ii);
    if (colorBmp) DeleteObject(colorBmp);
    if (maskBmp) DeleteObject(maskBmp);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    return icon;
}

void SyncTrayIcon() {
    if (!g_hostWnd) return;
    if (g_settings.showTrayIcon && !g_trayAdded) {
        NOTIFYICONDATAW nid{};
        nid.cbSize           = sizeof(nid);
        nid.hWnd             = g_hostWnd;
        nid.uID              = kTrayIconId;
        nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_TRAYICON;
        nid.hIcon            = CreateTrayIcon();
        wcscpy_s(nid.szTip, L"NetSpeedBar");
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            g_trayAdded = true;
        }
        if (nid.hIcon) DestroyIcon(nid.hIcon);
    } else if (!g_settings.showTrayIcon && g_trayAdded) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd   = g_hostWnd;
        nid.uID    = kTrayIconId;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        g_trayAdded = false;
    }
}

void ShowContextMenu(HWND owner) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    HMENU unitSub = CreatePopupMenu();
    AppendMenuW(unitSub, MF_STRING | (!g_settings.unitBits ? MF_CHECKED : 0), IDM_UNIT_BYTES, L"Bytes/s (KB/s, MB/s)");
    AppendMenuW(unitSub, MF_STRING | (g_settings.unitBits ? MF_CHECKED : 0), IDM_UNIT_BITS, L"Bits/s (Kbps, Mbps)");

    HMENU ramSub = CreatePopupMenu();
    AppendMenuW(ramSub, MF_STRING | (g_settings.showRam ? MF_CHECKED : 0), IDM_SHOW_RAM, L"Show RAM");
    AppendMenuW(ramSub, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(ramSub, MF_STRING | (g_settings.ramMode == RamMode::Percent ? MF_CHECKED : 0),
                IDM_RAM_PERCENT, L"Percentage (48%)");
    AppendMenuW(ramSub, MF_STRING | (g_settings.ramMode == RamMode::UsedGB ? MF_CHECKED : 0),
                IDM_RAM_GB, L"Used GB (15.4 GB)");

    HMENU posSub = CreatePopupMenu();
    AppendMenuW(posSub, MF_STRING | (g_settings.posMode == PosMode::LeftOfBatteryHub ? MF_CHECKED : 0),
                IDM_POS_LEFT_BATTERY, L"Left of BatteryHub");
    AppendMenuW(posSub, MF_STRING | (g_settings.posMode == PosMode::NextToTray ? MF_CHECKED : 0),
                IDM_POS_NEXT_TRAY, L"Next to System Tray");

    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(unitSub), L"Units");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(ramSub), L"RAM");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(posSub), L"Position");
    AppendMenuW(menu, MF_STRING | (g_settings.allMonitors ? MF_CHECKED : 0), IDM_ALL_MONITORS, L"Show on All Monitors");
    AppendMenuW(menu, MF_STRING | (g_settings.coloredArrows ? MF_CHECKED : 0), IDM_COLORED_ARROWS, L"Colored Accents");
    AppendMenuW(menu, MF_STRING | (g_settings.showTrayIcon ? MF_CHECKED : 0), IDM_SHOW_TRAY, L"Show Tray Icon");
    AppendMenuW(menu, MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : 0), IDM_AUTOSTART, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_RESET_TOTALS, L"Reset Session Totals");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(owner);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, owner, nullptr);
    PostMessageW(owner, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
        case IDM_UNIT_BYTES:
            g_settings.unitBits = false;
            WriteRegDword(L"UnitBits", 0);
            PaintAllWidgets();
            UpdateAllTooltips();
            RepositionAllWidgets();
            if (g_cardVisible) PaintCard();
            break;
        case IDM_UNIT_BITS:
            g_settings.unitBits = true;
            WriteRegDword(L"UnitBits", 1);
            PaintAllWidgets();
            UpdateAllTooltips();
            RepositionAllWidgets();
            if (g_cardVisible) PaintCard();
            break;
        case IDM_SHOW_RAM:
            g_settings.showRam = !g_settings.showRam;
            WriteRegDword(L"ShowRam", g_settings.showRam ? 1 : 0);
            PaintAllWidgets();
            UpdateAllTooltips();
            RepositionAllWidgets();
            break;
        case IDM_RAM_PERCENT:
            g_settings.ramMode = RamMode::Percent;
            g_settings.showRam = true;
            WriteRegDword(L"RamMode", 0);
            WriteRegDword(L"ShowRam", 1);
            PaintAllWidgets();
            UpdateAllTooltips();
            RepositionAllWidgets();
            break;
        case IDM_RAM_GB:
            g_settings.ramMode = RamMode::UsedGB;
            g_settings.showRam = true;
            WriteRegDword(L"RamMode", 1);
            WriteRegDword(L"ShowRam", 1);
            PaintAllWidgets();
            UpdateAllTooltips();
            RepositionAllWidgets();
            break;
        case IDM_POS_LEFT_BATTERY:
            g_settings.posMode = PosMode::LeftOfBatteryHub;
            WriteRegDword(L"PosMode", 0);
            for (auto& w : g_widgets) w.lastPos = { INT_MIN, INT_MIN };
            RepositionAllWidgets();
            break;
        case IDM_POS_NEXT_TRAY:
            g_settings.posMode = PosMode::NextToTray;
            WriteRegDword(L"PosMode", 1);
            for (auto& w : g_widgets) w.lastPos = { INT_MIN, INT_MIN };
            RepositionAllWidgets();
            break;
        case IDM_ALL_MONITORS:
            g_settings.allMonitors = !g_settings.allMonitors;
            WriteRegDword(L"AllMonitors", g_settings.allMonitors ? 1 : 0);
            if (g_settings.allMonitors && g_uiaWake) SetEvent(g_uiaWake);
            RepositionAllWidgets();
            break;
        case IDM_COLORED_ARROWS:
            g_settings.coloredArrows = !g_settings.coloredArrows;
            WriteRegDword(L"ColoredArrows", g_settings.coloredArrows ? 1 : 0);
            PaintAllWidgets();
            if (g_cardVisible) PaintCard();
            break;
        case IDM_SHOW_TRAY:
            g_settings.showTrayIcon = !g_settings.showTrayIcon;
            WriteRegDword(L"ShowTrayIcon", g_settings.showTrayIcon ? 1 : 0);
            SyncTrayIcon();
            break;
        case IDM_AUTOSTART:
            SetAutostart(!IsAutostartEnabled());
            break;
        case IDM_RESET_TOTALS:
            g_stats.totalDown = 0;
            g_stats.totalUp   = 0;
            UpdateAllTooltips();
            if (g_cardVisible) PaintCard();
            break;
        case IDM_EXIT:
            PostQuitMessage(0);
            break;
        default:
            break;
    }
}

LRESULT CALLBACK CardWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) {
                HideCard();
            }
            return 0;
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                HideCard();
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

LRESULT CALLBACK WidgetWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    BarWidget* w = FindWidgetByHwnd(hwnd);
    switch (msg) {
        case WM_MOUSEMOVE:
            if (w && !w->hover) {
                w->hover = true;
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                PaintBarWidget(*w);
            }
            return 0;
        case WM_MOUSELEAVE:
            if (w && w->hover) {
                w->hover = false;
                PaintBarWidget(*w);
            }
            return 0;
        case WM_LBUTTONUP:
            ToggleCard(hwnd);
            return 0;
        case WM_RBUTTONUP:
            HideCard();
            ShowContextMenu(g_hostWnd ? g_hostWnd : hwnd);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == g_taskbarCreatedMsg && g_taskbarCreatedMsg != 0) {
        HideCard();
        DestroyAllWidgets();
        g_trayAdded = false;
        SyncTrayIcon();
        RepositionAllWidgets();
        if (g_uiaWake) SetEvent(g_uiaWake);
        return 0;
    }
    switch (msg) {
        case WM_REFRESH_LAYOUT:
            RepositionAllWidgets();
            return 0;
        case WM_TIMER:
            if (wParam == kTimerSample) {
                SampleNetwork();
                PaintAllWidgets();
                UpdateAllTooltips();
                RepositionAllWidgets();
                if (g_cardVisible) PaintCard();
            } else if (wParam == kTimerLayout) {
                RepositionAllWidgets();
            }
            return 0;
        case WM_SETTINGCHANGE:
            RefreshTheme();
            PaintAllWidgets();
            if (g_cardVisible) PaintCard();
            return 0;
        case WM_DISPLAYCHANGE:
            for (auto& w : g_widgets) w.lastPos = { INT_MIN, INT_MIN };
            if (g_uiaWake) SetEvent(g_uiaWake);
            RepositionAllWidgets();
            if (g_cardVisible) PaintCard();
            return 0;
        case WM_TRAYICON:
            if (LOWORD(lParam) == WM_LBUTTONUP) {
                HWND primaryWnd = (!g_widgets.empty() ? g_widgets[0].wnd : nullptr);
                ToggleCard(primaryWnd);
            } else if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
                HideCard();
                ShowContextMenu(hwnd);
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kTimerSample);
            KillTimer(hwnd, kTimerLayout);
            InterlockedExchange(&g_uiaStop, 1);
            if (g_uiaWake) SetEvent(g_uiaWake);
            if (g_uiaThread) {
                WaitForSingleObject(g_uiaThread, 1500);
                CloseHandle(g_uiaThread);
                g_uiaThread = nullptr;
            }
            if (g_uiaWake) {
                CloseHandle(g_uiaWake);
                g_uiaWake = nullptr;
            }
            if (g_cardWnd) {
                DestroyWindow(g_cardWnd);
                g_cardWnd = nullptr;
                g_cardVisible = false;
            }
            DestroyAllWidgets();
            if (g_trayAdded) {
                NOTIFYICONDATAW nid{};
                nid.cbSize = sizeof(nid);
                nid.hWnd   = hwnd;
                nid.uID    = kTrayIconId;
                Shell_NotifyIconW(NIM_DELETE, &nid);
                g_trayAdded = false;
            }
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (!mutex) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND old = FindWindowW(kHostClass, kAppName)) {
            PostMessageW(old, WM_CLOSE, 0, 0);
        }
        DWORD w = WaitForSingleObject(mutex, 2000);
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
            CloseHandle(mutex);
            return 0;
        }
    }

    g_inst = hInst;
    QueryPerformanceFrequency(&g_qpcFreq);
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    LoadSettings();
    RefreshTheme();
    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW hc{};
    hc.cbSize        = sizeof(hc);
    hc.lpfnWndProc   = HostWndProc;
    hc.hInstance     = hInst;
    hc.lpszClassName = kHostClass;
    RegisterClassExW(&hc);

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = WidgetWndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWidgetClass;
    RegisterClassExW(&wc);

    WNDCLASSEXW cc{};
    cc.cbSize        = sizeof(cc);
    cc.lpfnWndProc   = CardWndProc;
    cc.hInstance     = hInst;
    cc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    cc.lpszClassName = kCardClass;
    RegisterClassExW(&cc);

    // Top-level hidden host window (not HWND_MESSAGE) so it receives TaskbarCreated and WM_SETTINGCHANGE.
    g_hostWnd = CreateWindowExW(WS_EX_TOOLWINDOW, kHostClass, kAppName, WS_POPUP,
                                0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (!g_hostWnd) {
        CloseHandle(mutex);
        CoUninitialize();
        return 1;
    }

    g_uiaWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_uiaThread = CreateThread(nullptr, 0, UiaThreadProc, nullptr, 0, nullptr);

    SampleNetwork();
    SyncTrayIcon();
    RepositionAllWidgets();

    SetTimer(g_hostWnd, kTimerSample, 1000, nullptr);
    SetTimer(g_hostWnd, kTimerLayout, 400, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_cardSmallFmt.Reset();
    g_cardTitleFmt.Reset();
    g_textFmt.Reset();
    g_tabularTypo.Reset();
    g_dcTarget.Reset();
    g_dwFactory.Reset();
    g_d2dFactory.Reset();
    CoUninitialize();
    CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
