#pragma once

#include "pch.h"

namespace menu_helpers {
pfc::string8 get_context_menu_node_name(contextmenu_item_node* p_node);
void get_context_menu_item_parent_names(const contextmenu_item::ptr& menu_item, std::list<std::string>& names);

std::string contextpath_from_guid(GUID p_guid, GUID p_subcommand, bool short_form = false);
bool maingroupname_from_guid(GUID p_guid, pfc::string_base& p_out, GUID& parentout);
bool mainmenunode_subguid_to_path(
    const mainmenu_node::ptr& ptr_node, const GUID& p_subguid, pfc::string8& p_out, bool b_is_root = false);
std::string mainpath_from_guid(GUID p_guid, GUID p_subguid, bool b_short = false);
// 自編版新增（2026-12-14）：是不是 fb2k 內建的主選單頂層（檔案、編輯、檢視、播放、媒體庫、說明）。
// 主選單按鈕和選單列排頂層時，排序值一樣的話內建的排前面（Nocturne 那組跟媒體庫同值，要接在它後面，見 menu_items.cpp）
bool is_core_main_menu_root(const GUID& guid);
} // namespace menu_helpers

struct MenuItemIdentifier {
    GUID m_command{};
    GUID m_subcommand{};
};

bool operator==(const MenuItemIdentifier& p1, const MenuItemIdentifier& p2);
bool operator!=(const MenuItemIdentifier& p1, const MenuItemIdentifier& p2);

class MenuItemInfo : public MenuItemIdentifier {
public:
    pfc::string8 m_name;
    pfc::string8 m_desc;
};
namespace cui::helpers {

std::vector<MenuItemInfo> get_main_menu_items();

inline bool execute_main_menu_command(MenuItemIdentifier command)
{
    if (command.m_subcommand != GUID{})
        return mainmenu_commands::g_execute_dynamic(command.m_command, command.m_subcommand);

    return mainmenu_commands::g_execute(command.m_command);
}
} // namespace cui::helpers
