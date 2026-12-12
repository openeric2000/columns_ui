#include "pch.h"

#include "../core/lyric_library.h"

// ESLyric 轉接。
// ESLyric 的來源腳本沒有讀檔能力，只能用 request 問本機服務，所以這一層在 fb2k 行程裡開一個
// 只綁 127.0.0.1 的小服務：收腳本送來的路徑、子曲目、標題等，轉給核心，把結果包成腳本要的格式。
//
// 規則：
// - 只透過 core\lyric_library.h 的介面叫核心，不碰核心的實作細節。
// - ESLyric 特有的處理（回傳欄位、isLocal 這類）都放這裡，不放進核心。
//
// Step 2 只有骨架：啟動時確認拿得到核心。小服務與來源腳本在 Step 5 做。

namespace local_lyrics {
namespace {

class eslyric_bridge : public initquit {
public:
    void on_init() override
    {
        m_library = lyric_library::tryGet();
        if (m_library.is_empty())
            console::print("Local Lyrics: lyric library core is not available; ESLyric bridge disabled.");
    }

    void on_quit() override { m_library.release(); }

private:
    lyric_library::ptr m_library;
};

FB2K_SERVICE_FACTORY(eslyric_bridge);

} // namespace
} // namespace local_lyrics
