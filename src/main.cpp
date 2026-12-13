#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <shellapi.h>
#include <commctrl.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kAppName[]        = L"NetSpeedBar";
constexpr wchar_t kHostClass[]      = L"NetSpeedBarHost";
constexpr wchar_t kWidgetClass[]    = L"NetSpeedBarWidget";
constexpr wchar_t kRegKey[]         = L"Software\\NetSpeedBar";
constexpr wchar_t kRunRegKey[]      = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kMutexName[]      = L"Local\\NetSpeedBar_SingleInstance";

constexpr UINT WM_TRAYICON          = WM_APP + 10;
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

HINSTANCE g_inst                 = nullptr;
HWND g_hostWnd                   = nullptr;
HWND g_taskbar                   = nullptr;
HWND g_widgetWnd                 = nullptr;
HWND g_tooltipWnd                = nullptr;
UINT g_taskbarCreatedMsg         = 0;
bool g_lightTheme                = false;
bool g_hover                     = false;
bool g_trayAdded                 = false;
int g_dpi                        = 96;
SIZE g_widgetSize                = {};
SIZE g_lastPlacedSize            = {};
POINT g_lastPos                  = { INT_MIN, INT_MIN };
int g_lastBarH                   = 0;
bool g_widgetVisible             = false;

Settings g_settings;
NetStats g_stats;
std::unordered_map<UINT64, PrevSample> g_prevIf;
LARGE_INTEGER g_qpcFreq          = {};
LARGE_INTEGER g_lastQpc          = {};
bool g_hasLastQpc                = false;

ComPtr<ID2D1Factory> g_d2dFactory;
ComPtr<IDWriteFactory> g_dwFactory;
ComPtr<ID2D1DCRenderTarget> g_dcTarget;
ComPtr<IDWriteTextFormat> g_textFmt;
ComPtr<IDWriteTypography> g_tabularTypo;
int g_cachedFmtDpi               = 0;

int Px(int dp, int dpi = g_dpi) {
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

bool EnsureD2DResources() {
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
    if (!g_textFmt || g_cachedFmtDpi != g_dpi) {
        g_textFmt.Reset();
        const wchar_t* chosenFont = L"Segoe UI";
        ComPtr<IDWriteFontCollection> sysFonts;
        if (SUCCEEDED(g_dwFactory->GetSystemFontCollection(sysFonts.GetAddressOf()))) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(sysFonts->FindFamilyName(L"Segoe UI Variable Text", &idx, &exists)) && exists) {
                chosenFont = L"Segoe UI Variable Text";
            }
        }
        float fontSize = static_cast<float>(Px(11));
        if (FAILED(g_dwFactory->CreateTextFormat(
                chosenFont, nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                fontSize, L"", g_textFmt.GetAddressOf()))) {
            return false;
        }
        g_cachedFmtDpi = g_dpi;
    }
    return true;
}

