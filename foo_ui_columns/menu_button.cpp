#include "pch.h"

#include "fallback_menu.h"
#include "layout.h"
#include "menu_button.h"
#include "nocturne_text.h"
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
// 按鈕文字「全部收合」（中英兩套在 nocturne_text.h）
using nocturne_text::collapse_text;
// 按鈕文字「正在播放」
using nocturne_text::go_to_playing_text;
// 以下尺寸單位是 DIP：☰ 的可點範圍是正方形、圖示置中；「收合」同高、寬度＝字寬＋左右留白；
// 面板高度固定；☰ 和「收合」各離左右邊 button_margin；「正在播放」緊接在「收合」左邊，中間不留空
constexpr int panel_height = 48;
constexpr int button_size = 40;
constexpr int button_margin = 4;
constexpr int glyph_font_size = 20;
constexpr int text_button_padding = 12;

// 文字按鈕的字色：文字色往背景色混的比例。平常跟未選的分頁一樣；不能按時更淡（預覽定的 rgb(78,78,78)）
constexpr double text_button_blend = 0.62;
constexpr double text_button_disabled_blend = 0.21;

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

// 把 item 和它後面的兄弟節點裡，展開中的都收合（子節點先收，重新展開時底下也是收合的）
// Album list（reupen/album_list_panel）的節點展開狀態靠 TVN_ITEMEXPANDED 記錄、關閉時存起來，
// 但程式送的 TVM_EXPAND 在節點展開過一次後就不會再發這個通知，所以收合後照它自己的格式補送一個；
// 選取若在被收合的節點底下，會移到該節點，這種選取變更（TVC_UNKNOWN）Album list 不會送歌到播放清單
void collapse_tree_items(HWND tree_wnd, HTREEITEM item)
{
    for (; item; item = TreeView_GetNextSibling(tree_wnd, item)) {
        if (!(TreeView_GetItemState(tree_wnd, item, TVIS_EXPANDED) & TVIS_EXPANDED))
            continue;

        collapse_tree_items(tree_wnd, TreeView_GetChild(tree_wnd, item));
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
    void collapse_album_list() const;
    bool is_go_to_playing_shown() const;
    RECT get_tooltip_rect(Button button) const;
    void set_playing(bool is_playing);
    void create_tooltip();
    void update_tooltip_rects() const;
    void set_tooltip_theme() const;

    std::optional<uih::BufferedPaintInitialiser> m_buffered_paint_initialiser;
    std::unique_ptr<colours::dark_mode_notifier> m_dark_mode_notifier;
    std::unique_ptr<PlayStateCallback> m_play_state_callback;
    std::shared_ptr<FallbackMenu> m_menu;
    wil::unique_hfont m_glyph_font;
    wil::unique_hfont m_text_font;
    int m_collapse_text_width{};
    int m_go_to_playing_text_width{};
    // 「正在播放」：Album list 有那個命令才顯示；有在播（暫停也算）才能按
    bool m_has_go_to_playing_command{};
    bool m_is_playing{};
    HWND m_tooltip_wnd{};
    Button m_hot_button{Button::none};
    // 收合：按下就執行，按住期間顯示按下的底色
    Button m_pressed_button{Button::none};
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

    update_tooltip_rects();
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

        if (is_pressed || is_hot) {
            const wil::unique_hbrush hot_brush(CreateSolidBrush(blend(is_pressed ? 0.18 : 0.10)));
            FillRect(dc, &button_rect, hot_brush.get());
        }

        if (button == Button::menu) {
            SetTextColor(dc, is_pressed || is_hot ? text_colour : blend(0.86));
            const auto _select_font = wil::SelectObject(dc, m_glyph_font.get());
            DrawText(dc, hamburger_glyph, -1, &button_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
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

    m_menu->show_at(wnd, {button_rect.left, button_rect.bottom});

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

void MenuButton::collapse_album_list() const
{
    const auto album_list = g_layout_window.find_window_by_guid(album_list_panel_guid);

    if (!album_list.is_valid())
        return;

    // 直接收合樹狀圖的節點（2026-10-28 實測 4～9ms）。原本「再選一次目前的檢視」會整棵樹重建，曲庫大時要約 670ms
    if (const auto tree_wnd = FindWindowEx(album_list->get_wnd(), nullptr, WC_TREEVIEW, nullptr)) {
        collapse_tree_view(tree_wnd);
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

void MenuButton::create_tooltip()
{
    m_tooltip_wnd = CreateWindowEx(WS_EX_TOPMOST | WS_EX_TRANSPARENT, TOOLTIPS_CLASS, nullptr,
        WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, get_wnd(),
        nullptr, core_api::get_my_instance(), nullptr);

    if (!m_tooltip_wnd)
        return;

    set_tooltip_theme();

    // ☰ 和「正在播放」有提示（「收合」本身的字就夠清楚），範圍在 update_tooltip_rects 跟著按鈕位置更新
    const std::pair<Button, const wchar_t*> tools[]{
        {Button::menu, nocturne_text::menu_tooltip}, {Button::go_to_playing, nocturne_text::go_to_playing_tooltip}};

    for (const auto& [button, text] : tools) {
        TOOLINFO ti{};
        ti.cbSize = TTTOOLINFO_V1_SIZE;
        ti.uFlags = TTF_SUBCLASS;
        ti.hwnd = get_wnd();
        ti.uId = static_cast<UINT_PTR>(button);
        ti.rect = get_tooltip_rect(button);
        ti.lpszText = const_cast<wchar_t*>(text);
        SendMessage(m_tooltip_wnd, TTM_ADDTOOL, 0, reinterpret_cast<LPARAM>(&ti));
    }
}

// 提示的範圍＝按鈕的範圍；「正在播放」沒顯示或沒在播時給空範圍（滑過不出提示）
RECT MenuButton::get_tooltip_rect(Button button) const
{
    if (button == Button::go_to_playing && !(m_is_playing && is_go_to_playing_shown()))
        return {};

    return get_button_rect(button);
}

void MenuButton::update_tooltip_rects() const
{
    if (!m_tooltip_wnd)
        return;

    for (const auto button : {Button::menu, Button::go_to_playing}) {
        TOOLINFO ti{};
        ti.cbSize = TTTOOLINFO_V1_SIZE;
        ti.hwnd = get_wnd();
        ti.uId = static_cast<UINT_PTR>(button);
        ti.rect = get_tooltip_rect(button);
        SendMessage(m_tooltip_wnd, TTM_NEWTOOLRECT, 0, reinterpret_cast<LPARAM>(&ti));
    }
}

void MenuButton::set_tooltip_theme() const
{
    if (m_tooltip_wnd)
        SetWindowTheme(m_tooltip_wnd, colours::is_dark_mode_active() ? L"DarkMode_Explorer" : nullptr, nullptr);
}

LRESULT MenuButton::on_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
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
            GetTextExtentPoint32(dc.get(), collapse_text, gsl::narrow<int>(wcslen(collapse_text)), &text_size);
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

        create_tooltip();

        m_dark_mode_notifier = std::make_unique<colours::dark_mode_notifier>([this, self = ptr{this}] {
            set_tooltip_theme();
            RedrawWindow(get_wnd(), nullptr, nullptr, RDW_INVALIDATE);
        });
        break;
    }
    case WM_DESTROY: {
        auto& windows = live_windows();
        windows.erase(std::remove(windows.begin(), windows.end(), wnd), windows.end());
    }
        m_play_state_callback.reset();
        m_dark_mode_notifier.reset();
        if (m_tooltip_wnd) {
            DestroyWindow(m_tooltip_wnd);
            m_tooltip_wnd = nullptr;
        }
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
        if (!(lpwp->flags & SWP_NOSIZE)) {
            update_tooltip_rects();
            InvalidateRect(wnd, nullptr, FALSE);
        }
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

        if (hot_button != Button::none) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
            TrackMouseEvent(&tme);
        }
        break;
    }
    case WM_MOUSELEAVE:
        if (m_hot_button != Button::none) {
            m_hot_button = Button::none;
            InvalidateRect(wnd, nullptr, FALSE);
        }
        break;
    case WM_LBUTTONDOWN: {
        if (std::exchange(m_ignore_next_click, false))
            return 0;

        const auto button = hit_test({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});

        if (button == Button::menu) {
            show_menu();
        } else if (button == Button::collapse || button == Button::go_to_playing) {
            // 按下就執行（原本放開才執行，使用者覺得反應慢）；先把按下的底色畫出來再執行，Album list 重建時也看得到有按到
            // 命令可能會動到版面，先留住自己
            ptr self{this};
            m_pressed_button = button;
            SetCapture(wnd);
            RedrawWindow(wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);

            if (button == Button::collapse)
                collapse_album_list();
            else
                mainmenu_commands::g_execute(go_to_playing_folder_command_guid);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        m_ignore_next_click = false;

        if (m_pressed_button == Button::none)
            break;

        m_pressed_button = Button::none;
        ReleaseCapture();
        InvalidateRect(wnd, nullptr, FALSE);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (m_pressed_button != Button::none) {
            m_pressed_button = Button::none;
            InvalidateRect(wnd, nullptr, FALSE);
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
