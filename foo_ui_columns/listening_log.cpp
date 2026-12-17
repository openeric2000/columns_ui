#include "pch.h"

#include <shlwapi.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "listening_log.h"
#include "dark_mode_dialog.h"
#include "ng_playlist/ng_playlist.h"
#include "nocturne_cover_decode.h"
#include "nocturne_text.h"

#pragma comment(lib, "shlwapi.lib")

// 公開版（build_columns_ui.ps1 -Public 定義 NOCTURNE_PUBLIC_BUILD）：2.1 起也記聆聽紀錄、播放器上的次數也用新門檻
// （工作區 docs\計畫書\聆聽紀錄與紀錄頁\聆聽紀錄公開版計畫書.md Step 7，取代 2026-11-23「公開版不放」）。
// 只拿掉筆電用的：「筆電的聆聽紀錄」「主環境的次數給筆電」兩段，和開著時每 10 秒看筆電的檢查（start_laptop_watch）。
// 公開版沒有筆電版，沒有 laptop-merge.json、main-counts.jsonl 這些本來就不會動，拿掉是少一份程式和字串。
// 次數表的資料結構（MainCounts、Lookup 的 from_main）兩邊共用：公開版 main_counts 一直是空的，筆電那條分支走不到。

// 聆聽紀錄（2026-11-23，工作區 docs\計畫書\聆聽紀錄計畫書.md 的 Step 2、Step 3）
//
// 自己記每一次播放，不靠 foo_playcount／foo_enhanced_playcount：
// - fb2k 主程式「算一次播放」的門檻固定是 60 秒（SDK play_callback.h 的 playback_statistics_collector），
//   兩個統計元件都只是收這個通知，改不了。使用者要「聽一半或滿 4 分鐘」，所以這裡記下每次實際聽了幾秒，
//   門檻交給聆聽紀錄面板（網頁）判斷，之後想改門檻，記過的紀錄也能照新規則重算。
// - 每播完一首（換歌、停止、關 fb2k）在 profile\nocturne-stats\plays-年.jsonl 加一行：
//   {"t":開始時間（UTC 毫秒）,"e":結束時間（2026-11-23 起才有）,"p":路徑,"s":子音軌,"len":歌長秒,"sec":實際聽了幾秒,"ti":歌名,"ar":藝人,"al":專輯,"img":封面縮圖}
//   只往後加、不改寫；聽不到 5 秒的不記（多半是在選歌）。fb2k 當掉最多少掉正在播的那一首。
// - 實際聽了幾秒：fb2k 播放中每秒呼叫一次 on_playback_time，數這個就好。暫停時不會呼叫；往後拖動不會讓它變多。
// - 封面縮圖：網頁讀不到每首歌的封面，所以開始播一首時在背景取封面、裁成正方形縮成 200×200 JPEG，
//   存到 profile\webview\default\thumbs\（網頁直接 <img> 引用）。檔名＝封面內容的雜湊，同一張封面只存一次。
//   另存一張 600×600 到 thumbs-l\（同檔名）給總覽磚塊和詳細頁大圖；原圖比 600 小就照原尺寸。
// - 舊紀錄（Step 3）：第一次啟動時把 foo_enhanced_playcount 已經記下的每次播放時間（%played_times_js%），
//   連同路徑存成 profile\nocturne-stats\history.jsonl，第一行記切換時間。enhanced 照標籤對紀錄，之後改標籤就讀不到了，
//   所以趁現在照路徑存一份固定的。已經有這個檔就不再做。
// - 給瀏覽器讀的檔（2026-11-23 使用者決定統計頁不放進 fb2k，直接用瀏覽器開 webview\default\stats.html）：
//   瀏覽器直接開本機檔案時網頁不能讀 .jsonl，只能用 <script> 載入 .js，所以每個 .jsonl 旁邊有一份同名 .js，
//   每一行包成函式呼叫：plays-年.js 是 NS_PLAY({…});、history.js 是 NS_HISTORY({…});。
//   往 .jsonl 加一行時同時加到 .js；fb2k 啟動時在背景整份重建一次（兩邊沒同步、或舊資料還沒有 .js 時補齊）。
//   另外兩個小檔：library.js（曲庫總首數、媒體庫根目錄、各資料夾首數，啟動時與媒體庫有增減時寫）、now.js（正在播放，換歌、暫停、停止時寫）。
//   .js 都是從 .jsonl 或 fb2k 狀態算出來的，刪掉也沒關係，下次啟動會再產生。
// - 新的播放次數（Step 8）：播放器上看得到的次數改照新門檻算，見下面「新的播放次數」一節與 listening_log.h。
// - 即時送出（2026-11-29，docs\計畫書\筆電聆聽紀錄即時同步計畫書.md Step 2）只在開發分支（筆電用）：
//   release 分支沒有 app_update.cpp（主環境沒有啟動器，不送紀錄），這裡只有 Step 3 的 10 秒檢查。

namespace cui::listening_log {

namespace {

constexpr uint32_t min_listened_seconds = 5;
constexpr int thumb_size = 200;
constexpr int thumb_large_size = 600;     // 總覽磚塊、詳細頁大圖用：200 放大會糊（2026-11-29）
constexpr ULONG thumb_jpeg_quality = 85;

std::wstring widen(const char* text)
{
    return std::wstring(pfc::stringcvt::string_wide_from_utf8(text).get_ptr());
}

std::string narrow(const wchar_t* text)
{
    return std::string(pfc::stringcvt::string_utf8_from_wide(text).get_ptr());
}

const std::wstring& profile_dir()
{
    static const auto path = [] {
        const pfc::string8 native = ::filesystem::g_get_native_path(core_api::get_profile_path());
        return widen(native.c_str());
    }();
    return path;
}

std::wstring stats_dir()
{
    return profile_dir() + L"\\nocturne-stats";
}

std::wstring thumbs_dir()
{
    return profile_dir() + L"\\webview\\default\\thumbs";
}

std::wstring thumbs_large_dir()
{
    return profile_dir() + L"\\webview\\default\\thumbs-l";
}

int64_t now_unix_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch())
        .count();
}

uint64_t fnv1a(const void* data, size_t size, uint64_t hash = 14695981039346656037ull)
{
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

void append_json_string(std::string& out, std::string_view text)
{
    out += '"';
    for (const char ch : text) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20)
                out += fmt::format("\\u{:04x}", c);
            else
                out += ch;
        }
    }
    out += '"';
}

// 路徑一律存成 Windows 路徑（E:\音樂\…）；不是本機檔案（網路串流等）就原樣
std::string native_path(const metadb_handle_ptr& track)
{
    pfc::string8 out;
    if (!::filesystem::g_get_native_path(track->get_path(), out))
        out = track->get_path();
    return std::string(out.c_str());
}

// titleformat 腳本：第一次用到才編譯，之後共用同一份（2026-12-01，原本換歌時每個欄位都重編一次）。
// 只當 static 用；編好的腳本可以在任何執行緒拿來 format
class Script {
public:
    explicit Script(const char* source) : m_source(source) {}

    std::string format(metadb_handle* handle)
    {
        std::call_once(m_compiled, [this] { titleformat_compiler::get()->compile_safe(m_object, m_source); });
        pfc::string8 text;
        handle->format_title(nullptr, text, m_object, nullptr);
        return std::string(text.c_str());
    }

private:
    const char* m_source;
    std::once_flag m_compiled;
    titleformat_object::ptr m_object;
};

// 腳本用 $char(1) 分開幾個欄位（歌名、藝人、專輯裡不會有這個字元）：切成 count 個，不足補空字串、多的丟掉
std::vector<std::string> split_fields(std::string_view text, size_t count)
{
    std::vector<std::string> out(1);
    for (const char ch : text) {
        if (ch != '\x01')
            out.back() += ch;
        else if (out.size() < count)
            out.emplace_back();
        else
            break;
    }
    out.resize(count);
    return out;
}

struct TrackMeta {
    std::string title;
    std::string artist;
    std::string album;
};

// 歌名、藝人、專輯：一個腳本一次取（換歌時開始、結束各取一次）
TrackMeta track_meta(const metadb_handle_ptr& track)
{
    static Script script("[%title%]$char(1)[%artist%]$char(1)[%album%]");
    auto fields = split_fields(script.format(track.get_ptr()), 3);
    return {std::move(fields[0]), std::move(fields[1]), std::move(fields[2])};
}

// 開始時間落在本地時間的哪一年（plays-年.jsonl 照這個分檔）
int local_year(int64_t unix_ms)
{
    const auto seconds = static_cast<time_t>(unix_ms / 1000);
    tm local{};
    localtime_s(&local, &seconds);
    return local.tm_year + 1900;
}

// 播放紀錄檔：plays-年（這台記的）、laptop-plays-年（主環境併進來的筆電播放，見「筆電的聆聽紀錄」）。副檔名另外看
bool is_own_plays_file(std::wstring_view name)
{
    return name.starts_with(L"plays-");
}

bool is_plays_file(std::wstring_view name)
{
    return is_own_plays_file(name) || name.starts_with(L"laptop-plays-");
}

// 所有紀錄檔的寫入共用一把鎖，背景執行緒與關 fb2k 時的同步寫入不會交錯
std::mutex file_mutex;

void append_raw(const std::wstring& path, const std::string& text)
{
    const auto file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    DWORD written{};
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
}

// 整份寫好再換上（先寫暫存檔再改名），瀏覽器不會讀到寫一半的檔
bool write_file_atomic(const std::wstring& path, const std::string& text)
{
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ignored);
    wchar_t suffix[32];
    std::swprintf(suffix, std::size(suffix), L".%lu.tmp", GetCurrentThreadId());
    const auto temp_path = path + suffix;
    const auto file
        = CreateFileW(temp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD written{};
    const auto ok
        = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
    CloseHandle(file);
    if (!ok || !MoveFileExW(temp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp_path.c_str());
        return false;
    }
    return true;
}

// 讀整個檔（UTF-8）；沒有或太大傳回空字串
std::string read_file(const std::wstring& path)
{
    const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    LARGE_INTEGER size{};
    std::string data;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < 512ll * 1024 * 1024) {
        data.resize(static_cast<size_t>(size.QuadPart));
        DWORD read{};
        if (!ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr))
            read = 0;
        data.resize(read);
    }
    CloseHandle(file);
    return data;
}

template <class Callback>
void for_each_line(const std::string& data, Callback&& callback)
{
    size_t begin = 0;
    while (begin < data.size()) {
        auto end = data.find('\n', begin);
        if (end == std::string::npos)
            end = data.size();
        std::string_view line(data.data() + begin, end - begin);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        // 只收完整的一行（fb2k 當掉時最後一行可能只寫了一半）
        if (line.size() >= 2 && line.front() == '{' && line.back() == '}')
            callback(line);
        begin = end + 1;
    }
}

// .jsonl 旁邊給瀏覽器讀的 .js：路徑與每一行要包的函式名稱。不是聆聽紀錄的 .jsonl 傳回空的
struct JsMirror {
    std::wstring path;
    std::string callback;
};

std::optional<JsMirror> js_mirror(const std::wstring& jsonl_path)
{
    std::filesystem::path path(jsonl_path);
    if (path.extension() != L".jsonl")
        return {};
    const auto stem = path.stem().wstring();
    // laptop-plays-年：筆電的播放（下面「筆電的聆聽紀錄」），格式跟 plays-年 一樣，網頁用同一個函式收
    // thumbs-latest：後補的封面（下面「後補的封面」），NS_THUMB(…)
    std::string callback = stem == L"history" ? "NS_HISTORY"
        : is_plays_file(stem)                 ? "NS_PLAY"
        : stem == L"thumbs-latest"            ? "NS_THUMB"
                                              : "";
    if (callback.empty())
        return {};
    path.replace_extension(L".js");
    return JsMirror{path.wstring(), std::move(callback)};
}

// 把一行加到檔案尾端（UTF-8，換行 \n），旁邊的 .js 也加同一行
void append_line(const std::wstring& path, const std::string& line)
{
    std::scoped_lock lock(file_mutex);
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ignored);
    append_raw(path, line + "\n");
    if (const auto mirror = js_mirror(path))
        append_raw(mirror->path, mirror->callback + "(" + line + ");\n");
}

// 照 .jsonl 整份重建 .js。只收「{ 開頭、} 結尾」的行：fb2k 當掉時最後一行可能只寫了一半，
// 包進 .js 會讓整個檔語法錯誤、瀏覽器整份都不執行
void rebuild_js_mirror(const std::wstring& jsonl_path)
{
    const auto mirror = js_mirror(jsonl_path);
    if (!mirror)
        return;

    std::scoped_lock lock(file_mutex);
    // .jsonl 不見了（例如剛被搬走）就不動 .js；空的 .jsonl 照舊寫成空的 .js
    if (GetFileAttributesW(jsonl_path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return;
    const auto data = read_file(jsonl_path);
    std::string out;
    out.reserve(data.size() + data.size() / 8);
    for_each_line(data, [&](std::string_view line) {
        out += mirror->callback;
        out += '(';
        out += line;
        out += ");\n";
    });
    write_file_atomic(mirror->path, out);
}

void rebuild_all_js_mirrors()
{
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(stats_dir(), error)) {
        if (core_api::is_shutting_down())
            return;
        if (entry.is_regular_file(error) && entry.path().extension() == L".jsonl")
            rebuild_js_mirror(entry.path().wstring());
    }
}

// now.js：正在播放（NS_NOW({…}) 或 NS_NOW(null)）。在背景寫；連續觸發時舊的比新的晚寫完就略過，畫面不會倒退
std::mutex now_mutex;
uint64_t now_written{};
std::atomic<uint64_t> now_generation{};

void write_now(std::string body, bool sync)
{
    const auto generation = ++now_generation;
    auto job = [generation, body = std::move(body)] {
        std::scoped_lock lock(now_mutex);
        if (generation < now_written)
            return;
        now_written = generation;
        write_file_atomic(stats_dir() + L"\\now.js", "NS_NOW(" + body + ");\n");
    };
    if (sync)
        job();
    else
        std::thread(std::move(job)).detach();
}

// ---------- 封面縮圖 ----------

bool ensure_gdiplus()
{
    // 自己握一份 GDI+ 的啟動計數，用到進程結束
    static const bool ok = [] {
        ULONG_PTR token{};
        const Gdiplus::GdiplusStartupInput input;
        return Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
    }();
    return ok;
}

bool jpeg_encoder(CLSID& clsid)
{
    UINT count{};
    UINT size{};
    if (Gdiplus::GetImageEncodersSize(&count, &size) != Gdiplus::Ok || size == 0)
        return false;
    std::vector<BYTE> buffer(size);
    auto* encoders = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
    if (Gdiplus::GetImageEncoders(count, size, encoders) != Gdiplus::Ok)
        return false;
    for (UINT i = 0; i < count; ++i) {
        if (wcscmp(encoders[i].MimeType, L"image/jpeg") == 0) {
            clsid = encoders[i].Clsid;
            return true;
        }
    }
    return false;
}

// 裁中間的正方形（同網頁的 background-size:cover）縮成 size×size 存成 JPEG。
// 先存暫存檔再改名，網頁不會讀到寫到一半的圖；暫存檔名帶執行緒編號，兩首同封面的歌同時做也不會互搶
bool save_square_jpeg(Gdiplus::Bitmap& source, const CLSID& jpeg, int size, const std::wstring& final_path)
{
    const auto width = static_cast<int>(source.GetWidth());
    const auto height = static_cast<int>(source.GetHeight());
    const int side = std::min(width, height);
    const int crop_x = (width - side) / 2;
    const int crop_y = (height - side) / 2;

    Gdiplus::Bitmap result(size, size, PixelFormat24bppRGB);
    {
        Gdiplus::Graphics graphics(&result);
        graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        graphics.Clear(Gdiplus::Color(255, 24, 24, 24));
        Gdiplus::ImageAttributes attributes;
        attributes.SetWrapMode(Gdiplus::WrapModeTileFlipXY);      // 邊緣不要混進透明的黑邊
        graphics.DrawImage(&source, Gdiplus::Rect(0, 0, size, size), crop_x, crop_y, side, side,
            Gdiplus::UnitPixel, &attributes);
    }

    Gdiplus::EncoderParameters parameters{};
    ULONG quality = thumb_jpeg_quality;
    parameters.Count = 1;
    parameters.Parameter[0].Guid = Gdiplus::EncoderQuality;
    parameters.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
    parameters.Parameter[0].NumberOfValues = 1;
    parameters.Parameter[0].Value = &quality;

    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(final_path).parent_path(), ignored);
    wchar_t temp_suffix[32];
    std::swprintf(temp_suffix, std::size(temp_suffix), L".%lu.tmp", GetCurrentThreadId());
    const auto temp_path = final_path + temp_suffix;
    if (result.Save(temp_path.c_str(), &jpeg, &parameters) != Gdiplus::Ok
        || !MoveFileExW(temp_path.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp_path.c_str());
        return std::filesystem::exists(final_path, ignored);
    }
    return true;
}

