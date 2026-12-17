#pragma once
#include "fb2k_keyboard.h"

namespace cui::panels::splitter {

constexpr auto max_panel_dimension = 0x7fff;

// 自編版新增（View/Layout/切換播放頁）：主內容與播放列兩個面板的自訂標題
// 播放列面板的子視窗（ESLyric）另外會掛 s_now_playing_bar_subclass_proc
// 中英兩種標題都認（中文版、個人版的版面是中文，英文版是英文），所以兩種語言的 DLL 都能用在任何一版的版面上
using PanelTitles = std::array<std::string_view, 2>;
inline constexpr PanelTitles now_playing_main_title{"主內容", "Main Content"};
inline constexpr PanelTitles now_playing_bar_title{"播放列", "Now Playing Bar"};
// 自編版新增：播放列高度固定為 ESLyric 佈局 main.xml 播放列（bar）的高度 138 DIP，改了那邊要跟著改
// 版面裡存的高度會跟著存檔時的 DPI 換算而有誤差（219 實測少約 5px），播放列頂端的進度條就會被切掉
inline constexpr int now_playing_bar_height = 138;
// 展開頁樣式 2（靠左＋VU 表）已在 2026-11-07 拿掉。舊版面裡可能還留著同一層自訂標題「展開頁右側」的面板（VU 表），
// 認得它只是為了一律藏起來，免得它變成一般面板擠進版面
inline constexpr PanelTitles now_playing_side_title{"展開頁右側", "Now Playing Side"};
// 自編版新增（展開頁動畫）：展開時視窗區域的上緣從播放列往上推、收合時往下蓋回的時間長度
// 2026-10-28 使用者在示意頁選 A 款；280ms 實測「不夠絲滑」，改 400ms 並換平緩的曲線（見 get_now_playing_animation_rect）
inline constexpr int now_playing_animation_duration_ms = 400;
// 下一格動畫的訊息：每格畫完、等螢幕顯示出來就送下一個，不靠計時器
// （計時器最快約 15.6ms 一次，主螢幕 240Hz 時看得出跟不上）
inline constexpr UINT msg_now_playing_animation_frame = WM_USER + 0x4e5;
// 展開頁滑動交給 DirectComposition 時（2026-11-23），滑完的通知：另一條執行緒時間到才投遞，wParam＝這段動畫的流水號
inline constexpr UINT msg_now_playing_slide_done = WM_USER + 0x4f0;

enum Orientation {
    horizontal,
    vertical,
};

class FlatSplitterPanel : public uie::container_uie_window_v3_t<uie::splitter_window_v3> {
public:
    virtual Orientation get_orientation() const = 0;
    static int g_get_caption_size();
    void get_category(pfc::string_base& p_out) const override;
    unsigned get_type() const override;

    void insert_panel(size_t index, const uie::splitter_item_t* p_item) override;

    void remove_panel(size_t index) override;
    void replace_panel(size_t index, const uie::splitter_item_t* p_item) override;
    void reorder_panels(const size_t* order, size_t count) override;

    size_t get_panel_count() const override;
    uie::splitter_item_t* get_panel(size_t index) const override;
    enum {
        stream_version_current = 0
    };

    void set_config(stream_reader* config, size_t p_size, abort_callback& p_abort) override;
    void import_config(stream_reader* p_reader, size_t p_size, abort_callback& p_abort) override;
    void export_config(stream_writer* p_writer, abort_callback& p_abort) const override;

    void get_config(stream_writer* out, abort_callback& p_abort) const override;

    bool is_index_valid(size_t index) const;

    bool get_config_item_supported(size_t index, const GUID& p_type) const override;

    bool get_config_item(
        size_t index, const GUID& p_type, stream_writer* p_out, abort_callback& p_abort) const override;

    bool set_config_item(size_t index, const GUID& p_type, stream_reader* p_source, abort_callback& p_abort) override;

    class FlatSplitterPanelHost : public ui_extension::window_host_ex {
    public:
        FlatSplitterPanelHost() {}
        explicit FlatSplitterPanelHost(FlatSplitterPanel* window_instance) : m_this(window_instance) {}

        const GUID& get_host_guid() const override;

        bool get_keyboard_shortcuts_enabled() const override;
        void get_children(pfc::list_base_t<window::ptr>& p_out) override;

        void on_size_limit_change(HWND wnd, unsigned flags) override;

        // unsigned get_orientation();
        Orientation get_orientation() const;

        unsigned is_resize_supported(HWND wnd) const override;

