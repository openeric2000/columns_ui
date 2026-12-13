#pragma once

namespace cui {

struct FallbackMenuRootItem {
    std::string name_with_accelerator;
    std::optional<wchar_t> accelerator;
    uint32_t sort_priority{};
    GUID guid{};   // 自編版（2026-12-14）：排序同值時分辨是不是 fb2k 內建的頂層
    mainmenu_manager::ptr manager;
};

// 自編版新增（2026-12-12）：主選單按鈕要在 File～Help 上面多放的一項（有新版時提醒的「前往下載」）
struct FallbackMenuTopItem {
    std::wstring text;
    // 項目前面的小圖（32 位元含透明）；不擁有，呼叫端要撐到 show_at 回來
    HBITMAP bitmap{};
    std::function<void()> on_click;
};

class FallbackMenu : public std::enable_shared_from_this<FallbackMenu> {
public:
    using Ptr = std::shared_ptr<FallbackMenu>;

    void show(HWND wnd);
    void show_for_accelerator(HWND wnd, wchar_t accelerator);
    // 自編版新增：在指定的螢幕座標彈出（主選單按鈕用），不自動選取第一項；有 top_item 時放在最上面，下面接一條分隔線
    void show_at(HWND wnd, POINT screen_point, const FallbackMenuTopItem* top_item = nullptr);
    bool on_menu_select(uint32_t id, uint32_t flags) const;

private:
    void initialise();
    void show_internal(HWND wnd, std::optional<wchar_t> accelerator = {}, std::optional<POINT> screen_point = {},
        const FallbackMenuTopItem* top_item = nullptr);

    bool m_initialised{};
    std::vector<FallbackMenuRootItem> m_root_items;
    ui_status_text_override::ptr m_status_text_override;
    uint32_t m_base_id_increment{};
};

} // namespace cui
