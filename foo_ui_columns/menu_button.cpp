#include "pch.h"

#include "fallback_menu.h"
#include "layout.h"
#include "menu_button.h"
#include "nocturne_layered.h"
#include "nocturne_popup_motion.h"
#include "nocturne_segment.h"
#include "nocturne_surface.h"
#include "nocturne_text.h"
#include "nocturne_tooltip.h"
#include "nocturne_update_check.h"
#include "ng_playlist/ng_playlist.h"

// 自編版新增：主選單按鈕（☰）
// - 按下時在按鈕下方彈出 File／Edit／View／Playback／Library／Help 六組子選單，
//   用的是主視窗沒有 Menu 工具列時的 FallbackMenu，內容跟 Menu 工具列一樣由 fb2k 產生
// - 同時宣告工具列與面板兩種類型，可以放在頂端工具列區，也可以放進版面（例如專輯列表上方）
// - Alt、Alt＋字母不用另外處理：拿掉 Menu 工具列後，主視窗本來就會改用 FallbackMenu
// - 底色與圖示顏色跟 Playlist view 的配色一致（專輯列表、播放清單、底線式分頁同一套）
// - 2026-10-28 同一列最右邊加文字按鈕「收合」：讓版面裡的 Album list 回到初始狀態（只展開最上層）
//   原本用兩個箭頭對指的圖示，使用者回報小尺寸看起來像 X、看不出用途，改成直接寫字
// - 2026-12-09「全部收合」左邊加文字按鈕「正在播放」：執行自編版 Album list 的主選單命令「回到正在播放的資料夾」
//   樣式跟「全部收合」一樣，多一個滑過提示；沒在播時變淡、不能按（使用者從預覽選的）
//   Album list 不是自編版（沒有那個命令）或面板窄到放不下時不顯示
// - 2026-12-10「全部收合」改成「收合」（使用者提議，從預覽頁 mockups\collapse-hold-progress-preview.html 選樣式）：
//   按一下收起樹最裡面那一層展開的資料夾；按住 0.5 秒全部收合（0.15 秒後按鈕底部出現一條往右長的底線，跑滿就收），
//   全部收合時收之前的樹畫面蓋在上面 0.18 秒淡掉（E2）；按鈕寬度照舊用「全部收合」量，字置中
// - 2026-12-10 三顆按鈕的滑過提示從 Windows 原生提示框改成 Nocturne 自己畫的（nocturne_tooltip::show_below），
//   跟播放頁「隨機一首」「加入佇列」同一個樣子：按鈕正下方置中、圓角陰影、主題字型（使用者覺得原生的跟那邊不一樣很怪）
// - 2026-12-10 滑過、按下的底色從直角改成圓角 6（使用者問圓角會不會比較現代，從預覽 mockups\topbar-corner-preview.html 選 B；
//   平常照舊沒有框，不做加入佇列那種有外框的膠囊）
// - 2026-12-12 公開版有新版時提醒（使用者從預覽 mockups\update-notice-preview.html 選 C）：查到比自己新的 Release、
//   而且還沒點過時，☰ 右上角亮紅點，滑過提示改成「Nocturne vX.Y 已推出」，選單最上面多一項「前往下載」（前面也有紅點），
//   點了開 Release 頁、紅點消失。判斷與記錄在 nocturne_update_check.cpp，非公開版永遠不亮

namespace cui::panels::menu_button {

namespace {

// foo_uie_albumlist 的面板 GUID
constexpr GUID album_list_panel_guid{0x606e9cdd, 0x45ee, 0x4c3b, {0x9f, 0xd5, 0x49, 0x38, 0x1c, 0xeb, 0xe8, 0xae}};

// 自編版 Album list 的主選單命令「回到正在播放的資料夾」（album_list_panel 的 main.cpp，go_to_playing_folder_command_guid）
constexpr GUID go_to_playing_folder_command_guid{
    0xed8a7765, 0xddaa, 0x4962, {0xad, 0x64, 0x3f, 0x01, 0x8d, 0x7f, 0x8b, 0x14}};

// 「收合」的字型跟播放清單分頁同一個（Colours and fonts 的 Playlist tabs，playlist_tabs.cpp 的
// g_guid_playlist_switcher_tabs_font；那邊是檔內常數，這裡照抄 GUID）
constexpr GUID playlist_tabs_font_guid{0x942c36a4, 0x4e28, 0x4cea, {0x96, 0x44, 0xf2, 0x23, 0xc9, 0xa8, 0x38, 0xec}};

// Segoe MDL2 Assets 的漢堡圖示（GlobalNavigationButton）
constexpr wchar_t hamburger_glyph[] = L"\xE700";
// 按鈕文字「收合」（中英兩套在 nocturne_text.h）；寬度用「全部收合」量
using nocturne_text::collapse_text;
using nocturne_text::collapse_width_text;
// 按鈕文字「正在播放」
using nocturne_text::go_to_playing_text;
// 以下尺寸單位是 DIP：☰ 的可點範圍是正方形、圖示置中；「收合」同高、寬度＝字寬＋左右留白；
// 面板高度固定；☰ 和「收合」各離左右邊 button_margin；「正在播放」緊接在「收合」左邊，中間不留空
constexpr int panel_height = 48;
constexpr int button_size = 40;
constexpr int button_margin = 4;
constexpr int glyph_font_size = 20;
constexpr int text_button_padding = 12;
// 滑過、按下底色的圓角（2026-12-10 使用者從預覽選 B「小圓角 6」）
constexpr int button_corner_radius = 6;

// 文字按鈕的字色：文字色往背景色混的比例。平常跟未選的分頁一樣；不能按時更淡（預覽定的 rgb(78,78,78)）
constexpr double text_button_blend = 0.62;
constexpr double text_button_disabled_blend = 0.21;
// 滑過、按下的底色（文字色往背景色混的比例）
constexpr double hot_fill_blend = 0.10;
constexpr double pressed_fill_blend = 0.18;

// 收合按住的時間（使用者 2026-12-10 從預覽定的，要調改這裡）：
// 按住滿 hold_full_ms 全部收合；按住滿 hold_bar_delay_ms 才開始畫底線（快速連點時看不到底線），底線在 hold_full_ms 剛好跑滿
constexpr auto hold_full_ms = 500.f;
constexpr auto hold_bar_delay_ms = 150.f;
// 底線：按鈕底部、高 2 DIP、文字亮色 241；放開、取消或全部收合之後 0.2 秒淡掉
constexpr int hold_bar_height_dip = 2;
constexpr BYTE hold_bar_grey = 241;
constexpr auto hold_bar_fade_ms = 200.f;
// 全部收合時，收之前的樹畫面蓋在上面淡掉多久（E2）
constexpr auto tree_fade_ms = 180.f;
// 滑過按鈕停多久出現提示（跟網頁面板的提示一樣）
constexpr UINT tip_delay_ms = 500;

// 有新版時的紅點（2026-12-12 使用者從預覽選 C）：主題紅（跟播放清單分頁底線同色），
// 圓心離 ☰ 按鈕右邊、上邊各 update_dot_inset_x／_y DIP，外圍一圈底色把它跟 ☰ 隔開；尺寸照預覽頁
// （2026-12-12 跟預覽頁 C 的底圖逐像素對過：預覽在 125% 是直徑 10 px、圓心在 ☰ 右上角往右 7、往上 3 px，
// 原本 9／6／11 畫出來高 3 px、偏左 1 px、大 1 px，看起來壓在 ☰ 角上，改成下面的值）
constexpr COLORREF update_dot_colour = RGB(229, 38, 43);
constexpr float update_dot_diameter = 8.f;
constexpr float update_dot_ring = 2.f;
constexpr float update_dot_inset_x = 5.2f;
constexpr float update_dot_inset_y = 13.4f;
// 選單那一項前面的紅點：小圖邊長與點的直徑（DIP）
constexpr int menu_dot_bitmap_size = 16;
constexpr float menu_dot_diameter = 8.f;

// DIP 換成像素（小數；scale_dpi_value 只有整數版）
float scale_dip(float value)
{
    return value * static_cast<float>(uih::get_system_dpi_cached().cx) / static_cast<float>(USER_DEFAULT_SCREEN_DPI);
}

// 選單那一項前面的紅點小圖：32 位元預乘透明的 DIB，直接用 GDI+ 畫進去（選單畫 hbmpItem 時照透明度疊）
wil::unique_hbitmap create_menu_dot_bitmap()
{
    const auto size = uih::scale_dpi_value(menu_dot_bitmap_size);

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits{};
    wil::unique_hbitmap bitmap(CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0));
    if (!bitmap || !bits)
        return {};

