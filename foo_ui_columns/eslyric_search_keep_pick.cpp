#include "pch.h"

#include "eslyric_search_dialog.h"

// 自編版新增（2026-12-12）：ESLyric「歌詞搜尋」視窗在搜尋中雙擊的歌詞，不再被搜尋途中和跑完時蓋回清單第一筆。
//
// ESLyric 每收到一批結果（和搜尋結束時），會在 fb2k 主執行緒的回呼裡自己把清單第一筆再套用一次，蓋掉使用者搜尋中雙擊選的那筆。
// 這是 ESLyric 本身的問題，它不開放原始碼也沒有選項，所以在 fb2k 行程裡補回：
// - 搜尋中（搜尋鍵停用時）使用者在結果清單上雙擊，就記下清單內座標、當下的垂直捲動位置和正在播的歌
//   （結果清單是 libPPUI 的 CListControl，沒有清單項目可讀，只能記位置；新結果只會加在最後，所以同一個位置就是同一筆）
// - 補送：ESLyric 每次設進度條、每次自己套用歌詞，就對搜尋視窗排一個自己的訊息；等那個回呼跑完、處理這個訊息時，
//   對清單補送一次雙擊。對已經套用的那列再雙擊，ESLyric 不會有任何動作（2026-12-12 在 219 實測），沒被蓋掉時補送沒有副作用
// - 凍結畫面：ESLyric 套用第一筆後約 0.1 秒就畫出來，補送的那份要再晚 0.1～0.15 秒，中間會閃（2026-12-12 實測）。
//   ESLyric 每次套用歌詞都會先讀解析腳本（eslyric-data\scripts\parser\*.js），所以改寫 ESLyric 匯入表的 CreateFileW：
//   主執行緒上不是使用者、也不是補送觸發的讀腳本，就是它要自己蓋回去了，趁還沒畫出來，先截下歌詞面板目前在螢幕上的樣子，
//   蓋一個凍結畫面在面板上，補送後 freeze_ms 再拿掉。原本在進度條設值時凍結，但搜尋途中那幾批是先套用、後設進度條，
//   截到的已經是第一筆（2026-12-12 使用者錄影，219 重現閃了約 1 秒），所以改認讀腳本
// - 按「搜尋」、搜尋視窗關閉或隱藏、搜尋結束那次補完之後、換歌之後，就清掉記住的位置
// - 這次搜尋沒雙擊過就完全不介入，照 ESLyric 原本的做法
// - ESLyric 改版不再這樣讀腳本時，凍結畫面不會出現，退回「留得住但閃一下」；改版換掉控制項編號時整個不介入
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
DWORD g_main_thread{};
bool g_has_pick{};
POINT g_pick_point{};
int g_pick_scroll{};
metadb_handle_ptr g_pick_track;
bool g_replay_pending{};
// 使用者雙擊或補送雙擊正在處理中：這時 ESLyric 讀腳本是在套用使用者選的那筆，不是蓋回去
bool g_own_apply{};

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

metadb_handle_ptr now_playing()
{
    metadb_handle_ptr track;
    playback_control::get()->get_now_playing(track);
    return track;
}

void clear_pick()
{
    g_has_pick = false;
    g_pick_track.release();
}

void post_replay()
{
    if (!g_replay_pending && g_dialog && PostMessageW(g_dialog, g_replay_message, 0, 0))
        g_replay_pending = true;
}

