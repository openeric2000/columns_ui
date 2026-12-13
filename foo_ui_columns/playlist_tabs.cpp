#include "pch.h"
#include "playlist_tabs.h"

#include "dark_mode_spin.h"
#include "dark_mode_tabs.h"
#include "ng_playlist/ng_playlist.h"
#include "playlist_manager_utils.h"
#include "win32.h"

namespace cui::panels::playlist_tabs {

namespace {

// 自編版新增：底線式分頁的底線顏色（主題紅 #e5262b，跟專輯標頭播放鍵、進度條同色；原本是 247,11,11，2026-11-07 調柔）
constexpr COLORREF underline_tab_accent_colour = RGB(229, 38, 43);
// 自編版新增：底線式分頁的左右、上下留白（DIP）
constexpr int underline_tab_padding_x = 14;
constexpr int underline_tab_padding_y = 5;

// ---- 大資料夾專用清單（2026-12-14，說明見 playlist_tabs.h）----
// 專用清單標記（值是 Album list 的節點路徑）、主清單標記。兩個 GUID 跟自編版 Album list 的 playlist_utils.cpp 共用
constexpr GUID folder_playlist_property{0x5b1c6f0e, 0x3a47, 0x4c92, {0x9d, 0x15, 0x6e, 0x2a, 0x80, 0xc4, 0x71, 0xf3}};
constexpr GUID main_playlist_property{0xc8e2a4d7, 0x60b9, 0x4f31, {0xb2, 0x7c, 0x19, 0x5d, 0xe3, 0x0a, 0x46, 0x8e}};

// 資料夾清單（主清單加上所有專用清單）最後看的是哪一份：專用清單記它標記裡的節點路徑，主清單是空字串。
// 記路徑不記索引：清單的索引會因為增刪、拖動而變
std::string g_last_folder_playlist_path;

bool is_folder_playlist(size_t playlist)
{
    return playlist != pfc_infinite
        && playlist_manager_v2::get()->playlist_have_property(playlist, folder_playlist_property);
}

bool get_folder_playlist_path(size_t playlist, std::string& out)
{
    pfc::array_t<uint8_t> data;
    if (playlist == pfc_infinite
        || !playlist_manager_v2::get()->playlist_get_property(playlist, folder_playlist_property, data))
        return false;
    out.assign(reinterpret_cast<const char*>(data.get_ptr()), data.get_size());
    return true;
}

size_t find_main_folder_playlist()
{
    const auto api = playlist_manager_v2::get();
    const auto count = api->get_playlist_count();
    for (size_t i = 0; i < count; i++) {
        if (api->playlist_have_property(i, main_playlist_property)
            && !api->playlist_have_property(i, folder_playlist_property))
            return i;
    }
    return pfc_infinite;
}

void note_active_playlist(size_t playlist)
{
    std::string path;
    if (get_folder_playlist_path(playlist, path))
        g_last_folder_playlist_path = std::move(path);
    else if (playlist != pfc_infinite && playlist == find_main_folder_playlist())
        g_last_folder_playlist_path.clear();
}

} // namespace

size_t tab_to_playlist(size_t tab)
{
    const auto count = playlist_manager::get()->get_playlist_count();
    size_t visible = 0;
    for (size_t i = 0; i < count; i++) {
        if (is_folder_playlist(i))
            continue;
        if (visible == tab)
            return i;
        visible++;
    }
    return pfc_infinite;
}

size_t playlist_to_tab(size_t playlist)
{
    if (is_folder_playlist(playlist))
        playlist = find_main_folder_playlist();

    if (playlist == pfc_infinite || playlist >= playlist_manager::get()->get_playlist_count())
        return pfc_infinite;

    size_t tab = 0;
    for (size_t i = 0; i < playlist; i++) {
        if (!is_folder_playlist(i))
            tab++;
    }
    return tab;
}

size_t get_tab_playlist_count()
{
    const auto count = playlist_manager::get()->get_playlist_count();
    size_t visible = 0;
    for (size_t i = 0; i < count; i++) {
        if (!is_folder_playlist(i))
            visible++;
    }
    return visible;
}

size_t resolve_tab_activation(size_t playlist)
{
    if (playlist == pfc_infinite || g_last_folder_playlist_path.empty() || playlist != find_main_folder_playlist())
        return playlist;

    const auto count = playlist_manager::get()->get_playlist_count();
    std::string path;
    for (size_t i = 0; i < count; i++) {
        if (get_folder_playlist_path(i, path) && path == g_last_folder_playlist_path)
            return i;
    }
    return playlist;
}

void move_playlist(size_t from, size_t to)
{
    const auto api = playlist_manager::get();
    const auto count = api->get_playlist_count();

    if (from >= count || to >= count || from == to)
        return;

    order_helper order(count);
    auto n = from;
    while (n < to) {
        order.swap(n, n + 1);
        n++;
    }
    while (n > to) {
        order.swap(n, n - 1);
        n--;
    }
    api->reorder(order.get_ptr(), count);
}

void init_folder_playlists()
{
    SetEnvironmentVariableW(L"NOCTURNE_TABS_HIDE_FOLDER_LISTS", L"1");
    note_active_playlist(playlist_manager::get()->get_active_playlist());
}

cfg_guid cfg_default_playlist(
    GUID{0x68527c89, 0xb0f7, 0xf653, {0x00, 0x53, 0x8c, 0xeb, 0x47, 0xe7, 0xa3, 0xb3}}, guid_playlist_view_v2);

// {942C36A4-4E28-4cea-9644-F223C9A838EC}
const GUID g_guid_playlist_switcher_tabs_font
    = {0x942c36a4, 0x4e28, 0x4cea, {0x96, 0x44, 0xf2, 0x23, 0xc9, 0xa8, 0x38, 0xec}};

void remove_playlist_helper(size_t index)
{
    const auto api = playlist_manager::get();
    if (index == api->get_active_playlist()) {
        if (get_tab_playlist_count() != api->get_playlist_count()) {
            // Nocturne（2026-12-14）：有沒分頁的專用清單時，移除後落在旁邊看得到的那一份
            // （後面那個分頁，沒有就前面那個）。交給核心選的話可能落到專用清單上
            const auto tab = playlist_to_tab(index);
            auto neighbour = tab == pfc_infinite ? pfc_infinite : tab_to_playlist(tab + 1);
            if (neighbour == pfc_infinite && tab != pfc_infinite && tab > 0)
                neighbour = tab_to_playlist(tab - 1);
            if (neighbour != pfc_infinite)
                api->set_active_playlist(resolve_tab_activation(neighbour));
        } else if (index && index + 1 == api->get_playlist_count())
            api->set_active_playlist(index - 1);
    }
    api->remove_playlist_switch(index);
}

ui_extension::window_factory<PlaylistTabs> blah;
ui_extension::window_host_factory<PlaylistTabs::WindowHost> g_tab_host;

HFONT PlaylistTabs::g_font = nullptr;

void PlaylistTabs::get_supported_panels(
    const pfc::list_base_const_t<window::ptr>& p_windows, bit_array_var& p_mask_unsupported)
{
    const uie::window_host::ptr host = m_host.is_valid() ? m_host : fb2k::service_new<WindowHost>(this);
    const size_t count = p_windows.get_count();

    for (size_t i = 0; i < count; i++)
        p_mask_unsupported.set(i, !p_windows[i]->is_available(host));
}

bool PlaylistTabs::is_point_ours(HWND wnd_point, const POINT& pt_screen, pfc::list_base_t<window::ptr>& p_hierarchy)
{
    if (wnd_point == get_wnd() || IsChild(get_wnd(), wnd_point)) {
        if (wnd_point == get_wnd() || wnd_point == wnd_tabs) {
            p_hierarchy.add_item(this);
            return true;
        }
        {
            uie::splitter_window_v2_ptr sptr;
            if (m_child.is_valid()) {
                if (m_child->service_query_t(sptr)) {
                    pfc::list_t<window::ptr> temp;
                    temp.add_item(this);
                    if (sptr->is_point_ours(wnd_point, pt_screen, temp)) {
                        p_hierarchy.add_items(temp);
                        return true;
                    }
                } else if (wnd_point == m_child_wnd || IsChild(m_child_wnd, wnd_point)) {
                    p_hierarchy.add_item(this);
                    p_hierarchy.add_item(m_child);
                    return true;
                }
            }
        }
    }
    return false;
}

void PlaylistTabs::on_font_change()
{
    if (g_font != nullptr) {
        const auto count = list_wnd.get_count();
        for (unsigned n = 0; n < count; n++) {
            HWND wnd = list_wnd[n]->wnd_tabs;
            if (wnd)
                SendMessage(wnd, WM_SETFONT, (WPARAM)0, MAKELPARAM(0, 0));
        }
        DeleteObject(g_font);
    }

    g_font = fb2k::std_api_get<fonts::manager>()->get_font(g_guid_playlist_switcher_tabs_font);

    const auto count = list_wnd.get_count();
    for (unsigned n = 0; n < count; n++) {
        HWND wnd = list_wnd[n]->wnd_tabs;
        if (wnd) {
            list_wnd[n]->set_tab_padding();
            SendMessage(wnd, WM_SETFONT, (WPARAM)g_font, MAKELPARAM(1, 0));
            list_wnd[n]->on_size();
            list_wnd[n]->on_child_position_change();
        }
    }
}

pfc::ptr_list_t<PlaylistTabs> PlaylistTabs::list_wnd;

void PlaylistTabs::kill_switch_timer()
{
    if (m_switch_timer) {
        m_switch_timer = false;
        KillTimer(get_wnd(), SWITCH_TIMER_ID);
    }
}

void PlaylistTabs::switch_to_playlist_delayed2(size_t idx)
{
    // if have a timer already and idxs re same dont bother
    if (!(m_switch_timer && idx == m_switch_playlist)) {
        if (m_switch_timer)
            kill_switch_timer();
        m_switch_playlist = idx;
        m_playlist_switched = false;
        m_switch_timer = (SetTimer(get_wnd(), SWITCH_TIMER_ID, cfg_autoswitch_delay, nullptr) != 0);
    }
}

PlaylistTabs::~PlaylistTabs() = default;

LRESULT WINAPI PlaylistTabs::main_hook(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) noexcept
{
    auto p_this = reinterpret_cast<PlaylistTabs*>(GetWindowLongPtr(wnd, GWLP_USERDATA));
    return p_this ? p_this->hook(wnd, msg, wp, lp) : DefWindowProc(wnd, msg, wp, lp);
}

void PlaylistTabs::create_child()
{
    destroy_child();
    if (m_host.is_valid()) {
        create_by_guid(m_child_guid, m_child);
        if (m_child.is_valid()) {
            try {
                abort_callback_dummy abortCallback;
                m_child->set_config_from_ptr(m_child_data.get_ptr(), m_child_data.get_size(), abortCallback);
            } catch (const exception_io&) {
            }
            m_child_wnd
                = m_child->create_or_transfer_window(m_host_wnd, ui_extension::window_host_ptr(m_host.get_ptr()));
            if (m_child_wnd) {
                SetWindowPos(m_child_wnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            }
        }
    }
    reset_size_limits();
    on_size();
    if (IsWindowVisible(get_wnd())) {
        get_host()->on_size_limit_change(get_wnd(), uie::size_limit_all);
        ShowWindow(m_child_wnd, SW_SHOWNORMAL);
    }
}

void PlaylistTabs::destroy_child()
{
    if (m_child.is_valid()) {
        m_child->destroy_window();
        m_child_wnd = nullptr;
        m_child.release();
        reset_size_limits();
        if (IsWindowVisible(get_wnd()))
            get_host()->on_size_limit_change(get_wnd(), uie::size_limit_all);
    }
}

bool PlaylistTabs::create_tabs()
{
    bool rv = false;
    bool force_close = false;

    const auto playlist_api = playlist_manager::get();

    // Nocturne（2026-12-14）：算有分頁的清單數（專用清單不算）
    if (cfg_pl_autohide) {
        force_close = (get_tab_playlist_count() <= 1);
    }

    if (wnd_tabs && force_close) {
        DestroyWindow(wnd_tabs);
        wnd_tabs = nullptr;
        m_tab_names.clear();
        rv = true;
    } else if (!wnd_tabs && !force_close) {
        const auto t = get_tab_playlist_count();

        int x = 0;
        int y = 0;
        int cx = 0; // bah
        int cy = 0;

        wnd_tabs = CreateWindowEx(0, WC_TABCONTROL, _T("Playlist switcher"),
            WS_CHILD | WS_TABSTOP | TCS_HOTTRACK | TCS_TABS | (t > 1 ? TCS_MULTILINE : 0) | (true ? WS_VISIBLE : 0)
                | WS_CLIPCHILDREN,
            x, y, cx, cy, m_host_wnd, HMENU(5002), core_api::get_my_instance(), nullptr);

        if (wnd_tabs) {
            SetWindowLongPtr(wnd_tabs, GWLP_USERDATA, (LPARAM)(this));
            set_tab_padding();

            if (g_font) {
                SendMessage(wnd_tabs, WM_SETFONT, (WPARAM)g_font, MAKELPARAM(0, 0));
            } else
                on_font_change();

            SetWindowPos(wnd_tabs, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);

            tabproc = (WNDPROC)SetWindowLongPtr(wnd_tabs, GWLP_WNDPROC, (LPARAM)main_hook);

            m_tab_names.clear();
            sync_tabs();
            set_styles();

            RECT rc;
            GetWindowRect(wnd_tabs, &rc);
            adjust_rect(FALSE, &rc);
            m_child_top = rc.top;

            rv = true;
        }
    }
    if (rv) {
        reset_size_limits();
        get_host()->on_size_limit_change(get_wnd(),
            uie::size_limit_maximum_height | uie::size_limit_maximum_width | uie::size_limit_minimum_height
                | uie::size_limit_minimum_width);
        on_size();
    }
    return rv;
}

const GUID& PlaylistTabs::get_extension_guid() const
{
    return extension_guid;
}

void PlaylistTabs::get_name(pfc::string_base& out) const
{
    out.set_string("Playlist tabs");
}
void PlaylistTabs::get_category(pfc::string_base& out) const
{
    out.set_string("Splitters");
}
bool PlaylistTabs::get_short_name(pfc::string_base& out) const
{
    out.set_string("Playlist tabs");
    return true;
}

// {ABB72D0D-DBF0-4bba-8C68-3357EBE07A4D}
const GUID PlaylistTabs::extension_guid
    = {0xabb72d0d, 0xdbf0, 0x4bba, {0x8c, 0x68, 0x33, 0x57, 0xeb, 0xe0, 0x7a, 0x4d}};

LRESULT WINAPI PlaylistTabs::hook(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return FALSE;
    case WM_PAINT:
        if (colours::is_dark_mode_active()) {
            // 自編版：改成底線式分頁，底色與文字色跟 Playlist view 的配色一致
            colours::helper colour_helper(playlist_view::ColoursClient::id);
            dark::handle_underline_tab_control_paint(wnd, colour_helper.get_colour(colours::colour_background),
                colour_helper.get_colour(colours::colour_text), underline_tab_accent_colour);
        } else
            uih::paint_subclassed_window_with_buffering(wnd, tabproc);
        return 0;
    case WM_PARENTNOTIFY:
        switch (LOWORD(wp)) {
        case WM_CREATE: {
            const auto child_window = reinterpret_cast<HWND>(lp);
            std::array<wchar_t, 128> class_name{};
            GetClassName(child_window, class_name.data(), gsl::narrow<int>(class_name.size()));

            if (!wcsncmp(UPDOWN_CLASSW, class_name.data(), class_name.size())) {
                m_up_down_control_wnd = child_window;
                uih::subclass_window_and_paint_with_buffering(child_window);
                set_up_down_window_theme();
            }
            break;
        }
        case WM_DESTROY:
            if (m_up_down_control_wnd == reinterpret_cast<HWND>(lp))
                m_up_down_control_wnd = nullptr;
            break;
        }
        break;
    case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS;
    case WM_KEYDOWN: {
        if (wp != VK_LEFT && wp != VK_RIGHT && g_process_keydown_keyboard_shortcuts(wp))
            return 0;

        if (wp == VK_TAB) {
            win32::handle_tab_key(wnd);
            return 0;
        }

        uih::show_focus_indicator_on_keydown(get_wnd(), wp);
        break;
    }
    case WM_SYSKEYDOWN: {
        ptr self = this;

        if ((m_ignore_next_wm_syschar_message = g_process_keydown_keyboard_shortcuts(wp)))
            return 0;
        break;
    }
    case WM_SYSCHAR:
        if (m_ignore_next_wm_syschar_message) {
            m_ignore_next_wm_syschar_message = false;
            return 0;
        }
        break;
    case WM_LBUTTONDOWN: {
        {
            TCHITTESTINFO hittest;
            hittest.pt.x = GET_X_LPARAM(lp);
            hittest.pt.y = GET_Y_LPARAM(lp);
            int idx = TabCtrl_HitTest(wnd_tabs, &hittest);
            if (idx >= 0) {
                const auto playlist_api = playlist_manager::get();
                if (cfg_drag_pl) {
                    SetCapture(wnd);
                    m_dragging = true;
                    m_dragging_idx = idx;
                    TabCtrl_GetItemRect(wnd, idx, &m_dragging_rect);
                }
            }
        }
        break;
    }
    case WM_MOUSEMOVE:
        if (m_dragging && (wp & MK_LBUTTON)) {
            TCHITTESTINFO hittest;
            hittest.pt.x = GET_X_LPARAM(lp);
            hittest.pt.y = GET_Y_LPARAM(lp);
            const auto hit_test_index = TabCtrl_HitTest(wnd_tabs, &hittest);
            if (hit_test_index >= 0 && !PtInRect(&m_dragging_rect, hittest.pt)) {
                // Nocturne（2026-12-14）：分頁索引換成清單索引再移（中間可能隔著沒分頁的專用清單）；
                // m_dragging_idx、m_dragging_rect 記的是分頁
                const auto target_tab = gsl::narrow<size_t>(hit_test_index);
                const auto from = tab_to_playlist(m_dragging_idx);
                const auto to = tab_to_playlist(target_tab);

                if (target_tab != m_dragging_idx && from != pfc_infinite && to != pfc_infinite) {
                    TabCtrl_GetItemRect(wnd, hit_test_index, &m_dragging_rect);
                    move_playlist(from, to);
                    m_dragging_idx = target_tab;
                }
            }
        } else
            m_dragging = false;

        break;
    case WM_LBUTTONUP:
        if (m_dragging) {
            m_dragging = false;
            ReleaseCapture();
        }
        break;
    case WM_LBUTTONDBLCLK:
    case WM_MBUTTONUP: {
        TCHITTESTINFO hittest{};
        hittest.pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        const auto tab_index = TabCtrl_HitTest(wnd_tabs, &hittest);
        const auto playlist_api = playlist_manager::get();
        if (tab_index >= 0) {
            // Nocturne（2026-12-14）：分頁索引換成清單索引
            const auto index = tab_to_playlist(gsl::narrow<size_t>(tab_index));
            if (index == pfc_infinite)
                break;
            if (config::cfg_playlist_tabs_middle_click && msg == WM_MBUTTONUP) {
                remove_playlist_helper(index);
            }
            if (cfg_plm_rename && msg == WM_LBUTTONDBLCLK) {
                playlist_manager_utils::rename_playlist(index, get_wnd());
            }
        } else {
            const auto new_idx = playlist_api->create_playlist(
                pfc::string8("Untitled"), pfc_infinite, playlist_api->get_playlist_count());
            playlist_api->set_active_playlist(new_idx);
        }
        break;
    }
    case WM_MOUSEWHEEL: {
        if ((GetWindowLongPtr(wnd, GWL_STYLE) & TCS_MULTILINE) != 0)
            return 0;

        if (!m_up_down_control_wnd || !IsWindowVisible(m_up_down_control_wnd))
            return 0;

        int min{};
        int max{};
        SendMessage(
            m_up_down_control_wnd, UDM_GETRANGE32, reinterpret_cast<WPARAM>(&min), reinterpret_cast<LPARAM>(&max));

        const auto index = gsl::narrow<int>(SendMessage(m_up_down_control_wnd, UDM_GETPOS32, NULL, NULL));

        if (max == 0)
            return 0;

        const int wheel_delta = GET_WHEEL_DELTA_WPARAM(wp);

        m_mousewheel_delta += wheel_delta;

        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(wnd, &pt);

        if (abs(m_mousewheel_delta) < WHEEL_DELTA)
            return 0;

        if (m_mousewheel_delta > 0 && index > min) {
            SendMessage(wnd, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, index - 1), NULL);
            SendMessage(wnd, WM_HSCROLL, MAKEWPARAM(SB_ENDSCROLL, 0), NULL);
            SendMessage(m_up_down_control_wnd, UDM_SETPOS32, NULL, index - 1);
            SendMessage(wnd, WM_MOUSEMOVE, GET_KEYSTATE_WPARAM(wp), POINTTOPOINTS(pt));
        } else if (m_mousewheel_delta < 0 && index + 1 <= max) {
            SendMessage(wnd, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, index + 1), NULL);
            SendMessage(wnd, WM_HSCROLL, MAKEWPARAM(SB_ENDSCROLL, 0), NULL);
            SendMessage(m_up_down_control_wnd, UDM_SETPOS32, NULL, index + 1);
            SendMessage(wnd, WM_MOUSEMOVE, GET_KEYSTATE_WPARAM(wp), POINTTOPOINTS(pt));
        }

        m_mousewheel_delta = 0;
        return 0;
    }
    }
    return CallWindowProc(tabproc, wnd, msg, wp, lp);
}

