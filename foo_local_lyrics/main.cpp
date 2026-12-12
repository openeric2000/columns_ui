#include "pch.h"

// 本機歌詞索引元件（計畫書：Nocturne docs\計畫書\播放器與介面\自寫快速本機歌詞來源計畫書.md）
// 分兩層，原始檔分開放：
// - core\：歌詞庫核心，對外只有 core\lyric_library.h 的 fb2k 服務介面，不認識 ESLyric、網路、腳本
// - adapter\：ESLyric 轉接，只透過上面那個介面叫核心；不用 ESLyric 時整個資料夾拿掉，核心不用改

VALIDATE_COMPONENT_FILENAME("foo_local_lyrics.dll");

DECLARE_COMPONENT_VERSION("Local Lyrics", "0.1.0",
    "Indexes local lyric folders so lyric lookups do not rescan every file.\n"
    "Core: in-process lyric library service. Adapter: loopback bridge for ESLyric source scripts.");