// ---- 凍結畫面：蓋在 ESLyric 面板上、內容是 ESLyric 蓋回去之前那一刻的截圖 ----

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
    if (memory_dc && bitmap) {
        const auto old_bitmap = SelectObject(memory_dc, bitmap);
        BitBlt(memory_dc, 0, 0, size.cx, size.cy, screen_dc, origin.x, origin.y, SRCCOPY);

        const auto freeze = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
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

// 已經凍著就從現在起重算 freeze_ms；傳回有沒有凍著
bool extend_freeze()
{
    for (const auto freeze : g_freezes)
        SetTimer(freeze, freeze_timer_id, freeze_ms, nullptr);
    return !g_freezes.empty();
}

void freeze_panels()
{
    // 已經凍著就延長，不重截：重截會截到凍結畫面本身，結果一樣但多花工
    if (extend_freeze() || !register_freeze_class())
        return;
    for (const auto panel : visible_eslyric_panels())
        freeze_panel(panel);
}

// ---- 認出「ESLyric 自己要蓋回去了」：改寫 ESLyric 匯入表的 CreateFileW ----

using CreateFileWFn = HANDLE WINAPI(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
CreateFileWFn* g_original_create_file{};
void** g_create_file_slot{};

bool is_parser_script(const wchar_t* name)
{
    // ESLyric 套用歌詞時讀 eslyric-data/scripts/parser/krc.js、qrc.js、srt.js（斜線方向兩種都認）
    return name && (wcsstr(name, L"/parser/") || wcsstr(name, L"\\parser\\")) && wcsstr(name, L".js");
}

HANDLE WINAPI hooked_create_file(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
    DWORD disposition, DWORD flags, HANDLE template_file)
{
    // 背景執行緒也常讀這些腳本（解析搜尋結果），先比執行緒，其他判斷只在主執行緒做
    if (g_has_pick && GetCurrentThreadId() == g_main_thread && !g_own_apply && g_dialog && is_parser_script(name)) {
        freeze_panels();
        post_replay();
    }
    return g_original_create_file(name, access, share, security, disposition, flags, template_file);
}

void install_create_file_hook()
{
    if (g_create_file_slot)
        return;
    const auto module = GetModuleHandleW(eslyric_module_name);
    if (!module)
        return;
    const auto base = reinterpret_cast<BYTE*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress)
        return;
    for (auto* descriptor = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
         descriptor->Name; ++descriptor) {
        if (_stricmp(reinterpret_cast<const char*>(base + descriptor->Name), "KERNEL32.dll") != 0
            || !descriptor->OriginalFirstThunk)
            continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + descriptor->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                continue;
            const auto* by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (strcmp(reinterpret_cast<const char*>(by_name->Name), "CreateFileW") != 0)
                continue;
            auto** slot = reinterpret_cast<void**>(&slots->u1.Function);
            DWORD old_protect{};
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protect))
                return;
            g_original_create_file = reinterpret_cast<CreateFileWFn*>(*slot);
            *slot = reinterpret_cast<void*>(&hooked_create_file);
            VirtualProtect(slot, sizeof(void*), old_protect, &old_protect);
            g_create_file_slot = slot;
            return;
        }
    }
}

void uninstall_create_file_hook()
{
    if (!g_create_file_slot || *g_create_file_slot != reinterpret_cast<void*>(&hooked_create_file))
        return;
    DWORD old_protect{};
    if (!VirtualProtect(g_create_file_slot, sizeof(void*), PAGE_READWRITE, &old_protect))
        return;
    *g_create_file_slot = reinterpret_cast<void*>(g_original_create_file);
    VirtualProtect(g_create_file_slot, sizeof(void*), old_protect, &old_protect);
    g_create_file_slot = nullptr;
}

// ---- 補送雙擊 ----

void replay_pick()
{
    if (!g_has_pick || !g_list || !IsWindow(g_list))
        return;
    // 搜尋中途換歌了：記住的是上一首的結果，不能套到這首
    if (now_playing() != g_pick_track) {
        clear_pick();
        return;
    }

    // 捲動過就用捲動位置的差換算回同一列；換算後不在清單可見範圍內就不送
    POINT point = g_pick_point;
    point.y -= vertical_scroll(g_list) - g_pick_scroll;
    RECT client{};
    GetClientRect(g_list, &client);
    if (!PtInRect(&client, point))
        return;

    // 凍著的話，從補送這一刻起再算 freeze_ms，等補送的那份畫好再拿掉
    extend_freeze();

    const auto lp = MAKELPARAM(point.x, point.y);
    g_own_apply = true;
    SendMessageW(g_list, WM_LBUTTONDBLCLK, MK_LBUTTON, lp);
    SendMessageW(g_list, WM_LBUTTONUP, 0, lp);
    g_own_apply = false;
}

LRESULT CALLBACK list_subclass(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR)
{
    switch (msg) {
    case WM_LBUTTONDBLCLK:
        if (!g_own_apply && g_dialog) {
            if (search_running(g_dialog)) {
                g_pick_point = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                g_pick_scroll = vertical_scroll(wnd);
                g_pick_track = now_playing();
                g_has_pick = true;
            } else {
                // 搜尋結束後雙擊不會被蓋回去，不用記
                clear_pick();
            }
            // 使用者這次雙擊，ESLyric 會讀腳本套用使用者選的那筆，那不是蓋回去
            g_own_apply = true;
            const auto result = DefSubclassProc(wnd, msg, wp, lp);
            g_own_apply = false;
            return result;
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
    // 搜尋結束那一批是設完進度條才套用第一筆；保險起見每次設值都排一次補送（沒被蓋掉時補送沒有動作）
    if (msg == PBM_SETPOS && g_has_pick)
        post_replay();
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

    install_create_file_hook();
    g_dialog = wnd;
    g_list = list;
    g_main_thread = GetCurrentThreadId();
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
        g_has_pick = false;
        if (g_hook) {
            UnhookWinEvent(g_hook);
            g_hook = nullptr;
        }
        uninstall_create_file_hook();
        for (const auto freeze : std::vector<HWND>(g_freezes))
            DestroyWindow(freeze);
        g_pick_track.release();
    }
};

initquit_factory_t<EslyricSearchKeepPickInitQuit> eslyric_search_keep_pick_initquit;

} // namespace

} // namespace cui::eslyric_search_keep_pick