void PlaylistTabs::on_child_position_change()
{
    reset_size_limits();
    get_host()->on_size_limit_change(get_wnd(),
        uie::size_limit_maximum_height | uie::size_limit_maximum_width | uie::size_limit_minimum_height
            | uie::size_limit_minimum_width);
}

void PlaylistTabs::set_up_down_window_theme() const
{
    if (!m_up_down_control_wnd)
        return;

    const auto is_dark = colours::is_dark_mode_active();

    if (is_dark)
        dark::spin::add_window(m_up_down_control_wnd);
    else
        dark::spin::remove_window(m_up_down_control_wnd);

    SetWindowTheme(m_up_down_control_wnd, is_dark ? L"DarkMode_Explorer" : nullptr, nullptr);
}

// 自編版新增：深色（底線式分頁）時加大分頁留白；淺色維持 Windows 預設
// 留白要在下一次 WM_SETFONT 或新增分頁時才會重新排版；執行中切回淺色要重開才會恢復預設留白
void PlaylistTabs::set_tab_padding() const
{
    if (!wnd_tabs || !colours::is_dark_mode_active())
        return;

    TabCtrl_SetPadding(
        wnd_tabs, uih::scale_dpi_value(underline_tab_padding_x), uih::scale_dpi_value(underline_tab_padding_y));
}

