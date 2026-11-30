#pragma once

// 自編版新增（2026-12-01，Step 14 抽共用）：分層視窗（WS_EX_LAYERED）貼圖用的畫面緩衝。
// 原本音量、輸出裝置（清單與滑過面板）、封面放大、封面線、模式卡、分段切換卡片、滑鼠提示、下一首卡片、VU 表
// 各自寫一份「建 32 位元預乘 alpha 的 DIB、建記憶體 DC、選進去、UpdateLayeredWindow」。
// 每個元件貼上時的參數（位置、螢幕 DC、不透明度）照原本各自的寫法傳，這裡只收共同的部分。

#include <functional>

namespace cui::nocturne_layered {

// 32 位元預乘 alpha、由上往下的 DIB，已經選進自己的記憶體 DC。大小不變就沿用（重複使用的元件放成成員）
class Buffer {
public:
    Buffer() = default;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    ~Buffer() { reset(); }

    // 大小不同或還沒建就重建；建不起來傳 false，緩衝變成空的
    bool ensure(int width, int height)
    {
        if (m_bits && width == m_width && height == m_height)
            return true;
        reset();

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        const auto screen_dc = wil::GetDC(nullptr);
        void* bits{};
        wil::unique_hbitmap bitmap(CreateDIBSection(screen_dc.get(), &info, DIB_RGB_COLORS, &bits, nullptr, 0));
        wil::unique_hdc dc(CreateCompatibleDC(screen_dc.get()));
        if (!bitmap || !bits || !dc)
            return false;

        m_old_bitmap = SelectObject(dc.get(), bitmap.get());
        m_bitmap = std::move(bitmap);
        m_dc = std::move(dc);
        m_bits = bits;
        m_width = width;
        m_height = height;
        return true;
    }

    // 先把 DIB 從 DC 裡換出來再刪（還選在 DC 裡的 bitmap 刪不掉）
    void reset()
    {
        if (m_dc && m_old_bitmap)
            SelectObject(m_dc.get(), m_old_bitmap);
        m_old_bitmap = nullptr;
        m_dc.reset();
        m_bitmap.reset();
        m_bits = nullptr;
        m_width = m_height = 0;
    }

    bool valid() const { return m_bits != nullptr; }
    HDC dc() const { return m_dc.get(); }
    uint32_t* pixels() const { return static_cast<uint32_t*>(m_bits); }
    BYTE* bytes() const { return static_cast<BYTE*>(m_bits); }
    int width() const { return m_width; }
    int height() const { return m_height; }
    size_t byte_size() const { return static_cast<size_t>(m_width) * m_height * 4; }

    // 整張貼到 wnd。origin＝視窗左上角的螢幕座標（nullptr＝不移動）；alpha＝整個視窗再乘上的不透明度；
    // screen_dc＝UpdateLayeredWindow 的 hdcDst（有的元件傳螢幕 DC、有的傳 nullptr，照原本的寫法）
    BOOL present(HWND wnd, HDC screen_dc, const POINT* origin, BYTE alpha) const
    {
        SIZE size{m_width, m_height};
        POINT source{0, 0};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
        return UpdateLayeredWindow(
            wnd, screen_dc, const_cast<POINT*>(origin), &size, m_dc.get(), &source, 0, &blend, ULW_ALPHA);
    }

private:
    wil::unique_hbitmap m_bitmap;
    wil::unique_hdc m_dc;
    HGDIOBJ m_old_bitmap{};
    void* m_bits{};
    int m_width{};
    int m_height{};
};

// 在緩衝上用 GDI+ 畫：先清成全透明再交給 draw。antialias＝先開圖形與文字反鋸齒
// （封面線的熱區不開：整塊填 1/255 的底，開了邊緣那圈會被捨入成 0、滑鼠穿過去）
inline void paint(Buffer& buffer, const std::function<void(Gdiplus::Graphics&)>& draw, bool antialias = true)
{
    Gdiplus::Bitmap canvas(buffer.width(), buffer.height(), buffer.width() * 4, PixelFormat32bppPARGB, buffer.bytes());
    Gdiplus::Graphics g(&canvas);
    if (antialias) {
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    }
    g.Clear(Gdiplus::Color(0, 0, 0, 0));
    draw(g);
}

// 畫一次就丟：建一張緩衝、畫好、用螢幕 DC 貼到 wnd（origin＝nullptr 不移動視窗）
inline void present_drawn(HWND wnd, const POINT* origin, int width, int height, BYTE alpha,
    const std::function<void(Gdiplus::Graphics&)>& draw, bool antialias = true)
{
    Buffer buffer;
    if (!buffer.ensure(width, height))
        return;
    paint(buffer, draw, antialias);
    const auto screen_dc = wil::GetDC(nullptr);
    buffer.present(wnd, screen_dc.get(), origin, alpha);
}

} // namespace cui::nocturne_layered
