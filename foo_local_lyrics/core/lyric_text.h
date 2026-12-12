#pragma once

// 讀歌詞檔並轉成 UTF-8（核心內部用）。只用 Win32 和 std，不碰 fb2k。

#include <string>

namespace local_lyrics {

//! 讀檔並判斷編碼，成功時把內容轉成 UTF-8（不帶 BOM）寫進 utf8_out。
//! 判斷順序：BOM（UTF-8、UTF-16 LE／BE）→ 合法的 UTF-8 → Windows 內建偵測（MLang）→ 系統預設 code page。
//! 檔案打不開、超過 8 MB 時回傳 false。
bool read_lyric_file(const std::wstring& path, std::string& utf8_out);

} // namespace local_lyrics
