#pragma once

// 自編版新增（2026-12-01，Step 14 第 7 項抽共用）：播放列上「分層子視窗」元件的共用外殼（CRTP 基底）。
// 輸出裝置顯示（output_chip 的 Chip）與音量圖示（volume_chip 的 Zone）原本各寫一份：
// 物件指標存在 GWLP_USERDATA、登記存活清單、WM_NCDESTROY 時移出清單並 delete、分層視窗不靠 WM_PAINT、
// 貼圖前檢查大小、要求 WM_MOUSELEAVE、放掉捕捉時取消按下、註冊視窗類別、建視窗、排版批次（defer_layout）。
// 這裡只收這些一字不差的部分；滑鼠進出與按下、清單、滑桿、滑動動畫兩邊不同，留在各自的類別。
//
// Derived 要提供（可以是 private，記得 friend 這個基底）：
//   static constexpr const wchar_t* window_class      視窗類別名稱
//   RECT compute_layout()                              視窗該放的位置（分割面板座標），空矩形＝要藏起來
//   void apply_layout()                                照 compute_layout() 放好視窗並重畫
//   void draw(Gdiplus::Graphics&, int width, int height)  render() 時畫的內容（已經清成全透明）
//   LRESULT on_message(HWND, UINT, WPARAM, LPARAM)     基底沒處理的訊息，沒處理的交給 DefWindowProc
//   void on_destroy()                                  WM_NCDESTROY 時、移出存活清單之前的收尾
//   static void on_last_destroyed()                    存活清單空了（最後一個視窗關掉）之後的收尾
// 可以另外定義 set_bar_rect() 蓋掉基底那份（Chip 要在滑動途中處理播放列大小變了）。

#include "nocturne_layered.h"

namespace cui::nocturne_bar_child {

template <class Derived>
class LayeredChild {
public:
    static Derived* from(HWND wnd) { return reinterpret_cast<Derived*>(GetWindowLongPtr(wnd, GWLP_USERDATA)); }

    // 目前活著的視窗（每種元件各一份）
    static std::vector<Derived*>& live()
    {
        static std::vector<Derived*> items;
        return items;
    }

    // 註冊視窗類別，只做一次
    static bool register_class()
    {
        static const auto class_registered = [] {
            WNDCLASSEX window_class{};
            window_class.cbSize = sizeof(window_class);
            window_class.style = CS_HREDRAW | CS_VREDRAW;
            window_class.lpfnWndProc = s_wndproc;
            window_class.hInstance = core_api::get_my_instance();
            window_class.hCursor = LoadCursor(nullptr, IDC_HAND);
            window_class.lpszClassName = Derived::window_class;
            return RegisterClassEx(&window_class) != 0;
        }();
        return class_registered;
    }

    // 在 parent（分割面板）底下建一個分層子視窗，先不顯示、大小 0（排版時才放好）
    static HWND create_window(HWND parent)
    {
        if (!register_class())
            return nullptr;
        return CreateWindowEx(WS_EX_LAYERED, Derived::window_class, L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 0, 0,
            parent, nullptr, core_api::get_my_instance(), nullptr);
    }

    static void layout(HWND wnd, const RECT& bar_rect)
    {
        if (const auto self = from(wnd)) {
            self->set_bar_rect(bar_rect);
            self->apply_layout();
        }
    }

    // 排版批次：跟其他播放列元件一起用 DeferWindowPos 放好
    static HDWP defer_layout(HDWP dwp, HWND wnd, const RECT& bar_rect)
    {
        const auto self = from(wnd);
        if (!self)
            return dwp;

        self->set_bar_rect(bar_rect);
        const auto target = self->compute_layout();

        if (IsRectEmpty(&target)) {
            if (IsWindowVisible(wnd))
                return DeferWindowPos(dwp, wnd, nullptr, 0, 0, 0, 0,
                    SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            return dwp;
        }

        return DeferWindowPos(dwp, wnd, HWND_TOP, target.left, target.top, target.right - target.left,
            target.bottom - target.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    void set_bar_rect(const RECT& rect) { m_bar_rect = rect; }

    // 分層視窗的內容要自己貼上去：位置、大小、反白狀態變了都靠這裡重畫
    void render()
    {
        if (!m_wnd || !IsWindowVisible(m_wnd))
            return;

        RECT client{};
        GetClientRect(m_wnd, &client);
        if (client.right <= 0 || client.bottom <= 0)
            return;

        nocturne_layered::present_drawn(m_wnd, nullptr, client.right, client.bottom, 255,
            [&](Gdiplus::Graphics& g) { derived().draw(g, client.right, client.bottom); });
    }

protected:
    // 游標進來時要求一次 WM_MOUSELEAVE（要求一次只送一次，送過要重新要求）
    void track_mouse_leave()
    {
        if (m_tracking)
            return;
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, m_wnd, 0};
        if (TrackMouseEvent(&tme))
            m_tracking = true;
    }

    HWND m_wnd{};
    RECT m_bar_rect{};
    bool m_hot{};
    // 是否已要求 WM_MOUSELEAVE
    bool m_tracking{};
    bool m_pressed{};

private:
    Derived& derived() { return static_cast<Derived&>(*this); }

    static LRESULT CALLBACK s_wndproc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_NCCREATE) {
            const auto self = new Derived();
            self->m_wnd = wnd;
            SetWindowLongPtr(wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            live().push_back(self);
            return DefWindowProc(wnd, msg, wp, lp);
        }

        const auto self = from(wnd);
        if (!self)
            return DefWindowProc(wnd, msg, wp, lp);

        switch (msg) {
        case WM_NCDESTROY: {
            self->on_destroy();
            auto& items = live();
            items.erase(std::remove(items.begin(), items.end(), self), items.end());
            if (items.empty())
                Derived::on_last_destroyed();
            SetWindowLongPtr(wnd, GWLP_USERDATA, 0);
            delete self;
            return DefWindowProc(wnd, msg, wp, lp);
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            // 分層視窗的畫面由 render() 貼上去，這裡只要把更新區域標成已處理
            PAINTSTRUCT ps{};
            BeginPaint(wnd, &ps);
            EndPaint(wnd, &ps);
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (self->m_pressed) {
                self->m_pressed = false;
                self->render();
            }
            break;
        default:
            return self->on_message(wnd, msg, wp, lp);
        }

        return DefWindowProc(wnd, msg, wp, lp);
    }
};

} // namespace cui::nocturne_bar_child
