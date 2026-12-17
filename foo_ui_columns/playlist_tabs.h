#pragma once

#include "fb2k_keyboard.h"
#include "pch.h"

namespace cui::panels::playlist_tabs {

void g_on_autohide_tabs_change();
void g_on_multiline_tabs_change();
void g_on_tabs_font_change();

void remove_playlist_helper(size_t index);
constexpr unsigned SWITCH_TIMER_ID = 670u;

// ---- Nocturne（2026-12-14）：大資料夾專用清單不出現在分頁列 ----
// 自編版 Album list 替 5,000 首以上的資料夾各建一份自己的播放清單（點了只切換，不用清空再加入），
// 清單上寫了一個屬性當標記。分頁列不替這些清單建分頁；它們作用中時亮的是主清單（「目前選取資料夾」，
// Album list 也替它寫了標記）那一頁，使用者看到的還是同一個分頁，只是背後換了一份。
// 所以「第 N 個分頁」不再等於「第 N 份清單」，兩邊一律經過下面兩個換算。
// 專用清單排在哪裡都可以（不靠「排最後」這種約定）；清單只有一二十份，每次換算走一遍
//
// 第 tab 個分頁是第幾份清單；超出範圍回傳 pfc_infinite
size_t tab_to_playlist(size_t tab);
// 第 playlist 份清單是第幾個分頁；專用清單回傳主清單那一頁，沒有主清單回傳 pfc_infinite
size_t playlist_to_tab(size_t playlist);
// 有分頁的清單有幾份
size_t get_tab_playlist_count();
// 要切到 playlist 時實際該切到哪一份：playlist 是主清單、而資料夾清單最後看的是某份專用清單（還在）時，回傳那份專用清單。
// 專用清單作用中時切去別的分頁再點回「目前選取資料夾」，回到的才是剛剛看的那一份
size_t resolve_tab_activation(size_t playlist);
// 把第 from 份清單移到第 to 份的位置，中間的往旁邊挪一格
void move_playlist(size_t from, size_t to);
// 分頁列建立時呼叫：設環境變數 NOCTURNE_TABS_HIDE_FOLDER_LISTS 告訴 Album list「這個分頁列會藏專用清單」
// （它看到才啟用專用清單，配舊版 Columns UI 時不會多出一排分頁；用環境變數是因為只在這次執行有效，不會留在設定裡），
// 並記下現在作用中的是不是資料夾清單（fb2k 開機時還原上次作用中的清單，不會送切換的回呼）
void init_folder_playlists();

class PlaylistTabs
    : public uie::container_uie_window_v3_t<uie::splitter_window_v2>
    , public playlist_callback {
public:
    enum : uint32_t {
        MSG_RESET_SIZE_LIMITS = WM_USER + 3
    };
    class WindowHost : public ui_extension::window_host {
    public:
        WindowHost() {}
        explicit WindowHost(PlaylistTabs* window_instance) : m_this(window_instance) {}

        unsigned is_resize_supported(HWND wnd) const override;

        bool request_resize(HWND wnd, unsigned flags, unsigned width, unsigned height) override;
        bool is_visible(HWND wnd) const override;
        bool is_visibility_modifiable(HWND wnd, bool desired_visibility) const override;
        bool set_window_visibility(HWND wnd, bool visibility) override;

        bool get_keyboard_shortcuts_enabled() const override;

        virtual bool get_show_shortcuts() const;

        void on_size_limit_change(HWND wnd, unsigned flags) override;

        const GUID& get_host_guid() const override;

        bool override_status_text_create(service_ptr_t<ui_status_text_override>& p_out) override;

        void relinquish_ownership(HWND wnd) override;

    private:
        service_ptr_t<PlaylistTabs> m_this;
    };

public:
    static pfc::ptr_list_t<PlaylistTabs> list_wnd;

    HWND wnd_tabs{nullptr};
    LRESULT WINAPI hook(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT WINAPI main_hook(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    LRESULT on_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) override;
    PlaylistTabs() = default;

    ~PlaylistTabs();

    class PlaylistTabsDropTarget : public IDropTarget {
    public:
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID FAR* ppvObject) override;
        ULONG STDMETHODCALLTYPE AddRef() override;
        ULONG STDMETHODCALLTYPE Release() override;
        HRESULT STDMETHODCALLTYPE DragEnter(
            IDataObject* pDataObj, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override;
        HRESULT STDMETHODCALLTYPE DragOver(DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override;
        HRESULT STDMETHODCALLTYPE DragLeave() override;
        HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override;
        explicit PlaylistTabsDropTarget(PlaylistTabs* p_wnd);

    private:
        bool m_last_rmb{};
        bool m_is_accepted_type{};
        long drop_ref_count{};
        POINTL last_over{};
        service_ptr_t<PlaylistTabs> p_list;
        wil::com_ptr<IDataObject> m_DataObject;
        wil::com_ptr<IDropTargetHelper> m_DropTargetHelper;
    };

    void on_items_removing(size_t p_playlist, const bit_array& p_mask, size_t p_old_count, size_t p_new_count) override
    {
    }
    void on_items_removed(size_t p_playlist, const bit_array& p_mask, size_t p_old_count, size_t p_new_count) override
    {
    }

    void on_playlist_activate(size_t p_old, size_t p_new) noexcept override;

    void on_playlists_reorder(const size_t* p_order, size_t p_count) noexcept override;
    void on_playlist_created(size_t p_index, const char* p_name, size_t p_name_len) noexcept override;
    void on_playlists_removed(const bit_array& p_mask, size_t p_old_count, size_t p_new_count) noexcept override;
    void on_playlist_renamed(size_t p_index, const char* p_new_name, size_t p_new_name_len) noexcept override;

    void on_items_added(size_t, size_t, const pfc::list_base_const_t<metadb_handle_ptr>&, const bit_array&) override {}
    void on_items_reordered(size_t, const size_t*, size_t) override {}
    void on_items_selection_change(size_t, const bit_array&, const bit_array&) override {}
    void on_item_focus_change(size_t, size_t, size_t) override {}
    void on_items_modified(size_t, const bit_array&) override {}
    void on_items_modified_fromplayback(size_t, const bit_array&, play_control::t_display_level) override {}
    void on_items_replaced(size_t, const bit_array&, const pfc::list_base_const_t<t_on_items_replaced_entry>&) override
    {
    }
    void on_item_ensure_visible(size_t, size_t) override {}
    void on_playlists_removing(const bit_array&, size_t, size_t) override {}
    void on_default_format_changed() override {}
    void on_playback_order_changed(size_t) override {}
    void on_playlist_locked(size_t, bool) override {}

    void kill_switch_timer();

    void switch_to_playlist_delayed2(size_t idx);

    static const GUID extension_guid;

    const GUID& get_extension_guid() const override;

    void get_name(pfc::string_base& out) const override;
    void get_category(pfc::string_base& out) const override;
    bool get_short_name(pfc::string_base& out) const override;

    void set_styles(bool visible = true);

    void reset_size_limits();

    void on_size();

    void adjust_rect(bool b_larger, RECT* rc);

    void on_size(unsigned cx, unsigned cy);

    unsigned get_type() const override;
    static void on_font_change();
    bool create_tabs();
    // Nocturne（2026-12-14）：照現在的清單把分頁列對一次（跳過專用清單）。算出該有哪些分頁、名稱各是什麼，
    // 跟分頁列現有的比：數量一樣只改名稱不同的那幾頁，數量不同才整列重建；最後亮對的那一頁
    void sync_tabs();
    // 清單有增減：先看自動隱藏要不要建立或拿掉整個分頁列，沒有才對分頁
    void on_playlists_changed();

    void create_child();
    void destroy_child();

    bool is_point_ours(HWND wnd_point, const POINT& pt_screen, pfc::list_base_t<window::ptr>& p_hierarchy) override;
    void get_supported_panels(
        const pfc::list_base_const_t<window::ptr>& p_windows, bit_array_var& p_mask_unsupported) override;

    void insert_panel(size_t index, const uie::splitter_item_t* p_item) override;
    void remove_panel(size_t index) override;
    void replace_panel(size_t index, const uie::splitter_item_t* p_item) override;
    size_t get_panel_count() const override;
    size_t get_maximum_panel_count() const override;
    uie::splitter_item_t* get_panel(size_t index) const override;

    void import_config(stream_reader* p_reader, size_t p_size, abort_callback& p_abort) override;
    void export_config(stream_writer* p_writer, abort_callback& p_abort) const override;

    void refresh_child_data(abort_callback& aborter = fb2k::noAbort) const;
    void set_config(stream_reader* config, size_t p_size, abort_callback& p_abort) override;
    void get_config(stream_writer* out, abort_callback& p_abort) const override;

    void on_child_position_change();

private:
    uie::container_window_v3_config get_window_config() override
    {
        return {L"{ABB72D0D-DBF0-4bba-8C68-3357EBE07A4D}", true, CS_DBLCLKS};
    }
    void set_up_down_window_theme() const;
    void set_tab_padding() const;

    static HFONT g_font;

    service_ptr_t<ui_status_text_override> m_status_override;

    WNDPROC tabproc{nullptr};

    // 分頁列上現在有哪些分頁（名稱），sync_tabs 拿來跟該有的比
    std::vector<std::string> m_tab_names;

    bool m_dragging{false};
    // 正在拖的是第幾個分頁（分頁索引，不是清單索引）
    size_t m_dragging_idx{0};
    RECT m_dragging_rect{};

    bool m_playlist_switched{false};
    bool m_switch_timer{false};
    // 延遲切換要切到第幾份清單（清單索引）
    size_t m_switch_playlist{0};
    bool initialised{false};
    bool m_ignore_next_wm_syschar_message{};

    int32_t m_mousewheel_delta{0};
    UINT ID_CUSTOM_BASE{NULL};

    service_ptr_t<contextmenu_manager> p_manager;

    GUID m_child_guid{};
    mutable pfc::array_t<uint8_t> m_child_data;
    service_ptr_t<WindowHost> m_host;
    ui_extension::window_ptr m_child;
    HWND m_child_wnd{nullptr};
    HWND m_host_wnd{nullptr};
    HWND m_up_down_control_wnd{};

    unsigned m_child_top{0};

    MINMAXINFO m_mmi{};
    std::unique_ptr<colours::dark_mode_notifier> m_dark_mode_notifier;
    mmh::EventToken::Ptr m_get_message_hook_token;
    std::optional<uih::BufferedPaintInitialiser> m_buffered_paint_initialiser;
    fb2k_utils::SimpleKeyboardShortcutProcessor m_keyboard_shortcut_processor;
};

extern ui_extension::window_host_factory<PlaylistTabs::WindowHost> g_tab_host;

} // namespace cui::panels::playlist_tabs