// 取封面、存縮圖，回傳檔名（不含副檔名）；沒封面或失敗回空字串。已經存過同一張就直接回傳檔名
std::string make_thumb(const metadb_handle_ptr& track)
{
    try {
        album_art_data_ptr data;
        abort_callback_dummy abort;
        {
            pfc::list_single_ref_t<metadb_handle_ptr> items(track);
            pfc::list_single_ref_t<GUID> ids(album_art_ids::cover_front);
            const auto instance = album_art_manager_v2::get()->open(items, ids, abort);
            if (!instance->query(album_art_ids::cover_front, data, abort) || !data.is_valid() || data->get_size() == 0)
                return {};
        }

        const auto hash = fnv1a(data->get_ptr(), data->get_size());
        const auto key = fmt::format("{:016x}", hash);
        const auto file_name = widen(key.c_str()) + L".jpg";
        const auto small_path = thumbs_dir() + L"\\" + file_name;
        const auto large_path = thumbs_large_dir() + L"\\" + file_name;
        std::error_code ignored;
        const bool has_small = std::filesystem::exists(small_path, ignored);
        const bool has_large = std::filesystem::exists(large_path, ignored);
        if (has_small && has_large)
            return key;
        const auto fallback = has_small ? key : std::string{};

        if (!ensure_gdiplus())
            return fallback;

        // GDI+ 讀不了的（WebP）改用 WIC，見 nocturne_cover_decode.h（2026-12-17：WebP 封面的歌在紀錄頁一直沒有縮圖）
        const auto source = nocturne_cover::decode(data->get_ptr(), data->get_size());
        const auto width = source.width();
        const auto height = source.height();
        if (!source || width <= 0 || height <= 0)
            return fallback;

        CLSID jpeg{};
        if (!jpeg_encoder(jpeg))
            return fallback;

        // 已經有小的（大縮圖這版之前播過的歌）只補大的；大的失敗不影響回傳，網頁會退回小的
        if (!has_small && !save_square_jpeg(*source.get(), jpeg, thumb_size, small_path))
            return {};
        // 原圖不到 600 就照原尺寸存，不硬放大
        if (!has_large)
            save_square_jpeg(*source.get(), jpeg, std::min(thumb_large_size, std::min(width, height)), large_path);
        return key;
    } catch (const std::exception&) {
        return {};
    }
}

// ---------- 新的播放次數（Step 8） ----------
// baseline.jsonl：第一次啟動（還沒有這個檔）時照路徑存下媒體庫每首的 foo_playcount 次數與最後播放，第一行記切換時間：
//   {"switch":UTC 毫秒,"source":"foo_playcount"}
//   {"p":路徑,"s":子音軌,"n":次數,"lp":"YYYY-MM-DD HH:MM:SS"}
// 新次數＝快照次數＋切換之後照新門檻算到的次數。切換之後的播放在啟動時從 plays-年.jsonl 讀一次（t ≥ 切換時間的），
// 之後播放中過了門檻就即時加一。切換時間是第一次裝上這版 DLL 的那一刻，在那之前的播放已經算在 foo_playcount 的次數裡。
// 快照裡沒有的歌（之後才加進媒體庫、搬過檔、媒體庫外的檔）：起點＝foo_playcount 現在的次數扣掉切換之後照 60 秒規則算的次數。
//   新加的歌兩者相等，起點是 0；搬過檔的 foo_playcount 照標籤對、次數還在，起點就是搬之前的次數。
// 為什麼要快照：foo_playcount 照標籤對紀錄，之後改標籤次數就接不上；快照照路徑存，跟聆聽紀錄一樣不怕改標籤。

struct Counts {
    bool in_baseline{};
    uint32_t base{};          // 快照的次數
    std::string base_last;    // 快照的最後播放（foo_playcount 的寫法）
    uint32_t added{};         // 切換之後照新門檻算到的次數
    uint32_t old_rule{};      // 切換之後照 60 秒規則會算的次數（只給快照裡沒有的歌算起點用）
    int64_t last_ms{};        // 切換之後最後一次算數的那次播放：播放中是開始時間，播完改成結束時間
    double listened{};        // 切換之後實際聽的秒數（含沒到門檻的）
};

std::shared_mutex counts_mutex;
// 每次拿 counts_mutex 的寫入鎖改東西就加一（lookup 的快取靠它知道要重查，見 lookup）。
// 跟下面的 counts_generation 分開：那個只在次數變了才加，主環境靠它決定要不要重寫給筆電的表；這個連聽的秒數每秒更新都加
std::atomic<uint64_t> lookup_generation{};
// counts_mutex 的寫入鎖：放開前把 lookup_generation 加一。改 counts、live_key、live_listened、main_counts、counts_loaded 一律用它
struct CountsWriteLock {
    std::unique_lock<std::shared_mutex> lock{counts_mutex};
    ~CountsWriteLock() { ++lookup_generation; }
};
std::unordered_map<std::string, Counts> counts;   // 鍵：路徑|子音軌
bool counts_loaded{};                             // 以上兩個都受 counts_mutex 保護
// 次數表每變一次加一（主環境輸出給筆電的次數表看它決定要不要重寫，見「主環境的次數給筆電」）
std::atomic<uint64_t> counts_generation{1};

// 筆電用：主環境輸出的次數表（main-counts.jsonl，筆電的啟動器下載的）。有這份表時，播放器上的次數改成
// 「主環境的值＋主環境還沒收到的筆電播放」。鍵：音樂資料夾底下的相對路徑（小寫）|子音軌
struct MainRow {
    uint32_t n{};
    std::string lp;
    double sec{};
};
struct MainCounts {
    int64_t up_to{};          // 主環境已經併到筆電的哪一筆（開始時間）：筆電只加比這晚的
    std::string root_name;    // 音樂資料夾的名字（「音樂」），筆電的路徑從這一層之後比對
    std::unordered_map<std::string, MainRow> rows;
};
std::shared_ptr<const MainCounts> main_counts;   // 受 counts_mutex 保護；沒有表＝照筆電自己的算

// 正在播的這一次已經聽的秒數（播完才加進 Counts::listened）。live_key 受 counts_mutex 保護
// 2026-11-23：次數在播放中過門檻就加一，秒數卻要等播完才加，資訊卡會出現「累計聽了 不到 1 分鐘」；
// 累計聆聽時間查的是正在播的這首時，把這一次已經聽的秒數也算進去
// live_listened（2026-12-01 改 atomic）：每秒更新那次不取寫入鎖，存完自己把 lookup_generation 加一（見 on_playback_time）；
// 換歌、播完清成 0 時照舊在寫入鎖裡跟 live_key、次數表一起改，查的人（拿讀取鎖）不會看到算兩次的瞬間
std::string live_key;
std::atomic<double> live_listened{};

void clear_live()
{
    CountsWriteLock lock;
    live_key.clear();
    live_listened = 0;
}

std::string count_key(const std::string& path, int64_t subsong)
{
    return path + "|" + std::to_string(subsong);
}

std::string count_key(const metadb_handle_ptr& track)
{
    return count_key(native_path(track), track->get_subsong_index());
}

// fb2k 原本的規則（foo_playcount 收的通知）：播到 60 秒，比 60 秒短的歌播到倒數 1 秒
bool old_rule_counted(double length, uint32_t listened)
{
    const auto at = length > 0 && length < 60.0 ? std::max(1.0, length - 1.0) : 60.0;
    return listened >= at;
}

bool new_rule_counted(double length, uint32_t listened)
{
    if (length <= 0)
        return false;
    if (length >= 30.0)
        return listened >= std::min(length / 2.0, 240.0);
    return listened >= std::floor(length) - 1.0;
}

std::string format_local_time(int64_t unix_ms)
{
    const auto seconds = static_cast<time_t>(unix_ms / 1000);
    tm local{};
    localtime_s(&local, &seconds);
    return fmt::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
        local.tm_hour, local.tm_min, local.tm_sec);
}

// foo_playcount 的 %last_played%、%play_count% 現值（快照裡沒有的歌用）
std::string live_last_played(metadb_handle* handle)
{
    static Script script("[%last_played%]");
    return script.format(handle);
}

uint32_t live_play_count(metadb_handle* handle)
{
    static Script script("[%play_count%]");
    return static_cast<uint32_t>(std::strtoul(script.format(handle).c_str(), nullptr, 10));
}

// 從我們自己寫的一行 JSON 取值。key 帶引號與冒號（"\"p\":"），字串裡的引號都有跳脫，不會誤配到值裡面
std::optional<std::string> json_string(std::string_view line, std::string_view key)
{
    const auto at = line.find(key);
    if (at == std::string_view::npos)
        return {};
    auto i = at + key.size();
    if (i >= line.size() || line[i] != '"')
        return {};
    std::string out;
    for (++i; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"')
            return out;
        if (ch != '\\') {
            out += ch;
            continue;
        }
        if (++i >= line.size())
            return {};
        switch (line[i]) {
        case 'n':
            out += '\n';
            break;
        case 'r':
            out += '\r';
            break;
        case 't':
            out += '\t';
            break;
        case 'u': {
            // 我們只會把控制字元寫成 \u00XX；其他的照 UTF-8 原樣寫
            if (i + 4 >= line.size())
                return {};
            const auto code = std::strtoul(std::string(line.substr(i + 1, 4)).c_str(), nullptr, 16);
            if (code < 0x80)
                out += static_cast<char>(code);
            i += 4;
            break;
        }
        default:
            out += line[i];
        }
    }
    return {};
}

std::optional<double> json_number(std::string_view line, std::string_view key)
{
    const auto at = line.find(key);
    if (at == std::string_view::npos)
        return {};
    const std::string rest(line.substr(at + key.size(), 32));
    char* end{};
    const auto value = std::strtod(rest.c_str(), &end);
    if (end == rest.c_str())
        return {};
    return value;
}

// ---------- 搬檔自動接回（2026-11-24） ----------
// 統計頁和新的播放次數都用「路徑＋子音軌」認歌，檔案搬家、資料夾改名以後舊紀錄就接不上新檔（使用者：不要每次都手動接）。
// 這裡在兩個時機自動把紀錄裡的舊路徑換成新路徑：
// - fb2k 啟動時：紀錄裡的路徑不在媒體庫、磁碟上也找不到，就到整個媒體庫找新位置（處理 fb2k 關著時搬的檔）。
// - 執行中：媒體庫移除了有紀錄的歌、又有新檔加進來（檔案總管搬檔，fb2k 看到的就是移除＋新增），停 3 秒沒有新變動再比對。
//   待接的紀錄留 5 分鐘、新加的候選留 10 分鐘；啟動時沒接的待接留 10 分鐘，等 fb2k 啟動後重新掃描到的新檔
//   （啟動那輪比完之前就加進來的新檔也先收著，比完馬上一起比）。
// 怎麼判斷是同一首（照 2026-11-24 主環境 97 個斷掉的路徑實測訂的，2026-12-14 整批搬移接錯 89 個路徑後改，
// docs\計畫書\聆聽紀錄與紀錄頁\搬檔接回不再接錯計畫書.md）：
// 1. 檔名一樣（不分大小寫）、子音軌一樣、歌長差 1 秒內，候選自己沒有任何紀錄。
// 2. 對不到同檔名的才比歌名＋藝人一樣、歌長差 1 秒內，候選自己沒有任何紀錄（例如 04. Crow Song.wav 改成 01.）。
// 每一組配得上的再看資料夾（去掉「01. 」這種編號）：從最後一層往上連續幾層同名，或只差最後一層改名（上一層一樣）。
// 分把握：同名 2 層以上或只差最後一層改名的同檔名，啟動那輪就接；同名 1 層（或比歌名＋藝人時同名 1 層以上）
// 執行中停 3 秒就接；資料夾一層都對不上的，等待接的紀錄快到期那次才接（那時自己的檔多半已經到了、先被配走）。
// 整輪一起排：分數高的先配（同檔名高於歌名＋藝人，同名層數多的高），每個候選只給一筆；同分分不出來的紀錄和候選都不動。
// 接回時把每個紀錄檔裡的舊路徑（JSON 字串）整串換成新路徑，其他內容一個字都不動，
// 每一組記進 nocturne-stats\relink.jsonl（時間、舊路徑、新路徑、規則；快到期才接的規則是 name-late／tags-late），
// 要還原就照它反過來換。

struct RecordInfo {
    std::string title;
    std::string artist;
    double length{};
};

std::mutex relink_mutex;
std::unordered_map<std::string, RecordInfo> recorded;   // 有任何紀錄的歌，鍵：路徑|子音軌（受 relink_mutex 保護）
std::atomic<bool> relink_ready{};                       // 啟動時的比對做完才開始收媒體庫通知

// 後補的封面（2026-12-08，見下面「後補的封面」一節）：路徑 → 最新的封面縮圖。搬檔接回時跟著換路徑，所以宣告在這裡
// 解碼版本：1 = GDI+ 讀不了改用 WIC（2026-12-17，WebP 封面）。舊版記成沒封面的歌，版本比這個舊就再讀一次
constexpr int64_t latest_decode_version = 1;

struct LatestThumb {
    std::string img;       // 縮圖檔名；"" 表示這次看還是沒封面
    int64_t subsong{};
    int64_t modified_ms{};  // 做縮圖時音樂檔的修改時間（UTC 毫秒），沒變就不再讀檔
    int64_t decode{};       // 做縮圖時的解碼版本（latest_decode_version），舊紀錄沒有這欄就是 0
};
std::mutex latest_mutex;                                      // 保護下面兩個，也讓補做一次只跑一批
std::unordered_map<std::string, LatestThumb> latest_thumbs;   // 鍵：路徑（原字）
bool latest_loaded{};
void save_latest_locked();