        bool request_resize(HWND wnd, unsigned flags, unsigned width, unsigned height) override;

        bool override_status_text_create(service_ptr_t<ui_status_text_override>& p_out) override;

        bool is_visible(HWND wnd) const override;

        bool is_visibility_modifiable(HWND wnd, bool desired_visibility) const override;
        bool set_window_visibility(HWND wnd, bool visibility) override;

        void relinquish_ownership(HWND wnd) override;

    private:
        service_ptr_t<FlatSplitterPanel> m_this;
    };

    bool is_point_ours(HWND wnd_point, const POINT& pt_screen, pfc::list_base_t<window::ptr>& p_hierarchy) override;
    void get_supported_panels(
        const pfc::list_base_const_t<window::ptr>& p_windows, bit_array_var& p_mask_unsupported) override;

    static void s_on_size_change();

    // 自編版新增（View/Layout/切換播放頁）：直向分割面板裡同一層有自訂標題「主內容」「播放列」兩個面板時，
    // 播放列的容器一直撐滿整個分割面板、疊在最上層，收合時用視窗區域只露出排版給它的位置，展開時拿掉區域整塊蓋住主內容。
    // 切換時沒有任何視窗移動或改變大小（改大小時 ESLyric 會先貼一格舊畫面、主內容要重新排版，都會閃）。
    // 展開狀態只存在記憶體，重開一律收合
    static bool s_toggle_now_playing();
    static bool s_is_now_playing_expanded();
    // 自編版新增（2026-11-17）：從別的視窗點播放列切回 fb2k 的那一下，只把視窗叫到前面，不收放展開頁。
    // 是這一下觸發的「切換播放頁」就傳回 true（同時清掉記號），呼叫端要略過切換
    static bool s_consume_activation_click();
    // 自編版新增（下一首提示）：展開頁已經完全展開（沒有動畫、沒有截圖視窗）時，傳回展開頁在螢幕上的位置與它所在的主視窗
    static bool s_get_now_playing_stage(RECT& screen_rect, HWND& owner);
    // 自編版新增（2026-12-11，提早換歌的封面蓋層）：播放列在螢幕上的位置與它所在的主視窗（展開、收合都有）；
    // 展開動畫、截圖視窗還在時傳回 false
    static bool s_get_now_playing_bar(RECT& screen_rect, HWND& owner);
    // 自編版新增（停止畫面）：展開頁已經完全展開時，截下展開頁目前的畫面（跟 screen_rect 一樣大）；不能截就傳回空的
    static wil::unique_hbitmap s_capture_now_playing_stage(RECT& screen_rect, HWND& owner);
    // 給標題格式欄位用（可能在別的執行緒讀），跟 m_now_playing_expanded 同步
    static std::atomic<bool> s_now_playing_expanded_for_fields;
    // 自編版新增（2026-11-11，展開頁 VU 表模式）：版面裡有沒有自訂標題「展開頁右側」的面板（VU 表）
    static bool s_has_now_playing_side();
    // 切換展開頁顯示內容後重排：VU 表面板顯示或藏起來、歌詞防誤拖蓋上或拿掉
    static void s_refresh_now_playing();

private:
    struct SizeLimit {
        int min_height{};
        int max_height{};
        int min_width{};
        int max_width{};
        SizeLimit() = default;
    };
    class Panel : public std::enable_shared_from_this<Panel> {
    public:
        class PanelContainer : fbh::LowLevelMouseHookManager::HookCallback {
        public:
            enum {
                MSG_AUTOHIDE_END = WM_USER + 2
            };

            explicit PanelContainer(Panel* p_panel);

            ~PanelContainer();

            HWND create(HWND parent) const;
            void destroy() const;
            HWND get_wnd() const { return m_wnd; }

            void set_window_ptr(FlatSplitterPanel* p_ptr);
            void enter_autohide_hook();
            // private:
            LRESULT on_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
            void on_hooked_message(WPARAM msg, const MSLLHOOKSTRUCT& mllhs) override;
            service_ptr_t<FlatSplitterPanel> m_this;

            wil::unique_htheme m_theme;
            Panel* m_panel;

            bool m_hook_active;
            bool m_timer_active;

        private:
            void reopen_theme();
            void close_theme();
            bool test_autohide_window(HWND wnd);

            inline constexpr static auto class_name = L"foo_ui_columns_splitter_panel_child_container";

            HWND m_wnd{};
            std::unique_ptr<uie::container_window_v3> m_window;
            std::unique_ptr<colours::dark_mode_notifier> m_dark_mode_notifier;
        } m_container;

