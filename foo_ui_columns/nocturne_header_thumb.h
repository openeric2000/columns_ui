#pragma once

// 自編版新增（2026-12-14）：標頭網頁的封面改向這裡要縮好的小圖。
// 計畫書：Nocturne 工作區 docs\計畫書\播放器與介面\標頭封面改向Columns UI要縮好的小圖計畫書.md

namespace cui::header_thumb {

// 縮完的短邊（px），三檔依序對應欄位 %cui_header_thumb_400%、%cui_header_thumb_600%、%cui_header_thumb_800%
inline constexpr std::array<unsigned, 3> tier_sizes{400, 600, 800};

// 欄位的內容（menu_items.cpp）。可以在任何執行緒呼叫：只查記憶體、排背景工作，不碰硬碟、不解圖。
// 回答（計畫書 Step 4「欄位規格」）：
// - 「t1|指紋|寬|高|jpeg或png|base64」：做好了。指紋是原圖的（16 位小寫十六進位），寬高是交出去那張圖的
// - 「none」：fb2k 照封面設定找不到正面封面
// - 「wait」：還沒好，同時把這一首排到最前面
// - 「error」：找到了但讀不出來或解不開
std::string field_text(size_t tier, const metadb_handle_ptr& track);

} // namespace cui::header_thumb