void PlaylistTabs::refresh_child_data(abort_callback& aborter) const
{
    if (m_child.is_valid())
        m_child_data = m_child->get_config_as_array(aborter);
}

void PlaylistTabs::get_config(stream_writer* out, abort_callback& p_abort) const
{
    out->write_lendian_t(m_child_guid, p_abort);

    refresh_child_data();
    out->write_lendian_t(gsl::narrow<uint32_t>(m_child_data.get_size()), p_abort);
    out->write(m_child_data.get_ptr(), m_child_data.get_size(), p_abort);
}

void PlaylistTabs::set_config(stream_reader* config, size_t p_size, abort_callback& p_abort)
{
    if (p_size) {
        config->read_lendian_t(m_child_guid, p_abort);
        unsigned size = 0;
        config->read_lendian_t(size, p_abort);
        m_child_data.set_size(0);
        m_child_data.set_size(size);
        config->read(m_child_data.get_ptr(), size, p_abort);
    }
}

void PlaylistTabs::export_config(stream_writer* p_writer, abort_callback& p_abort) const
{
    abort_callback_dummy abortCallback;
    p_writer->write_lendian_t(m_child_guid, p_abort);
    uie::window_ptr ptr = m_child;
    if (!ptr.is_valid() && m_child_guid != pfc::guid_null) {
        if (create_by_guid(m_child_guid, ptr)) {
            try {
                ptr->set_config_from_ptr(m_child_data.get_ptr(), m_child_data.get_size(), abortCallback);
            } catch (const exception_io&) {
            }
        } else
            throw fcl::exception_missing_panel();
    }
    pfc::array_t<uint8_t> data;
    stream_writer_memblock_ref w(data);
    if (ptr.is_valid())
        ptr->export_config(&w, abortCallback);
    p_writer->write_lendian_t(gsl::narrow<uint32_t>(data.get_size()), p_abort);
    p_writer->write(data.get_ptr(), data.get_size(), p_abort);
}

