#include "pch.h"

#include "lyric_library.h"

// 歌詞庫核心的實作。
// Step 2 只有骨架：兩個入口都回傳空結果。
// Step 3 加索引與資料夾監看，Step 4 加 5 條範本比對、歌曲資料夾當場列檔、讀檔轉 UTF-8。

namespace local_lyrics {
namespace {

class lyric_results_impl : public lyric_results {
public:
    struct entry {
        pfc::string8 path;
        pfc::string8 text;
    };

    void add(const char* path, const char* text) { m_entries.push_back({path, text}); }

    size_t count() const override { return m_entries.size(); }

    const char* path(size_t index) const override
    {
        return index < m_entries.size() ? m_entries[index].path.c_str() : "";
    }

    const char* text(size_t index) const override
    {
        return index < m_entries.size() ? m_entries[index].text.c_str() : "";
    }

private:
    std::vector<entry> m_entries;
};

class lyric_library_impl : public lyric_library {
public:
    lyric_results::ptr find_for_track(const metadb_handle_ptr& track, abort_callback& abort) override
    {
        (void)track;
        abort.check();
        return fb2k::service_new<lyric_results_impl>();
    }

    lyric_results::ptr find_by_tags(
        const char* title, const char* artist, const char* album, abort_callback& abort) override
    {
        (void)title;
        (void)artist;
        (void)album;
        abort.check();
        return fb2k::service_new<lyric_results_impl>();
    }
};

FB2K_SERVICE_FACTORY(lyric_library_impl);

} // namespace
} // namespace local_lyrics
