#include "pch.h"

#if __has_include("nocturne_build_info.h")
#include "nocturne_build_info.h"
#endif

#include "nocturne_occlusion.h"

#include "config_vars.h"
#include "main_window.h"
#include "nocturne_eslyric_overlay.h"
#include "nocturne_static_page.h"
#include "nocturne_text.h"
#include "now_playing_cover_zoom.h"
#include "now_playing_vu_meter.h"

// 說明見 nocturne_occlusion.h

namespace cui::nocturne_occlusion {

namespace {

// 平常多久看一次
constexpr UINT check_interval_ms = 500;
// 暫停中多久看一次：移開擋住的視窗後最多晚這麼久恢復
constexpr UINT paused_check_interval_ms = 100;
// 連續蓋住這麼久才暫停：拖別的視窗經過 fb2k 上面不會觸發
constexpr ULONGLONG cover_hold_ms = 2000;
// 恢復時面板顯示回來之後，等這麼久才拿掉靜態頁面：讓 ESLyric 先畫好第一格（每秒 120 格，約 2～3 格的時間），切回來才不會先看到空白
constexpr UINT page_remove_delay_ms = 40;
// 然後靜態頁面用這麼久淡出（2026-12-10 使用者在預覽頁選的「封面對齊＋淡出 250 ms」）
constexpr UINT page_fade_ms = 250;

// 這一項每個版本都有（不是開發版專用）：判斷靠自己算，碰到沒看過的視窗類型誤判時可以關掉
advconfig_checkbox_factory pause_when_covered(nocturne_text::occlusion_pause_name,
    {0x925a5a27, 0x35ad, 0x45fe, {0xbf, 0x62, 0x50, 0xaf, 0x86, 0x91, 0xce, 0x38}},
    cui::config::advconfig_branch_columns_ui_id, 90, true);

UINT_PTR g_timer{};
UINT g_interval{};
bool g_alive{};
bool g_paused{};
std::optional<ULONGLONG> g_covered_since;
// 暫停時由這裡藏起來的 ESLyric 面板；恢復時只顯示這些，原本就藏著的不動
std::vector<HWND> g_hidden;
// 墊在藏起來的面板原位的靜態頁面（nocturne_static_page）：面板 → 頁面
std::vector<std::pair<HWND, HWND>> g_pages;
// 恢復後等著拿掉靜態頁面的計時器（見 page_remove_delay_ms）
UINT_PTR g_remove_timer{};
// 計時器到了是淡出（平常切回來）還是直接拿掉（Alt+Tab：這時 fb2k 還在後面，看不到換頁）
bool g_fade_on_remove{true};

// 暫停中按下 Alt：面板先在靜態頁面底下顯示、開始畫，靜態頁面還蓋著。記下按下的時刻；
// 這時 fb2k 被叫到前面（Alt+Tab 放開）就直接拿掉靜態頁面、不淡出（面板已經畫好）；放開 Alt 之後 alt_release_grace_ms
// 內都沒切到 fb2k，就把面板藏回去（2026-12-10 使用者錄影：快速 Alt+Tab 切換畫面只出現不到 50 ms，看切換畫面來不及）。
// 不看 Tab：Win10 的 Alt+Tab 由 explorer 先攔走，Tab 不會送到 Raw Input（219 實測，Console 只記到 Alt）。
// 打遊戲按住 Alt（例如 LoL 自我施放）時，只有按著的那段（加放開後那一小段）面板在畫
std::optional<ULONGLONG> g_primed_since;
std::optional<ULONGLONG> g_alt_released_at;
// 放開 Alt 到 fb2k 被叫到前面通常只差幾十 ms，留寬一點
constexpr ULONGLONG alt_release_grace_ms = 300;
// 收鍵盤 Raw Input 的訊息視窗：只在暫停中登記，只收不攔（不加 RIDEV_NOLEGACY），不會拖慢別的程式打字
constexpr wchar_t key_class_name[] = L"columns_ui_nocturne_occlusion_keys";
HWND g_key_wnd{};
bool g_listening{};

// fb2k 是「系統 DPI 感知」：別台螢幕上的視窗，GetWindowRect 給的是換算過的座標，DWM 給的外框卻是實際像素，
// 兩種混著算會錯。檢查的這一小段把這條執行緒切成「每台螢幕各自感知」，所有座標都變成實際像素
class PhysicalCoordinates {
public:
    PhysicalCoordinates()
        : m_previous(SetThreadDpiAwarenessContext(reinterpret_cast<DPI_AWARENESS_CONTEXT>(static_cast<INT_PTR>(-3))))
    {
    }