    {
        Gdiplus::Bitmap canvas(size, size, size * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(bits));
        Gdiplus::Graphics g(&canvas);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));
        const auto diameter = scale_dip(menu_dot_diameter);
        const auto offset = (static_cast<float>(size) - diameter) / 2.f;
        const Gdiplus::SolidBrush brush(Gdiplus::Color(
            GetRValue(update_dot_colour), GetGValue(update_dot_colour), GetBValue(update_dot_colour)));
        g.FillEllipse(&brush, offset, offset, diameter, diameter);
    }
    GdiFlush();
    return bitmap;
}

constexpr UINT_PTR tip_timer_id = 2;

enum class Button {
    none,
    menu,
    go_to_playing,
    collapse,
};

// 開始播、停止時通知頂排（「正在播放」按鈕要跟著變淡或恢復）。換下一首中間的那次停止不算停
class PlayStateCallback : public play_callback_impl_base {
public:
    explicit PlayStateCallback(std::function<void(bool)> on_change)
        : play_callback_impl_base(flag_on_playback_new_track | flag_on_playback_stop)
        , m_on_change(std::move(on_change))
    {
    }

    void on_playback_new_track(metadb_handle_ptr track) override { m_on_change(true); }
    void on_playback_stop(play_control::t_stop_reason reason) override
    {
        if (reason != play_control::stop_reason_starting_another && reason != play_control::stop_reason_shutting_down)
            m_on_change(false);
    }

private:
    std::function<void(bool)> m_on_change;
};

// 目前存在的頂排視窗（Album list 通知「可不可以捲動」變了時全部重畫，見 menu_button.h）
std::vector<HWND>& live_windows()
{
    static std::vector<HWND> windows;
    return windows;
}

// 底部細線：樹的上緣離頂排下緣多遠以內算「緊接在下面」（中間只隔一條分隔器）
constexpr int divider_adjacent_dip = 12;

bool is_tree_item_expanded(HWND tree_wnd, HTREEITEM item)
{
    return (TreeView_GetItemState(tree_wnd, item, TVIS_EXPANDED) & TVIS_EXPANDED) != 0;
}

// 收合一個節點
// Album list（reupen/album_list_panel）的節點展開狀態靠 TVN_ITEMEXPANDED 記錄、關閉時存起來，
// 但程式送的 TVM_EXPAND 在節點展開過一次後就不會再發這個通知，所以收合後照它自己的格式補送一個；
// 選取若在被收合的節點底下，會移到該節點，這種選取變更（TVC_UNKNOWN）Album list 不會送歌到播放清單
void collapse_tree_item(HWND tree_wnd, HTREEITEM item)
{
    TreeView_Expand(tree_wnd, item, TVE_COLLAPSE);

    NMTREEVIEW nmtv{};
    nmtv.hdr.hwndFrom = tree_wnd;
    nmtv.hdr.idFrom = gsl::narrow_cast<UINT_PTR>(GetDlgCtrlID(tree_wnd));
    nmtv.hdr.code = TVN_ITEMEXPANDED;
    nmtv.action = TVE_COLLAPSE;
    nmtv.itemNew.mask = TVIF_HANDLE | TVIF_PARAM | TVIF_STATE;
    nmtv.itemNew.hItem = item;
    nmtv.itemNew.stateMask = TVIS_EXPANDED;
    if (TreeView_GetItem(tree_wnd, &nmtv.itemNew))
        SendMessage(GetParent(tree_wnd), WM_NOTIFY, nmtv.hdr.idFrom, reinterpret_cast<LPARAM>(&nmtv));
}

// 把 item 和它後面的兄弟節點裡，展開中的都收合（子節點先收，重新展開時底下也是收合的）
void collapse_tree_items(HWND tree_wnd, HTREEITEM item)
{
    for (; item; item = TreeView_GetNextSibling(tree_wnd, item)) {
        if (!is_tree_item_expanded(tree_wnd, item))
            continue;

        collapse_tree_items(tree_wnd, TreeView_GetChild(tree_wnd, item));
        collapse_tree_item(tree_wnd, item);
    }
}

// 最上層從哪個節點開始算：最上層只有一個節點時，當成 Album list 的根節點（設定裡開了 show root node），根節點本身不收
HTREEITEM first_collapsible_item(HWND tree_wnd)
{
    const auto root = TreeView_GetRoot(tree_wnd);
    if (!root || TreeView_GetNextSibling(tree_wnd, root))
        return root;
    return TreeView_GetChild(tree_wnd, root);
}