void PlaylistTabs::import_config(stream_reader* p_reader, size_t p_size, abort_callback& p_abort)
{
    if (p_size) {
        p_reader->read_lendian_t(m_child_guid, p_abort);
        unsigned size = 0;
        p_reader->read_lendian_t(size, p_abort);
        m_child_data.set_size(0);

        pfc::array_t<uint8_t> data;
        data.set_size(size);
        p_reader->read(data.get_ptr(), size, p_abort);
        uie::window_ptr ptr;
        if (create_by_guid(m_child_guid, ptr)) {
            try {
                ptr->import_config_from_ptr(data.get_ptr(), data.get_size(), p_abort);
            } catch (const exception_io&) {
            }
            ptr->get_config_to_array(m_child_data, p_abort, true);
        }
    }
}

uie::splitter_item_t* PlaylistTabs::get_panel(size_t index) const
{
    auto ptr = new uie::splitter_item_simple_t;
    ptr->set_panel_guid(m_child_guid);

    ptr->set_panel_config_from_ptr(m_child_data.get_ptr(), m_child_data.get_size());

    if (index == 0 && m_child_guid != pfc::guid_null) {
        if (m_child_wnd && m_child.is_valid())
            ptr->set_window_ptr(m_child);
    }
    return ptr;
}

size_t PlaylistTabs::get_maximum_panel_count() const
{
    return 1;
}

