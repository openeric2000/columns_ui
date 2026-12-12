#pragma once

// 自編版新增（2026-12-12）：判斷「這是 ESLyric 的歌詞搜尋視窗」，給 eslyric_search_owner.cpp 和 eslyric_search_keep_pick.cpp 共用。
// 認法：ESLyric 模組的對話框，裡面有結果清單（1018）和進度條（1017）。歌詞編輯器等其他 ESLyric 視窗沒有這兩個控制項。
// ESLyric 改版換掉控制項編號時這裡就認不到，兩個功能都會整個不介入。

namespace cui::eslyric_search {

constexpr wchar_t eslyric_module_name[] = L"foo_uie_eslyric.dll";
constexpr int search_button_id = 1016;
constexpr int progress_bar_id = 1017;
constexpr int result_list_id = 1018;

inline bool has_class(HWND wnd, const wchar_t* name)
{
    wchar_t buffer[64]{};
    return GetClassNameW(wnd, buffer, static_cast<int>(std::size(buffer))) > 0 && wcscmp(buffer, name) == 0;
}

inline bool is_search_dialog(HWND wnd)
{
    if (!has_class(wnd, L"#32770"))
        return false;
    // 沒載入 ESLyric 就不會有它的視窗
    const auto module = GetModuleHandleW(eslyric_module_name);
    if (!module || reinterpret_cast<HMODULE>(GetWindowLongPtrW(wnd, GWLP_HINSTANCE)) != module)
        return false;
    const auto list = GetDlgItem(wnd, result_list_id);
    const auto progress = GetDlgItem(wnd, progress_bar_id);
    return list && progress && has_class(progress, PROGRESS_CLASSW);
}

} // namespace cui::eslyric_search