// 展開中、而且底下真的有子節點（展開旗標掛在沒有子節點的節點上時，收了畫面也不會變，不算）
bool is_open_with_children(HWND tree_wnd, HTREEITEM item)
{
    return is_tree_item_expanded(tree_wnd, item) && TreeView_GetChild(tree_wnd, item) != nullptr;
}

// 找「最裡面那一層」：自己展開、子節點都沒展開的節點（2026-12-10）
// 只走進展開中的節點：祖先已經收起、自己還留著展開旗標的節點看不到，不能算，不然按下去畫面沒變
void collect_innermost_open_items(HWND tree_wnd, HTREEITEM item, std::vector<HTREEITEM>& items)
{
    for (; item; item = TreeView_GetNextSibling(tree_wnd, item)) {
        if (!is_open_with_children(tree_wnd, item))
            continue;

        const auto first_child = TreeView_GetChild(tree_wnd, item);
        auto has_open_child = false;
        for (auto child = first_child; child && !has_open_child; child = TreeView_GetNextSibling(tree_wnd, child))
            has_open_child = is_open_with_children(tree_wnd, child);

        if (has_open_child)
            collect_innermost_open_items(tree_wnd, first_child, items);
        else
            items.push_back(item);
    }
}

// 讓樹狀圖回到初始狀態：最上層以下全部收合、捲回最上面
// 最上層只有一個節點時，當成 Album list 的根節點（設定裡開了 show root node），保持展開、只收合它底下
void collapse_tree_view(HWND tree_wnd)
{
    const auto root = TreeView_GetRoot(tree_wnd);
    if (!root)
        return;

    SetWindowRedraw(tree_wnd, FALSE);

    if (TreeView_GetNextSibling(tree_wnd, root))
        collapse_tree_items(tree_wnd, root);
    else
        collapse_tree_items(tree_wnd, TreeView_GetChild(tree_wnd, root));

    SendMessage(tree_wnd, WM_VSCROLL, MAKEWPARAM(SB_TOP, 0), 0);
    SendMessage(tree_wnd, WM_HSCROLL, MAKEWPARAM(SB_LEFT, 0), 0);

    SetWindowRedraw(tree_wnd, TRUE);
    RedrawWindow(tree_wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME);
}

// 收起樹最裡面那一層展開的資料夾（2026-12-10，收合按一下）。不捲回最上面，捲動位置交給樹自己調
void collapse_tree_one_level(HWND tree_wnd)
{
    std::vector<HTREEITEM> items;
    collect_innermost_open_items(tree_wnd, first_collapsible_item(tree_wnd), items);
    if (items.empty())
        return;

    SetWindowRedraw(tree_wnd, FALSE);
    for (const auto item : items)
        collapse_tree_item(tree_wnd, item);
    SetWindowRedraw(tree_wnd, TRUE);
    RedrawWindow(tree_wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME);
}

// 全部收合時的淡出（2026-12-10，使用者從預覽選 E2：原本整棵樹一下就跳掉「太衝」）
// 收合前把樹在螢幕上的畫面截下來，放進一個蓋在樹上面的分層視窗（不接受滑鼠、不搶焦點），收合後讓它淡掉，
// 新的樹從底下透出來。Windows「動畫效果」關掉時不蓋，直接收
class TreeFade {
public:
    TreeFade() = default;
    TreeFade(const TreeFade&) = delete;
    TreeFade& operator=(const TreeFade&) = delete;
    ~TreeFade() { destroy(); }

    // 截下樹目前的畫面、不透明地蓋上去；動畫關掉或截不到就回傳 false（呼叫端照樣收合，只是沒有淡出）
    bool cover(HWND tree_wnd)
    {
        hide();
        nocturne_segment::refresh_settings();
        if (!nocturne_segment::animations_enabled())
            return false;

        // 2026-12-10：整段用實體像素座標。fb2k 是系統 DPI 程式，放在縮放比例跟主螢幕不同的螢幕上（169 的副螢幕）時，
        // GetWindowRect 拿到的是換算過的座標，但從螢幕 BitBlt 不會換算，截到的是別處的畫面（實測截到播放鍵那一塊），
        // 蓋上去就閃一下。蓋層視窗也在這個模式下建，位置、大小、截圖都是同一套實體像素，一個像素對一個像素
        const auto physical = uih::dpi::set_thread_per_monitor_dpi_aware();

        RECT rect{};
        GetWindowRect(tree_wnd, &rect);
        const auto width = wil::rect_width(rect);
        const auto height = wil::rect_height(rect);
        if (width <= 0 || height <= 0 || !ensure_window(GetAncestor(tree_wnd, GA_ROOT)) || !m_buffer.ensure(width, height))
            return false;

        // 從螢幕截：樹上面的細捲軸浮層（Album list 面板的另一個子視窗）也一起截進來
        {
            const auto screen_dc = wil::GetDC(nullptr);
            if (!BitBlt(m_buffer.dc(), 0, 0, width, height, screen_dc.get(), rect.left, rect.top, SRCCOPY))
                return false;
        }
        GdiFlush();
        // BitBlt 不寫 alpha，整張設成不透明（不透明時預乘 alpha 就是原色）
        const auto pixels = m_buffer.pixels();
        for (size_t index = 0, count = static_cast<size_t>(width) * height; index < count; ++index)
            pixels[index] |= 0xff000000;

        const POINT origin{rect.left, rect.top};
        m_buffer.present(m_wnd, nullptr, &origin, 255);
        SetWindowPos(m_wnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        return true;
    }

    // 開始淡掉（前後都緩，跟預覽的 cubic-bezier(.4,0,.6,1) 同一類）
    void start()
    {
        if (!m_wnd || !IsWindowVisible(m_wnd))
            return;
        m_start = nocturne_segment::Clock::now();
        m_duration = tree_fade_ms * nocturne_segment::slow_factor();
        m_clock.ensure(m_wnd);
    }

    // 立刻拿掉（淡出途中又按了收合、按鈕要關掉）
    void hide()
    {
        m_clock.stop();
        if (m_wnd && IsWindowVisible(m_wnd))
            ShowWindow(m_wnd, SW_HIDE);
        m_buffer.reset();
    }

    void destroy()
    {
        hide();
        if (m_wnd) {
            DestroyWindow(m_wnd);
            m_wnd = nullptr;
        }
        m_owner = nullptr;
    }

private:
    static constexpr wchar_t class_name[] = L"columns_ui_nocturne_tree_fade";

    static LRESULT CALLBACK s_wndproc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        }
        if (msg == nocturne_segment::FrameClock::message()) {
            if (const auto self = reinterpret_cast<TreeFade*>(GetWindowLongPtr(wnd, GWLP_USERDATA)))
                self->on_frame();
            return 0;
        }
        return DefWindowProc(wnd, msg, wp, lp);
    }

    // 擁有者是主視窗：蓋在主視窗上面、但不會蓋到別的程式
    bool ensure_window(HWND owner)
    {
        if (m_wnd && m_owner == owner)
            return true;
        destroy();

        static const auto registered = [] {
            WNDCLASSEX wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = s_wndproc;
            wc.hInstance = core_api::get_my_instance();
            wc.lpszClassName = class_name;
            return RegisterClassEx(&wc) != 0;
        }();
        if (!registered)
            return false;

        m_wnd = CreateWindowEx(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, class_name, L"",
            WS_POPUP, 0, 0, 0, 0, owner, nullptr, core_api::get_my_instance(), nullptr);
        if (!m_wnd)
            return false;

        m_owner = owner;
        SetWindowLongPtr(m_wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        nocturne_popup_motion::disable_system_transitions(m_wnd);
        return true;
    }

    void on_frame()
    {
        // 時脈停掉之前已經送出的那一則：不處理
        if (!m_clock.active())
            return;

        const auto elapsed = std::chrono::duration<float, std::milli>(nocturne_segment::Clock::now() - m_start).count();
        const auto t = m_duration > 0.f ? std::clamp(elapsed / m_duration, 0.f, 1.f) : 1.f;
        const auto opacity = 1.f - nocturne_popup_motion::apply_curve(nocturne_popup_motion::Curve::in_out, t);

        if (t >= 1.f) {
            hide();
            return;
        }

        // 蓋層視窗是用實體像素建的，貼圖的大小也照實體像素算（見 cover）
        const auto physical = uih::dpi::set_thread_per_monitor_dpi_aware();
        m_buffer.present(m_wnd, nullptr, nullptr, static_cast<BYTE>(std::lround(opacity * 255.f)));
        m_clock.frame_done();
    }

    HWND m_wnd{};
    HWND m_owner{};
    nocturne_layered::Buffer m_buffer;
    nocturne_segment::FrameClock m_clock;
    nocturne_segment::Clock::time_point m_start{};
    float m_duration{};
};