void remember_recorded(const std::string& key, const std::string& title, const std::string& artist, double length)
{
    std::scoped_lock lock(relink_mutex);
    auto& info = recorded[key];
    if (!title.empty())
        info.title = title;
    if (!artist.empty())
        info.artist = artist;
    if (length > 0)
        info.length = length;
}

// 紀錄的來源檔（.jsonl）；接回時要改的還有給瀏覽器讀的 .js 和縮圖對照表。laptop-plays-年 是筆電的播放
bool is_record_source(const std::wstring& name)
{
    return (is_plays_file(name) && name.ends_with(L".jsonl")) || name == L"history.jsonl"
        || name == L"history-lastfm.jsonl" || name == L"baseline.jsonl";
}

bool is_record_file(const std::wstring& name)
{
    return is_record_source(name) || (is_plays_file(name) && name.ends_with(L".js"))
        || name == L"history.js" || name == L"history-lastfm.js" || name == L"history-thumbs.json"
        || name == L"history-thumbs.js" || name == L"thumbs-latest.jsonl" || name == L"thumbs-latest.js";
}

// 字串欄位：DLL 寫的是 "p":"…"，Python 工具寫的 history-lastfm 是 "p": "…"
std::optional<std::string> field_string(std::string_view line, std::string_view name)
{
    const auto key = fmt::format("\"{}\":", name);
    if (auto value = json_string(line, key))
        return value;
    return json_string(line, key + " ");
}

std::string json_quoted(std::string_view text)
{
    std::string out;
    append_json_string(out, text);
    return out;
}

std::string ascii_lower(std::string_view text)
{
    std::string out(text);
    for (auto& ch : out)
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    return out;
}

std::string_view file_name(std::string_view path)
{
    const auto slash = path.find_last_of('\\');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// 路徑裡的資料夾（不含檔名），去掉開頭的「01. 」編號、轉小寫
std::vector<std::string> folder_names(std::string_view path)
{
    std::vector<std::string> out;
    const auto slash = path.find_last_of('\\');
    if (slash == std::string_view::npos)
        return out;
    size_t begin = 0;
    const auto folders = path.substr(0, slash);
    while (begin <= folders.size()) {
        auto end = folders.find('\\', begin);
        if (end == std::string_view::npos)
            end = folders.size();
        auto part = folders.substr(begin, end - begin);
        size_t digits = 0;
        while (digits < part.size() && part[digits] >= '0' && part[digits] <= '9')
            ++digits;
        if (digits > 0 && digits + 1 < part.size() && part[digits] == '.' && part[digits + 1] == ' ')
            part.remove_prefix(digits + 2);
        out.push_back(ascii_lower(part));
        begin = end + 1;
    }
    return out;
}

// 兩串資料夾（folder_names）從最後一層往上數，連續幾層名稱相同
size_t tail_layers(const std::vector<std::string>& left, const std::vector<std::string>& right)
{
    size_t score = 0;
    while (score < left.size() && score < right.size()
        && left[left.size() - 1 - score] == right[right.size() - 1 - score])
        ++score;
    return score;
}

// 只差最後一層資料夾改名：層數一樣、最後一層以外都相同（例如執行中改專輯資料夾名）。
// 上一層至少要有磁碟以外的一層：磁碟根目錄底下的兩個資料夾不算
bool only_last_folder_renamed(const std::vector<std::string>& left, const std::vector<std::string>& right)
{
    return left.size() >= 3 && left.size() == right.size() && left.back() != right.back()
        && std::equal(left.begin(), left.end() - 1, right.begin());
}

bool length_close(double record, double candidate)
{
    return record <= 0 || std::abs(record - candidate) <= 1.0;
}

struct Orphan {
    std::string path;
    int64_t subsong{};
    RecordInfo info;
    int64_t expires_ms{};
};

struct Candidate {
    std::string path;
    int64_t subsong{};
    double length{};
    std::string title;
    std::string artist;
    bool has_records{};
};

struct Relink {
    std::string from;
    std::string to;
    int64_t subsong{};
    const char* rule{};
};

Candidate make_candidate(const metadb_handle_ptr& track, const titleformat_object::ptr& script)
{
    Candidate out{native_path(track), track->get_subsong_index(), track->get_length()};
    pfc::string8 meta;
    track->format_title(nullptr, meta, script, nullptr);
    auto fields = split_fields(meta.c_str(), 2);
    out.title = std::move(fields[0]);
    out.artist = std::move(fields[1]);
    return out;
}

titleformat_object::ptr candidate_script()
{
    titleformat_object::ptr script;
    // 欄位之間用 $char(1) 分開：歌名、藝人裡不會有這個字元
    titleformat_compiler::get()->compile_safe(script, "[%title%]$char(1)[%artist%]");
    return script;
}

// 配對的把握：low 執行中等待接的紀錄快到期才接；high 執行中停 3 秒就接；
// startup 啟動那輪也接（那時媒體庫還是上次關掉時的樣子，fb2k 關著時搬的新檔還不在裡面，能比的只有別處的複本）
enum class Confidence { low, high, startup };
enum class MatchMode { startup, live };

// 低把握的配對：待接的紀錄到期前 15 秒那次比對才接
constexpr int64_t relink_late_lead_ms = 15 * 1000;

struct MatchResult {
    std::vector<Relink> relinks;
    int64_t next_late_ms{};   // 執行中：還有低把握的配對在等，最早一筆該在這個時間（UNIX 毫秒）再比一次；0 表示沒有
};

MatchResult match_orphans(const std::vector<Orphan>& orphans, const std::vector<Candidate>& candidates,
    MatchMode mode, std::vector<Orphan>* unresolved)
{
    std::unordered_map<std::string, std::vector<size_t>> by_name;
    std::unordered_map<std::string, std::vector<size_t>> by_tags;
    for (size_t index = 0; index < candidates.size(); ++index) {
        const auto& candidate = candidates[index];
        by_name[ascii_lower(file_name(candidate.path))].push_back(index);
        if (!candidate.title.empty())
            by_tags[ascii_lower(candidate.title) + '\x01' + ascii_lower(candidate.artist)].push_back(index);
    }

    // 媒體庫還沒重新掃描前，裡面可能留著已經搬走的舊路徑（219 很久沒開時實測到），候選一定要真的在磁碟上
    std::unordered_map<size_t, bool> exists_cache;
    const auto exists = [&](size_t index) {
        const auto [it, inserted] = exists_cache.try_emplace(index, false);
        if (inserted)
            it->second = PathFileExistsW(widen(candidates[index].path.c_str()).c_str()) != FALSE;
        return it->second;
    };

    // 1. 列出每一組配得上的「待接紀錄 × 候選」，給分數和把握。有紀錄的候選不配：
    //    接過去兩首的紀錄就併在一起，分不開（2026-12-14 星街すいせい、安全地帯 6 個路徑就是這樣）
    struct Pairing {
        size_t orphan{};
        size_t candidate{};
        size_t score{};   // 同檔名 1000 起、歌名＋藝人 0 起，再加資料夾同名層數 × 2（只差最後一層改名算 1 層）
        Confidence confidence{};
        bool by_name{};
    };
    std::vector<Pairing> pairs;
    std::unordered_map<size_t, std::vector<std::string>> folders_cache;
    const auto folders_of = [&](size_t index) -> const std::vector<std::string>& {
        const auto [it, inserted] = folders_cache.try_emplace(index);
        if (inserted)
            it->second = folder_names(candidates[index].path);
        return it->second;
    };
    for (size_t orphan_index = 0; orphan_index < orphans.size(); ++orphan_index) {
        const auto& orphan = orphans[orphan_index];
        const auto orphan_folders = folder_names(orphan.path);
        bool named = false;
        if (const auto it = by_name.find(ascii_lower(file_name(orphan.path))); it != by_name.end()) {
            for (const auto index : it->second) {
                const auto& candidate = candidates[index];
                if (candidate.has_records || candidate.subsong != orphan.subsong || candidate.path == orphan.path
                    || !length_close(orphan.info.length, candidate.length) || !exists(index))
                    continue;
                const auto& folders = folders_of(index);
                const auto tail = tail_layers(orphan_folders, folders);
                const bool renamed = tail == 0 && only_last_folder_renamed(orphan_folders, folders);
                auto confidence = Confidence::low;
                if (tail >= 2 || renamed)
                    confidence = Confidence::startup;
                else if (tail == 1)
                    confidence = Confidence::high;
                pairs.push_back({orphan_index, index, 1000 + 2 * tail + (renamed ? 2 : 0), confidence, true});
                named = true;
            }
        }
        if (named || orphan.info.length <= 0 || orphan.info.title.empty())
            continue;
        const auto key = ascii_lower(orphan.info.title) + '\x01' + ascii_lower(orphan.info.artist);
        if (const auto it = by_tags.find(key); it != by_tags.end()) {
            for (const auto index : it->second) {
                const auto& candidate = candidates[index];
                if (candidate.has_records || candidate.subsong != orphan.subsong || candidate.path == orphan.path
                    || std::abs(orphan.info.length - candidate.length) > 1.0 || !exists(index))
                    continue;
                const auto tail = tail_layers(orphan_folders, folders_of(index));
                pairs.push_back(
                    {orphan_index, index, 2 * tail, tail >= 1 ? Confidence::high : Confidence::low, false});
            }
        }
    }

    // 2. 分數高的先配。同一個分數裡，待接的紀錄和候選都只出現一次才配；出現不只一次（分不出來）的，
    //    那幾筆紀錄和候選都不再往低分配，免得被次一等的拿走或拿到次一等的
    std::ranges::stable_sort(pairs, std::ranges::greater{}, &Pairing::score);
    enum class Slot : char { open, taken, blocked };
    std::vector<Slot> orphan_state(orphans.size(), Slot::open);
    std::vector<Slot> candidate_state(candidates.size(), Slot::open);
    const auto is_open = [&](const Pairing& pair) {
        return orphan_state[pair.orphan] == Slot::open && candidate_state[pair.candidate] == Slot::open;
    };
    std::vector<const Pairing*> chosen;
    for (size_t begin = 0; begin < pairs.size();) {
        auto end = begin;
        while (end < pairs.size() && pairs[end].score == pairs[begin].score)
            ++end;
        std::unordered_map<size_t, size_t> orphan_hits;
        std::unordered_map<size_t, size_t> candidate_hits;
        for (auto index = begin; index < end; ++index) {
            if (is_open(pairs[index])) {
                ++orphan_hits[pairs[index].orphan];
                ++candidate_hits[pairs[index].candidate];
            }
        }
        std::vector<const Pairing*> picked;
        std::vector<const Pairing*> tied;
        for (auto index = begin; index < end; ++index) {
            const auto& pair = pairs[index];
            if (is_open(pair))
                (orphan_hits[pair.orphan] == 1 && candidate_hits[pair.candidate] == 1 ? picked : tied).push_back(&pair);
        }
        for (const auto* pair : picked) {
            orphan_state[pair->orphan] = Slot::taken;
            candidate_state[pair->candidate] = Slot::taken;
            chosen.push_back(pair);
        }
        for (const auto* pair : tied) {
            orphan_state[pair->orphan] = Slot::blocked;
            candidate_state[pair->candidate] = Slot::blocked;
        }
        begin = end;
    }

    // 3. 配到的看把握夠不夠現在接：啟動那輪只接 startup；執行中接 high，待接的快到期了才連 low 也接。
    //    還不能接的，候選照樣留給它（上面已經不給別人），快到期那次再比
    const auto now = now_unix_ms();
    MatchResult out;
    std::vector<bool> linked(orphans.size());
    std::unordered_map<std::string, std::string> target_of;   // 同一個舊路徑的每個子音軌要接到同一個新路徑
    for (const auto* pair : chosen) {
        const auto& orphan = orphans[pair->orphan];
        const auto late_at = orphan.expires_ms - relink_late_lead_ms;
        auto needed = Confidence::high;
        if (mode == MatchMode::startup)
            needed = Confidence::startup;
        else if (now >= late_at)
            needed = Confidence::low;
        if (pair->confidence < needed) {
            if (mode == MatchMode::live && (!out.next_late_ms || late_at < out.next_late_ms))
                out.next_late_ms = late_at;
            continue;
        }
        const auto& target = candidates[pair->candidate].path;
        const auto [it, inserted] = target_of.try_emplace(orphan.path, target);
        if (!inserted && it->second != target)
            continue;
        linked[pair->orphan] = true;
        const bool late = pair->confidence == Confidence::low;
        const char* rule = pair->by_name ? (late ? "name-late" : "name") : (late ? "tags-late" : "tags");
        out.relinks.push_back({orphan.path, target, orphan.subsong, rule});
    }
    if (unresolved) {
        for (size_t index = 0; index < orphans.size(); ++index)
            if (!linked[index])
                unresolved->push_back(orphans[index]);
    }
    return out;
}

size_t replace_all(std::string& text, std::string_view from, std::string_view to)
{
    size_t count = 0;
    for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
        ++count;
    }
    return count;
}

// 搬過來的那首：舊路徑的次數併進新路徑
void merge_counts(Counts& into, Counts&& from)
{
    if (from.in_baseline) {
        if (!into.in_baseline || into.base_last < from.base_last)
            into.base_last = std::move(from.base_last);
        into.base = (into.in_baseline ? into.base : 0) + from.base;
        into.in_baseline = true;
    }
    into.added += from.added;
    into.old_rule += from.old_rule;
    into.last_ms = std::max(into.last_ms, from.last_ms);
    into.listened += from.listened;
}

// 在背景執行緒呼叫：改紀錄檔、記 relink.jsonl、換掉記憶體裡的次數表與「有紀錄的歌」
void apply_relinks(const std::vector<Relink>& relinks, const char* when)
{
    if (relinks.empty())
        return;
    // 子音軌不同、同一個檔的只換一次
    std::vector<std::pair<std::string, std::string>> pairs;
    for (const auto& relink : relinks) {
        auto from = json_quoted(relink.from);
        if (std::ranges::none_of(pairs, [&](const auto& pair) { return pair.first == from; }))
            pairs.emplace_back(std::move(from), json_quoted(relink.to));
    }

    size_t replaced = 0;
    {
        // 跟寫新紀錄同一把鎖：改到一半不會有新的一行插進來
        std::scoped_lock lock(file_mutex);
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(stats_dir(), error)) {
            if (!entry.is_regular_file(error) || !is_record_file(entry.path().filename().wstring()))
                continue;
            auto text = read_file(entry.path().wstring());
            size_t changed = 0;
            for (const auto& [from, to] : pairs)
                changed += replace_all(text, from, to);
            if (changed && write_file_atomic(entry.path().wstring(), text))
                replaced += changed;
        }
        std::string log;
        const auto now = now_unix_ms();
        for (const auto& relink : relinks) {
            log += fmt::format("{{\"t\":{},\"from\":", now);
            append_json_string(log, relink.from);
            log += ",\"to\":";
            append_json_string(log, relink.to);
            log += fmt::format(",\"s\":{},\"rule\":\"{}\",\"when\":\"{}\"}}\n", relink.subsong, relink.rule, when);
        }
        append_raw(stats_dir() + L"\\relink.jsonl", log);
    }
    {
        std::scoped_lock lock(relink_mutex);
        for (const auto& relink : relinks) {
            const auto from_key = count_key(relink.from, relink.subsong);
            if (const auto it = recorded.find(from_key); it != recorded.end()) {
                auto info = std::move(it->second);
                recorded.erase(it);
                auto& into = recorded[count_key(relink.to, relink.subsong)];
                if (into.title.empty())
                    into = std::move(info);
            }
        }
    }
    {
        // 後補封面的對照：檔案上面已經跟著換了，記憶體裡讀過的也換，再存一次（補做剛好在跑時存回去的是舊路徑）
        std::scoped_lock lock(latest_mutex);
        if (latest_loaded) {
            bool moved = false;
            for (const auto& relink : relinks) {
                if (auto node = latest_thumbs.extract(relink.from); !node.empty()) {
                    node.key() = relink.to;
                    latest_thumbs.insert(std::move(node));
                    moved = true;
                }
            }
            if (moved)
                save_latest_locked();
        }
    }
    {
        CountsWriteLock lock;
        if (counts_loaded) {
            for (const auto& relink : relinks) {
                if (const auto it = counts.find(count_key(relink.from, relink.subsong)); it != counts.end()) {
                    auto from = std::move(it->second);
                    counts.erase(it);
                    merge_counts(counts[count_key(relink.to, relink.subsong)], std::move(from));
                }
            }
        }
    }
    fb2k::inMainThread([count = relinks.size(), replaced, label = std::string(when)] {
        console::print(fmt::format("Nocturne: relinked {} moved track(s) in listening history ({} replacements, {})",
            count, replaced, label).c_str());
        panels::playlist_view::PlaylistView::s_update_all_items();
    });
}

