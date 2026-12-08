#pragma once

// 自編版新增（2026-12-08）：浮出元件共用的進出場
// 使用者從預覽頁（Nocturne\mockups\chip-popup-motion-preview.html）選 B，照聆聽紀錄頁「i 說明卡」那套：
// - 出現：淡入＋從靠近錨點的那一側浮 4 DIP 到定位，0.16 秒（先快後慢）；收起：反著播（淡出＋沉回錨點那側）
// - 收到一半又叫出來：從目前的透明度與位置接著跑回來，不會先消失再出現
// - 收起可以各自設長度與曲線（set_close）：2026-12-08 使用者在 219 試過，說音量滑桿、輸出裝置滑過面板「離開時有點快」，
//   這兩個改成 0.2 秒、前後都緩（easeInOutSine）；先快後慢的曲線收起時前段一下淡掉七成，大面板看起來像啪一下不見
// - Windows「動畫效果」關掉時直接出現、直接消失；開發版的 NOCTURNE_ANIM_SLOW 一樣能放慢
// - 每一格跟螢幕更新同步（nocturne_segment::FrameClock），位置取整數像素
// 用在：輸出裝置的滑過面板與裝置清單（output_chip.cpp）、滑鼠提示（nocturne_tooltip.cpp）、音量滑桿（volume_chip.cpp）
// 右鍵卡片（封面下排、VU 樣式卡、模式卡）維持原本的淡入＋放大，不走這裡

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

#include "nocturne_segment.h"