float MeasureStringWidth(const std::wstring& s) {
    if (!EnsureD2DResources() || !g_textFmt) return static_cast<float>(Px(64));
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(g_dwFactory->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()),
                                             g_textFmt.Get(), 1000.0f, 100.0f, layout.GetAddressOf()))) {
        return static_cast<float>(Px(64));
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

LayoutMetrics ComputeLayoutMetrics(int barHeight) {
    LayoutMetrics lm{};
    float padX = static_cast<float>(Px(7));

    float netValW = g_settings.unitBits
        ? std::max({ MeasureStringWidth(L"99.9 Mbps"), MeasureStringWidth(L"999 Kbps"), MeasureStringWidth(L"1.00 Gbps") })
        : std::max({ MeasureStringWidth(L"99.9 MB/s"), MeasureStringWidth(L"999 KB/s"), MeasureStringWidth(L"1.00 GB/s") });
    lm.arrowW   = std::max(MeasureStringWidth(L"↓"), MeasureStringWidth(L"↑"));
    lm.arrowGap = static_cast<float>(Px(3));
    float netW  = std::ceil(netValW + lm.arrowGap + lm.arrowW);

    float curX = padX;
    if (g_settings.showRam) {
        const wchar_t* worstRam = (g_settings.ramMode == RamMode::UsedGB) ? L"99.9 GB" : L"100%";
        float ramW = std::ceil(std::max(MeasureStringWidth(L"RAM"), MeasureStringWidth(worstRam)));
        lm.ramLeft  = curX;
        lm.ramRight = curX + ramW;
        curX        = lm.ramRight + static_cast<float>(Px(6));
        lm.sepX     = curX;
        curX       += static_cast<float>(Px(7));
    }

    lm.netLeft  = curX;
    lm.netRight = curX + netW;
    curX        = lm.netRight + padX;

    lm.total.cx = static_cast<int>(std::ceil(curX));
    lm.total.cy = std::max(barHeight, Px(30));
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

void PaintWidget() {
    if (!g_widgetWnd || !g_taskbar) return;
    RECT barRect{};
    if (!GetWindowRect(g_taskbar, &barRect)) return;
    int barH = std::max(1, static_cast<int>(barRect.bottom - barRect.top));

    UINT barDpi = GetDpiForWindow(g_taskbar);
    if (barDpi > 0) g_dpi = static_cast<int>(barDpi);
    if (!EnsureD2DResources()) return;

    LayoutMetrics lm = ComputeLayoutMetrics(barH);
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

        if (g_hover) {
            ComPtr<ID2D1SolidColorBrush> hoverBrush;
            D2D1_COLOR_F hc = g_lightTheme
                ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f)
                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f);
            if (SUCCEEDED(g_dcTarget->CreateSolidColorBrush(hc, hoverBrush.GetAddressOf()))) {
                float marginX = static_cast<float>(Px(1));
                float marginY = static_cast<float>(Px(4));
                D2D1_ROUNDED_RECT rr{
                    D2D1::RectF(marginX, marginY, static_cast<float>(sz.cx) - marginX, static_cast<float>(sz.cy) - marginY),
                    static_cast<float>(Px(5)), static_cast<float>(Px(5))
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
            float rowH = static_cast<float>(Px(14));
            float totalH = rowH * 2.0f;
            float yStart = (static_cast<float>(sz.cy) - totalH) * 0.5f;

            if (g_settings.showRam) {
                DrawCenteredLine(L"RAM", lm.ramLeft, lm.ramRight, yStart, rowH, DWRITE_TEXT_ALIGNMENT_CENTER, ramLblBrush.Get());
                DrawCenteredLine(FormatRamValue(), lm.ramLeft, lm.ramRight, yStart + rowH, rowH,
                                 DWRITE_TEXT_ALIGNMENT_CENTER, ramValBrush.Get());

                float sepTop = yStart + static_cast<float>(Px(4));
                float sepBot = yStart + totalH - static_cast<float>(Px(4));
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
    if (UpdateLayeredWindow(g_widgetWnd, screenDC, nullptr, &wndSz, memDC, &src, 0, &bf, ULW_ALPHA)) {
        g_widgetSize = sz;
    }

    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
}

void UpdateTooltipText() {
    if (!g_tooltipWnd || !g_widgetWnd) return;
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

    TOOLINFOW ti{};
    ti.cbSize   = sizeof(ti);
    ti.uFlags   = TTF_IDISHWND;
    ti.hwnd     = g_widgetWnd;
    ti.uId      = reinterpret_cast<UINT_PTR>(g_widgetWnd);
    ti.lpszText = const_cast<wchar_t*>(text.c_str());
    SendMessageW(g_tooltipWnd, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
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

HWND FindPrimaryTaskbar() {
    // Prefer the visible Explorer Shell_TrayWnd (same rule as BatteryHub when docks create secondary Shell_TrayWnd).
    for (HWND t = FindWindowExW(nullptr, nullptr, L"Shell_TrayWnd", nullptr); t;
         t = FindWindowExW(nullptr, t, L"Shell_TrayWnd", nullptr)) {
        if (IsWindowVisible(t)) return t;
    }
    return FindWindowW(L"Shell_TrayWnd", nullptr);
}

void DestroyWidget() {
    if (g_tooltipWnd) {
        DestroyWindow(g_tooltipWnd);
        g_tooltipWnd = nullptr;
    }
    if (g_widgetWnd) {
        DestroyWindow(g_widgetWnd);
        g_widgetWnd = nullptr;
    }
    g_taskbar = nullptr;
    g_widgetSize = {};
    g_lastPlacedSize = {};
    g_lastPos = { INT_MIN, INT_MIN };
    g_lastBarH = 0;
    g_widgetVisible = false;
    g_hover = false;
}

bool EnsureWidgetCreated() {
    HWND tb = FindPrimaryTaskbar();
    if (!tb || !IsWindow(tb)) {
        DestroyWidget();
        return false;
    }
    if (g_widgetWnd && IsWindow(g_widgetWnd) && g_taskbar == tb) {
        return true;
    }
    DestroyWidget();
    g_taskbar = tb;
    UINT barDpi = GetDpiForWindow(tb);
    if (barDpi > 0) g_dpi = static_cast<int>(barDpi);

    g_widgetWnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_NOACTIVATE,
        kWidgetClass, L"NetSpeedBar",
        WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 1, 1,
        tb, nullptr, g_inst, nullptr);
    if (!g_widgetWnd) {
        g_taskbar = nullptr;
        return false;
    }

    g_tooltipWnd = CreateWindowExW(
        WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        g_widgetWnd, nullptr, g_inst, nullptr);
    if (g_tooltipWnd) {
        SendMessageW(g_tooltipWnd, TTM_SETMAXTIPWIDTH, 0, 400);
        TOOLINFOW ti{};
        ti.cbSize   = sizeof(ti);
        ti.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd     = g_widgetWnd;
        ti.uId      = reinterpret_cast<UINT_PTR>(g_widgetWnd);
        ti.lpszText = const_cast<wchar_t*>(L"NetSpeedBar");
        SendMessageW(g_tooltipWnd, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    }

    PaintWidget();
    UpdateTooltipText();
    return true;
}

void RepositionWidget() {
    if (!EnsureWidgetCreated()) return;

    RECT bar{};
    if (!GetWindowRect(g_taskbar, &bar) || bar.right <= bar.left || bar.bottom <= bar.top) return;

    // Only support horizontal taskbars (bottom/top); hide cleanly if docked vertically.
    if ((bar.bottom - bar.top) > (bar.right - bar.left)) {
        if (g_widgetVisible) {
            ShowWindow(g_widgetWnd, SW_HIDE);
            g_widgetVisible = false;
        }
        return;
    }

    int barH = static_cast<int>(bar.bottom - bar.top);
    UINT barDpi = GetDpiForWindow(g_taskbar);
    int newDpi = barDpi > 0 ? static_cast<int>(barDpi) : 96;
    if (newDpi != g_dpi || barH != g_lastBarH || g_widgetSize.cx <= 0) {
        g_dpi = newDpi;
        g_lastBarH = barH;
        PaintWidget();
    }
    if (g_widgetSize.cx <= 0 || g_widgetSize.cy <= 0) return;

    HWND tray = FindWindowExW(g_taskbar, nullptr, L"TrayNotifyWnd", nullptr);
    RECT tr{};
    if (!tray || !IsWindowVisible(tray) || !GetWindowRect(tray, &tr) || tr.right <= tr.left) return;

    bool rtl = (GetWindowLongW(g_taskbar, GWL_EXSTYLE) & WS_EX_LAYOUTRTL) != 0;
    int edge = rtl ? tr.right : tr.left;

    // Step past Windows 10 News & Interests / Weather if present.
    if (!rtl) {
        for (const wchar_t* cls : { L"ShellFeedsTaskbarViewWindow", L"DynamicContent2" }) {
            HWND feeds = FindWindowExW(g_taskbar, nullptr, cls, nullptr);
            RECT fr{};
            if (feeds && IsWindowVisible(feeds) && GetWindowRect(feeds, &fr) && fr.right > fr.left && fr.left < edge) {
                edge = fr.left;
            }
        }
    }

    // If configured to sit left of BatteryHub, find BatteryHub's strip(s) on this taskbar and dock next to them.
    if (g_settings.posMode == PosMode::LeftOfBatteryHub) {
        for (const wchar_t* bhCls : { L"WirelessBatteryWidget", L"WirelessBatteryNowPlaying" }) {
            for (HWND bh = FindWindowExW(g_taskbar, nullptr, bhCls, nullptr); bh;
                 bh = FindWindowExW(g_taskbar, bh, bhCls, nullptr)) {
                if (!IsWindowVisible(bh)) continue;
                RECT br{};
                if (!GetWindowRect(bh, &br) || br.right <= br.left) continue;
                if (!rtl) {
                    // Only anchor against BatteryHub strips docked on the tray side (not FarLeft/AfterApps).
                    if (br.left < edge && br.right <= tr.left + Px(8) && br.left > bar.left + (bar.right - bar.left) / 2) {
                        edge = br.left;
                    }
                } else {
                    if (br.right > edge && br.left >= tr.right - Px(8) && br.right < bar.right - (bar.right - bar.left) / 2) {
                        edge = br.right;
                    }
                }
            }
        }
    }

    int gap = Px(4);
    int screenLeft = rtl ? (edge + gap) : (edge - g_widgetSize.cx - gap);

    // Avoid overlapping Start button / far edge.
    if (screenLeft < bar.left + Px(48) || screenLeft + g_widgetSize.cx > bar.right) {
        if (g_widgetVisible) {
            ShowWindow(g_widgetWnd, SW_HIDE);
            g_widgetVisible = false;
        }
        return;
    }

    POINT clientPt{ rtl ? (screenLeft + g_widgetSize.cx) : screenLeft, bar.top };
    ScreenToClient(g_taskbar, &clientPt);

    bool needRaise = CoveredByOtherSibling(g_widgetWnd);
    if (g_widgetVisible && clientPt.x == g_lastPos.x && clientPt.y == g_lastPos.y &&
        g_widgetSize.cx == g_lastPlacedSize.cx && g_widgetSize.cy == g_lastPlacedSize.cy && !needRaise) {
        return;
    }

    g_lastPos = clientPt;
    g_lastPlacedSize = g_widgetSize;
    g_widgetVisible = true;
    SetWindowPos(g_widgetWnd, HWND_TOP, clientPt.x, clientPt.y, g_widgetSize.cx, g_widgetSize.cy,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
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
            PaintWidget();
            UpdateTooltipText();
            RepositionWidget();
            break;
        case IDM_UNIT_BITS:
            g_settings.unitBits = true;
            WriteRegDword(L"UnitBits", 1);
            PaintWidget();
            UpdateTooltipText();
            RepositionWidget();
            break;
        case IDM_SHOW_RAM:
            g_settings.showRam = !g_settings.showRam;
            WriteRegDword(L"ShowRam", g_settings.showRam ? 1 : 0);
            PaintWidget();
            UpdateTooltipText();
            RepositionWidget();
            break;
        case IDM_RAM_PERCENT:
            g_settings.ramMode = RamMode::Percent;
            g_settings.showRam = true;
            WriteRegDword(L"RamMode", 0);
            WriteRegDword(L"ShowRam", 1);
            PaintWidget();
            UpdateTooltipText();
            RepositionWidget();
            break;
        case IDM_RAM_GB:
            g_settings.ramMode = RamMode::UsedGB;
            g_settings.showRam = true;
            WriteRegDword(L"RamMode", 1);
            WriteRegDword(L"ShowRam", 1);
            PaintWidget();
            UpdateTooltipText();
            RepositionWidget();
            break;
        case IDM_POS_LEFT_BATTERY:
            g_settings.posMode = PosMode::LeftOfBatteryHub;
            WriteRegDword(L"PosMode", 0);
            g_lastPos = { INT_MIN, INT_MIN };
            RepositionWidget();
            break;
        case IDM_POS_NEXT_TRAY:
            g_settings.posMode = PosMode::NextToTray;
            WriteRegDword(L"PosMode", 1);
            g_lastPos = { INT_MIN, INT_MIN };
            RepositionWidget();
            break;
        case IDM_COLORED_ARROWS:
            g_settings.coloredArrows = !g_settings.coloredArrows;
            WriteRegDword(L"ColoredArrows", g_settings.coloredArrows ? 1 : 0);
            PaintWidget();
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
            UpdateTooltipText();
            break;
        case IDM_EXIT:
            PostQuitMessage(0);
            break;
        default:
            break;
    }
}

LRESULT CALLBACK WidgetWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEMOVE:
            if (!g_hover) {
                g_hover = true;
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                PaintWidget();
            }
            return 0;
        case WM_MOUSELEAVE:
            if (g_hover) {
                g_hover = false;
                PaintWidget();
            }
            return 0;
        case WM_RBUTTONUP:
            ShowContextMenu(g_hostWnd ? g_hostWnd : hwnd);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == g_taskbarCreatedMsg && g_taskbarCreatedMsg != 0) {
        DestroyWidget();
        g_trayAdded = false;
        SyncTrayIcon();
        RepositionWidget();
        return 0;
    }
    switch (msg) {
        case WM_TIMER:
            if (wParam == kTimerSample) {
                SampleNetwork();
                PaintWidget();
                UpdateTooltipText();
                RepositionWidget();
            } else if (wParam == kTimerLayout) {
                RepositionWidget();
            }
            return 0;
        case WM_SETTINGCHANGE:
            RefreshTheme();
            PaintWidget();
            return 0;
        case WM_DISPLAYCHANGE:
            g_lastPos = { INT_MIN, INT_MIN };
            RepositionWidget();
            return 0;
        case WM_TRAYICON:
            if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
                ShowContextMenu(hwnd);
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kTimerSample);
            KillTimer(hwnd, kTimerLayout);
            DestroyWidget();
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

    // Top-level hidden host window (not HWND_MESSAGE) so it receives TaskbarCreated and WM_SETTINGCHANGE.
    g_hostWnd = CreateWindowExW(WS_EX_TOOLWINDOW, kHostClass, kAppName, WS_POPUP,
                                0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (!g_hostWnd) {
        CloseHandle(mutex);
        CoUninitialize();
        return 1;
    }

    SampleNetwork();
    SyncTrayIcon();
    RepositionWidget();

    SetTimer(g_hostWnd, kTimerSample, 1000, nullptr);
    SetTimer(g_hostWnd, kTimerLayout, 400, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_textFmt.Reset();
    g_tabularTypo.Reset();
    g_dcTarget.Reset();
    g_dwFactory.Reset();
    g_d2dFactory.Reset();
    CoUninitialize();
    CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
