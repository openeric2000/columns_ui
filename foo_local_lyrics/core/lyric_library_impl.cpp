#include "pch.h"

#include "lyric_index.h"
#include "lyric_library.h"

// 歌詞庫核心的實作。
// Step 3：啟動時讀資料夾清單、在背景建檔名索引並監看。
// Step 4 才會用索引照 5 條範本找歌詞；在那之前兩個入口都回傳空結果。

namespace local_lyrics {
namespace {

std::wstring to_wide(const char* utf8)
{
    return std::wstring(pfc::stringcvt::string_wide_from_utf8(utf8).get_ptr());
}

void log_line(const std::wstring& message)
{
    pfc::string8 text("Local Lyrics: ");
    text += pfc::stringcvt::string_utf8_from_wide(message.c_str()).get_ptr();
    console::print(text);
}

//! profile 資料夾的本機路徑，不帶結尾反斜線。
std::wstring profile_folder()
{
    pfc::string8 native;
    const auto profile = core_api::get_profile_path(); // file://C:\...
    if (!filesystem::g_get_native_path(profile, native))
        native = profile;
    auto path = to_wide(native.c_str());
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/'))
        path.pop_back();
    return path;
}

std::wstring read_text_file(const std::wstring& path, bool& found)
{
    found = false;
    const HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    found = true;

    std::string bytes;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < 1024 * 1024) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr))
            read = 0;
        bytes.resize(read);
    }
    CloseHandle(file);

    if (bytes.size() >= 3 && bytes.compare(0, 3, "\xEF\xBB\xBF") == 0)
        bytes.erase(0, 3);
    return to_wide(bytes.c_str());
}

//! 要掃的中央歌詞資料夾，照優先順序。
//! - profile\lyrics 一定掃（ESLyric 的儲存位置，ESLyric 也一定會掃）。
//! - 其他資料夾寫在 profile\local_lyrics_folders.txt，一行一個，# 開頭是註解；
//!   %fb2k_profile_path% 照 ESLyric 的寫法代表 profile 資料夾（帶結尾反斜線）。
//!   檔案裡有寫 profile\lyrics 就照檔案的位置排，沒寫就排最後。
//! 網路分享這類私人路徑只放在這個檔，不寫進 DLL（公開版會掃私人字串）。
std::vector<std::wstring> load_folder_list()
{
    const auto profile = profile_folder();
    const auto default_folder = profile + L"\\lyrics";

    std::vector<std::wstring> folders;
    bool found = false;
    const auto text = read_text_file(profile + L"\\local_lyrics_folders.txt", found);

    size_t start = 0;
    while (start < text.size()) {
        auto end = text.find_first_of(L"\r\n", start);
        if (end == std::wstring::npos)
            end = text.size();
        auto line = text.substr(start, end - start);
        start = end + 1;

        const auto first = line.find_first_not_of(L" \t");
        if (first == std::wstring::npos || line[first] == L'#')
            continue;
        line = line.substr(first, line.find_last_not_of(L" \t") - first + 1);

        constexpr std::wstring_view token = L"%fb2k_profile_path%";
        for (auto pos = line.find(token); pos != std::wstring::npos; pos = line.find(token))
            line.replace(pos, token.size(), profile + L"\\");
        folders.push_back(std::move(line));
    }

    // 去重交給 lyric_index（先解開 junction 再比），這裡只保證 profile\lyrics 在清單裡
    folders.push_back(default_folder);
    if (!found)
        log_line(L"no local_lyrics_folders.txt in profile; using " + default_folder);
    return folders;
}

std::unique_ptr<lyric_index> g_index;

class core_lifecycle : public initquit {
public:
    void on_init() override
    {
        g_index = std::make_unique<lyric_index>(log_line);
        g_index->start(load_folder_list());
    }

    void on_quit() override
    {
        if (g_index) {
            g_index->stop();
            g_index.reset();
        }
    }
};

FB2K_SERVICE_FACTORY(core_lifecycle);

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
