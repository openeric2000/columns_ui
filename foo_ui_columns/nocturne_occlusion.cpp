#include "pch.h"

#if __has_include("nocturne_build_info.h")
#include "nocturne_build_info.h"
#endif

#include "nocturne_occlusion.h"

#include "config_vars.h"
#include "main_window.h"
#include "nocturne_eslyric_overlay.h"
#include "nocturne_text.h"

// 說明見 nocturne_occlusion.h

namespace cui::nocturne_occlusion {

namespace {

// 平常多久看一次
constexpr UINT check_interval_ms = 500;
// 暫停中多久看一次：移開擋住的視窗後最多晚這麼久恢復
constexpr UINT paused_check_interval_ms = 100;
// 連續蓋住這麼久才暫停：拖別的視窗經過 fb2k 上面不會觸發
constexpr ULONGLONG cover_hold_ms = 2000;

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
    }

    return is_fully_covered(main);
}

bool is_eslyric_panel(HWND wnd)
{
    char name[64]{};
    GetClassNameA(wnd, name, static_cast<int>(std::size(name)));
    return strcmp(name, nocturne_eslyric_overlay::eslyric_window_class) == 0;
}

// 把主視窗裡還顯示著的 ESLyric 面板藏起來，記下是自己藏的
void hide_eslyric_panels(HWND main)
{
    EnumChildWindows(
        main,
        [](HWND child, LPARAM) -> BOOL {
            if (!(GetWindowLongPtr(child, GWL_STYLE) & WS_VISIBLE) || !is_eslyric_panel(child))
                return TRUE;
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

    if (rebuilt)
        hide_eslyric_panels(main);
}

void CALLBACK on_timer(HWND, UINT, UINT_PTR, DWORD) noexcept;

void set_interval(UINT interval_ms)
{
    if (!g_alive || (g_timer && g_interval == interval_ms))
        return;
    g_timer = SetTimer(nullptr, g_timer, interval_ms, on_timer);
    g_interval = interval_ms;
}

void pause(HWND main)
{
    g_paused = true;
    hide_eslyric_panels(main);
    set_interval(paused_check_interval_ms);
#if defined(NOCTURNE_BUILD_DEV)
    console::print(fmt::format("[Nocturne] occlusion: paused ({} panel(s) hidden)", g_hidden.size()).c_str());
#endif
}

void resume()
{
    if (!g_paused)
        return;

    g_paused = false;
    g_covered_since.reset();

    // 顯示回來但不搶焦點
    for (const auto wnd : g_hidden) {
        if (IsWindow(wnd))
            ShowWindow(wnd, SW_SHOWNA);
    }
    g_hidden.clear();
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
        resume();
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

void on_main_window_activated()
{
    resume();
}

} // namespace cui::nocturne_occlusion
