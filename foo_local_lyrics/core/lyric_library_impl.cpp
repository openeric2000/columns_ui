#include "pch.h"

#include "lyric_index.h"
#include "lyric_library.h"
#include "lyric_text.h"

// 歌詞庫核心的實作。
// - 啟動時讀資料夾清單、在背景建檔名索引並監看（lyric_index）。
// - 查詢：照 5 條檔名範本算出檔名，歌曲所在資料夾當場列檔比對、中央資料夾查索引，
//   讀檔轉成 UTF-8 回傳。順序：歌曲所在資料夾在前、中央資料夾在後；同一個資料夾裡照範本順序。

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

//! 檔名範本，跟 ESLyric「本機檔案」的設定相同（2026-12-12 從主環境、219、朋友版、筆電版的設定檔抽出來，四份一樣）。
//! 用 fb2k 的標題格式算，`%artist%` 退回哪個欄位這類細節跟 ESLyric 一致（推測，ESLyric 也用 fb2k 標題格式）。
constexpr const char* filename_templates[] = {
    "[%artist% -] [%album% - ][%title%]",
    "[%artist% -][%title%]",
    "%filename_ext%",
    "%filename%",
    "%title%",
};

const std::vector<titleformat_object::ptr>& compiled_templates()
{
    static const std::vector<titleformat_object::ptr> scripts = [] {
        std::vector<titleformat_object::ptr> list;
        for (const auto* text : filename_templates) {
            titleformat_object::ptr script;
            titleformat_compiler::get()->compile_safe(script, text);
            list.push_back(script);
        }
        return list;
    }();
    return scripts;
}

//! 去掉重複的鍵，保留第一次出現的位置（例如沒有演出者時，前兩條範本會算出同一個字串）。
void push_unique_key(std::vector<std::wstring>& keys, std::wstring key)
{
    if (!key.empty() && std::find(keys.begin(), keys.end(), key) == keys.end())
        keys.push_back(std::move(key));
}

//! 曲目的標籤資料：先用 fb2k 快取的，沒有就讀檔。
//! 不在媒體庫、也不在播放清單裡的歌，快取裡可能沒有資料（2026-12-12 Step 6 實測：測試曲在播，
//! 舊寫法的 get_info 還是回 false），只用快取的話標籤範本全部算不出來。
//! 讀檔也失敗（檔案不在）就回空的，範本照樣算：%filename% 這類從路徑來的欄位還是有值。
metadb_info_container::ptr track_info(const metadb_handle_ptr& track, abort_callback& abort)
{
    metadb_info_container::ptr info;
    if (track->get_info_ref(info))
        return info;
    try {
        return track->get_full_info_ref(abort);
    } catch (const exception_aborted&) {
        throw;
    } catch (const std::exception&) {
        return {};
    }
}

std::vector<std::wstring> keys_for_track(const metadb_handle_ptr& track, abort_callback& abort)
{
    const auto info = track_info(track, abort);
    std::vector<std::wstring> keys;
    for (const auto& script : compiled_templates()) {
        pfc::string8 text;
        if (info.is_valid())
            track->format_title_from_external_info(info->info(), nullptr, text, script, nullptr);
        else
            track->format_title(nullptr, text, script, nullptr);
        push_unique_key(keys, normalize_name(to_wide(text.c_str())));
    }
    return keys;
}

//! 沒有曲目時照範本的方括號規則拼：方括號裡的欄位缺了，那一段就省略。
//! %filename_ext%、%filename% 沒有檔名可用，跳過；%title% 缺了也跳過。
std::vector<std::wstring> keys_for_tags(const char* title, const char* artist, const char* album)
{
    const std::wstring t = title ? to_wide(title) : std::wstring();
    const std::wstring a = artist ? to_wide(artist) : std::wstring();
    const std::wstring b = album ? to_wide(album) : std::wstring();
    const std::wstring a_part = a.empty() ? std::wstring() : a + L" -";
    const std::wstring b_part = b.empty() ? std::wstring() : b + L" - ";

    std::vector<std::wstring> keys;
    push_unique_key(keys, normalize_name(a_part + L" " + b_part + t)); // [%artist% -] [%album% - ][%title%]（空白不算，連字號要算）
    push_unique_key(keys, normalize_name(a_part + t)); // [%artist% -][%title%]
    if (!t.empty())
        push_unique_key(keys, normalize_name(t)); // %title%
    return keys;
}

