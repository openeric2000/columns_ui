#pragma once

// 自編版新增（2026-12-14）：標頭網頁「整份重算」要的每一首欄位，由這裡分批算好、切成小段交出去。
// 計畫書：Nocturne 工作區 docs\計畫書\播放器與介面\標頭整份重算改由DLL分批準備計畫書.md

namespace cui::list_rows {

// 欄位 %cui_list_rows% 的內容（menu_items.cpp）。可以在任何執行緒呼叫。
// 有沒過期的結果：每讀一次給下一段（輪著給），「r1|世代|段號|總段數|首數|清單位置」後面接 ␝ 和這一段的列，
// 列與列之間也是 ␝（段號、清單位置從 0 起算）。
// 沒有結果或已過期：傳回「wait」，並排到主執行緒開始算；標頭過一下再讀
std::string field_text();

} // namespace cui::list_rows
