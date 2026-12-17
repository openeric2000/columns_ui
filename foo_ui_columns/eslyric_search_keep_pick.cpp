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
// - 但第一筆是本機歌詞檔（.lrc）時，ESLyric 搜尋一開始就讀進記憶體，套用時不讀腳本，上面那條等不到，仍會閃一下
//   （2026-12-12 使用者回報，219 重現約 7～28 ms）。套用前也沒有別的攔得到的呼叫，事後才截圖只會截到第一筆，
//   所以沒在播（暫停、停止）時改成 hold：使用者選的那筆一畫上去就截圖蓋上（雙擊前先截一張當對照，比對才知道畫上去了沒），
//   一路蓋到搜尋結束、補送後再拿掉，沒在播畫面本來就不動，蓋著看不出來。
//   開始播、面板移動或改大小、面板收起、搜尋視窗移動、蓋超過 hold_max_ms 就立刻拿掉
// - 認出 ESLyric 自己套用：讀解析腳本，或結果清單「重畫過、還沒再設進度條就又重畫」（改寫匯入表的 RedrawWindow），
//   兩種都排補送
// - 按「搜尋」、搜尋視窗關閉或隱藏、搜尋結束那次補完之後、換歌之後，就清掉記住的位置
// - 這次搜尋沒雙擊過就完全不介入，照 ESLyric 原本的做法
// - 播放中第一筆是本機歌詞檔時仍會閃一下（播放中歌詞會動，不能一路蓋）；ESLyric 改版不再這樣讀腳本、重畫時，
//   凍結畫面不會出現，退回「留得住但閃一下」；改版換掉控制項編號時整個不介入
// 細節與實測紀錄在 Nocturne 的 docs\計畫書\播放器與介面\ESLyric搜尋中選的歌詞被蓋回去計畫書.md。

namespace cui::eslyric_search_keep_pick {

namespace {

using namespace eslyric_search;

constexpr UINT_PTR subclass_id = 0x4e7f;
constexpr wchar_t eslyric_panel_class[] = L"uie_eslyric_wnd_class";
constexpr wchar_t freeze_class_name[] = L"NocturneEslyricSearchFreeze";
constexpr UINT freeze_ms = 300;
constexpr UINT_PTR freeze_timer_id = 1;
// 暫停時一路蓋到搜尋結束（見 hold 說明）：每 100 ms 檢查一次還該不該蓋，最多蓋 20 秒
constexpr UINT_PTR hold_check_timer_id = 2;
constexpr UINT hold_check_ms = 100;
constexpr DWORD hold_max_ms = 20000;
// 使用者雙擊後多久開始截 hold 的圖、還沒畫上去時隔多久再試、最多試幾次
constexpr UINT_PTR hold_capture_timer_id = 0x4e71;
constexpr UINT hold_settle_ms = 100;
constexpr UINT hold_retry_ms = 50;
constexpr int hold_max_attempts = 8;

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

// hold：凍結畫面一路蓋到搜尋結束（只在沒在播時，見 on_hold_capture_timer）
bool g_holding{};
DWORD g_hold_started{};
// 已排好 hold 截圖；dirty＝排好之後 ESLyric 又自己套用過，要等補送後重排
bool g_hold_capture_scheduled{};
bool g_hold_capture_dirty{};
// 搜尋視窗疊在面板上時，截圖裡有它；hold 期間它被拖走，截圖裡那塊舊影像就會露出來，所以記下位置，動了就拿掉
RECT g_hold_dialog_rect{};

void start_hold()
{
    g_holding = true;
    g_hold_started = GetTickCount();
    GetWindowRect(g_dialog, &g_hold_dialog_rect);
}

bool hold_dialog_unmoved()
{
    RECT rect{};
    return g_dialog && GetWindowRect(g_dialog, &rect) && EqualRect(&rect, &g_hold_dialog_rect);
}

bool playing_unpaused()
{
    const auto playback = playback_control::get();
    return playback->is_playing() && !playback->is_paused();
}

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

void release_hold();
void cancel_hold_capture();

void clear_pick()
{
    g_has_pick = false;
    g_pick_track.release();
    cancel_hold_capture();
    release_hold();
}

void post_replay()
{
    if (!g_replay_pending && g_dialog && PostMessageW(g_dialog, g_replay_message, 0, 0))
        g_replay_pending = true;
}

// ---- 改寫 ESLyric 匯入表：只影響 ESLyric 自己呼叫的那幾個系統函式 ----

void** find_eslyric_import(const char* dll, const char* function)
{
    const auto module = GetModuleHandleW(eslyric_module_name);
    if (!module)
        return nullptr;
    const auto base = reinterpret_cast<BYTE*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress)
        return nullptr;
    for (auto* descriptor = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
         descriptor->Name; ++descriptor) {
        if (_stricmp(reinterpret_cast<const char*>(base + descriptor->Name), dll) != 0
            || !descriptor->OriginalFirstThunk)
            continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + descriptor->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                continue;
            const auto* by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (strcmp(reinterpret_cast<const char*>(by_name->Name), function) == 0)
                return reinterpret_cast<void**>(&slots->u1.Function);
        }
    }
    return nullptr;
}