//! 另一組名稱多比的兩種：「演出者 - 標題」「標題」。ESLyric 會拿它整理過的搜尋欄位多比這兩種
//! （2026-12-12 Step 6 實測：去掉括號的 `Test Artist - Paren Song`、`Paren Song` 都找得到，加專輯的不會）。
void push_alt_keys(std::vector<std::wstring>& keys, const char* alt_title, const char* alt_artist)
{
    const std::wstring t = alt_title ? to_wide(alt_title) : std::wstring();
    if (t.empty())
        return;
    const std::wstring a = alt_artist ? to_wide(alt_artist) : std::wstring();
    if (!a.empty())
        push_unique_key(keys, normalize_name(a + L" - " + t));
    push_unique_key(keys, normalize_name(t));
}

//! 歌曲所在資料夾（只有本機或網路路徑的檔案才有；壓縮檔裡的歌沒有）。
std::wstring track_folder(const metadb_handle_ptr& track)
{
    pfc::string8 native;
    if (!filesystem::g_get_native_path(track->get_path(), native))
        return {};
    auto path = to_wide(native.c_str());
    const auto slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return {};
    path.resize(slash);
    return path;
}

//! 當場列歌曲所在資料夾，照 keys 的順序回傳符合的歌詞檔。
std::vector<std::wstring> find_in_folder(const std::wstring& folder, const std::vector<std::wstring>& keys)
{
    std::vector<std::pair<std::wstring, std::wstring>> files; // 正規化檔名, 檔名
    WIN32_FIND_DATAW data{};
    const auto pattern = folder + L"\\*";
    const HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            std::wstring_view stem;
            if (lyric_file_stem(data.cFileName, stem))
                files.emplace_back(normalize_name(stem), data.cFileName);
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }

    std::vector<std::wstring> result;
    for (const auto& key : keys) {
        for (const auto& [file_key, name] : files) {
            if (file_key == key)
                result.push_back(folder + L'\\' + name);
        }
    }
    return result;
}

service_ptr_t<lyric_results_impl> read_results(const std::vector<std::wstring>& paths, abort_callback& abort)
{
    auto results = fb2k::service_new<lyric_results_impl>();
    std::vector<std::wstring> seen;
    std::vector<std::string> seen_texts; // 內容相同的檔只留第一個（ESLyric 也是，Step 6 實測）
    for (const auto& path : paths) {
        abort.check();
        auto key = path;
        CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
        if (std::find(seen.begin(), seen.end(), key) != seen.end())
            continue;
        seen.push_back(std::move(key));

        std::string text;
        if (!read_lyric_file(path, text))
            continue;
        if (std::find(seen_texts.begin(), seen_texts.end(), text) != seen_texts.end())
            continue;
        results->add(pfc::stringcvt::string_utf8_from_wide(path.c_str()).get_ptr(), text.c_str());
        seen_texts.push_back(std::move(text));
    }
    return results;
}

std::vector<std::wstring> central_matches(const std::vector<std::wstring>& keys)
{
    return g_index ? g_index->lookup(keys) : std::vector<std::wstring>();
}

class lyric_library_impl : public lyric_library {
public:
    lyric_results::ptr find_for_track(const metadb_handle_ptr& track, const char* alt_title, const char* alt_artist,
        abort_callback& abort) override
    {
        if (track.is_empty())
            return fb2k::service_new<lyric_results_impl>();

        auto keys = keys_for_track(track, abort);
        push_alt_keys(keys, alt_title, alt_artist);
        std::vector<std::wstring> paths;
        if (const auto folder = track_folder(track); !folder.empty())
            paths = find_in_folder(folder, keys);
        abort.check();
        for (auto& path : central_matches(keys))
            paths.push_back(std::move(path));
        return read_results(paths, abort);
    }

    lyric_results::ptr find_by_tags(
        const char* title, const char* artist, const char* album, abort_callback& abort) override
    {
        abort.check();
        return read_results(central_matches(keys_for_tags(title, artist, album)), abort);
    }
};

FB2K_SERVICE_FACTORY(lyric_library_impl);

} // namespace
} // namespace local_lyrics