// 讀全部紀錄檔：有紀錄的歌與紀錄裡的歌名、藝人、歌長
std::unordered_map<std::string, RecordInfo> read_recorded()
{
    std::unordered_map<std::string, RecordInfo> out;
    std::error_code error;
    for (const auto& file : std::filesystem::directory_iterator(stats_dir(), error)) {
        if (!is_record_source(file.path().filename().wstring()))
            continue;
        for_each_line(read_file(file.path().wstring()), [&](std::string_view line) {
            const auto path = field_string(line, "p");
            if (!path || path->empty())
                return;
            auto& info = out[count_key(*path, static_cast<int64_t>(json_number(line, "\"s\":").value_or(0)))];
            if (auto title = field_string(line, "ti"); title && !title->empty())
                info.title = std::move(*title);
            if (auto artist = field_string(line, "ar"); artist && !artist->empty())
                info.artist = std::move(*artist);
            if (const auto length = json_number(line, "\"len\":"); length && *length > 0)
                info.length = *length;
        });
    }
    return out;
}

// 執行中收到的移除／新增（只在主執行緒碰）
std::vector<Orphan> pending_orphans;
std::vector<std::pair<int64_t, Candidate>> recent_added;   // 到期時間、新加進來的歌
uint64_t relink_generation{};
int64_t late_check_at{};   // 已經排好的「快到期」比對時間（UNIX 毫秒），0 表示沒排

void schedule_late_relink(int64_t at);

void run_live_relink()
{
    const auto now = now_unix_ms();
    std::erase_if(recent_added, [&](const auto& item) { return item.first < now; });
    // 從媒體庫拿掉、檔案還在的（例如改了媒體庫資料夾）不是搬家
    std::erase_if(pending_orphans, [&](const Orphan& orphan) {
        return orphan.expires_ms < now || PathFileExistsW(widen(orphan.path.c_str()).c_str());
    });
    if (pending_orphans.empty() || recent_added.empty())
        return;

    std::vector<Candidate> candidates;
    candidates.reserve(recent_added.size());
    {
        std::scoped_lock lock(relink_mutex);
        for (const auto& [expires, candidate] : recent_added) {
            candidates.push_back(candidate);
            candidates.back().has_records = recorded.contains(count_key(candidate.path, candidate.subsong));
        }
    }
    auto result = match_orphans(pending_orphans, candidates, MatchMode::live, nullptr);
    if (result.next_late_ms)
        schedule_late_relink(result.next_late_ms);
    auto relinks = std::move(result.relinks);
    if (relinks.empty())
        return;
    std::erase_if(pending_orphans, [&](const Orphan& orphan) {
        return std::ranges::any_of(relinks, [&](const Relink& r) { return r.from == orphan.path && r.subsong == orphan.subsong; });
    });
    std::erase_if(recent_added, [&](const auto& item) {
        return std::ranges::any_of(relinks, [&](const Relink& r) { return r.to == item.second.path && r.subsong == item.second.subsong; });
    });
    std::thread([relinks = std::move(relinks)] { apply_relinks(relinks, "live"); }).detach();
}

// 移除和新增常常分好幾批來：停 3 秒沒有新的通知再比對
void schedule_live_relink()
{
    const auto generation = ++relink_generation;
    std::thread([generation] {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        fb2k::inMainThread([generation] {
            if (generation == relink_generation && !core_api::is_shutting_down())
                run_live_relink();
        });
    }).detach();
}

// 低把握的配對：在待接的紀錄快到期時再比一次（平常只有收到媒體庫通知才比）。
// 只留最早的一次，那次比完會再排下一筆；被更早的取代、晚一點醒來的那次多比一次也沒關係
void schedule_late_relink(int64_t at)
{
    if (late_check_at && late_check_at <= at)
        return;
    late_check_at = at;
    std::thread([at] {
        // 一次睡到底會卡住關閉中的 fb2k，分段睡
        while (now_unix_ms() < at && !core_api::is_shutting_down())
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        fb2k::inMainThread([at] {
            if (core_api::is_shutting_down())
                return;
            if (late_check_at == at)
                late_check_at = 0;
            run_live_relink();
        });
    }).detach();
}

// ---------- 後補的封面（2026-12-08，docs\計畫書\聆聽紀錄與紀錄頁\紀錄頁回來時補捲數字與後補封面計畫書.md Step 4） ----------
// 播放紀錄的 img 是播的當下寫死的：那時還沒封面、之後才補嵌封面的歌，紀錄頁一直是空的，要再聽一次才換上（使用者 2026-12-08）；
// 換過更大張封面的也一直是舊的。所以另外記一份「路徑 → 最新的封面縮圖」，紀錄頁有就用它，播放紀錄本身不動：
//   thumbs-latest.jsonl  {"p":路徑,"s":子音軌,"img":縮圖檔名（"" 表示還是沒封面）,"m":音樂檔修改時間（UTC 毫秒）}
//   旁邊同樣有給瀏覽器讀的 thumbs-latest.js（NS_THUMB(…)）；搬檔接回時路徑跟著換（is_record_file、apply_relinks）。
// 什麼時候補：
// - 啟動時（背景，接回搬走的檔之後）：自記的播放裡沒封面的、舊紀錄對照（history-thumbs.json）裡沒封面的、這份裡已經有的，
//   音樂檔修改時間跟上次記的不一樣才重做（沒變的只看一下檔案時間，不讀檔）
// - 執行中：媒體庫通知有紀錄的歌改了，而且音樂檔是最近 10 分鐘內改的（補封面是嵌進檔案存檔；
//   播放次數這類不寫檔的變動也會通知，看修改時間擋掉），修改時間跟上次記的不一樣就重做

constexpr int64_t latest_recent_ms = 10 * 60 * 1000;

std::wstring latest_path()
{
    return stats_dir() + L"\\thumbs-latest.jsonl";
}

std::optional<int64_t> file_modified_ms(const std::string& path)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(widen(path.c_str()).c_str(), GetFileExInfoStandard, &data))
        return {};
    const auto ticks = (static_cast<int64_t>(data.ftLastWriteTime.dwHighDateTime) << 32)
        | data.ftLastWriteTime.dwLowDateTime;
    // FILETIME 是 1601 年起的 100 奈秒；換成 UNIX 毫秒（JSON 數字放得下，FILETIME 本身超過 double 的精確範圍）
    return (ticks - 116444736000000000ll) / 10000;
}

// 呼叫端持有 latest_mutex
void load_latest_locked()
{
    if (latest_loaded)
        return;
    latest_loaded = true;
    for_each_line(read_file(latest_path()), [](std::string_view line) {
        auto path = json_string(line, "\"p\":");
        if (!path || path->empty())
            return;
        auto& entry = latest_thumbs[std::move(*path)];
        entry.img = json_string(line, "\"img\":").value_or("");
        entry.subsong = static_cast<int64_t>(json_number(line, "\"s\":").value_or(0));
        entry.modified_ms = static_cast<int64_t>(json_number(line, "\"m\":").value_or(0));
        entry.decode = static_cast<int64_t>(json_number(line, "\"d\":").value_or(0));
    });
}

// 呼叫端持有 latest_mutex。整份重寫（幾百到一兩千行），照路徑排序，內容沒變就不寫
void save_latest_locked()
{
    std::vector<const std::pair<const std::string, LatestThumb>*> rows;
    rows.reserve(latest_thumbs.size());
    for (const auto& row : latest_thumbs)
        rows.push_back(&row);
    std::ranges::sort(rows, {}, [](const auto* row) -> const std::string& { return row->first; });
    std::string text;
    for (const auto* row : rows) {
        text += "{\"p\":";
        append_json_string(text, row->first);
        text += fmt::format(",\"s\":{},\"img\":", row->second.subsong);
        append_json_string(text, row->second.img);
        text += fmt::format(",\"m\":{},\"d\":{}}}\n", row->second.modified_ms, row->second.decode);
    }
    {
        std::scoped_lock lock(file_mutex);
        if (read_file(latest_path()) == text || !write_file_atomic(latest_path(), text))
            return;
    }
    rebuild_js_mirror(latest_path());
}

std::string make_thumb_for_path(const std::string& path, int64_t subsong)
{
    pfc::string8 canonical;
    ::filesystem::g_get_canonical_path(path.c_str(), canonical);
    return make_thumb(metadb::get()->handle_create(canonical, static_cast<t_uint32>(subsong)));
}

// 補做一批（背景執行緒）。recent_only：執行中的通知，只看最近改過的檔
void refresh_latest(const std::vector<std::pair<std::string, int64_t>>& targets, bool recent_only)
{
    std::scoped_lock lock(latest_mutex);
    load_latest_locked();
    const auto now = now_unix_ms();
    size_t made = 0;
    size_t found = 0;
    bool changed = false;
    for (const auto& [path, subsong] : targets) {
        if (core_api::is_shutting_down())
            return;
        const auto modified = file_modified_ms(path);
        if (!modified || (recent_only && now - *modified > latest_recent_ms))
            continue;
        // 檔案沒改過就跳過；但舊版解碼記成沒封面的，再讀一次（之後版本是新的，照舊跳過）
        const auto it = latest_thumbs.find(path);
        if (it != latest_thumbs.end() && it->second.modified_ms == *modified
            && (!it->second.img.empty() || it->second.decode >= latest_decode_version))
            continue;
        auto img = make_thumb_for_path(path, subsong);
        ++made;
        if (!img.empty())
            ++found;
        auto& entry = latest_thumbs[path];
        if (entry.img != img || entry.modified_ms != *modified || entry.subsong != subsong
            || entry.decode != latest_decode_version)
            changed = true;
        entry.img = std::move(img);
        entry.subsong = subsong;
        entry.modified_ms = *modified;
        entry.decode = latest_decode_version;
    }
    if (changed)
        save_latest_locked();
    if (made)
        fb2k::inMainThread([made, found, recent_only] {
            console::print(fmt::format("Nocturne: re-read cover art of {} track(s) in listening history, {} with art ({})",
                made, found, recent_only ? "live" : "startup").c_str());
        });
}

// history-thumbs.json（listening_thumbs.py 寫的單一 JSON 物件：{"路徑":"縮圖檔名",…}）裡值是空字串的路徑
std::vector<std::string> history_paths_without_art()
{
    std::vector<std::string> out;
    const auto data = read_file(stats_dir() + L"\\history-thumbs.json");
    // 鍵和值都是 "…"；照順序一個字串一個字串讀，鍵後面接的是空字串就收
    std::optional<std::string> key;
    for (size_t i = 0; i < data.size(); ++i) {
        if (data[i] != '"')
            continue;
        auto value = json_string(std::string_view(data).substr(i), "");
        if (!value)
            break;
        // 跳過這個字串（含跳脫）：從開頭引號找下一個沒被跳脫的引號
        size_t end = i + 1;
        while (end < data.size() && data[end] != '"')
            end += data[end] == '\\' ? 2 : 1;
        i = end;
        if (!key) {
            key = std::move(value);
            continue;
        }
        if (value->empty() && !key->empty())
            out.push_back(std::move(*key));
        key.reset();
    }
    return out;
}

void refresh_latest_at_startup()
{
    std::vector<std::pair<std::string, int64_t>> targets;
    std::unordered_set<std::string> seen;
    const auto add = [&](std::string path, int64_t subsong) {
        if (!path.empty() && seen.insert(path).second)
            targets.emplace_back(std::move(path), subsong);
    };
    std::error_code error;
    for (const auto& file : std::filesystem::directory_iterator(stats_dir(), error)) {
        if (!is_own_plays_file(file.path().filename().wstring()) || file.path().extension() != L".jsonl")
            continue;
        for_each_line(read_file(file.path().wstring()), [&](std::string_view line) {
            if (!json_string(line, "\"img\":").value_or("").empty())
                return;
            if (auto path = json_string(line, "\"p\":"))
                add(std::move(*path), static_cast<int64_t>(json_number(line, "\"s\":").value_or(0)));
        });
    }
    for (auto& path : history_paths_without_art())
        add(std::move(path), 0);
    {
        std::scoped_lock lock(latest_mutex);
        load_latest_locked();
        for (const auto& [path, entry] : latest_thumbs)
            add(path, entry.subsong);
    }
    refresh_latest(targets, false);
}

class ListeningRelinkCallback : public library_callback {
public:
    void on_items_added(metadb_handle_list_cref items) override
    {
        // 一次加幾萬首是重建媒體庫，不是搬家。
        // 啟動那輪還沒比完（relink_ready 之前）加進來的也收著：fb2k 關著時搬的檔，重新掃描常在這之前就加進來
        // （2026-12-14 219 實測，丟掉的話要等下次開機才接得回，中間聽完一次新路徑就有紀錄、再也接不回）；
        // 比對等啟動那輪比完再排（relink_at_startup 最後）
        if (items.get_count() == 0 || items.get_count() > 20000)
            return;
        static const auto script = candidate_script();
        // 候選留得比待接的紀錄久（待接 5 分鐘、啟動時沒接的 10 分鐘）：低把握的配對在待接快到期時才接，那時候選還要在
        const auto expires = now_unix_ms() + 10 * 60 * 1000;
        for (size_t index = 0; index < items.get_count(); ++index)
            recent_added.emplace_back(expires, make_candidate(items[index], script));
        if (recent_added.size() > 20000)
            recent_added.erase(recent_added.begin(), recent_added.begin() + (recent_added.size() - 20000));
        if (relink_ready && !pending_orphans.empty())
            schedule_live_relink();
    }

    void on_items_removed(metadb_handle_list_cref items) override
    {
        if (!relink_ready)
            return;
        const auto expires = now_unix_ms() + 5 * 60 * 1000;
        bool added = false;
        {
            std::scoped_lock lock(relink_mutex);
            for (size_t index = 0; index < items.get_count(); ++index) {
                const auto path = native_path(items[index]);
                const auto subsong = static_cast<int64_t>(items[index]->get_subsong_index());
                if (const auto it = recorded.find(count_key(path, subsong)); it != recorded.end()) {
                    pending_orphans.push_back({path, subsong, it->second, expires});
                    added = true;
                }
            }
        }
        if (added)
            schedule_live_relink();
    }

