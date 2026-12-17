#pragma once

// 歌詞庫核心的對外介面。
//
// 別的元件（例如之後自寫的歌詞面板）include 這個檔就能在 fb2k 行程內叫核心，不經過網路：
//   if (auto library = local_lyrics::lyric_library::tryGet(); library.is_valid()) { ... }
// tryGet() 拿不到代表 foo_local_lyrics.dll 沒裝，呼叫端自己退回別的做法。
//
// 規則：
// - 跨 DLL 只傳 fb2k 服務物件、const char*、size_t，不傳 std:: 容器（兩邊的 CRT 可能不同）。
// - 這裡不出現 ESLyric、網路、腳本相關的東西；那些放 adapter\。
// - include 前要先 include foobar2000 SDK（foobar2000.h）。

namespace local_lyrics {

//! 一次查詢的結果，依優先順序排（歌曲所在資料夾在前、中央資料夾在後；同資料夾照範本順序）。
//! 內容完全相同的檔只留第一個。
class NOVTABLE lyric_results : public service_base {
    FB2K_MAKE_SERVICE_INTERFACE(lyric_results, service_base);

public:
    virtual size_t count() const = 0;
    //! 歌詞檔的完整路徑（UTF-8）。index 超出範圍回傳空字串。
    virtual const char* path(size_t index) const = 0;
    //! 歌詞內容，已轉成 UTF-8。index 超出範圍回傳空字串。
    virtual const char* text(size_t index) const = 0;
};

//! 歌詞庫核心。整個行程只有一個實作（foo_local_lyrics.dll 註冊）。
//! 兩個查詢都可以在任何執行緒呼叫；索引還沒建好時回傳空結果，不等待。
class NOVTABLE lyric_library : public service_base {
    FB2K_MAKE_SERVICE_COREAPI(lyric_library);

public:
    //! 用一首歌查歌詞：照設定的檔名範本，用 fb2k 標題格式算出檔名去查。
    //! alt_title、alt_artist 是另一組名稱（例如整理過、去掉括號的搜尋用標題），會多比「演出者 - 標題」
    //! 和「標題」兩種，排在範本之後；不用就傳 nullptr 或空字串。
    virtual lyric_results::ptr find_for_track(
        const metadb_handle_ptr& track, const char* alt_title, const char* alt_artist, abort_callback& abort)
        = 0;

    //! 後備入口：沒有曲目可用時，拿標題、演出者、專輯去算範本；缺的欄位傳 nullptr 或空字串，用到它的範本就跳過。
    virtual lyric_results::ptr find_by_tags(
        const char* title, const char* artist, const char* album, abort_callback& abort)
        = 0;
};

// {ED9C00DB-E7D9-4EC6-8929-FB2ED40A85BE}
FOOGUIDDECL const GUID lyric_results::class_guid
    = {0xed9c00db, 0xe7d9, 0x4ec6, {0x89, 0x29, 0xfb, 0x2e, 0xd4, 0x0a, 0x85, 0xbe}};

// {03B2B8B1-97B5-4F0A-9EA0-6408805C118B}
FOOGUIDDECL const GUID lyric_library::class_guid
    = {0x03b2b8b1, 0x97b5, 0x4f0a, {0x9e, 0xa0, 0x64, 0x08, 0x80, 0x5c, 0x11, 0x8b}};

} // namespace local_lyrics