size_t PlaylistTabs::get_panel_count() const
{
    return m_child_guid != pfc::guid_null ? 1 : 0;
}

void PlaylistTabs::replace_panel(size_t index, const uie::splitter_item_t* p_item)
{
    if (index == 0 && m_child_guid != pfc::guid_null) {
        if (initialised)
            destroy_child();

        m_child_data.set_size(0);
        stream_writer_memblock_ref w(m_child_data);
        p_item->get_panel_config(&w);
        m_child_guid = p_item->get_panel_guid();

        if (initialised)
            create_child();
    }
}

void PlaylistTabs::remove_panel(size_t index)
{
    if (index == 0 && m_child_guid != pfc::guid_null) {
        if (initialised)
            destroy_child();

        m_child_guid = pfc::guid_null;
        m_child_data.set_size(0);

        if (initialised)
            create_child();
    }
}

void PlaylistTabs::insert_panel(size_t index, const uie::splitter_item_t* p_item)
{
    if (index == 0 && m_child_guid == pfc::guid_null) {
        if (initialised)
            destroy_child();

        m_child_data.set_size(0);
        stream_writer_memblock_ref w(m_child_data);
        p_item->get_panel_config(&w);
        m_child_guid = p_item->get_panel_guid();

        if (initialised)
            create_child();
    }
}

