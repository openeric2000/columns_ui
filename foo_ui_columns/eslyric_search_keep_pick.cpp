#include "pch.h"

#include "eslyric_search_dialog.h"

// 自編版新增（2026-12-12）：ESLyric「歌詞搜尋」視窗在搜尋中雙擊的歌詞，不再被搜尋跑完時蓋回清單第一筆。
//
// ESLyric 每收到一批結果（和搜尋結束時），會在 fb2k 主執行緒的回呼裡先設進度條，接著自己把清單第一筆再套用一次，
// 蓋掉使用者搜尋中雙擊選的那筆。這是 ESLyric 本身的問題，它不開放原始碼也沒有選項，所以在 fb2k 行程裡補回：
// - 搜尋中（搜尋鍵停用時）使用者在結果清單上雙擊，就記下清單內座標和當下的垂直捲動位置
//   （結果清單是 libPPUI 的 CListControl，沒有清單項目可讀，只能記位置；新結果只會加在最後，所以同一個位置就是同一筆）
// - 進度條每次設值，就對搜尋視窗排一個自己的訊息；等 ESLyric 那個回呼跑完、處理這個訊息時，對清單補送一次雙擊。
//   對已經套用的那列再雙擊，ESLyric 不會有任何動作（2026-12-12 在 219 實測），所以沒被蓋掉時補送也沒有副作用
// - ESLyric 套用一份歌詞是排隊畫的：第一筆那份會先畫出來，約 0.1～0.15 秒後才輪到補送的那份，中間閃一下（2026-12-12 實測）。
//   所以進度條設值時（ESLyric 套用第一筆之前）先截下歌詞面板目前在螢幕上的樣子，蓋一個凍結畫面在面板上，補送後 freeze_ms 再拿掉；
//   代價是雙擊過之後，每批結果回來時面板會停住這麼久（使用者 2026-12-12 選的）
// - 按「搜尋」、搜尋視窗關閉或隱藏、搜尋結束那次補完之後，就清掉記住的位置
// - 這次搜尋沒雙擊過就完全不介入，照 ESLyric 原本的做法
// 細節與實測紀錄在 Nocturne 的 docs\計畫書\播放器與介面\ESLyric搜尋中選的歌詞被蓋回去計畫書.md。

