#pragma once

// 自編版新增（2026-12-14）：作用中清單的「共播放 N 次」由這裡分批算，標頭網頁只讀一個欄位。
// 計畫書：Nocturne 工作區 docs\計畫書\播放器與介面\標頭共播放改由DLL分批算計畫書.md

namespace cui::list_plays {

// 欄位 %cui_list_plays% 的內容（menu_items.cpp）。可以在任何執行緒呼叫。
// 有沒過期的結果：「總和|首數|清單位置」（位置從 0 起算）。
// 沒有結果或已過期：傳回「wait」，並排到主執行緒開始算；標頭過一下再讀
std::string field_text();

} // namespace cui::list_plays