unsigned PlaylistTabs::get_type() const
{
    return ui_extension::type_layout | uie::type_splitter;
}

void PlaylistTabs::on_size(unsigned cx, unsigned cy)
{
    if (wnd_tabs) {
        SetWindowPos(wnd_tabs, nullptr, 0, 0, cx, cy, SWP_NOZORDER);
        RECT rc = {0, 0, gsl::narrow<long>(cx), gsl::narrow<long>(cy)};
        adjust_rect(FALSE, &rc);
        if (m_child_wnd)
            SetWindowPos(m_child_wnd, nullptr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, SWP_NOZORDER);
        unsigned old_top = m_child_top; // prevent braindead (partial) recursion
        m_child_top = rc.top;
        if (rc.top != old_top) {
            // Avoid causing the host to trigger a sequence of resizes within another sequence of resizes.
            PostMessage(get_wnd(), MSG_RESET_SIZE_LIMITS, 0, 0);
        }
    } else if (m_child_wnd) {
        SetWindowPos(m_child_wnd, nullptr, 0, 0, cx, cy, SWP_NOZORDER);
    }
}

void PlaylistTabs::on_size()
{
    RECT rc;
    GetWindowRect(get_wnd(), &rc);
    on_size(rc.right - rc.left, rc.bottom - rc.top);
}

void PlaylistTabs::adjust_rect(bool b_larger, RECT* rc)
{
    if (b_larger) {
        RECT rc_child = *rc;
        TabCtrl_AdjustRect(wnd_tabs, FALSE, &rc_child);
        rc_child.top = rc->top + 2;
        TabCtrl_AdjustRect(wnd_tabs, TRUE, &rc_child);
        *rc = rc_child;
    } else {
        RECT rc_tabs = *rc;
        TabCtrl_AdjustRect(wnd_tabs, FALSE, &rc_tabs);
        rc->top = rc_tabs.top - 2;
    }
}