    ~PhysicalCoordinates()
    {
        if (m_previous)
            SetThreadDpiAwarenessContext(m_previous);
    }

    PhysicalCoordinates(const PhysicalCoordinates&) = delete;
    PhysicalCoordinates& operator=(const PhysicalCoordinates&) = delete;

private:
    DPI_AWARENESS_CONTEXT m_previous{};
};

bool is_cloaked(HWND wnd)
{
    DWORD cloaked{};
    return SUCCEEDED(DwmGetWindowAttribute(wnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

// 看得到的外框（GetWindowRect 會多算左右下三邊各幾 px 看不見的調整大小邊框）
RECT frame_bounds(HWND wnd)
{
    RECT bounds{};
    if (FAILED(DwmGetWindowAttribute(wnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))))
        GetWindowRect(wnd, &bounds);
    return bounds;
}

// 這個視窗會不會把後面擋住
bool can_block(HWND wnd, DWORD own_process)
{
    // 看不到、縮到最小：沒有真的蓋在上面
    if (!IsWindowVisible(wnd) || IsIconic(wnd))
        return false;

    // fb2k 自己的視窗（浮出元件、右鍵卡片、設定視窗）：使用者正在用 fb2k
    DWORD process{};
    GetWindowThreadProcessId(wnd, &process);
    if (process == own_process)
        return false;

    // 半透明、可穿透、不經重導向直接合成的視窗：透得過去就可能看得到 fb2k，分不出來就當成沒擋
    const auto ex_style = GetWindowLongPtr(wnd, GWL_EXSTYLE);
    if (ex_style & (WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP))
        return false;

    // 被系統隱形的（別的虛擬桌面上的視窗、沒在前景的 UWP 外殼）
    return !is_cloaked(wnd);
}

// 這個視窗擋住的範圍（螢幕座標）：看得到的外框；有設視窗形狀（圓角、不規則）的再跟形狀取交集
wil::unique_hrgn blocked_region(HWND wnd)
{
    const auto bounds = frame_bounds(wnd);
    wil::unique_hrgn region{CreateRectRgnIndirect(&bounds)};
    wil::unique_hrgn shape{CreateRectRgn(0, 0, 0, 0)};

    if (GetWindowRgn(wnd, shape.get()) != ERROR) {
        RECT window_rect{};
        GetWindowRect(wnd, &window_rect);
        OffsetRgn(shape.get(), window_rect.left, window_rect.top);
        CombineRgn(region.get(), region.get(), shape.get(), RGN_AND);
    }

    return region;
}

// 主視窗在螢幕上的部分是不是一點都沒露出來
bool is_fully_covered(HWND main)
{
    PhysicalCoordinates physical;

    const auto main_bounds = frame_bounds(main);
    wil::unique_hrgn remaining{CreateRectRgnIndirect(&main_bounds)};

    // 超出螢幕的部分本來就看不到，不用有東西蓋；整個在螢幕外就直接算看不到
    wil::unique_hrgn screens{CreateRectRgn(0, 0, 0, 0)};
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR, HDC, LPRECT rect, LPARAM lp) -> BOOL {
            const auto all = reinterpret_cast<HRGN>(lp);
            wil::unique_hrgn one{CreateRectRgnIndirect(rect)};
            CombineRgn(all, all, one.get(), RGN_OR);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(screens.get()));

    if (CombineRgn(remaining.get(), remaining.get(), screens.get(), RGN_AND) == NULLREGION)
        return true;

    struct Walk {
        HWND main;
        DWORD own_process;
        HRGN remaining;
        bool covered;
    } walk{main, GetCurrentProcessId(), remaining.get(), false};

    // EnumWindows 由上往下列出最上層視窗：列到主視窗之前的都疊在它上面
    EnumWindows(
        [](HWND wnd, LPARAM lp) -> BOOL {
            auto& state = *reinterpret_cast<Walk*>(lp);
            if (wnd == state.main)
                return FALSE;
            if (!can_block(wnd, state.own_process))
                return TRUE;

            const auto blocked = blocked_region(wnd);
            if (CombineRgn(state.remaining, state.remaining, blocked.get(), RGN_DIFF) != NULLREGION)
                return TRUE;

            state.covered = true;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&walk));

    return walk.covered;
}

// Win10 的 Alt+Tab 切換畫面（explorer 畫的，開著時它是最前面的視窗）。
// 「按下 Alt+Tab」的系統通知（EVENT_SYSTEM_SWITCHSTART）在 explorer 接手 Alt+Tab 之後不會送出，只能看最前面的視窗
bool is_alt_tab_switcher(HWND wnd)
{
    char name[64]{};
    GetClassNameA(wnd, name, static_cast<int>(std::size(name)));
    return strcmp(name, "MultitaskingViewFrame") == 0;
}

// 現在該不該算「被蓋住」。判斷不出來、或這時候不該停的情況都回答否
bool is_covered_now(HWND main)
{
    if (!pause_when_covered.get())
        return false;

    // 沒顯示、縮到最小：最小化本來就有各自的處理，這裡不管
    if (!main || !IsWindowVisible(main) || IsIconic(main))
        return false;

    // 開機時還在等網頁（視窗先隱形）或正在淡入（視窗暫時是分層視窗）
    if (main_window.is_startup_hold_active() || is_cloaked(main))
        return false;
    if (GetWindowLongPtr(main, GWL_EXSTYLE) & WS_EX_LAYERED)
        return false;

    // 最前面的是 fb2k 自己的視窗：使用者正在用，不用再算
    if (const auto foreground = GetForegroundWindow()) {
        DWORD process{};
        GetWindowThreadProcessId(foreground, &process);
        if (process == GetCurrentProcessId())
            return false;

        // Alt+Tab 切換畫面開著：使用者可能正要切回 fb2k。先當成沒被蓋住，ESLyric 在靜態頁面底下先畫好、靜態頁面先淡掉，
        // 放開時看到的就是歌詞，不會再有一段轉場（2026-12-10 使用者錄影）。切換畫面開著時也不會又被暫停；
        // 快速點一下、切換畫面一閃就沒的，靠暫停中收鍵盤（Alt 按下面板就先畫，見 on_raw_key）
        if (is_alt_tab_switcher(foreground)) {
#if defined(NOCTURNE_BUILD_DEV)
            if (g_paused)
                console::print("[Nocturne] occlusion: Alt+Tab switcher open, resume early");
#endif
            return false;
        }
    }

    return is_fully_covered(main);
}

bool is_eslyric_panel(HWND wnd)
{
    char name[64]{};
    GetClassNameA(wnd, name, static_cast<int>(std::size(name)));
    return strcmp(name, nocturne_eslyric_overlay::eslyric_window_class) == 0;
}

// 這個面板有沒有墊著靜態頁面
bool has_page(HWND panel)
{
    return std::ranges::find(g_pages, panel, &std::pair<HWND, HWND>::first) != g_pages.end();
}

// 靜態頁面全部拿掉
void destroy_pages()
{
    if (g_remove_timer) {
        KillTimer(nullptr, g_remove_timer);
        g_remove_timer = 0;
    }
    for (const auto& [panel, page] : std::exchange(g_pages, {})) {
        if (IsWindow(page))
            DestroyWindow(page);
    }
}

// 把主視窗裡還顯示著的 ESLyric 面板藏起來，記下是自己藏的。藏之前先在原位墊一頁靜態頁面，
// 預覽桌面、工作列縮圖、Alt+Tab 看到的才不是空白（2026-12-09 使用者截圖）
void hide_eslyric_panels(HWND main)
{
    EnumChildWindows(
        main,
        [](HWND child, LPARAM) -> BOOL {
            if (!(GetWindowLongPtr(child, GWL_STYLE) & WS_VISIBLE) || !is_eslyric_panel(child))
                return TRUE;
            if (!has_page(child)) {
                if (const auto page = nocturne_static_page::create_over(child))
                    g_pages.emplace_back(child, page);
            }
            ShowWindow(child, SW_HIDE);
            if (std::ranges::find(g_hidden, child) == g_hidden.end())
                g_hidden.push_back(child);
            return TRUE;
        },
        0);
}

// 暫停中每次檢查：自己藏的面板被別人顯示回來（版面重排）就再藏；有面板不見了（版面重建）就整個重找一次
void keep_eslyric_panels_hidden(HWND main)
{
    auto rebuilt = false;
    std::erase_if(g_hidden, [&rebuilt](HWND wnd) {
        if (IsWindow(wnd))
            return false;
        rebuilt = true;
        return true;
    });

    for (const auto wnd : g_hidden) {
        if (GetWindowLongPtr(wnd, GWL_STYLE) & WS_VISIBLE)
            ShowWindow(wnd, SW_HIDE);
    }

    // 靜態頁面：面板不在了就拿掉那一頁（通常已經跟著面板的容器一起被銷毀），還在的跟著面板搬
    std::erase_if(g_pages, [](const std::pair<HWND, HWND>& entry) {
        if (IsWindow(entry.first) && IsWindow(entry.second))
            return false;
        if (IsWindow(entry.second))
            DestroyWindow(entry.second);
        return true;
    });
    for (const auto& [panel, page] : g_pages)
        nocturne_static_page::follow(page, panel);

    if (rebuilt)
        hide_eslyric_panels(main);
}

// Alt 按下：面板顯示回來（不搶焦點），靜態頁面還在上面蓋著
void prime()
{
    g_alt_released_at.reset();
    if (!g_paused || g_primed_since)
        return;
    for (const auto wnd : g_hidden) {
        if (IsWindow(wnd))
            ShowWindow(wnd, SW_SHOWNA);
    }
    g_primed_since = GetTickCount64();
#if defined(NOCTURNE_BUILD_DEV)
    console::print("[Nocturne] occlusion: Alt down, panels drawing under static page");
#endif
}

// Alt 放開、沒切到 fb2k：面板藏回去，回到暫停
void unprime()
{
    if (!g_primed_since)
        return;
    g_primed_since.reset();
    g_alt_released_at.reset();
    for (const auto wnd : g_hidden) {
        if (IsWindow(wnd) && (GetWindowLongPtr(wnd, GWL_STYLE) & WS_VISIBLE))
            ShowWindow(wnd, SW_HIDE);
    }
#if defined(NOCTURNE_BUILD_DEV)
    console::print("[Nocturne] occlusion: Alt up, panels hidden again");
#endif
}

void on_raw_key(HRAWINPUT input)
{
    RAWINPUT data{};
    UINT size = sizeof(data);
    if (GetRawInputData(input, RID_INPUT, &data, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1))
        return;
    if (data.header.dwType != RIM_TYPEKEYBOARD)
        return;

    const auto& key = data.data.keyboard;
    if (key.VKey != VK_MENU && key.VKey != VK_LMENU && key.VKey != VK_RMENU)
        return;

    if ((key.Flags & RI_KEY_BREAK) == 0) {
        prime();
    } else if (g_primed_since) {
        // 放開時先不藏：Alt+Tab 放開後 fb2k 才會被叫到前面，藏回去交給 check() 等 alt_release_grace_ms
        g_alt_released_at = GetTickCount64();
    }
}

LRESULT CALLBACK key_wndproc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) noexcept
{
    if (msg == WM_INPUT) {
        try {
            on_raw_key(reinterpret_cast<HRAWINPUT>(lp));
        } catch (...) {
        }
    }
    return DefWindowProc(wnd, msg, wp, lp);
}

// 暫停中才收鍵盤：on = true 登記、false 取消。登記失敗就照舊只靠切換畫面與主視窗被啟用來恢復
void listen_for_keys(bool on)
{
    if (on == g_listening)
        return;

    if (on && !g_key_wnd) {
        static const bool registered = [] {
            WNDCLASSEX wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = key_wndproc;
            wc.hInstance = core_api::get_my_instance();
            wc.lpszClassName = key_class_name;
            return RegisterClassEx(&wc) != 0;
        }();
        if (registered)
            g_key_wnd = CreateWindowEx(
                0, key_class_name, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, core_api::get_my_instance(), nullptr);
    }
    if (!g_key_wnd)
        return;

    RAWINPUTDEVICE device{};
    device.usUsagePage = 0x01; // Generic Desktop
    device.usUsage = 0x06; // Keyboard
    device.dwFlags = on ? RIDEV_INPUTSINK : RIDEV_REMOVE;
    device.hwndTarget = on ? g_key_wnd : nullptr;
    if (RegisterRawInputDevices(&device, 1, sizeof(device)))
        g_listening = on;
}

void CALLBACK on_timer(HWND, UINT, UINT_PTR, DWORD) noexcept;

void set_interval(UINT interval_ms)
{
    if (!g_alive || (g_timer && g_interval == interval_ms))
        return;
    g_timer = SetTimer(nullptr, g_timer, interval_ms, on_timer);
    g_interval = interval_ms;
}

// 放大圖片按鈕與 VU 錶／頻譜是疊在面板上面的子視窗：有靜態頁面時藏起來（不然會壓在靜態頁面上），拿掉後照原本的規則重排
void relayout_overlays()
{
    cover_zoom::refresh_layouts();
    vu_meter::refresh_layouts();
}

void pause(HWND main)
{
    // 上一次恢復時還沒拿掉的靜態頁面先拿掉，下面重新墊
    destroy_pages();
    g_paused = true;
    hide_eslyric_panels(main);
    relayout_overlays();
    set_interval(paused_check_interval_ms);
    listen_for_keys(true);
#if defined(NOCTURNE_BUILD_DEV)
    console::print(fmt::format("[Nocturne] occlusion: paused ({} panel(s) hidden)", g_hidden.size()).c_str());
#endif
}

// 恢復後拿掉靜態頁面：交給頁面自己淡出、淡完銷毀；這裡馬上把它們從清單拿掉，放大按鈕與 VU 錶照常回來
void fade_out_pages()
{
    if (g_remove_timer) {
        KillTimer(nullptr, g_remove_timer);
        g_remove_timer = 0;
    }
    for (const auto& [panel, page] : std::exchange(g_pages, {}))
        nocturne_static_page::fade_out(page, page_fade_ms);
}

void CALLBACK on_remove_timer(HWND, UINT, UINT_PTR, DWORD) noexcept
{
    try {
        if (g_fade_on_remove) {
            fade_out_pages();
        } else {
            destroy_pages();
        }
        if (g_alive)
            relayout_overlays();
    } catch (...) {
    }
}

// immediate：fb2k 結束時直接拿掉靜態頁面，不等面板畫第一格
void resume(bool immediate = false)
{
    if (!g_paused)
        return;

    g_paused = false;
    g_covered_since.reset();
    const auto primed_since = std::exchange(g_primed_since, std::nullopt);
    g_alt_released_at.reset();
    listen_for_keys(false);

    // 顯示回來但不搶焦點。靜態頁面還在最上面，面板在底下畫好第一格之後才拿掉
    for (const auto wnd : g_hidden) {
        if (IsWindow(wnd))
            ShowWindow(wnd, SW_SHOWNA);
    }
    g_hidden.clear();

    // 按 Alt 時面板就開始畫了：只補足畫第一格的時間，到了直接拿掉、不淡出
    const auto primed_ms = primed_since ? GetTickCount64() - *primed_since : 0;

    if (immediate || g_pages.empty() || (primed_since && primed_ms >= page_remove_delay_ms)) {
        destroy_pages();
        if (!immediate)
            relayout_overlays();
    } else {
        g_fade_on_remove = !primed_since;
        const auto delay = primed_since ? page_remove_delay_ms - static_cast<UINT>(primed_ms) : page_remove_delay_ms;
        g_remove_timer = SetTimer(nullptr, g_remove_timer, delay, on_remove_timer);
    }
    set_interval(check_interval_ms);
#if defined(NOCTURNE_BUILD_DEV)
    console::print("[Nocturne] occlusion: resumed");
#endif
}

void check()
{
    const auto main = main_window.get_wnd();

    if (!is_covered_now(main)) {
        g_covered_since.reset();
        resume();
        return;
    }

    if (g_paused) {
        // Alt 按著、或剛放開還在等 fb2k 被叫到前面：面板正在靜態頁面底下畫，不藏。
        // 放開的通知漏掉（例如 Ctrl+Alt+Del 換到安全桌面）就從這裡開始算
        if (g_primed_since) {
            if (GetAsyncKeyState(VK_MENU) & 0x8000)
                return;
            const auto now = GetTickCount64();
            if (!g_alt_released_at)
                g_alt_released_at = now;
            if (now - *g_alt_released_at < alt_release_grace_ms)
                return;
            unprime();
        }
        keep_eslyric_panels_hidden(main);
        return;
    }

    const auto now = GetTickCount64();
    if (!g_covered_since)
        g_covered_since = now;
    else if (now - *g_covered_since >= cover_hold_ms)
        pause(main);
}

void CALLBACK on_timer(HWND, UINT, UINT_PTR, DWORD) noexcept
{
    if (!g_alive)
        return;
    try {
        check();
    } catch (...) {
    }
}

class OcclusionInitQuit : public initquit {
public:
    void on_init() override
    {
        g_alive = true;
        set_interval(check_interval_ms);
    }

    void on_quit() override
    {
        // 還在暫停就先把面板顯示回來，免得帶著藏起來的狀態收尾
        resume(true);
        destroy_pages();
        listen_for_keys(false);
        if (g_key_wnd)
            DestroyWindow(g_key_wnd);
        g_key_wnd = nullptr;
        if (g_timer)
            KillTimer(nullptr, g_timer);
        g_timer = 0;
        g_alive = false;
    }
};

initquit_factory_t<OcclusionInitQuit> occlusion_initquit;

} // namespace

bool is_unseen(HWND root)
{
    return IsIconic(root) || (g_paused && root == main_window.get_wnd());
}

bool hides_overlays()
{
    return !g_pages.empty();
}

void on_main_window_activated()
{
    resume();
}

} // namespace cui::nocturne_occlusion