namespace cui::eslyric_search_keep_pick {

namespace {

using namespace eslyric_search;

constexpr UINT_PTR subclass_id = 0x4e7f;
constexpr wchar_t eslyric_panel_class[] = L"uie_eslyric_wnd_class";
constexpr wchar_t freeze_class_name[] = L"NocturneEslyricSearchFreeze";
constexpr UINT freeze_ms = 300;
constexpr UINT_PTR freeze_timer_id = 1;

HWINEVENTHOOK g_hook{};
bool g_alive{};
UINT g_replay_message{};

HWND g_dialog{};
HWND g_list{};
bool g_has_pick{};
POINT g_pick_point{};
int g_pick_scroll{};
bool g_replay_pending{};
bool g_replaying{};

int vertical_scroll(HWND list)
{
    // libPPUI 清單用一般視窗捲軸，位置單位是像素；清單沒長到要捲時讀不到，當成 0
    SCROLLINFO info{sizeof(info), SIF_POS};
    return GetScrollInfo(list, SB_VERT, &info) ? info.nPos : 0;
}

bool search_running(HWND dialog)
{
    const auto button = GetDlgItem(dialog, search_button_id);
    return button && !IsWindowEnabled(button);
}

void clear_pick()
{
    g_has_pick = false;
}

// ---- 凍結畫面：蓋在 ESLyric 面板上、內容是補送前那一刻的截圖 ----

std::vector<HWND> g_freezes;

LRESULT CALLBACK freeze_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        if (wp == freeze_timer_id) {
            KillTimer(wnd, freeze_timer_id);
            DestroyWindow(wnd);
            return 0;
        }
        break;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_NCDESTROY:
        std::erase(g_freezes, wnd);
        break;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

bool register_freeze_class()
{
    static const bool registered = [] {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = freeze_proc;
        wc.hInstance = core_api::get_my_instance();
        wc.lpszClassName = freeze_class_name;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        return RegisterClassExW(&wc) != 0;
    }();
    return registered;
}

std::vector<HWND> visible_eslyric_panels()
{
    std::vector<HWND> panels;
    const auto main_window = core_api::get_main_window();
    if (!main_window || !IsWindowVisible(main_window) || IsIconic(main_window))
        return panels;
    EnumChildWindows(
        main_window,
        [](HWND child, LPARAM lp) -> BOOL {
            if (has_class(child, eslyric_panel_class) && IsWindowVisible(child))
                reinterpret_cast<std::vector<HWND>*>(lp)->push_back(child);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&panels));
    return panels;
}

// 截下 panel 現在在螢幕上的樣子，蓋一個同樣大小的分層視窗（滑鼠穿透、不搶焦點），排在搜尋視窗下面
void freeze_panel(HWND panel)
{
    RECT rect{};
    if (!GetWindowRect(panel, &rect) || rect.right <= rect.left || rect.bottom <= rect.top)
        return;
    const SIZE size{rect.right - rect.left, rect.bottom - rect.top};
    const POINT origin{rect.left, rect.top};

    const auto screen_dc = GetDC(nullptr);
    if (!screen_dc)
        return;
    const auto memory_dc = CreateCompatibleDC(screen_dc);
    const auto bitmap = CreateCompatibleBitmap(screen_dc, size.cx, size.cy);
    HWND freeze{};
    if (memory_dc && bitmap) {
        const auto old_bitmap = SelectObject(memory_dc, bitmap);
        BitBlt(memory_dc, 0, 0, size.cx, size.cy, screen_dc, origin.x, origin.y, SRCCOPY);

        freeze = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            freeze_class_name, L"", WS_POPUP, origin.x, origin.y, size.cx, size.cy, GetAncestor(panel, GA_ROOT),
            nullptr, core_api::get_my_instance(), nullptr);
        if (freeze) {
            POINT source{};
            SIZE layer_size = size;
            POINT layer_origin = origin;
            if (UpdateLayeredWindow(freeze, screen_dc, &layer_origin, &layer_size, memory_dc, &source, 0, nullptr,
                    ULW_OPAQUE)
                && SetTimer(freeze, freeze_timer_id, freeze_ms, nullptr)) {
                const HWND insert_after = g_dialog && IsWindowVisible(g_dialog) ? g_dialog : HWND_TOP;
                SetWindowPos(freeze, insert_after, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                g_freezes.push_back(freeze);
            } else {
                DestroyWindow(freeze);
            }
        }
        SelectObject(memory_dc, old_bitmap);
    }
    if (bitmap)
        DeleteObject(bitmap);
    if (memory_dc)
        DeleteDC(memory_dc);
    ReleaseDC(nullptr, screen_dc);
}

void freeze_panels()
{
    // 已經凍著（上一批剛補送完）就延長，不重截：重截會截到凍結畫面本身，結果一樣但多花工
    if (!g_freezes.empty()) {
        for (const auto freeze : g_freezes)
            SetTimer(freeze, freeze_timer_id, freeze_ms, nullptr);
        return;
    }
    if (!register_freeze_class())
        return;
    for (const auto panel : visible_eslyric_panels())
        freeze_panel(panel);
}

void replay_pick()
{
    if (!g_has_pick || !g_list || !IsWindow(g_list))
        return;

    // 捲動過就用捲動位置的差換算回同一列；換算後不在清單可見範圍內就不送
    POINT point = g_pick_point;
    point.y -= vertical_scroll(g_list) - g_pick_scroll;
    RECT client{};
    GetClientRect(g_list, &client);
    if (!PtInRect(&client, point))
        return;

    // 凍結畫面在進度條設值時已經蓋上；從補送這一刻起再算 freeze_ms，等補送的那份畫好再拿掉
    freeze_panels();

    const auto lp = MAKELPARAM(point.x, point.y);
    g_replaying = true;
    SendMessageW(g_list, WM_LBUTTONDBLCLK, MK_LBUTTON, lp);
    SendMessageW(g_list, WM_LBUTTONUP, 0, lp);
    g_replaying = false;
}

LRESULT CALLBACK list_subclass(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR)
{
    switch (msg) {
    case WM_LBUTTONDBLCLK:
        if (!g_replaying && g_dialog) {
            if (search_running(g_dialog)) {
                g_pick_point = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                g_pick_scroll = vertical_scroll(wnd);
                g_has_pick = true;
            } else {
                // 搜尋結束後雙擊不會被蓋回去，不用記
                clear_pick();
            }
        }
        break;
    case WM_NCDESTROY:
        RemoveWindowSubclass(wnd, list_subclass, id);
        if (g_list == wnd)
            g_list = nullptr;
        break;
    }
    return DefSubclassProc(wnd, msg, wp, lp);
}

LRESULT CALLBACK progress_subclass(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR)
{
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(wnd, progress_subclass, id);
        return DefSubclassProc(wnd, msg, wp, lp);
    }
    if (msg == PBM_SETPOS && g_has_pick && g_dialog) {
        // ESLyric 接著就會在同一個回呼裡把第一筆套上去，而且約 10 ms 內就畫出來（2026-12-12 實測），
        // 所以凍結畫面要在這裡、它套用之前就蓋上；等補送時再蓋就已經截到第一筆了
        freeze_panels();
        // 蓋回第一筆發生在同一個回呼裡、設值之後，所以排進佇列，等回呼跑完再補；同一個回呼設好幾次只排一個
        if (!g_replay_pending && PostMessageW(g_dialog, g_replay_message, 0, 0))
            g_replay_pending = true;
    }
    return DefSubclassProc(wnd, msg, wp, lp);
}

LRESULT CALLBACK dialog_subclass(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR)
{
    if (msg == g_replay_message && g_replay_message) {
        g_replay_pending = false;
        replay_pick();
        // 搜尋鍵恢復可按＝搜尋結束了，之後 ESLyric 不會再自己換，補完這次就不用再記
        if (!search_running(wnd))
            clear_pick();
        return 0;
    }

    switch (msg) {
    case WM_COMMAND:
        // 按「搜尋」（含按 Enter 交給預設按鈕）是新的一次搜尋，照 ESLyric 原本的做法套第一筆
        if (LOWORD(wp) == search_button_id && HIWORD(wp) == BN_CLICKED)
            clear_pick();
        break;
    case WM_SHOWWINDOW:
        if (!wp)
            clear_pick();
        break;
    case WM_NCDESTROY:
        RemoveWindowSubclass(wnd, dialog_subclass, id);
        if (g_dialog == wnd) {
            g_dialog = nullptr;
            g_list = nullptr;
            g_replay_pending = false;
            clear_pick();
        }
        break;
    }
    return DefSubclassProc(wnd, msg, wp, lp);
}

void attach(HWND wnd)
{
    if (!is_search_dialog(wnd))
        return;
    // 子類別只能在建立那個視窗的執行緒上掛（ESLyric 在主執行緒開，跟這個事件的執行緒相同）
    if (GetWindowThreadProcessId(wnd, nullptr) != GetCurrentThreadId())
        return;
    DWORD_PTR existing{};
    if (GetWindowSubclass(wnd, dialog_subclass, subclass_id, &existing))
        return;

    const auto list = GetDlgItem(wnd, result_list_id);
    const auto progress = GetDlgItem(wnd, progress_bar_id);
    if (!list || !progress)
        return;

    g_dialog = wnd;
    g_list = list;
    g_replay_pending = false;
    clear_pick();
    SetWindowSubclass(wnd, dialog_subclass, subclass_id, 0);
    SetWindowSubclass(list, list_subclass, subclass_id, 0);
    SetWindowSubclass(progress, progress_subclass, subclass_id, 0);
}

void CALLBACK on_win_event(HWINEVENTHOOK, DWORD, HWND wnd, LONG object_id, LONG child_id, DWORD, DWORD)
{
    if (!g_alive || !wnd || object_id != OBJID_WINDOW || child_id != CHILDID_SELF)
        return;
    attach(wnd);
}

class EslyricSearchKeepPickInitQuit : public initquit {
public:
    void on_init() override
    {
        g_replay_message = RegisterWindowMessageW(L"Nocturne.EslyricSearchKeepPick.Replay");
        if (!g_replay_message)
            return;
        g_alive = true;
        g_hook = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, on_win_event, GetCurrentProcessId(), 0,
            WINEVENT_OUTOFCONTEXT);
    }

    void on_quit() override
    {
        g_alive = false;
        if (g_hook) {
            UnhookWinEvent(g_hook);
            g_hook = nullptr;
        }
        for (const auto freeze : std::vector<HWND>(g_freezes))
            DestroyWindow(freeze);
    }
};

initquit_factory_t<EslyricSearchKeepPickInitQuit> eslyric_search_keep_pick_initquit;

} // namespace

} // namespace cui::eslyric_search_keep_pick