class MenuButton : public uie::container_uie_window_v3 {
public:
    static constexpr GUID extension_guid{0xf12d4a25, 0x36c8, 0x47b3, {0x86, 0x11, 0x5c, 0x70, 0xc2, 0xab, 0xa1, 0xc8}};

    const GUID& get_extension_guid() const override { return extension_guid; }
    void get_name(pfc::string_base& out) const override { out = nocturne_text::menu_button_panel_name; }
    void get_category(pfc::string_base& out) const override { out = "Toolbars"; }
    unsigned get_type() const override { return uie::type_toolbar | uie::type_panel; }

    uie::container_window_v3_config get_window_config() override
    {
        return {L"columns_ui_main_menu_button_f12d4a25", false};
    }

    LRESULT on_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) override;

private:
    RECT get_button_rect(Button button) const;
    Button hit_test(POINT pt) const;
    void paint(HDC dc) const;
    bool should_draw_divider() const;
    void show_menu();
    HWND find_album_list_tree() const;
    void collapse_album_list_one_level() const;
    void collapse_album_list();
    bool is_go_to_playing_shown() const;
    void set_playing(bool is_playing);
    // 收合按住：開始、每一格、結束（放開、滑出按鈕、失去 capture）
    void start_hold();
    void on_hold_timer();
    void end_hold();
    void start_bar_fade();
    // 滑過提示（nocturne_tooltip）：停在 button 上 tip_delay_ms 後出現；hide_tip 只收自己叫出來的
    void arm_tip(Button button);
    void show_tip();
    void hide_tip();

    std::optional<uih::BufferedPaintInitialiser> m_buffered_paint_initialiser;
    std::unique_ptr<colours::dark_mode_notifier> m_dark_mode_notifier;
    std::unique_ptr<PlayStateCallback> m_play_state_callback;
    std::shared_ptr<FallbackMenu> m_menu;
    wil::unique_hfont m_glyph_font;
    wil::unique_hfont m_text_font;
    // 收合按鈕的寬度用「全部收合」量（按鈕大小不變）
    int m_collapse_text_width{};
    int m_go_to_playing_text_width{};
    // 「正在播放」：Album list 有那個命令才顯示；有在播（暫停也算）才能按
    bool m_has_go_to_playing_command{};
    bool m_is_playing{};
    Button m_hot_button{Button::none};
    // 收合、正在播放：按下就執行，按住期間顯示按下的底色
    Button m_pressed_button{Button::none};
    // 收合按住中（還沒全部收合、沒滑出按鈕）；從什麼時候開始按
    bool m_is_holding{};
    std::chrono::steady_clock::time_point m_hold_start{};
    // 底線：進度（0～1）與不透明度（0～1）；淡掉時從 m_bar_fade_start 起算
    float m_bar_progress{};
    float m_bar_opacity{};
    bool m_is_bar_fading{};
    std::chrono::steady_clock::time_point m_bar_fade_start{};
    // 底線的動畫時脈（2026-12-13 使用者說底線幀數偏低：原本 15 ms 計時器在預設計時精度下只有約 32～64 格，
    // 改成跟其他動畫一樣每次畫面合成一格，240 Hz 螢幕就是 240 格）；按住或淡掉時才開
    nocturne_segment::FrameClock m_hold_clock;
    TreeFade m_tree_fade;
    // 提示：等著要出現的是哪顆、目前畫著的是不是自己叫出來的
    Button m_tip_button{Button::none};
    bool m_is_tip_shown{};
    // 剛按過的那顆：滑出去之前不再出提示（跟網頁面板一樣）
    Button m_tip_blocked_button{Button::none};
    bool m_is_menu_open{};
    // 選單開著時點按鈕會關掉選單，這一下點擊之後還會送到按鈕上，要略過，不然選單又會馬上打開
    bool m_ignore_next_click{};
};

