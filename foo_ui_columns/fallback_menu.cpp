#include "pch.h"

#include "fallback_menu.h"
#include "menu_helpers.h"
#include "menu_mnemonics.h"
#include "win32.h"

namespace cui {

namespace {

// 自編版：主選單按鈕多放的那一項用的編號。各組的編號是 1～m_base_id_increment × 組數，
// initialise 算 m_base_id_increment 時先扣掉這一個，組數剛好整除 65535 時也不會撞到（2026-12-12）
constexpr uint32_t top_item_id = UINT16_MAX;

} // namespace

void FallbackMenu::show(HWND wnd)
{
    show_internal(wnd, {});
}

void FallbackMenu::show_for_accelerator(HWND wnd, wchar_t accelerator)
{
    initialise();

    if (ranges::find_if(m_root_items, [&](const auto& item) { return item.accelerator == accelerator; })
        == ranges::end(m_root_items))
        return;

    fb2k::inMainThread([this, self{weak_from_this()}, wnd, accelerator] {
        if (self.expired())
            return;

        show_internal(wnd, accelerator);
    });
}

void FallbackMenu::show_at(HWND wnd, POINT screen_point, const FallbackMenuTopItem* top_item)
{
    show_internal(wnd, {}, screen_point, top_item);
}

bool FallbackMenu::on_menu_select(uint32_t id, uint32_t flags) const
{
    if (!m_status_text_override.is_valid() || m_root_items.empty() || m_base_id_increment == 0)
        return false;

    if (flags & MF_POPUP) {
        m_status_text_override->revert_text();
        return true;
    }

    const auto root_group_index = (id - 1) / m_base_id_increment;

    if (root_group_index >= m_root_items.size())
        return false;

    pfc::string8 description;

    m_root_items[root_group_index].manager->get_description(
        id - 1 - m_base_id_increment * gsl::narrow<uint32_t>(root_group_index), description);

    if (description.empty())
        m_status_text_override->revert_text();
    else
        m_status_text_override->override_text(description);

    return true;
}

void FallbackMenu::initialise()
{
    if (m_initialised)
        return;

    m_initialised = true;

    MnemonicManager mnemonic_manager;

    for (const auto group : mainmenu_group::enumerate()) {
        if (group->get_parent() != GUID{})
            continue;

        mainmenu_group_popup::ptr popup_group;
        popup_group &= group;

        if (!popup_group.is_valid())
            continue;

        FallbackMenuRootItem root_item;

        std::string name;
        mmh::StringAdaptor adapted_name(name);
        popup_group->get_display_string(adapted_name);

        mmh::StringAdaptor adapted_name_with_accelerator(root_item.name_with_accelerator);
        root_item.accelerator = mnemonic_manager.process_string(name.c_str(), adapted_name_with_accelerator);

        root_item.sort_priority = popup_group->get_sort_priority();
        root_item.guid = popup_group->get_guid();
        root_item.manager = mainmenu_manager::get();
        root_item.manager->instantiate(popup_group->get_guid());

        m_root_items.emplace_back(std::move(root_item));
    }

    // 自編版（2026-12-14）：排序值一樣時 fb2k 內建的排前面（Nocturne 那組跟媒體庫同值，要接在它後面，見 menu_items.cpp）
    std::ranges::sort(m_root_items, [](const auto& left, const auto& right) {
        if (left.sort_priority != right.sort_priority)
            return left.sort_priority < right.sort_priority;
        return menu_helpers::is_core_main_menu_root(left.guid) && !menu_helpers::is_core_main_menu_root(right.guid);
    });

    m_base_id_increment = (UINT16_MAX - 1) / gsl::narrow<uint16_t>(m_root_items.size());
}

void FallbackMenu::show_internal(HWND wnd, std::optional<wchar_t> accelerator, std::optional<POINT> screen_point,
    const FallbackMenuTopItem* top_item)
{
    initialise();

    if (m_root_items.empty() || m_base_id_increment == 0)
        return;

    const auto menu_flags
        = standard_config_objects::query_show_keyboard_shortcuts_in_menus() ? mainmenu_manager::flag_show_shortcuts : 0;

    uih::Menu menu;
    HMENU accelerator_menu{};

    for (auto&& [index, root_item] : ranges::views::enumerate(m_root_items)) {
        uih::Menu submenu;

        if (accelerator && root_item.accelerator == accelerator)
            accelerator_menu = submenu.get();

        root_item.manager->generate_menu_win32(
            submenu.get(), 1 + m_base_id_increment * gsl::narrow<uint32_t>(index), m_base_id_increment, menu_flags);
        menu.append_submenu(std::move(submenu), mmh::to_utf16(root_item.name_with_accelerator.c_str()));
    }

    menu_helpers::win32_auto_mnemonics(menu.get());

    // 自編版：主選單按鈕多放的一項，放在自動加助記鍵之後，免得它也被加上底線字
    if (top_item) {
        menu.insert_command(0, top_item_id, top_item->text);
        if (top_item->bitmap) {
            MENUITEMINFO mii{};
            mii.cbSize = sizeof(mii);
            mii.fMask = MIIM_BITMAP;
            mii.hbmpItem = top_item->bitmap;
            LOG_IF_WIN32_BOOL_FALSE(SetMenuItemInfo(menu.get(), 0, TRUE, &mii));
        }
        menu.insert_separator(1);
    }

    // 自編版：用滑鼠從主選單按鈕打開時（有指定座標）不自動選取第一項
    const auto select_first_item = !screen_point.has_value();

    fb2k::inMainThread([accelerator, accelerator_menu, menu{menu.get()}, select_first_item] {
        const auto menu_wnd = win32::find_window_for_menu(menu);

        if (!menu_wnd)
            return;

        if (accelerator && accelerator_menu) {
            SendMessage(menu_wnd, WM_CHAR, *accelerator, 0);

            if (const auto submenu_wnd = win32::find_window_for_menu(accelerator_menu))
                PostMessage(submenu_wnd, WM_KEYDOWN, VK_DOWN, 0);
        } else if (select_first_item) {
            PostMessage(menu_wnd, WM_KEYDOWN, VK_DOWN, 0);
        }
    });

    const auto self = shared_from_this();

    ui_control::get()->override_status_text_create(m_status_text_override);

    POINT pt{};
    if (screen_point)
        pt = *screen_point;
    else
        ClientToScreen(wnd, &pt);
    const auto id = menu.run(wnd, pt, {.is_right_button = false});

    m_status_text_override.reset();

    if (id == 0)
        return;

    if (top_item && id == top_item_id) {
        if (top_item->on_click)
            top_item->on_click();
        return;
    }

    const auto root_group_index = (id - 1) / m_base_id_increment;

    if (root_group_index >= m_root_items.size())
        return;

    m_root_items[root_group_index].manager->execute_command(
        id - 1 - m_base_id_increment * gsl::narrow<uint32_t>(root_group_index));
}

} // namespace cui
