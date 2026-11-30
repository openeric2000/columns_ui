#pragma once

// 自編版新增（2026-11-30，效能盤點 Step 14 抽共用）：播放器各元件原本各寫一份的小工具，集中在這裡。
// 只放跟外觀無關的機制；浮動元件的外觀（底色、圓角、陰影）在 nocturne_surface.h

namespace cui::nocturne_common {

// ---- DIP 換成目前 DPI 的像素（原本封面放大鈕、輸出裝置、音量滑桿各一份）----

inline int dip(int value)
{
    return uih::scale_dpi_value(value);
}

inline float dip_f(float value)
{
    return value * static_cast<float>(uih::scale_dpi_value(1000)) / 1000.0f;
}

// ---- 緩動曲線 ----

// 跟 CSS 的 cubic-bezier(x1, y1, x2, y2) 相同，給時間比例 x 求進度（原本 splitter_window.cpp、now_playing_style_transition.cpp 各一份）
inline double cubic_bezier(double x1, double y1, double x2, double y2, double x)
{
    // 起點 (0,0)、終點 (1,1) 的三次貝茲曲線，在參數 t 的值
    const auto sample = [](double p1, double p2, double t) {
        return ((1 + 3 * p1 - 3 * p2) * t + (3 * p2 - 6 * p1)) * t * t + 3 * p1 * t;
    };

    // x 隨 t 單調遞增，用二分法找出對應的 t
    double low = 0;
    double high = 1;
    double t = x;
    for (int iteration = 0; iteration < 32; ++iteration) {
        const auto value = sample(x1, x2, t);
        if (std::abs(value - x) < 1e-6)
            break;
        if (value < x)
            low = t;
        else
            high = t;
        t = (low + high) / 2;
    }

    return sample(y1, y2, t);
}

// 沒有現成導數公式的緩動曲線，用數值微分求斜率（給 nocturne_dcomp::make_animation 的 slope）
template <typename Ease>
auto numeric_slope(Ease ease)
{
    return [ease](double x) {
        constexpr double h = 1e-4;
        const auto a = std::max(0.0, x - h);
        const auto b = std::min(1.0, x + h);
        return (ease(b) - ease(a)) / (b - a);
    };
}

} // namespace cui::nocturne_common