bool write_import_slot(void** slot, void* value)
{
    DWORD old_protect{};
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protect))
        return false;
    *slot = value;
    VirtualProtect(slot, sizeof(void*), old_protect, &old_protect);
    return true;
}

template <typename Fn>
struct ImportHook {
    void** slot{};
    Fn* original{};

    void install(const char* dll, const char* function, Fn* hook)
    {
        if (slot)
            return;
        const auto found = find_eslyric_import(dll, function);
        if (!found)
            return;
        const auto current = reinterpret_cast<Fn*>(*found);
        if (write_import_slot(found, reinterpret_cast<void*>(hook))) {
            original = current;
            slot = found;
        }
    }

    // 別人在我們之後又改寫過這一格就不動，免得把對方的也拆掉
    void uninstall(Fn* hook)
    {
        if (slot && *slot == reinterpret_cast<void*>(hook))
            write_import_slot(slot, reinterpret_cast<void*>(original));
        slot = nullptr;
    }
};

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
        if (wp == hold_check_timer_id) {
            // 蓋著的時候開始播、面板移動或改大小、面板收起來、搜尋視窗移動、蓋太久，都立刻拿掉，免得蓋住會動的歌詞或蓋錯位置
            const auto panel = reinterpret_cast<HWND>(GetWindowLongPtrW(wnd, GWLP_USERDATA));
            RECT panel_rect{};
            RECT freeze_rect{};
            const bool keep = g_holding && panel && IsWindow(panel) && IsWindowVisible(panel)
                && GetWindowRect(panel, &panel_rect) && GetWindowRect(wnd, &freeze_rect)
                && EqualRect(&panel_rect, &freeze_rect) && hold_dialog_unmoved() && !playing_unpaused()
                && GetTickCount() - g_hold_started < hold_max_ms;
            if (!keep)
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
        if (g_freezes.empty())
            g_holding = false;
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

// 面板在螢幕上的一張截圖
struct PanelShot {
    HWND panel{};
    RECT rect{};
    HBITMAP bitmap{};

    PanelShot() = default;
    PanelShot(const PanelShot&) = delete;
    PanelShot& operator=(const PanelShot&) = delete;
    PanelShot(PanelShot&& other) noexcept
        : panel(other.panel)
        , rect(other.rect)
        , bitmap(std::exchange(other.bitmap, nullptr))
    {
    }
    PanelShot& operator=(PanelShot&&) = delete;
    ~PanelShot()
    {
        if (bitmap)
            DeleteObject(bitmap);
    }
};

std::optional<PanelShot> take_shot(HWND panel)
{
    PanelShot shot;
    shot.panel = panel;
    if (!GetWindowRect(panel, &shot.rect) || shot.rect.right <= shot.rect.left || shot.rect.bottom <= shot.rect.top)
        return {};
    const int width = shot.rect.right - shot.rect.left;
    const int height = shot.rect.bottom - shot.rect.top;

    const auto screen_dc = GetDC(nullptr);
    if (!screen_dc)
        return {};
    const auto memory_dc = CreateCompatibleDC(screen_dc);
    shot.bitmap = CreateCompatibleBitmap(screen_dc, width, height);
    bool ok = false;
    if (memory_dc && shot.bitmap) {
        const auto old_bitmap = SelectObject(memory_dc, shot.bitmap);
        ok = BitBlt(memory_dc, 0, 0, width, height, screen_dc, shot.rect.left, shot.rect.top, SRCCOPY) != 0;
        SelectObject(memory_dc, old_bitmap);
    }
    if (memory_dc)
        DeleteDC(memory_dc);
    ReleaseDC(nullptr, screen_dc);
    if (!ok)
        return {};
    return shot;
}

// 截圖的像素（32 位元、由上往下），用來比對兩張截圖是不是一樣
std::vector<std::uint32_t> shot_pixels(const PanelShot& shot)
{
    const int width = shot.rect.right - shot.rect.left;
    const int height = shot.rect.bottom - shot.rect.top;
    std::vector<std::uint32_t> pixels(static_cast<size_t>(width) * height);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    const auto screen_dc = GetDC(nullptr);
    const int lines = screen_dc ? GetDIBits(screen_dc, shot.bitmap, 0, height, pixels.data(), &info, DIB_RGB_COLORS) : 0;
    if (screen_dc)
        ReleaseDC(nullptr, screen_dc);
    if (lines != height)
        pixels.clear();
    return pixels;
}

// 用截圖蓋一個同樣大小的分層視窗（滑鼠穿透、不搶焦點）在面板上，排在搜尋視窗下面。
// hold 為 true 時不定時拿掉，改成每 hold_check_ms 檢查一次還該不該蓋
void show_freeze(const PanelShot& shot, bool hold)
{
    SIZE size{shot.rect.right - shot.rect.left, shot.rect.bottom - shot.rect.top};
    POINT origin{shot.rect.left, shot.rect.top};
    const auto freeze = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        freeze_class_name, L"", WS_POPUP, origin.x, origin.y, size.cx, size.cy, GetAncestor(shot.panel, GA_ROOT),
        nullptr, core_api::get_my_instance(), nullptr);
    if (!freeze)
        return;
    SetWindowLongPtrW(freeze, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(shot.panel));

    const auto screen_dc = GetDC(nullptr);
    const auto memory_dc = screen_dc ? CreateCompatibleDC(screen_dc) : nullptr;
    bool shown = false;
    if (memory_dc) {
        const auto old_bitmap = SelectObject(memory_dc, shot.bitmap);
        POINT source{};
        shown = UpdateLayeredWindow(freeze, screen_dc, &origin, &size, memory_dc, &source, 0, nullptr, ULW_OPAQUE)
            && (hold ? SetTimer(freeze, hold_check_timer_id, hold_check_ms, nullptr)
                     : SetTimer(freeze, freeze_timer_id, freeze_ms, nullptr));
        SelectObject(memory_dc, old_bitmap);
        DeleteDC(memory_dc);
    }
    if (screen_dc)
        ReleaseDC(nullptr, screen_dc);

    if (!shown) {
        DestroyWindow(freeze);
        return;
    }
    const HWND insert_after = g_dialog && IsWindowVisible(g_dialog) ? g_dialog : HWND_TOP;
    SetWindowPos(freeze, insert_after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    g_freezes.push_back(freeze);
}

// 已經凍著就從現在起重算 freeze_ms（hold 中不動，等搜尋結束再拿）；傳回有沒有凍著
bool extend_freeze()
{
    if (!g_holding) {
        for (const auto freeze : g_freezes)
            SetTimer(freeze, freeze_timer_id, freeze_ms, nullptr);
    }
    return !g_freezes.empty();
}

// 截下每個看得到的歌詞面板，蓋上凍結畫面
void freeze_panels()
{
    // 已經凍著就延長，不重截：重截會截到凍結畫面本身，結果一樣但多花工
    if (extend_freeze() || !register_freeze_class())
        return;
    for (const auto panel : visible_eslyric_panels()) {
        if (const auto shot = take_shot(panel))
            show_freeze(*shot, false);
    }
}

// hold 結束：再蓋 freeze_ms 讓補送的那份畫好才拿掉
void release_hold()
{
    if (!g_holding)
        return;
    g_holding = false;
    for (const auto freeze : g_freezes) {
        KillTimer(freeze, hold_check_timer_id);
        SetTimer(freeze, freeze_timer_id, freeze_ms, nullptr);
    }
}

void drop_freezes_now()
{
    g_holding = false;
    for (const auto freeze : std::vector<HWND>(g_freezes))
        DestroyWindow(freeze);
}

// ---- hold：沒在播的時候，凍結畫面從使用者選定後一路蓋到搜尋結束 ----
// 本機歌詞檔在搜尋一開始就讀進記憶體，ESLyric 自己套用它時沒有任何攔得到的呼叫，等認出來（清單重畫）時已經畫上去了，
// 那時才截圖只會截到第一筆（2026-12-12 在 219 實測：凍結反而把第一筆蓋了 0.3 秒）。所以沒在播時，
// 使用者選的那筆一畫上去就截好蓋上，之後 ESLyric 再怎麼換都看不到；沒在播畫面本來就不動，蓋著看不出來。
// 播放中歌詞會動，不能這樣一路蓋，仍只靠讀解析腳本時凍結。
// 「畫上去了沒」要比對截圖才知道：ESLyric 不是在雙擊的處理裡同步畫，雙擊後立刻截有時截到的還是舊的
// （2026-12-12 在 219 實測，舊歌詞被蓋了整段搜尋）；固定等 0.25 秒再截，中間被蓋回又會閃（實測約 17 ms）。
// 所以雙擊前先截一張當對照，hold_settle_ms 後截圖，跟對照一樣就是還沒畫上去，每 hold_retry_ms 再試，最多 hold_max_attempts 次

struct BeforeShot {
    HWND panel{};
    RECT rect{};
    std::vector<std::uint32_t> pixels;
};
std::vector<BeforeShot> g_before;
int g_hold_attempts{};

void remember_before()
{
    g_before.clear();
    for (const auto panel : visible_eslyric_panels()) {
        if (const auto shot = take_shot(panel))
            g_before.push_back({panel, shot->rect, shot_pixels(*shot)});
    }
}

bool same_as_before(const PanelShot& shot, const std::vector<std::uint32_t>& pixels)
{
    return std::ranges::any_of(g_before, [&](const BeforeShot& before) {
        return before.panel == shot.panel && EqualRect(&before.rect, &shot.rect) && !pixels.empty()
            && before.pixels == pixels;
    });
}

void set_hold_capture_timer(UINT delay)
{
    g_hold_capture_scheduled = true;
    SetTimer(g_dialog, hold_capture_timer_id, delay, nullptr);
}

void cancel_hold_capture()
{
    g_hold_capture_scheduled = false;
    g_hold_capture_dirty = false;
    if (g_dialog)
        KillTimer(g_dialog, hold_capture_timer_id);
    g_before.clear();
}

void schedule_hold_capture()
{
    if (g_holding || !g_dialog || !g_has_pick || playing_unpaused())
        return;
    g_hold_capture_dirty = false;
    g_hold_attempts = 0;
    set_hold_capture_timer(hold_settle_ms);
}

void on_hold_capture_timer()
{
    KillTimer(g_dialog, hold_capture_timer_id);
    // 排好之後 ESLyric 又自己套用過：等補送跑完會重排
    if (g_hold_capture_dirty)
        return;
    g_hold_capture_scheduled = false;
    if (g_holding || !g_has_pick || !search_running(g_dialog) || playing_unpaused() || !register_freeze_class())
        return;
    // 讀解析腳本那條剛凍著（短的）：截到的會是凍結畫面本身，等它拿掉再截
    if (!g_freezes.empty()) {
        set_hold_capture_timer(hold_retry_ms);
        return;
    }

    std::vector<PanelShot> shots;
    bool drawn = true;
    for (const auto panel : visible_eslyric_panels()) {
        auto shot = take_shot(panel);
        if (!shot)
            continue;
        if (same_as_before(*shot, shot_pixels(*shot)))
            drawn = false;
        shots.push_back(std::move(*shot));
    }
    if (shots.empty())
        return;
    if (!drawn) {
        // 還沒畫上去（或選的跟原本那筆長得一樣）：再等等，試夠了就不 hold，退回只靠讀解析腳本時凍結
        if (++g_hold_attempts < hold_max_attempts)
            set_hold_capture_timer(hold_retry_ms);
        return;
    }
    for (const auto& shot : shots)
        show_freeze(shot, true);
    if (!g_freezes.empty())
        start_hold();
}

// ---- 認出「ESLyric 自己要蓋回去了」：改寫 ESLyric 匯入表的 CreateFileW、RedrawWindow ----

using CreateFileWFn = HANDLE WINAPI(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using RedrawWindowFn = BOOL WINAPI(HWND, const RECT*, HRGN, UINT);
ImportHook<CreateFileWFn> g_create_file_hook;
ImportHook<RedrawWindowFn> g_redraw_hook;
// 上次設進度條之後，結果清單已經重畫過一次（那次是加新的一批結果）
bool g_list_redrawn_since_setpos{};

bool is_parser_script(const wchar_t* name)
{
    // ESLyric 套用歌詞時讀 eslyric-data/scripts/parser/krc.js、qrc.js、srt.js（斜線方向兩種都認）
    return name && (wcsstr(name, L"/parser/") || wcsstr(name, L"\\parser\\")) && wcsstr(name, L".js");
}

bool on_main_thread_with_foreign_pick()
{
    return g_has_pick && GetCurrentThreadId() == g_main_thread && !g_own_apply && g_dialog;
}

// ESLyric 自己套用了（或正要套用）：排補送；hold 還沒截好的話，補送後要重新計時再截
void on_eslyric_applied()
{
    post_replay();
    if (g_hold_capture_scheduled)
        g_hold_capture_dirty = true;
}

HANDLE WINAPI hooked_create_file(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
    DWORD disposition, DWORD flags, HANDLE template_file)
{
    // 背景執行緒也常讀這些腳本（解析搜尋結果），先比執行緒，其他判斷只在主執行緒做。
    // 讀腳本時還沒畫上去，來得及先截圖凍結
    if (on_main_thread_with_foreign_pick() && is_parser_script(name)) {
        freeze_panels();
        on_eslyric_applied();
    }
    return g_create_file_hook.original(name, access, share, security, disposition, flags, template_file);
}

// 本機歌詞檔在搜尋一開始就讀進記憶體，ESLyric 自己套用時不會再讀檔，所以還要認清單重畫：
// 每一批結果是「設進度條 → 重畫清單（加列）」，ESLyric 套用第一筆時會先選取第一列、再多重畫一次。
// 所以清單重畫過、還沒再設進度條就又重畫，就是它套用了第一筆（2026-12-12 在 219 記錄搜尋期間的呼叫順序確認）。
// 這時第一筆已經畫上去了，截圖凍結來不及（只會截到第一筆），所以這裡只排補送，畫面靠 hold 蓋著
BOOL WINAPI hooked_redraw_window(HWND wnd, const RECT* rect, HRGN region, UINT flags)
{
    if (wnd && wnd == g_list && on_main_thread_with_foreign_pick()) {
        if (g_list_redrawn_since_setpos)
            on_eslyric_applied();
        g_list_redrawn_since_setpos = true;
    }
    return g_redraw_hook.original(wnd, rect, region, flags);
}

void install_hooks()
{
    g_create_file_hook.install("KERNEL32.dll", "CreateFileW", &hooked_create_file);
    g_redraw_hook.install("USER32.dll", "RedrawWindow", &hooked_redraw_window);
}

void uninstall_hooks()
{
    g_create_file_hook.uninstall(&hooked_create_file);
    g_redraw_hook.uninstall(&hooked_redraw_window);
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

    // hold 還沒截好、中間又被 ESLyric 換過：從補送這一刻重新計時
    if (g_hold_capture_scheduled && g_hold_capture_dirty)
        schedule_hold_capture();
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
                // 下一批如果一開頭就重畫清單（沒先設進度條），就是 ESLyric 在套用第一筆
                g_list_redrawn_since_setpos = true;
                // 沒在播才會 hold：先截一張雙擊前的當對照，之後比對才知道選的那筆畫上去了沒
                cancel_hold_capture();
                if (!playing_unpaused())
                    remember_before();
            } else {
                // 搜尋結束後雙擊不會被蓋回去，不用記
                clear_pick();
            }
            // 使用者這次雙擊，ESLyric 會讀腳本套用使用者選的那筆，那不是蓋回去
            g_own_apply = true;
            const auto result = DefSubclassProc(wnd, msg, wp, lp);
            g_own_apply = false;
            if (g_has_pick) {
                // 舊的截圖是上一筆（或沒有），拿掉，等這筆畫上去再截
                drop_freezes_now();
                schedule_hold_capture();
            }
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
    if (msg == PBM_SETPOS && g_has_pick) {
        g_list_redrawn_since_setpos = false;
        post_replay();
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

    if (msg == WM_TIMER && wp == hold_capture_timer_id) {
        on_hold_capture_timer();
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

    install_hooks();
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
        uninstall_hooks();
        for (const auto freeze : std::vector<HWND>(g_freezes))
            DestroyWindow(freeze);
        g_pick_track.release();
    }
};

initquit_factory_t<EslyricSearchKeepPickInitQuit> eslyric_search_keep_pick_initquit;

} // namespace

} // namespace cui::eslyric_search_keep_pick