    // 有紀錄的歌改了（例如補嵌封面）：背景看檔案是不是最近改的，是就重做封面縮圖（後補的封面）
    void on_items_modified(metadb_handle_list_cref items) override
    {
        if (!relink_ready || items.get_count() == 0)
            return;
        std::vector<std::pair<std::string, int64_t>> targets;
        {
            std::scoped_lock lock(relink_mutex);
            for (size_t index = 0; index < items.get_count(); ++index) {
                auto path = native_path(items[index]);
                const auto subsong = static_cast<int64_t>(items[index]->get_subsong_index());
                if (recorded.contains(count_key(path, subsong)))
                    targets.emplace_back(std::move(path), subsong);
            }
        }
        if (!targets.empty())
            std::thread([targets = std::move(targets)] { refresh_latest(targets, true); }).detach();
    }
};

library_callback_factory_t<ListeningRelinkCallback> listening_relink_callback;

// 啟動時（背景執行緒，在讀次數表之前）：紀錄裡的路徑不在媒體庫、磁碟上也找不到，就到整個媒體庫找新位置
void relink_at_startup(const std::shared_ptr<metadb_handle_list>& items)
{
    auto known = read_recorded();
    std::unordered_set<std::string> library_keys;
    library_keys.reserve(items->get_count());
    for (size_t index = 0; index < items->get_count(); ++index)
        library_keys.insert(count_key(items->get_item_ref(index)));

    std::vector<Orphan> orphans;
    for (const auto& [key, info] : known) {
        if (library_keys.contains(key))
            continue;
        const auto bar = key.rfind('|');
        Orphan orphan{key.substr(0, bar), std::strtoll(key.c_str() + bar + 1, nullptr, 10), info, 0};
        // 只處理本機或網路芳鄰的檔；檔案還在（媒體庫外的檔）就不是搬家
        const bool local = orphan.path.size() > 2 && (orphan.path[1] == ':' || orphan.path.starts_with("\\\\"));
        if (!local || PathFileExistsW(widen(orphan.path.c_str()).c_str()))
            continue;
        orphans.push_back(std::move(orphan));
    }
    std::ranges::sort(orphans, {}, &Orphan::path);

    std::vector<Relink> relinks;
    std::vector<Orphan> unresolved;
    if (!orphans.empty() && !core_api::is_shutting_down()) {
        const auto script = candidate_script();
        std::vector<Candidate> candidates;
        candidates.reserve(items->get_count());
        for (size_t index = 0; index < items->get_count(); ++index) {
            if (index % 1000 == 0 && core_api::is_shutting_down())
                return;
            candidates.push_back(make_candidate(items->get_item_ref(index), script));
            candidates.back().has_records = known.contains(count_key(candidates.back().path, candidates.back().subsong));
        }
        // 這時的媒體庫是上次關掉時的樣子：fb2k 關著時搬的新檔還不在裡面，同檔名的多半是別處的複本
        // （2026-12-14 開機那輪接錯 8 筆，4 筆接到動畫／Vtuber 區），所以只接很有把握的，其他等重新掃描
        relinks = match_orphans(orphans, candidates, MatchMode::startup, &unresolved).relinks;
    }
    {
        // 啟動後馬上播完的歌可能已經先記進來了，留著
        std::scoped_lock lock(relink_mutex);
        for (auto& [key, info] : recorded)
            known.try_emplace(key, std::move(info));
        recorded = std::move(known);
    }
    apply_relinks(relinks, "startup");

    fb2k::inMainThread([unresolved = std::move(unresolved)]() mutable {
        // 對不到、或把握不夠在啟動那輪接的，留 10 分鐘，等 fb2k 啟動後重新掃描到的新檔（走執行中的比對）
        const auto expires = now_unix_ms() + 10 * 60 * 1000;
        for (auto& orphan : unresolved) {
            orphan.expires_ms = expires;
            pending_orphans.push_back(std::move(orphan));
        }
        if (!pending_orphans.empty())
            console::print(fmt::format("Nocturne: {} track(s) in listening history are missing and could not be relinked",
                pending_orphans.size()).c_str());
        relink_ready = true;
        // 啟動那輪比完之前已經加進來的新檔（on_items_added 先收著的），現在一起比
        if (!pending_orphans.empty() && !recent_added.empty())
            schedule_live_relink();
    });
}

// 背景執行緒：讀快照與切換之後的播放，整份做好再交給主執行緒換上
void load_counts();

// ---------- 這一次播放 ----------

struct Session {
    uint64_t id{};
    metadb_handle_ptr track;
    int64_t start_ms{};
    double length{};
    uint32_t listened{};
    std::string thumb;
    // now.js 用：開始時間、路徑、歌長、歌名、藝人、專輯（JSON 物件前半，在主執行緒先組好）
    std::string now_prefix;
    bool paused{};
    // 統計頁的進度條用：pos_at（UTC 毫秒）那一刻播到第幾秒。開始、暫停、繼續、拖動進度時更新；
    // 播放中網頁自己用 pos＋經過時間往前推，所以平常不用每秒寫 now.js
    double pos{};
    int64_t pos_at{};
    // 新的播放次數：這一次已經過了新門檻／60 秒規則（各只算一次）；pending＝過門檻時次數表還沒載入完，載入後補加
    bool counted{};
    bool old_counted{};
    bool count_pending{};
    bool old_pending{};
};

// 這一次播放過了門檻：次數表加一。次數表還沒載入完傳回 false（呼叫端記下來，載入後補）。呼叫端握著 session_mutex
bool add_count(const Session& session, bool new_rule)
{
    CountsWriteLock lock;
    if (!counts_loaded)
        return false;
    auto& entry = counts[count_key(session.track)];
    if (new_rule) {
        ++entry.added;
        entry.last_ms = std::max(entry.last_ms, session.start_ms);
    } else {
        ++entry.old_rule;
    }
    ++counts_generation;
    return true;
}

// now.js 的內容（呼叫端要握著 session_mutex）
std::string now_body(const Session& session)
{
    std::string body = session.now_prefix;
    body += ",\"img\":";
    append_json_string(body, session.thumb);
    body += fmt::format(",\"paused\":{},\"pos\":{:.2f},\"pat\":{},\"at\":{}}}", session.paused ? "true" : "false",
        session.pos, session.pos_at, now_unix_ms());
    return body;
}

std::mutex session_mutex;
std::optional<Session> current;
uint64_t next_session_id{1};

std::wstring plays_file(int64_t start_ms)
{
    return stats_dir() + L"\\plays-" + std::to_wstring(local_year(start_ms)) + L".jsonl";
}

// 收尾：把上一首寫成一行。sync＝關 fb2k 時直接寫完；平常交給背景執行緒
void finish(bool sync)
{
    std::optional<Session> done;
    {
        std::scoped_lock lock(session_mutex);
        done.swap(current);
    }
    if (!done || done->listened < min_listened_seconds || done->length <= 0 || !done->track.is_valid()) {
        clear_live();
        return;
    }

    // 結束時間（2026-11-23 使用者：剛播完寫「5 分鐘前」不合理）：播完、切歌、停止的這一刻。
    // 「幾分鐘前」、最後播放都改從這裡算；算在哪一天、哪個小時的統計照舊用開始時間 t。
    // e 緊接在 t 後面：json_number 找第一個 "e":，放在路徑、歌名前面才不會被字串裡的同樣字樣搶先
    const auto end_ms = now_unix_ms();

    // 歌名等等在主執行緒取（這個函式只從播放回呼與 on_quit 呼叫，都在主執行緒）
    std::string line = "{\"t\":";
    line += std::to_string(done->start_ms);
    line += ",\"e\":";
    line += std::to_string(end_ms);
    line += ",\"p\":";
    append_json_string(line, native_path(done->track));
    line += ",\"s\":";
    line += std::to_string(done->track->get_subsong_index());
    line += fmt::format(",\"len\":{:.1f},\"sec\":{}", done->length, done->listened);
    const auto meta = track_meta(done->track);
    line += ",\"ti\":";
    append_json_string(line, meta.title);
    line += ",\"ar\":";
    append_json_string(line, meta.artist);
    line += ",\"al\":";
    append_json_string(line, meta.album);
    line += ",\"img\":";
    append_json_string(line, done->thumb);
    line += "}";
    // 之後搬檔時要知道這首有紀錄
    remember_recorded(count_key(done->track), meta.title, meta.artist, done->length);

    // 新的累計聆聽時間：寫進紀錄檔的這一次也加進次數表（次數在播放中過門檻時已經加過）
    // 這一次有算進次數的話，最後播放改成結束時間（過門檻時先記開始時間，播放中顯示「現在」）
    bool last_changed{};
    {
        // 這一次的秒數搬進次數表，同一把鎖裡清掉「正在播的秒數」，才不會有一瞬間算兩次
        CountsWriteLock lock;
        live_key.clear();
        live_listened = 0;
        if (counts_loaded) {
            auto& entry = counts[count_key(done->track)];
            entry.listened += done->listened;
            ++counts_generation;
            if (done->counted && end_ms > entry.last_ms) {
                entry.last_ms = end_ms;
                last_changed = true;
            }
        }
    }
    // 播放清單裡這首的那幾列重算，馬上變「剛剛」。只動那幾列；不用 dispatch_refresh，換歌那一刻不廣播給整個介面
    if (last_changed && !sync)
        panels::playlist_view::PlaylistView::s_on_now_playing_file_change(done->track, done->track);

    const auto path = plays_file(done->start_ms);
    if (sync)
        append_line(path, line);
    else
        std::thread([path, line] { append_line(path, line); }).detach();
}

void start(const metadb_handle_ptr& track)
{
    finish(false);
    if (!track.is_valid())
        return;

    const auto start_ms = now_unix_ms();
    std::string prefix = fmt::format("{{\"t\":{},\"p\":", start_ms);
    append_json_string(prefix, native_path(track));
    const auto meta = track_meta(track);
    // s＝子曲目：統計頁用「路徑|子曲目」找詳細頁、認停下來的那首。DSD（.dff／.dsf）的子曲目是 1，cue 分軌各不同，
    // 沒寫的話網頁當成 0，DSD 正在播放的歌名不能點、停止後同一首在清單重複（2026-12-11）
    prefix += fmt::format(",\"s\":{},\"len\":{:.1f},\"ti\":", track->get_subsong_index(), track->get_length());
    append_json_string(prefix, meta.title);
    prefix += ",\"ar\":";
    append_json_string(prefix, meta.artist);
    prefix += ",\"al\":";
    append_json_string(prefix, meta.album);

    uint64_t id{};
    {
        std::scoped_lock lock(session_mutex);
        id = next_session_id++;
        current = Session{id, track, start_ms, track->get_length(), 0, {}, std::move(prefix)};
        current->pos_at = start_ms;
        write_now(now_body(*current), false);
    }
    {
        auto key = count_key(track);
        CountsWriteLock lock;
        live_key = std::move(key);
        live_listened = 0;
    }

    // 封面縮圖在背景做；做好時這首還在播，就記到這一次播放上（now.js 也補上封面）
    std::thread([track, id] {
        if (core_api::is_shutting_down())
            return;
        auto key = make_thumb(track);
        std::scoped_lock lock(session_mutex);
        if (current && current->id == id) {
            current->thumb = std::move(key);
            write_now(now_body(*current), false);
        }
    }).detach();
}

class ListeningLogPlayCallback : public play_callback_static {
public:
    unsigned get_flags() override
    {
        return flag_on_playback_new_track | flag_on_playback_stop | flag_on_playback_seek | flag_on_playback_time
            | flag_on_playback_pause;
    }

    void on_playback_new_track(metadb_handle_ptr track) override { start(track); }

    // 播放中每秒一次（暫停時不會來）：這一次播放實際聽了幾秒；過了門檻就把新的播放次數加一
    void on_playback_time(double time) override
    {
        metadb_handle_ptr refresh;
        {
            std::scoped_lock lock(session_mutex);
            if (!current)
                return;
            ++current->listened;
            // 每秒一次，不取次數表的寫入鎖：存完把版本號加一，lookup 的快取就會重查。
            // 跟換歌、播完清成 0 不會打架：那些也只在主執行緒（播放回呼）做
            live_listened = current->listened;
            ++lookup_generation;
            if (!current->counted && new_rule_counted(current->length, current->listened)) {
                current->counted = true;
                if (add_count(*current, true))
                    refresh = current->track;
                else
                    current->count_pending = true;
            }
            if (!current->old_counted && current->length > 0 && old_rule_counted(current->length, current->listened)) {
                current->old_counted = true;
                if (!add_count(*current, false))
                    current->old_pending = true;
            }
        }
        // 資訊卡、播放清單、標頭跟著重算（foo_playcount 播滿一分鐘時也是這樣通知）
        if (refresh.is_valid())
            metadb_io::get()->dispatch_refresh(refresh);
    }

    void on_playback_stop(play_control::t_stop_reason reason) override
    {
        const auto shutting_down = reason == play_control::stop_reason_shutting_down;
        finish(shutting_down);
        // 換歌時也會先收到「停止」（starting_another）：不寫 null，馬上會有新的一首
        if (reason != play_control::stop_reason_starting_another)
            write_now("null", shutting_down);
    }

    void on_playback_starting(play_control::t_track_command command, bool paused) override {}
    // 拖動進度：統計頁的進度條跟著跳到新位置
    void on_playback_seek(double time) override
    {
        std::scoped_lock lock(session_mutex);
        if (!current)
            return;
        current->pos = time;
        current->pos_at = now_unix_ms();
        write_now(now_body(*current), false);
    }
    // 暫停／繼續：記下當下的位置，統計頁的進度條停在這裡、繼續時從這裡往前走
    void on_playback_pause(bool state) override
    {
        const double position = playback_control::get()->playback_get_position();
        std::scoped_lock lock(session_mutex);
        if (!current)
            return;
        current->paused = state;
        current->pos = position;
        current->pos_at = now_unix_ms();
        write_now(now_body(*current), false);
    }
    void on_playback_edited(metadb_handle_ptr track) override {}
    void on_playback_dynamic_info(const file_info& info) override {}
    void on_playback_dynamic_info_track(const file_info& info) override {}
    void on_volume_change(float new_value) override {}
};

play_callback_static_factory_t<ListeningLogPlayCallback> listening_log_play_callback;

class ListeningLogInitQuit : public initquit {
public:
    void on_quit() override
    {
        finish(true);
        write_now("null", true);
    }
};

initquit_factory_t<ListeningLogInitQuit> listening_log_initquit;

// ---------- 舊紀錄（Step 3） ----------