void PlaylistTabs::reset_size_limits()
{
    constexpr auto max_value = static_cast<long>(USHRT_MAX);
    memset(&m_mmi, 0, sizeof(m_mmi));
    if (m_child_wnd) {
        m_mmi.ptMinTrackSize.x = 0;
        m_mmi.ptMinTrackSize.y = 0;
        m_mmi.ptMaxTrackSize.x = max_value;
        m_mmi.ptMaxTrackSize.y = max_value;
        SendMessage(m_child_wnd, WM_GETMINMAXINFO, 0, (LPARAM)&m_mmi);
        if (m_mmi.ptMinTrackSize.x != 0 || m_mmi.ptMinTrackSize.y != 0 || m_mmi.ptMaxTrackSize.x < max_value
            || m_mmi.ptMaxTrackSize.y < max_value) {
            RECT rc_min = {0, 0, m_mmi.ptMinTrackSize.x, m_mmi.ptMinTrackSize.y};
            RECT rc_max
                = {0, 0, std::min(m_mmi.ptMaxTrackSize.x, max_value), std::min(m_mmi.ptMaxTrackSize.y, max_value)};
            if (wnd_tabs) {
                adjust_rect(TRUE, &rc_min);
                adjust_rect(TRUE, &rc_max);
            }
            m_mmi.ptMinTrackSize.x = rc_min.right - rc_min.left;
            m_mmi.ptMinTrackSize.y = rc_min.bottom - rc_min.top;
            m_mmi.ptMaxTrackSize.x = rc_max.right - rc_max.left;
            m_mmi.ptMaxTrackSize.y = rc_max.bottom - rc_max.top;
        } else {
            if (wnd_tabs) {
                RECT rc;
                GetWindowRect(wnd_tabs, &rc);
                MapWindowPoints(HWND_DESKTOP, get_wnd(), (LPPOINT)&rc, 2);
                RECT rc_child = rc;
                adjust_rect(FALSE, &rc_child);
                m_mmi.ptMinTrackSize.x = rc_child.left - rc.left + rc.right - rc_child.right;
                m_mmi.ptMinTrackSize.y = rc_child.top - rc.top + rc.bottom - rc_child.bottom;
            }
            m_mmi.ptMaxTrackSize.x = MAXLONG;
            m_mmi.ptMaxTrackSize.y = MAXLONG;
        }
    } else {
        if (wnd_tabs) {
            RECT rc_tabs;
            GetWindowRect(wnd_tabs, &rc_tabs);
            MapWindowPoints(HWND_DESKTOP, get_wnd(), (LPPOINT)&rc_tabs, 2);
            RECT rc_child = rc_tabs;
            adjust_rect(FALSE, &rc_child);
            m_mmi.ptMinTrackSize.x = rc_child.left - rc_tabs.left + rc_tabs.right - rc_child.right;
            m_mmi.ptMinTrackSize.y = rc_child.top - rc_tabs.top + rc_tabs.bottom - rc_child.bottom;
            m_mmi.ptMaxTrackSize.y = m_mmi.ptMinTrackSize.y;
            m_mmi.ptMaxTrackSize.x = MAXLONG;
        } else {
            m_mmi.ptMaxTrackSize.x = MAXLONG;
            m_mmi.ptMaxTrackSize.y = 0;
        }
    }
}

void PlaylistTabs::set_styles(bool visible)
{
    if (wnd_tabs) {
        long flags = WS_CHILD | TCS_HOTTRACK | TCS_TABS
            | ((cfg_tabs_multiline && (TabCtrl_GetItemCount(wnd_tabs) > 1)) ? TCS_MULTILINE | TCS_RIGHTJUSTIFY
                                                                            : TCS_SINGLELINE)
            | (visible ? WS_VISIBLE : 0) | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | WS_TABSTOP;

        if (GetWindowLongPtr(wnd_tabs, GWL_STYLE) != flags)
            SetWindowLongPtr(wnd_tabs, GWL_STYLE, flags);
    }
}

