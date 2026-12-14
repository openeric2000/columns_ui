#pragma once

// 聆聽紀錄模組對外提供的「新的播放次數」（工作區 docs\計畫書\聆聽紀錄計畫書.md 的 Step 8）。
// 新次數＝切換那一刻 foo_playcount 的次數（快照，存在 profile\nocturne-stats\baseline.jsonl）
//        ＋切換之後照新門檻（聽一半或滿 4 分鐘）算到的次數。
// 還沒載入完（fb2k 剛啟動那一下）傳回 nullopt，呼叫端退回 foo_playcount 的舊欄位，畫面不會閃成空白。
namespace cui::listening_log {

// 新的播放次數；0 次也是有值（傳回 0）
std::optional<uint32_t> play_count(metadb_handle* handle);

// 新的最後播放時間，格式同 foo_playcount 的 %last_played%（YYYY-MM-DD HH:MM:SS，本地時間）；沒播過傳回空字串
std::optional<std::string> last_played(metadb_handle* handle);

// 新的累計聆聽秒數：起始次數×歌長＋切換之後實際聽的秒數
std::optional<double> listened_seconds(metadb_handle* handle);

// 次數表載入完了沒（%cui_counts_ready%）：還沒載入完時上面三個傳回 nullopt，畫面用的是 foo_playcount 的舊值。
// 標頭網頁開機後靠它知道什麼時候該重取「共播放 N 次」（2026-12-02）
bool counts_ready();

// 次數表每變一次加一（記了一次播放、一首播完、次數表載入完或重讀）。nocturne_list_plays.cpp 靠它知道
// 算好的「共播放」總和過期了沒（2026-12-14）
uint64_t counts_change_generation();

// 算不算一次播放（新門檻）：歌長 30 秒以上，實際聽了一半或滿 4 分鐘；不到 30 秒要播完（差 1 秒內算播完）
bool is_counted(double length, uint32_t listened);

// 用預設瀏覽器打開紀錄頁 profile\webview\default\stats.html（主選單 Nocturne/開啟聆聽紀錄，2026-12-14）。
// 找不到頁面、開不起來時跳訊息框
void open_stats_page(HWND wnd);

} // namespace cui::listening_log