void save_history()
{
    const auto final_path = stats_dir() + L"\\history.jsonl";
    std::error_code ignored;
    if (std::filesystem::exists(final_path, ignored))
        return;

    // 媒體庫清單只能在主執行緒拿；逐首讀欄位交給背景執行緒（主環境 8.8 萬首只讀這一欄約 0.3 秒）
    auto items = std::make_shared<metadb_handle_list>();
    library_manager::get()->get_all_items(*items);
    const auto cutover = now_unix_ms();

    std::thread([items, cutover, final_path] {
        titleformat_object::ptr times_script;
        titleformat_object::ptr meta_script;
        titleformat_compiler::get()->compile_safe(times_script, "[%played_times_js%]");
        // 欄位之間用 $char(1) 分開：歌名、藝人、專輯裡不會有這個字元
        titleformat_compiler::get()->compile_safe(
            meta_script, "[%title%]$char(1)[%artist%]$char(1)[%album%]$char(1)%length_seconds_fp%");

        std::string text = fmt::format("{{\"cutover\":{},\"source\":\"foo_enhanced_playcount\"}}\n", cutover);
        size_t tracks{};
        pfc::string8 buffer;
        for (size_t index = 0; index < items->get_count(); ++index) {
            if (index % 1000 == 0 && core_api::is_shutting_down())
                return;
            const auto& track = items->get_item_ref(index);
            track->format_title(nullptr, buffer, times_script, nullptr);
            const std::string_view times(buffer.c_str());
            // 沒有紀錄是「[]」；沒裝 foo_enhanced_playcount 時欄位不存在（空字串）
            if (times.size() < 3 || times.front() != '[' || times.back() != ']')
                continue;
            const std::string times_copy(times);

            pfc::string8 meta;
            track->format_title(nullptr, meta, meta_script, nullptr);
            const auto fields = split_fields(meta.c_str(), 4);

            text += "{\"p\":";
            append_json_string(text, native_path(track));
            text += ",\"s\":";
            text += std::to_string(track->get_subsong_index());
            text += ",\"len\":";
            text += fields[3].empty() ? "0" : fields[3];
            text += ",\"ti\":";
            append_json_string(text, fields[0]);
            text += ",\"ar\":";
            append_json_string(text, fields[1]);
            text += ",\"al\":";
            append_json_string(text, fields[2]);
            text += ",\"times\":";
            text += times_copy;
            text += "}\n";
            ++tracks;
        }

        if (!write_file_atomic(final_path, text))
            return;
        rebuild_js_mirror(final_path);
        fb2k::inMainThread([tracks] {
            console::print(fmt::format("Nocturne: listening history saved ({} tracks)", tracks).c_str());
        });
    }).detach();
}

// library.js：曲庫總首數（「聽過的歌佔曲庫幾成」）與媒體庫根目錄（資料夾名稱規則要用）
// 根目錄＝完整路徑扣掉媒體庫相對路徑；壓縮檔裡的歌（路徑有「|」）推不出來，跳過。
// 媒體庫有好幾個資料夾（主環境：E:\音樂、E:\ASMR）時，只看第一首會推到排在前面的那個（11/23 主環境寫成 E:\ASMR，
// 統計頁河流圖全變「其他」）。所以在整個曲庫平均挑 64 首來推，用最多首落在的那個
// dirs：磁碟（或網路分享 \\主機\分享）底下第 1～4 層每個資料夾有幾首（含子資料夾）。統計頁照它的排除清單
// （使用者在頁面上改，DLL 不知道）從總首數扣掉，也拿來算各分類的比例（使用者 2026-11-30）。主環境約 450 個、26 KB。
// 壓縮檔裡的歌算在壓縮檔所在的資料夾。在背景執行緒跑：fb2k 正在關就不算了（傳回空的）
static std::optional<std::map<std::string, size_t>> count_library_dirs(const metadb_handle_list& items)
{
    constexpr size_t max_depth = 4;
    std::map<std::string, size_t> dirs;
    for (size_t index = 0, count = items.get_count(); index < count; ++index) {
        if (index % 1000 == 0 && core_api::is_shutting_down())
            return std::nullopt;
        std::string path = native_path(items[index]);
        if (path.find('|') != std::string::npos) {
            const auto start = path.rfind("file://");
            if (start == std::string::npos)
                continue;
            const auto end = path.find('|', start);
            path = path.substr(start + 7, end == std::string::npos ? std::string::npos : end - start - 7);
        }
        // 前綴：E: 或 \\主機\分享
        size_t pos = 0;
        if (path.size() > 2 && path[1] == ':' && path[2] == '\\')
            pos = 2;
        else if (path.starts_with("\\\\")) {
            const auto host_end = path.find('\\', 2);
            pos = host_end == std::string::npos ? std::string::npos : path.find('\\', host_end + 1);
        } else
            continue;
        if (pos == std::string::npos)
            continue;
        const auto file_start = path.rfind('\\');
        for (size_t depth = 0; depth < max_depth; ++depth) {
            const auto next = path.find('\\', pos + 1);
            if (next == std::string::npos || next > file_start)
                break;
            ++dirs[path.substr(0, next)];
            pos = next;
        }
    }
    return dirs;
}

// 主執行緒只拿清單、抽 64 首推根目錄（get_relative_path 是媒體庫的 API，留在主執行緒）；逐首算 dirs、組內容、寫檔
// 都在背景執行緒（2026-12-16，開機讓路給標頭網頁計畫書 Step 1）：媒體庫載入完成時主執行緒逐首算 dirs，219 的 6.4 萬首
// 佔 0.1 秒，排在標頭網頁輪到主執行緒之前。檔案會晚幾十 ms 寫出來，讀它的只有統計頁
void save_library_info()
{
    auto items = std::make_shared<metadb_handle_list>();
    library_manager::get()->get_all_items(*items);
    const size_t count = items->get_count();
    constexpr size_t samples = 64;
    const size_t step = std::max<size_t>(1, count / samples);
    std::vector<std::pair<std::string, size_t>> votes;   // 根目錄 -> 幾首（媒體庫資料夾通常只有幾個，線性找就好）
    for (size_t index = step / 2; index < count; index += step) {
        const auto path = native_path((*items)[index]);
        pfc::string8 relative;
        if (path.find('|') != std::string::npos || !library_manager::get()->get_relative_path((*items)[index], relative))
            continue;
        const std::string_view rel(relative.c_str());
        if (rel.empty() || path.size() <= rel.size() || pfc::stricmp_ascii(path.c_str() + path.size() - rel.size(), rel.data()) != 0)
            continue;
        std::string candidate = path.substr(0, path.size() - rel.size());
        while (!candidate.empty() && (candidate.back() == '\\' || candidate.back() == '/'))
            candidate.pop_back();
        if (candidate.empty())
            continue;
        auto it = std::ranges::find_if(votes, [&](const auto& v) { return pfc::stricmp_ascii(v.first.c_str(), candidate.c_str()) == 0; });
        if (it == votes.end())
            votes.emplace_back(std::move(candidate), 1);
        else
            ++it->second;
    }
    std::string root;
    size_t best = 0;
    for (const auto& [candidate, n] : votes)
        if (n > best) {
            best = n;
            root = candidate;
        }
    std::thread([items, root = std::move(root)] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // 見 on_library_ready
        const auto dirs = count_library_dirs(*items);
        if (!dirs)
            return;
        std::string body = fmt::format("NS_LIBRARY({{\"total\":{},\"root\":", items->get_count());
        append_json_string(body, root);
        body += ",\"dirs\":{";
        bool first = true;
        for (const auto& [dir, n] : *dirs) {
            if (!first)
                body += ',';
            first = false;
            append_json_string(body, dir);
            body += fmt::format(":{}", n);
        }
        body += fmt::format("}},\"at\":{}}});\n", now_unix_ms());
        write_file_atomic(stats_dir() + L"\\library.js", body);
    }).detach();
}

// library-tracks.js：整個曲庫每首歌的歌名、藝人、長度（統計頁的藝人頁要列出「還沒聽過」的歌，使用者 2026-11-23）
// 一個資料夾一行，資料夾路徑只寫一次：NS_LIBTRACKS({"d":資料夾,"t":[[檔名,子音軌,歌名,藝人,秒數],…]});
// 主環境 8.8 萬首約 9 MB；統計頁只在打開藝人頁時才讀。啟動時寫一次，媒體庫有增減時再寫（schedule_library_files_rewrite）
void save_library_tracks()
{
    auto items = std::make_shared<metadb_handle_list>();
    library_manager::get()->get_all_items(*items);

    std::thread([items] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // 見 on_library_ready
        titleformat_object::ptr meta_script;
        // 欄位之間用 $char(1) 分開：歌名、藝人裡不會有這個字元
        titleformat_compiler::get()->compile_safe(meta_script, "[%title%]$char(1)[%artist%]$char(1)%length_seconds%");

        struct Entry {
            std::string file, title, artist, length;
            uint32_t subsong{};
        };
        std::map<std::string, std::vector<Entry>> by_dir;
        pfc::string8 meta;
        for (size_t index = 0; index < items->get_count(); ++index) {
            if (index % 1000 == 0 && core_api::is_shutting_down())
                return;
            const auto& track = items->get_item_ref(index);
            const auto path = native_path(track);
            const auto slash = path.find_last_of('\\');
            if (slash == std::string::npos)
                continue;
            track->format_title(nullptr, meta, meta_script, nullptr);
            auto fields = split_fields(meta.c_str(), 3);
            Entry entry;
            entry.file = path.substr(slash + 1);
            entry.subsong = track->get_subsong_index();
            entry.title = std::move(fields[0]);
            entry.artist = std::move(fields[1]);
            entry.length = std::move(fields[2]);
            by_dir[path.substr(0, slash)].push_back(std::move(entry));
        }

        std::string text;
        text.reserve(items->get_count() * 110);
        for (const auto& [dir, entries] : by_dir) {
            text += "NS_LIBTRACKS({\"d\":";
            append_json_string(text, dir);
            text += ",\"t\":[";
            bool first = true;
            for (const auto& entry : entries) {
                text += first ? "[" : ",[";
                first = false;
                append_json_string(text, entry.file);
                text += fmt::format(",{},", entry.subsong);
                append_json_string(text, entry.title);
                text += ',';
                append_json_string(text, entry.artist);
                text += ',';
                // 長度不明（例如 .ts 影片）是「?」：只收數字，其他寫 0
                const bool numeric = !entry.length.empty()
                    && std::all_of(entry.length.begin(), entry.length.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
                text += numeric ? entry.length : "0";
                text += ']';
            }
            text += "]});\n";
        }
        const auto tracks = items->get_count();
        if (!write_file_atomic(stats_dir() + L"\\library-tracks.js", text))
            return;
        fb2k::inMainThread([tracks, bytes = text.size()] {
            console::print(fmt::format("Nocturne: library track list saved ({} tracks, {} KB)", tracks, bytes / 1024).c_str());
        });
    }).detach();
}

// 媒體庫有增減時重寫 library.js、library-tracks.js（2026-12-17 使用者測全新安裝的公開版：第一次開時媒體庫是空的，
// 開了才設資料夾，紀錄頁「聽過的歌佔曲庫」一直是「3／0 首」，要重開 fb2k 才對）。
// 加資料夾、重新掃描會連續來很多次通知：最後一次通知後 5 秒內沒有新的才寫（每次寫都要走過整個曲庫，主環境 8.8 萬首）。
// 啟動時那次（on_library_ready）寫之前的通知不排，不然開機會多寫一次。只看增減：改標籤不影響首數
uint64_t library_files_generation{};
bool library_files_ready{};

void schedule_library_files_rewrite()
{
    if (!library_files_ready)
        return;
    const auto generation = ++library_files_generation;
    std::thread([generation] {
        // 一次睡到底會卡住關閉中的 fb2k，分段睡
        for (int slice = 0; slice < 10 && !core_api::is_shutting_down(); ++slice)
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        fb2k::inMainThread([generation] {
            if (generation != library_files_generation || core_api::is_shutting_down())
                return;
            save_library_info();
            save_library_tracks();
        });
    }).detach();
}

class LibraryFilesCallback : public library_callback {
public:
    void on_items_added(metadb_handle_list_cref) override { schedule_library_files_rewrite(); }
    void on_items_removed(metadb_handle_list_cref) override { schedule_library_files_rewrite(); }
    void on_items_modified(metadb_handle_list_cref) override {}
};

library_callback_factory_t<LibraryFilesCallback> library_files_callback;

#ifndef NOCTURNE_PUBLIC_BUILD
// ---------- 筆電的聆聽紀錄（2026-11-27） ----------
// 計畫書：工作區 docs\計畫書\筆電聆聽紀錄併入主環境計畫書.md（Step 3～5）。使用者在筆電上聽的也要算進主環境的紀錄頁與播放次數。
// 筆電的啟動器把筆電自己的 plays-年.jsonl 整份送到主電腦（E:\fb2k-report\plays\筆電版-<電腦名稱>\）。
// 這裡看到 nocturne-stats\laptop-merge.json 才併（listening_laptop_preview.py --enable 寫的，使用者看過第一次的檢查結果）：
//   一行一個 JSON：{"source":"筆電送來的資料夾"}、{"from":"筆電的路徑前綴","to":"主環境的路徑前綴"}（可以多行）
// 併法：換路徑前綴 → 照 relink.jsonl 跟上主環境搬過的檔 → 跟主環境自己的 plays 比「開始時間＋路徑＋子音軌」，一樣的不加 →
// 照年份整份寫成 laptop-plays-年.jsonl（旁邊的 .js 給網頁讀）。筆電的原檔、主環境自己的 plays 都不動；
// 要拿掉筆電的紀錄：刪掉 laptop-merge.json 和 laptop-plays-*。縮圖：主環境沒有的，用主環境的音樂檔做一張。
// 時機：fb2k 啟動時（次數表載入前）一次，開著的期間每 5 分鐘看一次筆電的檔有沒有變。

struct LaptopMerge {
    std::wstring source;
    std::vector<std::pair<std::string, std::string>> maps;   // 舊前綴、新前綴，長的在前
    std::wstring export_dir;   // 主環境的次數表輸出到哪裡（{"export":"…"} 那一行；沒有就不輸出）
};