        GUID m_guid{};
        unsigned m_caption_orientation{NULL};
        bool m_locked{false};
        bool m_hidden{false};
        bool m_autohide{false};
        HWND m_wnd{nullptr};
        HWND m_wnd_child{nullptr};
        bool m_show_caption{};
        pfc::array_t<uint8_t> m_child_data;
        SizeLimit m_size_limits;
        uie::window_ptr m_child;
        bool m_show_toggle_area{false};
        bool m_use_custom_title{false};
        pfc::string8 m_custom_title;

        uih::IntegerAndDpi<uint32_t> m_size{150};

        bool has_custom_title(const PanelTitles& titles) const;

        uie::splitter_item_full_v2_t* create_splitter_item(bool b_set_ptr = true);

        void set_from_splitter_item(const uie::splitter_item_t* p_source);

        void refresh_child_data(abort_callback& aborter = fb2k::noAbort);
        void _export(stream_writer* out, abort_callback& p_abort);
        void write(stream_writer* out, abort_callback& p_abort);
        void import(stream_reader* t, abort_callback& p_abort);
        void read(stream_reader* t, abort_callback& p_abort);
        void read_extra(stream_reader* reader, abort_callback& p_abort);
        void write_extra(stream_writer* writer, abort_callback& p_abort);

        void set_hidden(bool val);

        void on_size();
        void on_size(int cx, int cy);

        void destroy();
        Panel();

        using Ptr = std::shared_ptr<Panel>;
    };

    void read_config(stream_reader* p_reader, size_t p_size, bool is_import, abort_callback& p_abort);
    void write_config(stream_writer* p_writer, bool is_export, abort_callback& p_abort) const;

    void start_autohide_dehide(size_t index, bool b_next_too = true);

    LRESULT on_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) override;
    void get_panels_sizes(unsigned width, unsigned height, pfc::list_base_t<unsigned>& p_out);
    bool find_by_divider_pt(POINT& pt, size_t& p_out);
    bool test_divider_pt(const POINT& pt, size_t p_out);

    int get_panel_divider_size(size_t index) const;
    // 自編版新增（2026-11-14）：深色模式自己畫背景。整塊填面板底色，左右並排的面板之間在縫隙正中間畫 1 px 細線
    void paint_dark_divider_background(HDC dc) const;

    void on_size_changed(unsigned width, unsigned height);
    void on_size_changed();
    void save_sizes();

    void save_sizes(unsigned width, unsigned height);

    bool can_resize_divider(size_t index) const;
    bool can_resize_panel(size_t index) const;
    int override_size(const size_t panel, int delta);

    void refresh_children();
    void destroy_children();

    std::vector<Panel::Ptr>::iterator find_panel_by_container_wnd(HWND wnd);
    std::vector<Panel::Ptr>::iterator find_panel_by_panel_wnd(HWND wnd);
    Panel::Ptr find_panel_by_custom_title(const PanelTitles& titles) const;
    // 直向且同一層有主內容與播放列兩個面板時傳回播放列，否則 nullptr
    Panel::Ptr get_now_playing_bar_panel() const;
    // 有播放列時，同一層自訂標題「展開頁右側」的面板（VU 表），否則 nullptr。
    // 2026-11-07 拿掉樣式 2 後一律藏起來；2026-11-11 起展開頁切到「VU 表」模式時疊到歌詞欄的位置（layout_now_playing_side）
    Panel::Ptr get_now_playing_side_panel() const;
    // 展開頁完全展開而且是 VU 表模式時，把「展開頁右側」面板放到歌詞欄的位置，否則藏起來
    void layout_now_playing_side();
    // 自編版新增（展開頁動畫）：從目前看得到的區域開始，往 m_now_playing_expanded 的最終區域移動
    void start_now_playing_animation();
    void on_now_playing_animation_frame();
    // 動畫目前這一刻的播放列視窗區域
    RECT get_now_playing_animation_rect(unsigned width, unsigned height) const;
    // 自編版新增（展開頁動畫 B 款）：展開頁截圖整頁從播放列後面滑上來／滑下去（見 start_now_playing_animation）
    bool start_now_playing_slide();
    void on_now_playing_slide_frame();
    // 截圖視窗目前往下偏移多少：0＝蓋住整個展開頁，展開頁高度＝整個收到播放列後面
    int get_now_playing_slide_offset() const;
    // 同上，不取整數（DirectComposition 倒回時從這裡接著走，見 start_now_playing_animation）
    double get_now_playing_slide_position() const;
    // 截圖視窗的內容由 DirectComposition 提供時（2026-11-23）：把這段滑動交給 DWM、排好滑完的通知
    void animate_now_playing_slide_composition();
    // 滑完的通知到了（流水號對得上才收尾）
    void on_now_playing_slide_done(WPARAM generation);
    // 滑完：展開時確定底下是真的展開頁，再拿掉截圖
    void finish_now_playing_slide();
    // 自編版新增（2026-11-09）：展開／收合動畫完全結束時呼叫；收合完成就把資訊卡切回封面（下次打開一定是封面）
    void on_now_playing_animation_finished();
    // 自編版新增：動畫每格送出下一格前，先讓播放列（ESLyric 的進度條與時間）更新
    void let_now_playing_bar_update();
    // 自編版新增：排定下一格動畫。先處理輸入佇列裡的滑鼠、鍵盤訊息（已投遞的訊息優先於輸入，不處理的話點擊要等整段動畫結束），再投遞下一格
    void schedule_now_playing_animation_frame();

