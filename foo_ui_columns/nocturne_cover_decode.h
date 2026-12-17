#pragma once

// 自編版新增（2026-12-17）：Nocturne 自寫的幾處讀封面共用（紀錄頁縮圖、下一首提示卡片、靜態頁、提早換歌的封面蓋層）
// GDI+ 讀得到的照舊用 GDI+；讀不了的（WebP：偽物語 OP2、OP3 的 WAV 嵌的就是 WebP、標籤寫 image/jpeg）
// 改用 WIC 解成 32 位元 BGRA，再包成 GDI+ 點陣圖，後面裁切、縮圖的流程不用改。
// 原本這幾處只用 GDI+，WebP 封面在紀錄頁沒有縮圖、在提示卡片和蓋層變成沒封面佔位圖；虛化背景（expanded_cover_bg.cpp）
// 2026-12-15 已經用同一個做法修過。呼叫的執行緒還沒初始化 COM 也可以（背景執行緒），已經是 STA 也可以（主執行緒）

#include "wic.h"

namespace cui::nocturne_cover {

class DecodedImage;
inline DecodedImage decode(const void* data, size_t size);

class DecodedImage {
public:
    Gdiplus::Bitmap* get() const { return m_bitmap.get(); }
    explicit operator bool() const { return m_bitmap != nullptr; }
    int width() const { return m_bitmap ? static_cast<int>(m_bitmap->GetWidth()) : 0; }
    int height() const { return m_bitmap ? static_cast<int>(m_bitmap->GetHeight()) : 0; }

private:
    friend DecodedImage decode(const void* data, size_t size);

    // 宣告順序就是生命週期：點陣圖最先釋放。GDI+ 從資料流讀的點陣圖會留著資料流；WIC 那條的點陣圖直接指著 m_pixels 的記憶體
    wic::BitmapData m_pixels;
    wil::com_ptr<IStream> m_stream;
    std::unique_ptr<Gdiplus::Bitmap> m_bitmap;
};

// 讀不了（或資料是空的）回傳空的 DecodedImage；不丟例外。呼叫前要先啟動過 GDI+
inline DecodedImage decode(const void* data, size_t size)
{
    DecodedImage image;
    if (!data || size == 0)
        return image;

    image.m_stream.attach(SHCreateMemStream(static_cast<const BYTE*>(data), gsl::narrow<UINT>(size)));
    if (image.m_stream) {
        auto bitmap = std::make_unique<Gdiplus::Bitmap>(image.m_stream.get());
        if (bitmap->GetLastStatus() == Gdiplus::Ok && bitmap->GetWidth() > 0 && bitmap->GetHeight() > 0) {
            image.m_bitmap = std::move(bitmap);
            return image;
        }
    }
    image.m_stream.reset();

    try {
        // WIC 要先初始化 COM。RPC_E_CHANGED_MODE 表示這條執行緒已經是 STA（例如主執行緒），照樣能用、也不用結束；
        // 解完就只剩一般記憶體，離開這個區塊就可以結束 COM
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const auto uninitialize = wil::scope_exit([hr] {
            if (SUCCEEDED(hr))
                CoUninitialize();
        });
        image.m_pixels = wic::decode_image_data(data, size);
    } catch (...) {
        image.m_pixels = {};
        return image;
    }
    if (image.m_pixels.width == 0 || image.m_pixels.height == 0 || image.m_pixels.data.empty())
        return image;

    // WIC 解出來是 32 位元 BGRA、不預乘，跟 GDI+ 的 PixelFormat32bppARGB 排列一樣
    auto bitmap = std::make_unique<Gdiplus::Bitmap>(gsl::narrow<INT>(image.m_pixels.width),
        gsl::narrow<INT>(image.m_pixels.height), gsl::narrow<INT>(image.m_pixels.stride), PixelFormat32bppARGB,
        image.m_pixels.data.data());
    if (bitmap->GetLastStatus() == Gdiplus::Ok)
        image.m_bitmap = std::move(bitmap);
    return image;
}

} // namespace cui::nocturne_cover