std::optional<LaptopMerge> read_laptop_merge()
{
    LaptopMerge out;
    for_each_line(read_file(stats_dir() + L"\\laptop-merge.json"), [&](std::string_view line) {
        if (auto source = json_string(line, "\"source\":"))
            out.source = widen(source->c_str());
        if (auto dir = json_string(line, "\"export\":"))
            out.export_dir = widen(dir->c_str());
        auto from = json_string(line, "\"from\":");
        auto to = json_string(line, "\"to\":");
        if (from && to && !from->empty())
            out.maps.emplace_back(std::move(*from), std::move(*to));
    });
    if (out.source.empty() || out.maps.empty())
        return {};
    std::ranges::sort(out.maps, [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    return out;
}

std::optional<std::string> map_laptop_path(const std::string& path, const LaptopMerge& config)
{
    for (const auto& [from, to] : config.maps)
        if (path.size() >= from.size() && ascii_lower(std::string_view(path).substr(0, from.size())) == ascii_lower(from))
            return to + path.substr(from.size());
    return {};
}

std::mutex laptop_mutex;
std::string laptop_signature;   // 上次併的時候筆電那幾個檔的大小與時間（受 laptop_mutex 保護）
std::atomic<int64_t> laptop_up_to{};   // 併進來的筆電播放裡最晚的開始時間（輸出次數表時告訴筆電）

// 有新的就寫好 laptop-plays-年.jsonl 並傳回 true（呼叫端接著重讀次數表）。在背景執行緒呼叫
bool merge_laptop()
{
    std::scoped_lock merge_lock(laptop_mutex);
    const auto config = read_laptop_merge();
    if (!config)
        return false;

    std::error_code error;
    std::vector<std::filesystem::path> sources;
    std::string signature = fmt::format("{}",
        std::filesystem::last_write_time(stats_dir() + L"\\laptop-merge.json", error).time_since_epoch().count());
    for (const auto& entry : std::filesystem::directory_iterator(config->source, error)) {
        const auto name = entry.path().filename().wstring();
        if (!is_own_plays_file(name) || entry.path().extension() != L".jsonl")
            continue;
        std::error_code ignored;
        signature += fmt::format("|{}:{}:{}", narrow(name.c_str()), entry.file_size(ignored),
            entry.last_write_time(ignored).time_since_epoch().count());
        sources.push_back(entry.path());
    }
    // 共享資料夾讀不到、筆電還沒送：手上的 laptop-plays 照舊
    if (sources.empty() || signature == laptop_signature)
        return false;

    // 主環境搬過的檔（舊路徑|子音軌 → 新路徑）：筆電的紀錄還是舊路徑
    std::unordered_map<std::string, std::string> moved;
    for_each_line(read_file(stats_dir() + L"\\relink.jsonl"), [&](std::string_view line) {
        auto from = json_string(line, "\"from\":");
        auto to = json_string(line, "\"to\":");
        if (from && to)
            moved[count_key(*from, static_cast<int64_t>(json_number(line, "\"s\":").value_or(0)))] = std::move(*to);
    });
    // 主環境自己記的：開始時間|路徑|子音軌
    std::unordered_set<std::string> own;
    for (const auto& entry : std::filesystem::directory_iterator(stats_dir(), error)) {
        const auto name = entry.path().filename().wstring();
        if (!is_own_plays_file(name) || entry.path().extension() != L".jsonl")
            continue;
        for_each_line(read_file(entry.path().wstring()), [&](std::string_view line) {
            if (const auto path = json_string(line, "\"p\":"))
                own.insert(fmt::format("{}|{}", static_cast<int64_t>(json_number(line, "\"t\":").value_or(0)),
                    count_key(ascii_lower(*path), static_cast<int64_t>(json_number(line, "\"s\":").value_or(0)))));
        });
    }

    struct Row {
        int64_t start{};
        std::string line;
        std::string path;
        int64_t subsong{};
        std::string img;
    };
    std::vector<Row> rows;
    std::unordered_set<std::string> seen;
    size_t unmapped{}, duplicates{};
    for (const auto& source : sources) {
        for_each_line(read_file(source.wstring()), [&](std::string_view line) {
            const auto start = static_cast<int64_t>(json_number(line, "\"t\":").value_or(0));
            const auto path = json_string(line, "\"p\":");
            if (!start || !path)
                return;
            const auto subsong = static_cast<int64_t>(json_number(line, "\"s\":").value_or(0));
            auto mapped = map_laptop_path(*path, *config);
            if (!mapped) {
                ++unmapped;
                return;
            }
            for (int hop = 0; hop < 8; ++hop) {
                const auto it = moved.find(count_key(*mapped, subsong));
                if (it == moved.end() || it->second == *mapped)
                    break;
                mapped = it->second;
            }
            const auto key = fmt::format("{}|{}", start, count_key(ascii_lower(*mapped), subsong));
            if (own.contains(key) || !seen.insert(key).second) {
                ++duplicates;
                return;
            }
            // 只換路徑那一段（筆電的 DLL 用同一個函式寫字串，所以照原樣組得出來），其他欄位一個字都不動
            std::string text(line);
            const auto old_field = "\"p\":" + json_quoted(*path);
            const auto at = text.find(old_field);
            if (at == std::string::npos) {
                ++unmapped;
                return;
            }
            text.replace(at, old_field.size(), "\"p\":" + json_quoted(*mapped));
            rows.push_back({start, std::move(text), std::move(*mapped), subsong, json_string(line, "\"img\":").value_or("")});
        });
    }

    // 縮圖：主環境沒有那張就用主環境的音樂檔做（同一張封面檔名一樣）；做出來的檔名不同就換掉這一行的 img
    std::unordered_map<std::string, std::string> thumb_of;   // 路徑|子音軌 → 縮圖檔名
    for (auto& row : rows) {
        if (core_api::is_shutting_down())
            return false;
        std::error_code ignored;
        if (!row.img.empty() && std::filesystem::exists(thumbs_dir() + L"\\" + widen(row.img.c_str()) + L".jpg", ignored))
            continue;
        const auto key = count_key(row.path, row.subsong);
        auto found = thumb_of.find(key);
        if (found == thumb_of.end()) {
            std::string made;
            pfc::string8 canonical;
            if (PathFileExistsW(widen(row.path.c_str()).c_str())) {
                ::filesystem::g_get_canonical_path(row.path.c_str(), canonical);
                made = make_thumb(metadb::get()->handle_create(canonical, static_cast<t_uint32>(row.subsong)));
            }
            found = thumb_of.emplace(key, std::move(made)).first;
        }
        if (found->second.empty() || found->second == row.img)
            continue;
        const auto old_field = "\"img\":" + json_quoted(row.img);
        if (const auto at = row.line.rfind(old_field); at != std::string::npos)
            row.line.replace(at, old_field.size(), "\"img\":" + json_quoted(found->second));
        row.img = found->second;
    }

    std::ranges::stable_sort(rows, {}, &Row::start);
    if (!rows.empty())
        laptop_up_to = rows.back().start;
    std::map<int, std::string> by_year;
    for (const auto& row : rows)
        by_year[local_year(row.start)] += row.line + "\n";
    std::vector<std::wstring> written;
    {
        // 跟寫新紀錄、搬檔接回同一把鎖
        std::scoped_lock lock(file_mutex);
        for (const auto& [year, text] : by_year) {
            const auto path = stats_dir() + L"\\laptop-plays-" + std::to_wstring(year) + L".jsonl";
            if (read_file(path) != text && write_file_atomic(path, text))
                written.push_back(path);
        }
    }
    for (const auto& path : written)
        rebuild_js_mirror(path);
    laptop_signature = std::move(signature);

    fb2k::inMainThread([count = rows.size(), duplicates, unmapped, files = written.size()] {
        console::print(fmt::format("Nocturne: laptop listening history: {} play(s), {} duplicate(s) skipped, {} unmapped, "
                                   "{} file(s) updated",
            count, duplicates, unmapped, files)
                .c_str());
    });
    return !written.empty();
}

// ---------- 主環境的次數給筆電（2026-11-27） ----------
// 計畫書：工作區 docs\計畫書\主環境播放次數同步到筆電計畫書.md。筆電上的次數要跟主環境一樣。
// 主環境（laptop-merge.json 有 {"export":"資料夾"} 那一行）：把播放器上顯示的次數、最後播放、聆聽秒數，
//   照音樂資料夾底下的相對路徑寫成 <資料夾>\main-counts.jsonl。第一行：{"exported":輸出時間,"upTo":併到筆電的哪一筆,"root":"音樂"}，
//   之後一首一行：{"r":"01. 日文歌\…","s":子音軌,"n":次數,"lp":"最後播放","sec":聆聽秒數}（只列有次數或最後播放的）。
//   次數表載入完寫一次；開著的期間每 5 分鐘那一輪，次數有變才重寫。
// 筆電（啟動器把它下載成 nocturne-stats\main-counts.jsonl）：load_counts 看到就改用它，見 lookup()。

std::string main_counts_seen;   // 筆電：上次讀進來的 main-counts.jsonl 的大小與時間（受 laptop_mutex 保護）
uint64_t exported_generation{};   // 主環境：上次輸出時的 counts_generation（受 laptop_mutex 保護）

std::wstring main_counts_path()
{
    return stats_dir() + L"\\main-counts.jsonl";
}

std::string file_signature(const std::wstring& path)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error)
        return {};
    return fmt::format("{}:{}", size, std::filesystem::last_write_time(path, error).time_since_epoch().count());
}

#else

// 公開版沒有筆電版：啟動流程照樣呼叫，什麼都不做
bool merge_laptop()
{
    return false;
}

#endif // NOCTURNE_PUBLIC_BUILD（筆電的兩段）

// 「…\音樂\01. 日文歌\…」→「01. 日文歌\…」（小寫）。路徑裡沒有這一層傳回空的
// 筆電對主環境的次數表用；resolve 也呼叫，所以公開版照樣編（公開版沒有那份表，走不到）
std::string relative_lower(std::string_view path, std::string_view root_name)
{
    const auto marker = ascii_lower(fmt::format("\\{}\\", root_name));
    const auto lower = ascii_lower(path);
    const auto at = lower.find(marker);
    if (at == std::string::npos)
        return {};
    return lower.substr(at + marker.size());
}

// ---------- 播放器上顯示的值：次數、最後播放、累計聆聽秒數 ----------
// 播放器（play_count 等，經過 lookup 的快取）和給筆電的次數表（export_counts）共用這一套算法

// 這首在次數表裡的資料與起點
struct Lookup {
    uint32_t base{};
    Counts entry;
    double live{};   // 正在播的就是這首：這一次已經聽的秒數（不到 5 秒的播放不會記，這裡一樣不算）
    // 筆電有主環境的次數表時：base＝主環境的次數，entry 只有主環境還沒收到的這台播放
    bool from_main{};
    std::string main_lp;
    double main_sec{};
};

// 從次數表的一筆（呼叫端已經在讀取鎖裡複製出來）算出起點。live 是這首正在播的秒數（不是這首就 0）
Lookup resolve(metadb_handle* handle, const std::string& path, uint32_t subsong, Counts entry, double live,
    const std::shared_ptr<const MainCounts>& main)
{
    Lookup out;
    out.entry = std::move(entry);
    out.live = live;
    if (main) {
        // 主環境表裡沒有（主環境沒播過）：只算這台的
        out.from_main = true;
        const auto rel = relative_lower(path, main->root_name);
        if (!rel.empty())
            if (const auto it = main->rows.find(count_key(rel, subsong)); it != main->rows.end()) {
                out.base = it->second.n;
                out.main_lp = it->second.lp;
                out.main_sec = it->second.sec;
            }
        return out;
    }
    if (out.entry.in_baseline) {
        out.base = out.entry.base;
    } else {
        // 快照裡沒有：foo_playcount 現值扣掉切換之後照 60 秒規則算的次數
        const auto played = live_play_count(handle);
        out.base = played > out.entry.old_rule ? played - out.entry.old_rule : 0;
    }
    return out;
}

// 次數表還沒載入完傳回 false
bool lookup_uncached(metadb_handle* handle, Lookup& out)
{
    const metadb_handle_ptr track(handle);
    const auto path = native_path(track);
    const auto subsong = track->get_subsong_index();
    const auto key = count_key(path, subsong);
    Counts entry;
    double live{};
    std::shared_ptr<const MainCounts> main;
    {
        std::shared_lock lock(counts_mutex);
        if (!counts_loaded)
            return false;
        if (const auto it = counts.find(key); it != counts.end())
            entry = it->second;
        if (const double now_live = live_listened; key == live_key && now_live >= min_listened_seconds)
            live = now_live;
        main = main_counts;
    }
    out = resolve(handle, path, subsong, std::move(entry), live, main);
    return true;
}

uint32_t count_of(const Lookup& found)
{
    return found.base + found.entry.added;
}

std::string last_played_of(const Lookup& found, metadb_handle* handle)
{
    if (found.from_main) {
        // 主環境的最後播放和這台之後的，取比較晚的（同一種寫法，字串比大小就是比時間）
        auto own = found.entry.added > 0 ? format_local_time(found.entry.last_ms) : std::string{};
        return std::max(found.main_lp, own);
    }
    if (found.entry.added > 0)
        return format_local_time(found.entry.last_ms);
    if (found.entry.in_baseline)
        return found.entry.base_last;
    auto live = live_last_played(handle);
    return live == "N/A" ? std::string{} : live;
}

double seconds_of(const Lookup& found, metadb_handle* handle)
{
    if (found.from_main)
        return found.main_sec + found.entry.listened + found.live;
    return found.base * std::max(0.0, handle->get_length()) + found.entry.listened + found.live;
}

#ifndef NOCTURNE_PUBLIC_BUILD
void export_counts()
{
    std::scoped_lock lock(laptop_mutex);
    const auto config = read_laptop_merge();
    if (!config || config->export_dir.empty())
        return;
    const auto generation = counts_generation.load();
    if (generation == exported_generation)
        return;
    // 2026-12-01：在讀取鎖裡複製一份表，每首直接算（原本每首各查 3 次 lookup，每次重轉路徑、重拿鎖）。
    // 算法跟播放器上顯示的共用 resolve 和 *_of（快照裡沒有的歌會讀 foo_playcount 的現值）
    std::unordered_map<std::string, Counts> table;
    std::string playing_key;
    double playing_live{};
    std::shared_ptr<const MainCounts> main;
    {
        std::shared_lock counts_lock(counts_mutex);
        if (!counts_loaded)
            return;
        table = counts;
        playing_key = live_key;
        playing_live = live_listened;
        main = main_counts;
    }
    // 音樂資料夾：合併設定換到的那個前綴（E:\音樂\），去掉最後的反斜線取名字
    std::string root = config->maps.front().second;
    while (!root.empty() && root.back() == '\\')
        root.pop_back();
    const auto root_name = root.substr(root.find_last_of('\\') + 1);
    const auto prefix = ascii_lower(root + "\\");

    std::string text = fmt::format("{{\"exported\":{},\"upTo\":{},\"root\":", now_unix_ms(), laptop_up_to.load());
    append_json_string(text, root_name);
    text += "}\n";
    size_t rows{};
    size_t via_canonical{};
    for (const auto& [key, entry] : table) {
        if (core_api::is_shutting_down())
            return;
        const auto bar = key.rfind('|');
        if (bar == std::string::npos)
            continue;
        const auto path = key.substr(0, bar);
        if (ascii_lower(std::string_view(path).substr(0, std::min(path.size(), prefix.size()))) != prefix)
            continue;
        const auto subsong = static_cast<t_uint32>(std::strtoul(key.c_str() + bar + 1, nullptr, 10));
        // 2026-12-10：次數表的路徑本來就是 fb2k handle 去掉 file:// 存的，直接接回去拿 handle，不碰磁碟。
        // 原本每首先轉標準路徑，會從 E: 逐層開資料夾（14,000 多首），電腦重開機後頭兩分鐘拖慢點歌。
        // 拿到的 handle 沒資訊（筆電紀錄大小寫不同、已移除的檔）才照原本的轉法再拿一次，輸出跟以前一樣
        auto handle = metadb::get()->handle_create(("file://" + path).c_str(), subsong);
        if (metadb_info_container::ptr info; !handle->get_info_ref(info)) {
            pfc::string8 canonical;
            ::filesystem::g_get_canonical_path(path.c_str(), canonical);
            handle = metadb::get()->handle_create(canonical, subsong);
            ++via_canonical;
        }
        const auto live = key == playing_key && playing_live >= min_listened_seconds ? playing_live : 0.0;
        const auto found = resolve(handle.get_ptr(), path, subsong, entry, live, main);
        const auto n = count_of(found);
        const auto lp = last_played_of(found, handle.get_ptr());
        if (n == 0 && lp.empty())
            continue;
        text += "{\"r\":";
        append_json_string(text, std::string_view(path).substr(prefix.size()));
        text += fmt::format(",\"s\":{},\"n\":{},\"lp\":", subsong, n);
        append_json_string(text, lp);
        text += fmt::format(",\"sec\":{:.0f}}}\n", seconds_of(found, handle.get_ptr()));
        ++rows;
    }
    if (write_file_atomic(config->export_dir + L"\\main-counts.jsonl", text))
        exported_generation = generation;
    fb2k::inMainThread([rows, via_canonical] {
        console::print(fmt::format("Nocturne: play counts exported for the laptop ({} tracks, {} resolved via canonical path)",
            rows, via_canonical)
                .c_str());
    });
}