// Nocturne（2026-12-14）：下面五個清單回呼原本直接拿清單索引去增刪、改名、選取分頁；
// 有了沒分頁的專用清單之後兩種索引對不上，改成一律「照現在的清單把分頁列對一次」（sync_tabs）
void PlaylistTabs::sync_tabs()
{
    if (!wnd_tabs)
        return;

    const auto playlist_api = playlist_manager::get();
    const auto count = playlist_api->get_playlist_count();

    std::vector<std::string> names;
    pfc::string8 name;
    for (size_t i = 0; i < count; i++) {
        if (is_folder_playlist(i))
            continue;
        playlist_api->playlist_get_name(i, name);
        names.emplace_back(name.c_str());
    }

    if (names != m_tab_names) {
        if (names.size() == m_tab_names.size()) {
            // 改名、重排：分頁數沒變，只改名稱不同的那幾頁
            for (size_t i = 0; i < names.size(); i++) {
                if (names[i] != m_tab_names[i])
                    uTabCtrl_InsertItemText(wnd_tabs, gsl::narrow<int>(i), names[i].c_str(), false);
            }
        } else {
            // 新增、移除：整列重建（十個左右的分頁），前後關掉重畫
            SendMessage(wnd_tabs, WM_SETREDRAW, FALSE, 0);
            TabCtrl_DeleteAllItems(wnd_tabs);
            for (size_t i = 0; i < names.size(); i++)
                uTabCtrl_InsertItemText(wnd_tabs, gsl::narrow<int>(i), names[i].c_str());
            SendMessage(wnd_tabs, WM_SETREDRAW, TRUE, 0);
            RedrawWindow(wnd_tabs, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
        }

        m_tab_names = std::move(names);
        set_styles();
        if (cfg_tabs_multiline)
            on_size();
    }

    // 亮哪一頁：專用清單作用中時是主清單那一頁；沒有對應的分頁就都不亮
    const auto tab = playlist_to_tab(playlist_api->get_active_playlist());
    const auto wanted = tab == pfc_infinite ? -1 : gsl::narrow<int>(tab);
    if (TabCtrl_GetCurSel(wnd_tabs) != wanted)
        TabCtrl_SetCurSel(wnd_tabs, wanted);
}

void PlaylistTabs::on_playlists_changed()
{
    // create_tabs 只管自動隱藏：分頁列該出現或該拿掉時才做事（做了會回傳 true，新建的分頁列已經填好分頁）
    if (create_tabs())
        on_size();
    else
        sync_tabs();
}

void PlaylistTabs::on_playlist_renamed(size_t p_index, const char* p_new_name, size_t p_new_name_len) noexcept
{
    sync_tabs();
}

void PlaylistTabs::on_playlists_removed(const bit_array& p_mask, size_t p_old_count, size_t p_new_count) noexcept
{
    on_playlists_changed();
}

void PlaylistTabs::on_playlist_created(size_t p_index, const char* p_name, size_t p_name_len) noexcept
{
    // Album list 新建專用清單的當下還沒寫上標記，這裡會先替它建一頁；它接著馬上切過去，
    // on_playlist_activate 再對一次就把那一頁拿掉（同一輪訊息裡，中間不會畫出來）
    on_playlists_changed();
}

void PlaylistTabs::on_playlists_reorder(const size_t* p_order, size_t p_count) noexcept
{
    sync_tabs();
}

void PlaylistTabs::on_playlist_activate(size_t p_old, size_t p_new) noexcept
{
    note_active_playlist(p_new);
    sync_tabs();
}

void g_on_autohide_tabs_change()
{
    const auto count = PlaylistTabs::list_wnd.get_count();
    for (size_t n = 0; n < count; n++) {
        PlaylistTabs::list_wnd[n]->create_tabs();
    }
}

void g_on_multiline_tabs_change()
{
    const auto count = PlaylistTabs::list_wnd.get_count();
    for (size_t n = 0; n < count; n++) {
        PlaylistTabs* p_tabs = PlaylistTabs::list_wnd[n];
        p_tabs->set_styles();
        p_tabs->on_size();
    }
}

void g_on_tabs_font_change()
{
    PlaylistTabs::on_font_change();
}

class PlaylistTabsFontClient : public fonts::client {
public:
    const GUID& get_client_guid() const override { return g_guid_playlist_switcher_tabs_font; }
    void get_name(pfc::string_base& p_out) const override { p_out = "Playlist tabs"; }

    fonts::font_type_t get_default_font_type() const override { return fonts::font_type_labels; }

    void on_font_changed() const override { PlaylistTabs::on_font_change(); }
};

PlaylistTabsFontClient::factory<PlaylistTabsFontClient> g_font_client_switcher_tabs;

void PlaylistTabs::WindowHost::relinquish_ownership(HWND wnd)
{
    m_this->m_child_wnd = nullptr;
    m_this->m_host.release();
    m_this->m_child.release();
    m_this->m_child_guid = pfc::guid_null;
    m_this->m_child_data.set_size(0);
    m_this->reset_size_limits();
    m_this->get_host()->on_size_limit_change(m_this->get_wnd(), uie::size_limit_all);
}

bool PlaylistTabs::WindowHost::override_status_text_create(service_ptr_t<ui_status_text_override>& p_out)
{
    const auto api = ui_control::get();
    return m_this->get_host()->override_status_text_create(p_out);
}

const GUID& PlaylistTabs::WindowHost::get_host_guid() const
{
    // {20789B52-4998-43ae-9B20-CCFD3BFBEEBD}
    static const GUID guid = {0x20789b52, 0x4998, 0x43ae, {0x9b, 0x20, 0xcc, 0xfd, 0x3b, 0xfb, 0xee, 0xbd}};
    return guid;
}

void PlaylistTabs::WindowHost::on_size_limit_change(HWND wnd, unsigned flags)
{
    m_this->on_child_position_change();
}

bool PlaylistTabs::WindowHost::get_show_shortcuts() const
{
    return m_this->get_host()->get_keyboard_shortcuts_enabled();
}

bool PlaylistTabs::WindowHost::get_keyboard_shortcuts_enabled() const
{
    return m_this->get_host()->get_keyboard_shortcuts_enabled();
}

bool PlaylistTabs::WindowHost::set_window_visibility(HWND wnd, bool visibility)
{
    return false;
}

bool PlaylistTabs::WindowHost::is_visibility_modifiable(HWND wnd, bool desired_visibility) const
{
    return false;
}

bool PlaylistTabs::WindowHost::is_visible(HWND wnd) const
{
    return true;
}

bool PlaylistTabs::WindowHost::request_resize(HWND wnd, unsigned flags, unsigned width, unsigned height)
{
    if (flags == ui_extension::size_height && is_resize_supported(wnd)) {
        if (m_this->wnd_tabs) {
            RECT rc;
            GetWindowRect(m_this->m_child_wnd, &rc);
            MapWindowPoints(HWND_DESKTOP, m_this->get_wnd(), (LPPOINT)&rc, 2);
            rc.bottom = rc.top + height;
            m_this->adjust_rect(TRUE, &rc);
            // We would expect rc.top and rc.left to be 0.
            return m_this->get_host()->request_resize(m_this->get_wnd(), flags, rc.right, rc.bottom);
        }
        return m_this->get_host()->request_resize(m_this->get_wnd(), flags, width, height);
    }
    return false;
}

unsigned PlaylistTabs::WindowHost::is_resize_supported(HWND wnd) const
{
    // We won't support ui_extension::size_width since we can't reliably detect multiline tab shit
    return (m_this->get_host()->is_resize_supported(m_this->get_wnd()) & ui_extension::size_height);
}

} // namespace cui::panels::playlist_tabs
