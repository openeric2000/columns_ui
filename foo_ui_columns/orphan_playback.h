#pragma once

// 自編版新增：換資料夾後正在播的那首播完要接原本的下一首（孤立播放，orphan_playback.cpp）。
// 歌尾最後幾秒替核心把焦點移到下一列（「代移」），換歌前焦點框和標頭封面會先跳到下一首（使用者 2026-12-08 嫌不直覺）。
// 代移到換歌（或使用者自己動焦點、清單重建、停止）之間：清單不畫那列的焦點框，標頭照正在播的那首顯示。
// 計畫書 docs\計畫書\播放器與介面\歌尾焦點先跳到下一首計畫書.md

#include <optional>
#include <string>

namespace cui::orphan_playback {

// 這一列的焦點是不是代移的（清單畫焦點框前問）。只能在主執行緒呼叫
bool is_stand_in_focus(size_t playlist, size_t item);

// 給標頭的 %cui_focus_stand_in%：代移中傳回「清單|代移的那列|正在播那首」（都從 0 起算），不然空的。只能在主執行緒呼叫
std::optional<std::string> stand_in_text();

} // namespace cui::orphan_playback