// 筆電：讀主環境的次數表。沒有、讀不了傳回空的
std::shared_ptr<const MainCounts> read_main_counts()
{
    auto out = std::make_shared<MainCounts>();
    bool header{};
    for_each_line(read_file(main_counts_path()), [&](std::string_view line) {
        if (const auto exported = json_number(line, "\"exported\":")) {
            header = true;
            out->up_to = static_cast<int64_t>(json_number(line, "\"upTo\":").value_or(0));
            out->root_name = json_string(line, "\"root\":").value_or("");
            return;
        }
        const auto rel = json_string(line, "\"r\":");
        if (!rel)
            return;
        auto& row = out->rows[count_key(ascii_lower(*rel), static_cast<int64_t>(json_number(line, "\"s\":").value_or(0)))];
        row.n = static_cast<uint32_t>(json_number(line, "\"n\":").value_or(0));
        row.lp = json_string(line, "\"lp\":").value_or("");
        row.sec = json_number(line, "\"sec\":").value_or(0);
    });
    if (!header || out->root_name.empty())
        return {};
    return out;
}

// 開著的期間：
// - 每 10 秒（2026-11-29 從 5 分鐘改，docs\計畫書\筆電聆聽紀錄即時同步計畫書.md Step 3）：
//   主環境：筆電的檔有新的就併、重讀次數表；筆電：主環境的次數表換了（啟動器下載了新的）就重讀次數表。
//   沒變時只比對幾個檔的大小與時間，成本可以忽略
// - 每 5 分鐘：主環境次數有變就重寫給筆電的次數表（約 3 MB，不跟著改成 10 秒）
// 播放清單上的次數跟著更新
void start_laptop_watch()
{
    std::thread([] {
        constexpr int check_seconds = 10;
        constexpr int export_every = 5 * 60 / check_seconds;
        for (int round = 1;; ++round) {
            for (int tick = 0; tick < check_seconds; ++tick) {
                if (core_api::is_shutting_down())
                    return;
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            if (core_api::is_shutting_down())
                return;
            bool reload = merge_laptop();
            {
                std::scoped_lock lock(laptop_mutex);
                if (file_signature(main_counts_path()) != main_counts_seen)
                    reload = true;
            }
            if (reload)
                load_counts();   // 載入完會自己輸出次數表
            else if (round % export_every == 0)
                export_counts();
        }
    }).detach();
}

#else

// 公開版沒有筆電版：沒有筆電的檔要看，也不用輸出次數表
void start_laptop_watch() {}

#endif // NOCTURNE_PUBLIC_BUILD

// ---------- 新的播放次數：讀檔與快照 ----------

void load_counts()
{
    auto map = std::make_shared<std::unordered_map<std::string, Counts>>();
    int64_t switch_ms{};
    for_each_line(read_file(stats_dir() + L"\\baseline.jsonl"), [&](std::string_view line) {
        if (const auto value = json_number(line, "\"switch\":")) {
            switch_ms = static_cast<int64_t>(*value);
            return;
        }
        const auto path = json_string(line, "\"p\":");
        if (!path)
            return;
        auto& entry = (*map)[count_key(*path, static_cast<int64_t>(json_number(line, "\"s\":").value_or(0)))];
        // 用加的：搬檔接回後同一個路徑可能有兩行（原本兩處各有一份，刪掉一份後併過來）
        entry.in_baseline = true;
        entry.base += static_cast<uint32_t>(json_number(line, "\"n\":").value_or(0));
        auto last = json_string(line, "\"lp\":").value_or("");
        if (last > entry.base_last)
            entry.base_last = std::move(last);
    });
    // 沒有快照（寫失敗）就不啟用：欄位一直退回 foo_playcount 的舊值
    if (!switch_ms)
        return;

    // 筆電：有主環境的次數表就用它（lookup 先看它），這台的播放只算主環境還沒收到的（開始時間晚於 upTo）
    std::shared_ptr<const MainCounts> main;
#ifndef NOCTURNE_PUBLIC_BUILD
    {
        std::scoped_lock lock(laptop_mutex);
        main_counts_seen = file_signature(main_counts_path());
        main = read_main_counts();
    }
#endif
    const int64_t count_from = main ? main->up_to + 1 : switch_ms;

    std::error_code error;
    for (const auto& file : std::filesystem::directory_iterator(stats_dir(), error)) {
        const auto name = file.path().filename().wstring();
        // 筆電的播放（laptop-plays-年）也算進新次數與聆聽時間；60 秒規則的次數不算：那是拿來扣主環境 foo_playcount 的，
        // 主環境的 foo_playcount 沒數到筆電聽的
        if (!is_plays_file(name) || file.path().extension() != L".jsonl")
            continue;
        const bool laptop = !is_own_plays_file(name);
        for_each_line(read_file(file.path().wstring()), [&](std::string_view line) {
            const auto start = static_cast<int64_t>(json_number(line, "\"t\":").value_or(0));
            const auto path = json_string(line, "\"p\":");
            if (start < count_from || !path)
                return;
            // 最後播放用結束時間；2026-11-23 之前寫的紀錄沒有 e，照舊用開始時間
            const auto end = static_cast<int64_t>(json_number(line, "\"e\":").value_or(static_cast<double>(start)));
            const auto length = json_number(line, "\"len\":").value_or(0);
            const auto listened = static_cast<uint32_t>(json_number(line, "\"sec\":").value_or(0));
            auto& entry = (*map)[count_key(*path, static_cast<int64_t>(json_number(line, "\"s\":").value_or(0)))];
            entry.listened += listened;
            if (new_rule_counted(length, listened)) {
                ++entry.added;
                entry.last_ms = std::max(entry.last_ms, end);
            }
            if (!laptop && length > 0 && old_rule_counted(length, listened))
                ++entry.old_rule;
        });
    }

    fb2k::inMainThread([map, main] {
        {
            CountsWriteLock lock;
            counts = std::move(*map);
            main_counts = main;
            counts_loaded = true;
            ++counts_generation;
        }
        // 正在播的這首已經過了門檻：檔案裡還沒有這一次（播完才寫），現在補加。
        // 第一次載入時是載入前過門檻、等著補的；筆電紀錄有新的而重讀時（start_laptop_watch），舊表上加過的也跟著舊表丟了
        metadb_handle_ptr playing;
        {
            std::scoped_lock lock(session_mutex);
            if (current) {
                if (current->counted && add_count(*current, true))
                    current->count_pending = false;
                if (current->old_counted && add_count(*current, false))
                    current->old_pending = false;
                playing = current->track;
            }
        }
        // 載入前畫出來的是 foo_playcount 的舊值：播放清單整份重算，正在播的這首通知資訊卡與標頭
        panels::playlist_view::PlaylistView::s_update_all_items();
        if (playing.is_valid())
            metadb_io::get()->dispatch_refresh(playing);
#ifndef NOCTURNE_PUBLIC_BUILD
        // 主環境：給筆電的次數表跟著更新（沒有輸出設定就什麼都不做）
        std::thread(export_counts).detach();
#endif
    });
}

// 第一次啟動（沒有 baseline.jsonl）：照路徑存下媒體庫每首的 foo_playcount 次數與最後播放，存好再載入
void save_baseline_and_load()
{
    const auto final_path = stats_dir() + L"\\baseline.jsonl";
    auto items = std::make_shared<metadb_handle_list>();
    library_manager::get()->get_all_items(*items);
    std::error_code ignored;
    if (std::filesystem::exists(final_path, ignored)) {
        // 先接回搬走的檔再讀次數表，讀到的就是新路徑
        std::thread([items] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // 見 on_library_ready
            relink_at_startup(items);
            merge_laptop();
            load_counts();
            start_laptop_watch();
            refresh_latest_at_startup();
        }).detach();
        return;
    }

    const auto switch_ms = now_unix_ms();

    std::thread([items, switch_ms, final_path] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // 見 on_library_ready
        titleformat_object::ptr script;
        titleformat_compiler::get()->compile_safe(script, "[%play_count%]$char(1)[%last_played%]");
        std::string text = fmt::format("{{\"switch\":{},\"source\":\"foo_playcount\"}}\n", switch_ms);
        size_t tracks{};
        pfc::string8 buffer;
        for (size_t index = 0; index < items->get_count(); ++index) {
            if (index % 1000 == 0 && core_api::is_shutting_down())
                return;
            const auto& track = items->get_item_ref(index);
            track->format_title(nullptr, buffer, script, nullptr);
            auto fields = split_fields(buffer.c_str(), 2);
            const auto played = static_cast<uint32_t>(std::strtoul(fields[0].c_str(), nullptr, 10));
            auto last = std::move(fields[1]);
            if (last == "N/A")
                last.clear();
            if (played == 0 && last.empty())
                continue;
            text += "{\"p\":";
            append_json_string(text, native_path(track));
            text += fmt::format(",\"s\":{},\"n\":{},\"lp\":", track->get_subsong_index(), played);
            append_json_string(text, last);
            text += "}\n";
            ++tracks;
        }
        if (!write_file_atomic(final_path, text))
            return;
        fb2k::inMainThread([tracks] {
            console::print(fmt::format("Nocturne: play count baseline saved ({} tracks)", tracks).c_str());
        });
        relink_at_startup(items);
        merge_laptop();
        load_counts();
        start_laptop_watch();
        refresh_latest_at_startup();
    }).detach();
}

// 媒體庫載入完成時開的背景工作（library.js、library-tracks.js、搬檔接回＋次數表）優先權都降一級（2026-12-16，
// 開機時主執行緒讓路給標頭網頁計畫書「帶符號 wpr」那節）：這時 Album list 正平行建樹，219 錄 wpr 時 20 個邏輯核心
// 全滿，淡入在等那棵樹；這幾條不急，讓建樹先用 CPU。CPU 有空時照常跑，只是晚一點做完
void on_library_ready()
{
    save_history();
    save_library_info();
    save_library_tracks();
    library_files_ready = true;   // 之後媒體庫的增減才重寫（schedule_library_files_rewrite）
    save_baseline_and_load();
    std::thread(rebuild_all_js_mirrors).detach();
}

FB2K_ON_INIT_STAGE(on_library_ready, init_stages::after_library_init);

// lookup 的短期快取（2026-11-30）：ESLyric 每次重排版面都叫一大串欄位，同一首歌一秒內要查上萬次
// （219 最小化時光是轉路徑就每秒 14.8 ms）。同一首 0.1 秒內再查、次數表也沒改過（lookup_generation 沒變）就回上次的結果。
// 記到播放、換歌、聽的秒數更新都會改版本號，所以播放清單收到重畫通知時拿到的一定是新的；0.1 秒是保險
// （foo_playcount 現值那條路沒有版本號）。只存指標和 fb2k 路徑字串（比對用，指標被重用給別首也認得出來），
// 不握 fb2k 的物件，關 fb2k 時不用先放掉
bool lookup(metadb_handle* handle, Lookup& out)
{
    struct Entry {
        const metadb_handle* handle{};
        std::string fb2k_path;
        std::chrono::steady_clock::time_point at;
        uint64_t generation{};
        Lookup value;
    };
    constexpr auto max_age = std::chrono::milliseconds(100);
    static std::mutex cache_mutex;
    static std::array<Entry, 8> cache;
    static size_t next_slot{};

    const char* fb2k_path = handle->get_path();
    const auto now = std::chrono::steady_clock::now();
    // 查之前先讀版本號：查的途中有人改了次數表，存下來的就是舊版本，下次會重查
    const auto generation = lookup_generation.load();
    {
        std::scoped_lock lock(cache_mutex);
        for (const auto& entry : cache) {
            if (entry.handle == handle && entry.generation == generation && now - entry.at < max_age
                && entry.fb2k_path == fb2k_path) {
                out = entry.value;
                return true;
            }
        }
    }

    if (!lookup_uncached(handle, out))
        return false;

    std::scoped_lock lock(cache_mutex);
    // 同一首過期的那格直接覆蓋，不另佔一格把別首擠掉
    auto it = std::find_if(cache.begin(), cache.end(), [&](const Entry& entry) { return entry.handle == handle; });
    if (it == cache.end()) {
        it = cache.begin() + next_slot;
        next_slot = (next_slot + 1) % cache.size();
    }
    auto& slot = *it;
    slot.handle = handle;
    slot.fb2k_path = fb2k_path;
    slot.at = now;
    slot.generation = generation;
    slot.value = out;
    return true;
}

} // namespace

bool is_counted(double length, uint32_t listened)
{
    return new_rule_counted(length, listened);
}

std::optional<uint32_t> play_count(metadb_handle* handle)
{
    Lookup found;
    if (!handle || !lookup(handle, found))
        return {};
    return count_of(found);
}

std::optional<std::string> last_played(metadb_handle* handle)
{
    Lookup found;
    if (!handle || !lookup(handle, found))
        return {};
    return last_played_of(found, handle);
}

std::optional<double> listened_seconds(metadb_handle* handle)
{
    Lookup found;
    if (!handle || !lookup(handle, found))
        return {};
    return seconds_of(found, handle);
}

bool counts_ready()
{
    std::shared_lock lock(counts_mutex);
    return counts_loaded;
}

uint64_t counts_change_generation()
{
    return counts_generation.load();
}

// 主選單 Nocturne/開啟聆聽紀錄（2026-12-14，聆聽紀錄公開版計畫書 Step 8）：公開版使用者不知道紀錄頁在哪，從選單直接開。
// 先問 http 的預設瀏覽器（Windows 設定裡的「網頁瀏覽器」），把 file:/// 網址交給它：.html 可能被關聯到編輯器
// （例如 VS Code），照副檔名開會打開原始碼。問不到、或那支程式開不起來，才退回照 .html 的關聯開
void open_stats_page(HWND wnd)
{
    const auto page = profile_dir() + L"\\webview\\default\\stats.html";
    if (!PathFileExistsW(page.c_str())) {
        dark::modeless_info_box(wnd, nocturne_text::listening_history_error_title,
            fmt::format(fmt::runtime(nocturne_text::listening_history_missing), narrow(page.c_str())).c_str(),
            uih::InfoBoxType::Error);
        return;
    }

    bool opened{};
    std::array<wchar_t, MAX_PATH> browser{};
    auto browser_size = static_cast<DWORD>(browser.size());
    std::array<wchar_t, 4096> url{};
    auto url_size = static_cast<DWORD>(url.size());
    if (SUCCEEDED(AssocQueryStringW(
            ASSOCF_IS_PROTOCOL, ASSOCSTR_EXECUTABLE, L"http", L"open", browser.data(), &browser_size))
        && SUCCEEDED(UrlCreateFromPathW(page.c_str(), url.data(), &url_size, 0))) {
        const auto argument = L"\"" + std::wstring(url.data()) + L"\"";
        opened = reinterpret_cast<INT_PTR>(
                     ShellExecuteW(wnd, nullptr, browser.data(), argument.c_str(), nullptr, SW_SHOWNORMAL))
            > 32;
    }
    if (!opened)
        opened = reinterpret_cast<INT_PTR>(ShellExecuteW(wnd, nullptr, page.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    if (!opened)
        dark::modeless_info_box(wnd, nocturne_text::listening_history_error_title,
            fmt::format(fmt::runtime(nocturne_text::listening_history_open_failed), narrow(page.c_str())).c_str(),
            uih::InfoBoxType::Error);
}

} // namespace cui::listening_log