    service_ptr_t<FlatSplitterPanelHost> m_window_host;
    std::vector<Panel::Ptr> m_panels;
    HWND m_wnd{nullptr};

    bool m_refresh_children_in_progress{};
    bool m_now_playing_expanded{};
    // 自編版新增（展開頁動畫）：收合時的視窗區域（排版給播放列的位置，on_size_changed 時更新）、動畫的起點與開始時間
    RECT m_now_playing_bar_rect{};
    bool m_now_playing_animating{};
    RECT m_now_playing_animation_from{};
    std::chrono::steady_clock::time_point m_now_playing_animation_start;
    // 每格重畫時間的移動平均（毫秒），決定每格等幾次螢幕更新；同一次動畫裡只往上調。還沒畫第一格時是空的
    std::optional<double> m_now_playing_animation_paint_average;
    int m_now_playing_animation_refreshes_per_frame{1};
    // B 款：截圖視窗（展開時固定蓋住展開頁、收合時跟著往下移），
    // 以及這一段滑動的開始時間、展開頁在螢幕上的位置、起點偏移與方向
    HWND m_now_playing_snapshot_wnd{};
    // 播放列最上緣的進度條視窗（自己畫，見 now_playing_progress.h）；有播放列時才存在
    HWND m_now_playing_progress_wnd{};
    // 播放列上的輸出裝置顯示視窗（自己畫，見 output_chip.h）；有播放列時才存在
    HWND m_output_chip_wnd{};
    // 播放列上的音量圖示視窗（自己畫，見 volume_chip.h）；有播放列時才存在，設定頁沒開「音量條收成圖示」時藏起來
    HWND m_volume_chip_wnd{};
    // 展開頁大封面右下角的放大鈕（自己畫，見 now_playing_cover_zoom.h）；有播放列時才存在，只在完全展開的封面模式顯示
    HWND m_cover_zoom_wnd{};
    // 歌詞欄上的防誤拖蓋層（看不見，見 now_playing_cover_zoom.h 的 lyrics_lock）；有播放列時才存在
    HWND m_lyrics_lock_wnd{};
    // 自編版新增（2026-11-11）：展開頁 VU 表模式的自繪 VU 表（now_playing_vu_meter）
    HWND m_vu_meter_wnd{};
    // 自編版新增（2026-11-14）：精簡時封面下那一排的右鍵熱區（看不見，見 cover_line.h）
    HWND m_cover_line_wnd{};
    std::chrono::steady_clock::time_point m_now_playing_snapshot_start;
    RECT m_now_playing_slide_rect{};
    // 2026-11-23 起是小數：DirectComposition 倒回時從推算出來的位置接著走，取整數會差半格
    double m_now_playing_slide_from{};
    bool m_now_playing_slide_expanding{};
    int m_last_position{};
    size_t m_panel_dragging{};
    bool m_panel_dragging_valid{false};
    std::unique_ptr<colours::dark_mode_notifier> m_dark_mode_notifier;
    std::optional<uih::BufferedPaintInitialiser> m_buffered_paint_initialiser;
    fb2k_utils::SimpleKeyboardShortcutProcessor m_keyboard_shortcut_processor;

    static wil::unique_hfont g_font_menu_horizontal;
    static wil::unique_hfont g_font_menu_vertical;
    static unsigned g_count;
    static pfc::ptr_list_t<FlatSplitterPanel> g_instances;

    static LRESULT CALLBACK s_now_playing_bar_subclass_proc(
        HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref_data);

public:
    FlatSplitterPanel() = default;
};

} // namespace cui::panels::splitter
