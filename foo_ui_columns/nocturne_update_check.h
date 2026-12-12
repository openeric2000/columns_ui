#pragma once

// 自編版新增（2026-12-12）：公開版有新版時提醒。計畫書：Nocturne 工作區 docs\計畫書\公開版與安裝程式\有新版時提醒計畫書.md
// 只有公開版（NOCTURNE_PUBLIC_BUILD）真的會查；其他版本這些函式固定回「沒有」「關著」，呼叫端不用自己判斷建置種類

namespace cui::update_check {

struct NewVersion {
    // 顯示用的版本，例如 L"2.1"（Release 標籤去掉開頭的 v）
    std::wstring version;
    // 那一版的 Release 頁
    std::wstring url;
};

// 這顆 DLL 有沒有這個功能（公開版才有）；「關於」分頁靠它決定要不要顯示勾選
bool is_available();

// 上次查到的最新版比自己新就傳回它（「關於」分頁的「有新版」那行用，點過選單那項也照樣有）
std::optional<NewVersion> get_newer_version();

// 主選單按鈕要不要亮紅點：比自己新、而且使用者還沒點過選單裡的那一項
std::optional<NewVersion> get_unseen_version();

// 使用者點了「前往下載」：開 Release 頁、記下點過這一版、所有主選單按鈕重畫（紅點消失）
void open_release_page(HWND wnd);

// 「啟動時檢查更新」開關（預設開）；關掉後下次啟動不連網
bool is_check_enabled();
void set_check_enabled(bool enabled);

} // namespace cui::update_check
