#pragma once

// 自編版新增（2026-12-01，效能盤點 Step 14 抽共用）：蓋在 ESLyric 上的透明子視窗（歌詞防誤拖蓋層、封面線熱區）
// 共用的部分。兩邊各自決定要吃掉哪些按鍵、要做什麼；找底下的 ESLyric、把滑鼠訊息轉給它、照新位置重排的程式
// 原本在 now_playing_cover_zoom.cpp 和 cover_line.cpp 各一份，一字不差

namespace cui::nocturne_eslyric_overlay {

constexpr char eslyric_window_class[] = "uie_eslyric_wnd_class";

// 蓋層底下（同一個父視窗、看得到、包含這個螢幕座標）的 ESLyric 視窗；沒有就傳回 nullptr
inline HWND find_eslyric_under(HWND wnd, POINT screen_point)
{
    struct Search {
        HWND self;
        POINT point;
        HWND found;
    } search{wnd, screen_point, nullptr};

    EnumChildWindows(
        GetParent(wnd),
        [](HWND child, LPARAM lp) -> BOOL {
            auto& state = *reinterpret_cast<Search*>(lp);
            if (child == state.self || !IsWindowVisible(child))
                return TRUE;
            char name[64]{};
            GetClassNameA(child, name, static_cast<int>(std::size(name)));
            if (strcmp(name, eslyric_window_class) != 0)
                return TRUE;
            RECT rect{};
            GetWindowRect(child, &rect);
            if (!PtInRect(&rect, state.point))
                return TRUE;
            state.found = child;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&search));

    return search.found;
}

// 滑鼠按鍵訊息（座標是蓋層的用戶區座標）換算成 ESLyric 視窗的座標再送過去
inline void forward_client_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    POINT screen{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    ClientToScreen(wnd, &screen);
    const auto target = find_eslyric_under(wnd, screen);
    if (!target)
        return;
    ScreenToClient(target, &screen);
    SendMessage(target, msg, wp, MAKELPARAM(screen.x, screen.y));
}

// 滾輪（座標本來就是螢幕座標）原封不動轉給底下的 ESLyric
inline LRESULT forward_wheel(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    const POINT screen{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    if (const auto target = find_eslyric_under(wnd, screen))
        return SendMessage(target, msg, wp, lp);
    return 0;
}

// 照新位置（父視窗座標）擺好蓋層；位置是空的就藏起來。render 負責貼那塊幾乎看不見的底：
// 排版批次（defer_layout）可能已經改了大小，所以每次都重貼一次（只是一塊單色，很便宜）
template <typename Render>
void apply_layout(HWND wnd, const RECT& target, Render&& render)
{
    if (IsRectEmpty(&target)) {
        if (IsWindowVisible(wnd))
            ShowWindow(wnd, SW_HIDE);
        return;
    }

    RECT current{};
    GetWindowRect(wnd, &current);
    MapWindowPoints(HWND_DESKTOP, GetParent(wnd), reinterpret_cast<POINT*>(&current), 2);
    const auto visible = IsWindowVisible(wnd) != FALSE;

    if (!visible || !EqualRect(&current, &target))
        SetWindowPos(wnd, HWND_TOP, target.left, target.top, target.right - target.left, target.bottom - target.top,
            SWP_NOACTIVATE);
    render(wnd);
    if (!visible)
        SetWindowPos(wnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

} // namespace cui::nocturne_eslyric_overlay