RECT MenuButton::get_button_rect(Button button) const
{
    RECT client_rect{};
    GetClientRect(get_wnd(), &client_rect);

    const auto size = uih::scale_dpi_value(button_size);
    const auto margin = uih::scale_dpi_value(button_margin);
    const auto top = std::max(0l, (wil::rect_height(client_rect) - size) / 2);

    const auto padding = uih::scale_dpi_value(text_button_padding) * 2;
    const auto collapse_left = client_rect.right - margin - m_collapse_text_width - padding;

    if (button == Button::collapse)
        return {collapse_left, top, client_rect.right - margin, top + size};

    if (button == Button::go_to_playing)
        return {collapse_left - m_go_to_playing_text_width - padding, top, collapse_left, top + size};

    return {margin, top, margin + size, top + size};
}

// 「正在播放」要不要畫：Album list 有那個命令，而且它和 ☰ 之間還留得下一個邊距（面板太窄就不畫，不跟 ☰ 疊在一起）
bool MenuButton::is_go_to_playing_shown() const
{
    if (!m_has_go_to_playing_command)
        return false;

    return get_button_rect(Button::go_to_playing).left
        >= get_button_rect(Button::menu).right + uih::scale_dpi_value(button_margin);
}

Button MenuButton::hit_test(POINT pt) const
{
    for (const auto button : {Button::menu, Button::go_to_playing, Button::collapse}) {
        // 「正在播放」沒顯示或沒在播時當成不存在：滑過沒反應、按了沒作用
        if (button == Button::go_to_playing && !(m_is_playing && is_go_to_playing_shown()))
            continue;

        const auto rect = get_button_rect(button);
        if (PtInRect(&rect, pt))
            return button;
    }

    return Button::none;
}

void MenuButton::set_playing(bool is_playing)
{
    if (m_is_playing == is_playing)
        return;

    m_is_playing = is_playing;

    if (!is_playing && m_hot_button == Button::go_to_playing)
        m_hot_button = Button::none;

    // 「正在播放」不能按了：它的提示也收掉
    if (!is_playing && m_tip_button == Button::go_to_playing)
        hide_tip();

    InvalidateRect(get_wnd(), nullptr, FALSE);
}

