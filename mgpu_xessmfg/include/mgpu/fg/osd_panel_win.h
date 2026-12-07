// ============================================================================
//  mgpu_xessmfg / fg / osd_panel_win.h
//
//  OSD 面板：把一个字符串画进一个**分层窗口**（per-pixel alpha，药丸形半透明底）。
//  照搬老消费者 `dynamic_frame/osd_panel.h`（GDI + UpdateLayeredWindow）：
//    · flip-model 交换链没有 IDXGISurface1::GetDC，画不了字；
//    · OSD 若和呈现共用交换链会打断独立翻转（老仓实测 5.3ms -> 7.2ms）；
//    · 分层窗口完全独立，400ms 一次的 blit 成本可忽略。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <cstring>

namespace mgpu::fg {

inline void osd_panel_render(HWND wnd, const wchar_t* text, int len,
                             int scr_x, int scr_y, int dpi) {
    if (wnd == nullptr || text == nullptr || len <= 0) { return; }
    if (dpi <= 0) { dpi = 96; }

    const int fh = MulDiv(13, dpi, 96);
    const int pad_x = MulDiv(10, dpi, 96);
    const int pad_y = MulDiv(4, dpi, 96);

    HDC screen = GetDC(nullptr);
    if (screen == nullptr) { return; }
    HDC mdc = CreateCompatibleDC(screen);
    // 字体按 DPI 缓存：每次 400ms 重画都 CreateFont 会在热线程上制造无谓的 GDI 开销。
    static HFONT cached_font = nullptr;
    static int cached_dpi = 0;
    if (cached_font == nullptr || cached_dpi != dpi) {
        if (cached_font != nullptr) { DeleteObject(cached_font); }
        cached_font = CreateFontW(-fh, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                                  L"Segoe UI");
        cached_dpi = dpi;
    }
    HFONT font = cached_font;
    if (mdc == nullptr || font == nullptr) {
        if (mdc != nullptr) { DeleteDC(mdc); }
        ReleaseDC(nullptr, screen);
        return;
    }
    HGDIOBJ old_font = SelectObject(mdc, font);
    SIZE sz{};
    GetTextExtentPoint32W(mdc, text, len, &sz);
    const int w = sz.cx + pad_x * 2;
    const int h = sz.cy + pad_y * 2;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;                  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(mdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib != nullptr && bits != nullptr) {
        HGDIOBJ old_bmp = SelectObject(mdc, dib);
        BYTE* px = static_cast<BYTE*>(bits);
        std::memset(px, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

        // 药丸形半透明底（只写 alpha，颜色留黑 -> 合成为深色蒙层）
        const int rr = h / 2;
        for (int y = 0; y < h; ++y) {
            const int dy = (y < rr) ? (rr - y) : ((y >= h - rr) ? (y - (h - 1 - rr)) : 0);
            for (int x = 0; x < w; ++x) {
                const int dx = (x < rr) ? (rr - x) : ((x >= w - rr) ? (x - (w - 1 - rr)) : 0);
                if (dx != 0 && dy != 0 && dx * dx + dy * dy > rr * rr) { continue; }
                px[(static_cast<size_t>(y) * static_cast<size_t>(w) + x) * 4u + 3u] = 150;
            }
        }

        // 文字：GDI 把覆盖率写进 RGB 不动 alpha，之后再统一转成预乘白
        SetBkMode(mdc, TRANSPARENT);
        SetTextColor(mdc, RGB(255, 255, 255));
        RECT tr{ pad_x, pad_y, w - pad_x, h - pad_y };
        DrawTextW(mdc, text, len, &tr, DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_NOPREFIX);

        const size_t cnt = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < cnt; ++i) {
            BYTE* p = px + i * 4u;
            const BYTE v = (p[0] > p[1]) ? ((p[0] > p[2]) ? p[0] : p[2])
                                         : ((p[1] > p[2]) ? p[1] : p[2]);
            const int a = v + p[3] * (255 - v) / 255;
            p[0] = p[1] = p[2] = v;
            p[3] = static_cast<BYTE>(a > 255 ? 255 : a);
        }

        POINT dst{ scr_x, scr_y };
        SIZE size{ w, h };
        POINT src{ 0, 0 };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(wnd, screen, &dst, &size, mdc, &src, 0, &bf, ULW_ALPHA);

        // 只第一次 Show/topmost：每次都做会把叠加窗口在窗口栈里翻来翻去（老仓实测会
        // 把 OSD 顶掉又露出来，形成 400ms 的慢闪，并且打断独立翻转）。
        static HWND primed = nullptr;
        if (primed != wnd) {
            primed = wnd;
            ShowWindow(wnd, SW_SHOWNOACTIVATE);
            SetWindowPos(wnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }

        SelectObject(mdc, old_bmp);
        DeleteObject(dib);
    }
    SelectObject(mdc, old_font);
    DeleteDC(mdc);
    ReleaseDC(nullptr, screen);
}

}  // namespace mgpu::fg
#endif  // _WIN32
