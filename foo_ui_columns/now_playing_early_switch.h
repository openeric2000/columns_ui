#pragma once

// 自編版新增（2026-12-11）：原生 DSD 換歌時，畫面跟著聲音提早換到下一首（提早換歌顯示）
// ASIO 送原生 DSD 時，fb2k 回報的播放位置比聲音慢約 1.1 秒，「換歌了」通知（on_playback_new_track）也跟著晚，
// 預設介面一樣晚（使用者 2026-12-11 在 219 用耳朵和眼睛比過）。Nocturne 自己看定錨時鐘（now_playing_dsd_source.h 的
// stalled_track_position）：時鐘走到舊歌長度、猜得到下一首（next_track_toast 的 predict_next_track）、「播完這首停止」沒開，
// 就進入「提早期間」，畫面先換成下一首；fb2k 的通知到了就交還（同一首時時鐘從提早那一刻接著走，見 now_playing_dsd_source.cpp）。
// - 只在時鐘判定這首會晚（StallWatch）時才提早；FLAC、SACD 設 PCM 不受影響。不寫死 1.1 秒
// - 播放列與展開頁的文字是 ESLyric 照 main.xml 排的，Nocturne 叫不動它：提供 %cui_early% 與 %cui_early_<欄位名>%，
//   main.xml 每個跟歌有關的欄位寫成 $if(%cui_early%,%cui_early_欄位%,%欄位%)。封面另外蓋一張（now_playing_early_cover.h）
// - ESLyric 的歌詞在提早那一刻也換成下一首（now_playing_lyric_early.h）；通知到了之後歌詞讀到的位置已經校正過（now_playing_position_fix.h）
// 計畫書：docs\計畫書\播放器與介面\DSD換歌時畫面提早換計畫書.md

namespace cui::early_switch {

// 進度條每格呼叫（主執行緒）：檢查要不要進入、離開提早期間；期間中讓封面蓋層跟著版面
void poll();

// 現在是不是提早期間（任何執行緒）
bool active();

// 顯示用的正在播放：提早期間是提早顯示的那首，其他時候是 fb2k 的正在播放；沒在播放傳回 false（主執行緒）
bool get_shown_track(metadb_handle_ptr& out);

// 提早期間：從提早那一刻（聲音換到下一首的那一刻）起過了幾秒；其他時候傳回空（主執行緒）
std::optional<double> elapsed();

// 提早期間：提早顯示那首的長度；其他時候傳回空（主執行緒）
std::optional<double> shown_length();

// fb2k 的換歌通知（主執行緒，各模組在自己的 on_playback_new_track 裡呼叫，第一個呼叫的負責結束提早期間，之後的拿同一個結果）。
// 提早期間收到的、而且就是提早顯示那首時 matched＝true，elapsed＝這一刻離提早那一刻幾秒
struct Handoff {
    bool matched{};
    double elapsed{};
};
std::optional<Handoff> on_new_track(const metadb_handle_ptr& track);

} // namespace cui::early_switch