void MenuButton::paint(HDC dc) const
{
    colours::helper colour_helper(playlist_view::ColoursClient::id);
    const auto background_colour = colour_helper.get_colour(colours::colour_background);
    const auto text_colour = colour_helper.get_colour(colours::colour_text);

    // 跟分頁、播放列圖示同樣的作法：文字色往背景色混出淡底與略暗的圖示
    const auto blend = [&](double amount) {
        const auto mix = [amount](int from_value, int to_value) {
            return gsl::narrow_cast<BYTE>(std::lround(from_value + (to_value - from_value) * amount));
        };
        return RGB(mix(GetRValue(background_colour), GetRValue(text_colour)),
            mix(GetGValue(background_colour), GetGValue(text_colour)),
            mix(GetBValue(background_colour), GetBValue(text_colour)));
    };

    RECT client_rect{};
    GetClientRect(get_wnd(), &client_rect);

    const wil::unique_hbrush background_brush(CreateSolidBrush(background_colour));
    FillRect(dc, &client_rect, background_brush.get());

    SetBkMode(dc, TRANSPARENT);

    for (const auto button : {Button::menu, Button::go_to_playing, Button::collapse}) {
        if (button == Button::go_to_playing && !is_go_to_playing_shown())
            continue;

        auto button_rect = get_button_rect(button);
        const auto is_enabled = button != Button::go_to_playing || m_is_playing;
        const auto is_pressed = (button == Button::menu && m_is_menu_open) || m_pressed_button == button;
        const auto is_hot = is_enabled && m_hot_button == button;

        const auto fill_colour
            = is_pressed ? blend(pressed_fill_blend) : (is_hot ? blend(hot_fill_blend) : background_colour);
        const auto is_bar_drawn = button == Button::collapse && m_bar_opacity > 0.f && m_bar_progress > 0.f;

        // 滑過、按下的底色是圓角方塊（2026-12-10 使用者從預覽 mockups\topbar-corner-preview.html 選 B），
        // 用 GDI+ 反鋸齒畫；Graphics 在畫字之前就結束，免得跟後面的 GDI DrawText 搶 DC
        if (is_pressed || is_hot || is_bar_drawn) {
            Gdiplus::Graphics g(dc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            const Gdiplus::RectF shape(static_cast<float>(button_rect.left), static_cast<float>(button_rect.top),
                static_cast<float>(wil::rect_width(button_rect)), static_cast<float>(wil::rect_height(button_rect)));
            Gdiplus::GraphicsPath path;
            nocturne_surface::add_rounded(path, shape, static_cast<float>(uih::scale_dpi_value(button_corner_radius)));

            if (is_pressed || is_hot) {
                const Gdiplus::SolidBrush fill_brush(
                    Gdiplus::Color(GetRValue(fill_colour), GetGValue(fill_colour), GetBValue(fill_colour)));
                g.FillPath(&fill_brush, &path);
            }

            // 收合按住的底線（2026-12-10 使用者從預覽選 A）：按鈕底部從左往右長；淡掉時往底色混；
            // 裁在圓角裡，兩端順著圓角切掉一點
            if (is_bar_drawn) {
                const auto mix = [this](int under, int over) {
                    return gsl::narrow_cast<BYTE>(std::lround(under + (over - under) * m_bar_opacity));
                };
                const Gdiplus::SolidBrush bar_brush(Gdiplus::Color(mix(GetRValue(fill_colour), hold_bar_grey),
                    mix(GetGValue(fill_colour), hold_bar_grey), mix(GetBValue(fill_colour), hold_bar_grey)));
                const auto bar_height = static_cast<float>(uih::scale_dpi_value(hold_bar_height_dip));
                g.SetClip(&path);
                g.FillRectangle(&bar_brush, shape.X, shape.GetBottom() - bar_height,
                    std::round(shape.Width * m_bar_progress), bar_height);
                g.ResetClip();
            }
        }

        if (button == Button::menu) {
            SetTextColor(dc, is_pressed || is_hot ? text_colour : blend(0.86));
            {
                const auto _select_font = wil::SelectObject(dc, m_glyph_font.get());
                DrawText(
                    dc, hamburger_glyph, -1, &button_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            }

            // 有新版的紅點：畫在 ☰ 之後，外圍先畫一圈面板底色（照預覽，滑過、按下時也是面板底色）
            if (update_check::get_unseen_version()) {
                Gdiplus::Graphics g(dc);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
                const auto centre_x = static_cast<float>(button_rect.right) - scale_dip(update_dot_inset_x);
                const auto centre_y = static_cast<float>(button_rect.top) + scale_dip(update_dot_inset_y);
                const auto radius = scale_dip(update_dot_diameter) / 2.f;
                const auto ring_radius = radius + scale_dip(update_dot_ring);
                const Gdiplus::SolidBrush ring_brush(Gdiplus::Color(
                    GetRValue(background_colour), GetGValue(background_colour), GetBValue(background_colour)));
                g.FillEllipse(&ring_brush, centre_x - ring_radius, centre_y - ring_radius, ring_radius * 2.f,
                    ring_radius * 2.f);
                const Gdiplus::SolidBrush dot_brush(Gdiplus::Color(
                    GetRValue(update_dot_colour), GetGValue(update_dot_colour), GetBValue(update_dot_colour)));
                g.FillEllipse(&dot_brush, centre_x - radius, centre_y - radius, radius * 2.f, radius * 2.f);
            }
            continue;
        }

        // 文字按鈕平常是灰字（跟未選的分頁同一個混色比例），滑過或按下變白；「正在播放」沒在播時更淡
        if (!is_enabled)
            SetTextColor(dc, blend(text_button_disabled_blend));
        else
            SetTextColor(dc, is_pressed || is_hot ? text_colour : blend(text_button_blend));

        const auto _select_font = wil::SelectObject(dc, m_text_font.get());
        DrawText(dc, button == Button::collapse ? collapse_text : go_to_playing_text, -1, &button_rect,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    // 底部一條常駐的 1 px 細線（顏色規則同側欄右緣：底色亮 12；2026-11-14 使用者從「樹可以捲動才畫」改成常駐）
    if (should_draw_divider()) {
        const auto lighten = [](BYTE value) { return static_cast<BYTE>(std::min(value + 12, 255)); };
        const wil::unique_hbrush line_brush(CreateSolidBrush(RGB(lighten(GetRValue(background_colour)),
            lighten(GetGValue(background_colour)), lighten(GetBValue(background_colour)))));
        const RECT line{client_rect.left, client_rect.bottom - 1, client_rect.right, client_rect.bottom};
        FillRect(dc, &line, line_brush.get());
    }
}

// 要不要畫底部細線：深色模式、版面裡有 Album list、它緊接在這個頂排下面（不再看樹能不能捲動，常駐）
bool MenuButton::should_draw_divider() const
{
    if (!colours::is_dark_mode_active())
        return false;

    const auto album_list = g_layout_window.find_window_by_guid(album_list_panel_guid);
    if (!album_list.is_valid())
        return false;
    const auto album_list_wnd = album_list->get_wnd();
    if (!album_list_wnd || !IsWindowVisible(album_list_wnd))
        return false;

    RECT self_rect{};
    RECT album_list_rect{};
    GetWindowRect(get_wnd(), &self_rect);
    GetWindowRect(album_list_wnd, &album_list_rect);
    const auto gap = album_list_rect.top - self_rect.bottom;
    return gap >= 0 && gap <= uih::scale_dpi_value(divider_adjacent_dip) && album_list_rect.right > self_rect.left
        && album_list_rect.left < self_rect.right;
}

void MenuButton::show_menu()
{
    // 選單裡的命令可能會改版面、把這個按鈕關掉，所以先留住自己
    ptr self{this};
    const auto wnd = get_wnd();

    if (!m_menu)
        m_menu = std::make_shared<FallbackMenu>();

    auto button_rect = get_button_rect(Button::menu);
    MapWindowPoints(wnd, HWND_DESKTOP, reinterpret_cast<LPPOINT>(&button_rect), 2);

    m_is_menu_open = true;
    RedrawWindow(wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);

    // 有新版、還沒點過：最上面多一項「前往下載」，點了開 Release 頁（紅點跟著消失）
    std::optional<FallbackMenuTopItem> top_item;
    wil::unique_hbitmap top_item_bitmap;
    if (const auto version = update_check::get_unseen_version()) {
        top_item_bitmap = create_menu_dot_bitmap();
        top_item = FallbackMenuTopItem{fmt::format(nocturne_text::update_menu_item, version->version),
            top_item_bitmap.get(), [wnd] { update_check::open_release_page(wnd); }};
    }

    m_menu->show_at(wnd, {button_rect.left, button_rect.bottom}, top_item ? &*top_item : nullptr);

    if (!IsWindow(wnd))
        return;

    m_is_menu_open = false;

    // 選單是被「點這顆按鈕」關掉的：滑鼠左鍵還按著、而且在按鈕上
    POINT cursor_pos{};
    GetCursorPos(&cursor_pos);
    const auto primary_button = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    m_ignore_next_click = (GetAsyncKeyState(primary_button) & 0x8000) && PtInRect(&button_rect, cursor_pos);

    InvalidateRect(wnd, nullptr, FALSE);
}

HWND MenuButton::find_album_list_tree() const
{
    const auto album_list = g_layout_window.find_window_by_guid(album_list_panel_guid);
    if (!album_list.is_valid())
        return nullptr;
    return FindWindowEx(album_list->get_wnd(), nullptr, WC_TREEVIEW, nullptr);
}

// 收合按一下：收最裡面一層。找不到樹狀圖時不動（全部收合的備案是重建整棵樹，不適合拿來收一層）
void MenuButton::collapse_album_list_one_level() const
{
    if (const auto tree_wnd = find_album_list_tree())
        collapse_tree_one_level(tree_wnd);
}

// 收合按住：全部收合
void MenuButton::collapse_album_list()
{
    const auto album_list = g_layout_window.find_window_by_guid(album_list_panel_guid);

    if (!album_list.is_valid())
        return;

    // 直接收合樹狀圖的節點（2026-10-28 實測 4～9ms）。原本「再選一次目前的檢視」會整棵樹重建，曲庫大時要約 670ms
    // 2026-12-10 起收之前先截圖蓋上去，收完畫好新的樹再讓截圖淡掉（E2）
    if (const auto tree_wnd = FindWindowEx(album_list->get_wnd(), nullptr, WC_TREEVIEW, nullptr)) {
        const auto is_covered = m_tree_fade.cover(tree_wnd);
        collapse_tree_view(tree_wnd);
        if (is_covered) {
            UpdateWindow(tree_wnd);
            m_tree_fade.start();
        }
        return;
    }

    // 找不到樹狀圖時的備案，跟手動收合的做法一樣：在 Album list 自己的右鍵選單裡，再選一次目前的檢視（View 裡打勾的那一項），
    // 整棵樹會重建成初始狀態。不比對選單文字（Album list 介面語言改了也能用）：找第一個「有打勾子項目」的子選單，執行打勾的那一項
    const pfc::refcounted_object_ptr_t menu_hook = new uie::menu_hook_impl;
    album_list->get_menu_items(*menu_hook.get_ptr());

    for (size_t index = 0; index < menu_hook->get_children_count(); ++index) {
        uie::menu_node_ptr node;
        menu_hook->get_child(index, node);

        if (!node.is_valid() || node->get_type() != uie::menu_node_t::type_popup)
            continue;

        for (size_t child_index = 0; child_index < node->get_children_count(); ++child_index) {
            uie::menu_node_ptr child;
            node->get_child(child_index, child);

            pfc::string8 text;
            unsigned state{};
            if (child.is_valid() && child->get_type() == uie::menu_node_t::type_command
                && child->get_display_data(text, state) && (state & uie::menu_node_t::state_checked)) {
                child->execute();
                return;
            }
        }
    }
}

void MenuButton::start_hold()
{
    m_is_holding = true;
    m_hold_start = std::chrono::steady_clock::now();
    m_bar_progress = 0.f;
    m_bar_opacity = 0.f;
    m_is_bar_fading = false;
    m_hold_clock.ensure(get_wnd());
}

// 按住期間（時脈每格一次）：滿 hold_bar_delay_ms 開始畫底線，滿 hold_full_ms 全部收合；之後只剩底線淡掉
void MenuButton::on_hold_timer()
{
    // 時脈停掉之前已經送出的那一則：不處理
    if (!m_hold_clock.active())
        return;
    m_hold_clock.frame_done();

    const auto now = std::chrono::steady_clock::now();
    const auto wnd = get_wnd();
    const auto collapse_rect = get_button_rect(Button::collapse);

    if (m_is_holding) {
        const auto elapsed = std::chrono::duration<float, std::milli>(now - m_hold_start).count();
        if (elapsed >= hold_bar_delay_ms) {
            m_bar_opacity = 1.f;
            m_bar_progress = std::clamp((elapsed - hold_bar_delay_ms) / (hold_full_ms - hold_bar_delay_ms), 0.f, 1.f);
        }
        if (elapsed >= hold_full_ms) {
            // 全部收合的那一刻底線跟著淡掉，不留到放開
            m_is_holding = false;
            m_bar_progress = 1.f;
            start_bar_fade();
            RedrawWindow(wnd, &collapse_rect, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            collapse_album_list();
            return;
        }
    } else if (m_is_bar_fading) {
        const auto elapsed = std::chrono::duration<float, std::milli>(now - m_bar_fade_start).count();
        m_bar_opacity = std::clamp(1.f - elapsed / hold_bar_fade_ms, 0.f, 1.f);
        if (m_bar_opacity <= 0.f)
            m_is_bar_fading = false;
    }

    if (!m_is_holding && !m_is_bar_fading)
        m_hold_clock.stop();

    InvalidateRect(wnd, &collapse_rect, FALSE);
}

// 放開、滑出按鈕、失去 capture：不再全部收合；底線畫出來了就淡掉
void MenuButton::end_hold()
{
    if (!m_is_holding)
        return;

    m_is_holding = false;
    start_bar_fade();
    if (!m_is_bar_fading)
        m_hold_clock.stop();

    const auto collapse_rect = get_button_rect(Button::collapse);
    InvalidateRect(get_wnd(), &collapse_rect, FALSE);
}

// 底線還沒出現（快速連點）就什麼都不做；Windows「動畫效果」關掉時直接消失
void MenuButton::start_bar_fade()
{
    if (m_bar_opacity <= 0.f) {
        m_is_bar_fading = false;
        return;
    }

    nocturne_segment::refresh_settings();
    if (!nocturne_segment::animations_enabled()) {
        m_bar_opacity = 0.f;
        m_is_bar_fading = false;
        return;
    }

    m_is_bar_fading = true;
    m_bar_fade_start = std::chrono::steady_clock::now();
    m_hold_clock.ensure(get_wnd());
}

// 滑到另一顆（或離開）就重新等；同一顆不重來
void MenuButton::arm_tip(Button button)
{
    if (button == m_tip_button)
        return;

    hide_tip();
    m_tip_button = button;
    if (button != Button::none)
        SetTimer(get_wnd(), tip_timer_id, tip_delay_ms, nullptr);
}

// 跟播放頁按鈕同一個提示（2026-12-10）：畫在按鈕正下方、水平置中；按著或選單開著時不出
void MenuButton::show_tip()
{
    KillTimer(get_wnd(), tip_timer_id);

    if (m_tip_button == Button::none || m_tip_button != m_hot_button || m_pressed_button != Button::none
        || m_is_menu_open)
        return;

    std::wstring text = m_tip_button == Button::menu ? nocturne_text::menu_tooltip
        : m_tip_button == Button::go_to_playing      ? nocturne_text::go_to_playing_tooltip
                                                      : nocturne_text::collapse_tooltip;

    // ☰ 亮紅點時提示改成「Nocturne vX.Y 已推出」
    if (m_tip_button == Button::menu)
        if (const auto version = update_check::get_unseen_version())
            text = fmt::format(nocturne_text::update_tooltip, version->version);

    auto anchor = get_button_rect(m_tip_button);
    MapWindowPoints(get_wnd(), HWND_DESKTOP, reinterpret_cast<LPPOINT>(&anchor), 2);
    nocturne_tooltip::show_below(anchor, text, GetDpiForWindow(get_wnd()));
    m_is_tip_shown = true;
}

// 只收自己叫出來的（hide_below 收的是「元件下方的提示」，網頁面板也用同一個，不能收到它的）
void MenuButton::hide_tip()
{
    KillTimer(get_wnd(), tip_timer_id);
    m_tip_button = Button::none;
    if (std::exchange(m_is_tip_shown, false))
        nocturne_tooltip::hide_below();
}

LRESULT MenuButton::on_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    // 收合底線的時脈：每次畫面合成一則
    if (msg == nocturne_segment::FrameClock::message()) {
        // 全部收合可能走備案（重建整棵樹），先留住自己
        ptr self{this};
        on_hold_timer();
        return 0;
    }

    switch (msg) {
    case WM_CREATE: {
        m_buffered_paint_initialiser.emplace();
        live_windows().push_back(wnd);

        LOGFONT lf{};
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfQuality = CLEARTYPE_QUALITY;
        wcscpy_s(lf.lfFaceName, L"Segoe MDL2 Assets");
        lf.lfHeight = -uih::scale_dpi_value(glyph_font_size);
        m_glyph_font.reset(CreateFontIndirect(&lf));

        m_text_font.reset(fb2k::std_api_get<fonts::manager>()->get_font(playlist_tabs_font_guid));
        {
            const auto dc = wil::GetDC(wnd);
            const auto _select_font = wil::SelectObject(dc.get(), m_text_font.get());
            SIZE text_size{};
            GetTextExtentPoint32(
                dc.get(), collapse_width_text, gsl::narrow<int>(wcslen(collapse_width_text)), &text_size);
            m_collapse_text_width = text_size.cx;
            GetTextExtentPoint32(
                dc.get(), go_to_playing_text, gsl::narrow<int>(wcslen(go_to_playing_text)), &text_size);
            m_go_to_playing_text_width = text_size.cx;
        }

        {
            service_ptr_t<mainmenu_commands> command;
            uint32_t command_index{};
            m_has_go_to_playing_command
                = menu_item_resolver::g_resolve_main_command(go_to_playing_folder_command_guid, command, command_index);
        }
        m_is_playing = play_control::get()->is_playing();
        m_play_state_callback
            = std::make_unique<PlayStateCallback>([this](bool is_playing) { set_playing(is_playing); });

        m_dark_mode_notifier = std::make_unique<colours::dark_mode_notifier>(
            [this, self = ptr{this}] { RedrawWindow(get_wnd(), nullptr, nullptr, RDW_INVALIDATE); });
        break;
    }
    case WM_DESTROY: {
        auto& windows = live_windows();
        windows.erase(std::remove(windows.begin(), windows.end(), wnd), windows.end());
    }
        m_play_state_callback.reset();
        m_dark_mode_notifier.reset();
        hide_tip();
        m_hold_clock.stop();
        m_is_holding = false;
        m_is_bar_fading = false;
        m_tree_fade.destroy();
        m_glyph_font.reset();
        m_text_font.reset();
        m_buffered_paint_initialiser.reset();
        break;
    case WM_GETMINMAXINFO: {
        const auto mmi = reinterpret_cast<LPMINMAXINFO>(lp);
        mmi->ptMinTrackSize.x = uih::scale_dpi_value(button_margin * 4 + button_size + text_button_padding * 2)
            + m_collapse_text_width;
        mmi->ptMinTrackSize.y = uih::scale_dpi_value(panel_height);
        mmi->ptMaxTrackSize.y = uih::scale_dpi_value(panel_height);
        return 0;
    }
    case WM_WINDOWPOSCHANGED: {
        const auto lpwp = reinterpret_cast<LPWINDOWPOS>(lp);
        if (!(lpwp->flags & SWP_NOSIZE))
            InvalidateRect(wnd, nullptr, FALSE);
        break;
    }
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        const auto paint_dc = wil::BeginPaint(wnd, &ps);
        const auto buffered_dc = uih::BufferedPaint(paint_dc.get(), ps.rcPaint);
        paint(buffered_dc.get());
        return 0;
    }
    case WM_MOUSEMOVE: {
        const auto hot_button = hit_test({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});

        if (hot_button != m_hot_button) {
            m_hot_button = hot_button;
            InvalidateRect(wnd, nullptr, FALSE);
        }

        // 按住收合時滑出按鈕：取消，不會全部收合（滑回來也不重新計時，要重來就放開再按）
        if (m_is_holding && hot_button != Button::collapse)
            end_hold();

        // 提示：沒按著的時候，停在哪顆就等那顆的提示；剛按過的那顆要滑出去再回來才會再出
        if (hot_button != m_tip_blocked_button)
            m_tip_blocked_button = Button::none;
        if (m_pressed_button == Button::none)
            arm_tip(hot_button == m_tip_blocked_button ? Button::none : hot_button);

        if (hot_button != Button::none) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
            TrackMouseEvent(&tme);
        }
        break;
    }
    case WM_MOUSELEAVE:
        hide_tip();
        m_tip_blocked_button = Button::none;
        if (m_hot_button != Button::none) {
            m_hot_button = Button::none;
            InvalidateRect(wnd, nullptr, FALSE);
        }
        break;
    case WM_LBUTTONDOWN: {
        // 按下任何一顆都先收提示（跟網頁面板按下就收一樣），按住收合時提示不會擋著
        hide_tip();

        if (std::exchange(m_ignore_next_click, false))
            return 0;

        const auto button = hit_test({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        m_tip_blocked_button = button;

        if (button == Button::menu) {
            show_menu();
        } else if (button == Button::collapse || button == Button::go_to_playing) {
            // 按下就執行（原本放開才執行，使用者覺得反應慢）；先把按下的底色畫出來再執行，Album list 重建時也看得到有按到
            // 命令可能會動到版面，先留住自己
            ptr self{this};
            m_pressed_button = button;
            SetCapture(wnd);
            RedrawWindow(wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);

            if (button == Button::collapse) {
                // 收合：按下先收一層，再開始計按住多久（滿 0.5 秒全部收合）；上一次全部收合的淡出還在跑就直接拿掉
                m_tree_fade.hide();
                collapse_album_list_one_level();
                start_hold();
            } else {
                mainmenu_commands::g_execute(go_to_playing_folder_command_guid);
            }
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        m_ignore_next_click = false;

        if (m_pressed_button == Button::none)
            break;

        end_hold();
        m_pressed_button = Button::none;
        ReleaseCapture();
        InvalidateRect(wnd, nullptr, FALSE);
        return 0;
    }
    case WM_CAPTURECHANGED:
        end_hold();
        if (m_pressed_button != Button::none) {
            m_pressed_button = Button::none;
            InvalidateRect(wnd, nullptr, FALSE);
        }
        break;
    case WM_TIMER:
        if (wp == tip_timer_id) {
            show_tip();
            return 0;
        }
        break;
    case WM_MENUSELECT:
        if (m_menu)
            m_menu->on_menu_select(LOWORD(wp), HIWORD(wp));
        return 0;
    }
    return DefWindowProc(wnd, msg, wp, lp);
}

uie::window_factory<MenuButton> _menu_button_factory;

} // namespace

void refresh_dividers()
{
    for (const auto wnd : live_windows())
        InvalidateRect(wnd, nullptr, FALSE);
}

} // namespace cui::panels::menu_button
