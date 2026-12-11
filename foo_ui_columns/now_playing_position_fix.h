#pragma once

// 自編版新增（2026-12-11）：原生 DSD 會晚的那首，其他元件（ESLyric 歌詞）讀到的播放位置也照定錨時鐘校正
// ASIO 送原生 DSD 自然換歌後，fb2k 回報的播放位置整首都比聲音慢約 1.04 秒（219 Console 實測）。Nocturne 的進度條、時間文字
// 已經改看定錨時鐘（now_playing_dsd_source.h 的 stalled_track_position），但 ESLyric 照 fb2k 回報的位置捲歌詞，叫不動它，
// 歌詞就一直晚約 1 秒。這裡把 fb2k 核心 playback_control 物件 vtable 裡的 playback_get_position 換成自己的：
// - 進度條判定這首會晚（StallWatch 傳回時鐘）時，傳回跟進度條同一個時鐘的位置；其他時候照傳 fb2k 原本的
// - Nocturne 自己拿來跟時鐘比的地方（定錨時鐘、StallWatch）一律用 original_position()，不然會自己跟自己比
// - 換歌、跳轉、停止、暫停／繼續時馬上清掉；跟 fb2k 原本的差超過 2.5 秒也照傳原本的（別的元件比我們先收到通知時不會拿到舊的值）
// - 開發版有開關可以關掉對照；release 一律開
// 計畫書：docs\計畫書\播放器與介面\DSD換歌時畫面提早換計畫書.md（Step 7）

namespace cui::position_fix {

// fb2k 原本回報的位置（沒校正）。任何執行緒
double original_position();

// 主執行緒：這首判定會晚、時鐘說現在在 position 秒（length 是這首的長度，校正後的位置不會超過它）
void publish(double position, double length);

// 主執行緒：暫停中要回報的位置（按下暫停那一刻時鐘的位置）
void publish_paused(double position);

// 主執行緒：照傳 fb2k 原本的位置
void clear();

} // namespace cui::position_fix