namespace cui::nocturne_popup_motion {

inline constexpr float duration_ms = 160.f;
// 收起比較從容的那一種（音量滑桿、輸出裝置滑過面板）
inline constexpr float gentle_close_ms = 200.f;
// 收起時離定位多遠（DIP）
inline constexpr int shift_dip = 4;

enum class Curve {
    // 先快後慢（ease-out cubic）
    out,
    // 前後都緩（easeInOutSine）
    in_out,
};

inline float apply_curve(Curve curve, float t)
{
    if (curve == Curve::in_out)
        return 0.5f - 0.5f * std::cos(3.14159265f * t);
    const auto u = 1.f - t;
    return 1.f - u * u * u;
}

// 分層視窗不要再疊 Windows 自己的顯示／隱藏動畫
inline void disable_system_transitions(HWND wnd)
{
    BOOL disable = TRUE;
    DwmSetWindowAttribute(wnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
}

class Motion {
public:
    // dy：視窗放在定位往下幾像素；alpha：整個視窗的不透明度
    using Present = std::function<void(int dy, BYTE alpha)>;

    Motion() = default;
    Motion(const Motion&) = delete;
    Motion& operator=(const Motion&) = delete;
    ~Motion() { m_clock.stop(); }

    // wnd：要動的視窗，也是收時脈訊息的視窗；present：照目前的位移與不透明度把畫面貼上去（畫面本身由呼叫端畫好放著）
    void attach(HWND wnd, Present present)
    {
        m_wnd = wnd;
        m_present = std::move(present);
    }

    // 收起的長度與曲線（預設跟出現一樣：0.16 秒、先快後慢）
    void set_close(float ms, Curve curve)
    {
        m_close_ms = ms;
        m_close_curve = curve;
    }

    // 出現。shift＝收起時離定位幾像素（正＝在下方、往上浮；負＝在上方、往下浮）。
    // 視窗沒顯示、或 restart＝true 就從全透明開始；淡出到一半就接著跑回來。會先貼一格，呼叫端再 ShowWindow
    void open(int shift, bool restart = false)
    {
        nocturne_segment::refresh_settings();
        const auto was_visible = m_wnd && IsWindowVisible(m_wnd);
        m_closing = false;
        m_on_hidden = nullptr;
        m_shift = shift;
        if (!was_visible || restart)
            set(0.f);
        go(1.f, duration_ms, Curve::out);
        repaint();
        run_clock();
    }

    // 收起：淡出＋沉回去，跑完 SW_HIDE 再呼叫 on_hidden。視窗沒顯示、或已經在收就不動
    void close(std::function<void()> on_hidden = nullptr)
    {
        if (!m_wnd || !IsWindowVisible(m_wnd) || m_closing)
            return;
        nocturne_segment::refresh_settings();
        m_closing = true;
        m_on_hidden = std::move(on_hidden);
        go(0.f, m_close_ms, m_close_curve);
        if (!m_running) {
            finish();
            return;
        }
        run_clock();
    }

    // 立刻收（視窗要銷毀、版面藏起來），不呼叫 on_hidden
    void hide_now()
    {
        m_clock.stop();
        m_closing = false;
        m_on_hidden = nullptr;
        set(0.f);
        if (m_wnd && IsWindowVisible(m_wnd))
            ShowWindow(m_wnd, SW_HIDE);
    }

    // 畫面內容換了（反白、音量）：照目前的位移與不透明度重貼
    void repaint() const
    {
        if (m_present)
            m_present(offset(), alpha());
    }

    // 視窗的訊息先交給這裡：是動畫時脈就處理掉並回傳 true
    bool on_message(UINT msg)
    {
        if (msg != nocturne_segment::FrameClock::message())
            return false;
        // 時脈停掉之前已經送出的那一則：不處理
        if (!m_clock.active())
            return true;
        const auto running = update(nocturne_segment::Clock::now());
        repaint();
        if (!running) {
            m_clock.stop();
            if (m_closing)
                finish();
        }
        m_clock.frame_done();
        return true;
    }

    bool closing() const { return m_closing; }

private:
    // 0＝收起、1＝在定位
    void set(float value)
    {
        m_from = m_to = m_value = value;
        m_running = false;
    }

    // 從目前的值接著跑向 target（收到一半又叫出來時不會跳）
    void go(float target, float ms, Curve curve)
    {
        if (!nocturne_segment::animations_enabled() || ms <= 0.f) {
            set(target);
            return;
        }
        if (m_running ? target == m_to : target == m_value)
            return;
        m_from = m_value;
        m_to = target;
        m_curve = curve;
        m_duration = ms * nocturne_segment::slow_factor();
        m_start = nocturne_segment::Clock::now();
        m_running = true;
    }

    bool update(nocturne_segment::Clock::time_point now)
    {
        if (!m_running)
            return false;
        const auto elapsed = std::chrono::duration<float, std::milli>(now - m_start).count();
        const auto t = std::clamp(elapsed / m_duration, 0.f, 1.f);
        m_value = m_from + (m_to - m_from) * apply_curve(m_curve, t);
        if (t >= 1.f) {
            m_value = m_to;
            m_running = false;
        }
        return m_running;
    }

    int offset() const { return static_cast<int>(std::lround(static_cast<float>(m_shift) * (1.f - m_value))); }

    BYTE alpha() const { return static_cast<BYTE>(std::lround(std::clamp(m_value, 0.f, 1.f) * 255.f)); }

    void run_clock()
    {
        if (m_running && m_wnd)
            m_clock.ensure(m_wnd);
    }

    void finish()
    {
        m_closing = false;
        if (m_wnd && IsWindowVisible(m_wnd))
            ShowWindow(m_wnd, SW_HIDE);
        if (const auto on_hidden = std::exchange(m_on_hidden, nullptr))
            on_hidden();
    }

    HWND m_wnd{};
    Present m_present;
    std::function<void()> m_on_hidden;
    nocturne_segment::FrameClock m_clock;
    float m_close_ms{duration_ms};
    Curve m_close_curve{Curve::out};
    // 目前的進度與這一段動畫
    float m_value{};
    float m_from{};
    float m_to{};
    float m_duration{};
    Curve m_curve{Curve::out};
    nocturne_segment::Clock::time_point m_start{};
    bool m_running{};
    int m_shift{};
    bool m_closing{};
};

} // namespace cui::nocturne_popup_motion
