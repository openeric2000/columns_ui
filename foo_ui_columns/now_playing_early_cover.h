#pragma once

// 自編版新增（2026-12-11）：提早換歌顯示的封面蓋層（見 now_playing_early_switch.h）
// 播放列與展開頁的封面是 ESLyric 的 albumart 畫的，只會畫 ESLyric 自己記的那首（等 fb2k 的換歌通知），Nocturne 叫不動它。
// 所以提早期間在 ESLyric 封面的位置蓋一張下一首的封面：
// - 播放列小封面：左 16、72×72、圓角 4，上下置中在進度條下面那一排（跟靜態頁 nocturne_static_page.cpp 同一組數字）
// - 展開頁完全展開時的大封面：位置跟放大鈕、靜態頁同一組函式（main.xml 的 nocturne-cover-zoom 標記），圓角 8；資訊卡模式沒有封面不蓋
// 蓋層是置頂、點擊穿過的分層小視窗，只畫封面本身（陰影是底下 ESLyric 的）。封面取中間的正方形，沒有封面用 fb2k 的佔位圖。
// fb2k 的通知到了、是同一首：等 ESLyric 自己換好封面（它會溶約 0.26 秒）再淡出；猜錯或退回時馬上拿掉

namespace cui::early_cover {

// 快播完時先讀好這首的封面（背景執行緒）。主執行緒呼叫
void prefetch(const metadb_handle_ptr& track);

// 提早那一刻：蓋上這首的封面（還沒讀好就讀好時再蓋）。主執行緒呼叫
void show(const metadb_handle_ptr& track);

// 提早期間每格：跟著版面移動；展開頁收起來時拿掉大封面那張
void follow();

// fb2k 的換歌通知到了：matched（就是蓋著的那首）時等 ESLyric 換好再淡出，否則馬上拿掉
void on_new_track(bool matched);

// 退回舊歌（停止、跳轉、暫停、等太久）：馬上拿掉
void hide();

} // namespace cui::early_cover
