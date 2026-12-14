#pragma once

// 自編版新增（2026-12-11）：原生 DSD 提早換歌顯示時，ESLyric 的歌詞也跟著提早換成下一首
// 提早換歌（now_playing_early_switch.h）讓畫面跟著聲音先換，但 ESLyric 要等 fb2k 的換歌通知才換歌詞，
// 原生 DSD 的通知晚約 1.1 秒，新歌的歌詞就晚約 1.1 秒才出現（219 截圖實測：新歌第一行 1.14 秒才出現，之後每行對得上進度條）。
// ESLyric 叫不動，所以在它和 fb2k 之間墊一層：
// - ESLyric 用 play_callback_static 收通知（219 Console 實測：1 個、flags 0x1ff）。把它 play_callback 那一半的 vtable
//   換成自己的（只有 ESLyric 那個類別在用），平常原封不動呼叫 ESLyric 原本的
// - 提早期間一開始，主動送 on_playback_new_track(下一首) 給 ESLyric；期間中 ESLyric 問「正在播哪首」「播到哪」
//   （playback_control 的 get_now_playing、playback_get_position，見 now_playing_position_fix.cpp）時，只對 ESLyric
//   回答下一首、從提早那一刻起算的秒數；舊歌的 on_playback_time 不轉
// - fb2k 的通知到了、而且就是提早送過的那首：不再轉給 ESLyric（不重載一次）；不是那首就照轉
// - 跳轉、暫停、等太久退出提早期間：再送一次 on_playback_new_track(舊歌) 換回來；停止、重新開始播照 fb2k 的通知
// - 開發版有開關可以關掉對照；release 一律開
// 計畫書：docs\計畫書\播放器與介面\DSD換歌時畫面提早換計畫書.md（Step 8）

namespace cui::lyric_early {

// 主執行緒：提早期間開始（from＝fb2k 還在播的舊歌、next＝提早顯示的下一首、start＝提早那一刻，steady_clock 秒）
void on_enter(const metadb_handle_ptr& from, const metadb_handle_ptr& next, double start);

// 主執行緒：提早期間被取消。switch_back＝要送舊歌給 ESLyric 換回來（跳轉、暫停、等太久）；停止、重新開始播傳 false
void on_cancel(bool switch_back);

// 主執行緒：fb2k 的換歌通知到了（提早期間結束）
void on_handoff();

// 主執行緒（2026-12-14）：只叫 ESLyric 重算正在播那首的標題格式，做法是直接呼叫它的 on_playback_edited
// （跟 fb2k 通知它「正在播的檔案被改了」一樣），不經過 metadb_io::dispatch_refresh。
// dispatch_refresh 會把「這首被修改」廣播給所有元件（Album list、標頭網頁、播放清單…），原生 DSD 的時間文字每秒要重算一次，
// 等於播放中每秒都有一首被修改：標頭在沒封面的資料夾每秒重找封面（主環境實測每秒卡 17～30 ms），大清單的分批計算一直被作廢。
// 沒接到 ESLyric（沒裝、vtable 沒換成）或沒在播時傳回 false，呼叫端自己決定要不要退回 dispatch_refresh
bool notify_track_edited();

// 任何執行緒：呼叫端是 ESLyric、而且歌詞已經提早換過時，傳回要給它的值（見 now_playing_position_fix.cpp）
std::optional<double> position_for_caller(void* return_address);
bool now_playing_for_caller(void* return_address, metadb_handle_ptr& out);
// playback_format_title：ESLyric 用它拿正在播的標題、歌手找歌詞（219 實測：只送通知、get_now_playing 換成下一首，找到的還是舊歌的）
bool format_title_for_caller(void* return_address, titleformat_hook* hook, pfc::string_base& out,
    const service_ptr_t<titleformat_object>& script, titleformat_text_filter* filter);

} // namespace cui::lyric_early
