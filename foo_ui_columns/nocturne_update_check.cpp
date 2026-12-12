#include "pch.h"

#include <charconv>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "helpers.h"
#include "menu_button.h"
#include "nocturne_text.h"
#include "nocturne_update_check.h"

// 自編版新增（2026-12-12）：公開版有新版時提醒。計畫書：Nocturne 工作區 docs\計畫書\公開版與安裝程式\有新版時提醒計畫書.md
//
// - fb2k 啟動（initquit::on_init）時判斷：「啟動時檢查更新」關著、或距上次查成功不到 24 小時，就什麼都不做、不連網
// - 要查：背景執行緒等 10 秒（錯開開機讀檔），用 fb2k 核心的 http_client 向 GitHub API 要公開版倉庫最新的 Release，
//   只取 tag_name。整個請求最多等 10 秒，逾時或 fb2k 關閉時用 abort_callback 中止；查失敗什麼都不寫，下次啟動再試
// - 查成功：回主執行緒記下標籤與時間，所有主選單按鈕重畫。標籤比自己的 nocturne_version 新、而且還沒點過，
//   ☰ 就亮紅點（使用者 2026-12-12 從預覽選 C，畫法在 menu_button.cpp）
// - 記錄都放 fb2k 核心設定（config.sqlite），不放 Columns UI 的 .cfg：.cfg 會跟著公開 ZIP 的乾淨設定檔出去
//   （理由同 nocturne_default_stub.cpp）
// - 只編進公開版（NOCTURNE_PUBLIC_BUILD）；朋友版、筆電版有自己的更新（app_update.cpp，條件相反），個人版、開發版不需要
//
// 測試（計畫書 Step 7）：在不提交的工作樹於本檔開頭加 #define NOCTURNE_UPDATE_CHECK_TEST，每次啟動都查（不管 24 小時）；
// 另外定義 NOCTURNE_UPDATE_CHECK_TEST_URL "http://..." 可以把查詢網址換掉（測連不上）。正式建置不准有這兩個巨集

namespace cui::update_check {

#ifdef NOCTURNE_PUBLIC_BUILD

namespace {

constexpr auto enabled_key = "nocturne.updateCheck.enabled";
constexpr auto last_success_key = "nocturne.updateCheck.lastSuccess";
constexpr auto latest_tag_key = "nocturne.updateCheck.latestTag";
constexpr auto seen_tag_key = "nocturne.updateCheck.seenTag";

#ifdef NOCTURNE_UPDATE_CHECK_TEST_URL
constexpr auto api_url = NOCTURNE_UPDATE_CHECK_TEST_URL;
#else
constexpr auto api_url = "https://api.github.com/repos/openeric2000/fb2k-nocturne/releases/latest";
#endif
// Release 頁：標籤已經檢查過只有 v、數字、點，直接接在後面
constexpr wchar_t release_page_prefix[] = L"https://github.com/openeric2000/fb2k-nocturne/releases/tag/";

constexpr int64_t check_interval_seconds = 24 * 60 * 60;
constexpr auto start_delay = std::chrono::seconds(10);
constexpr auto request_timeout = std::chrono::seconds(10);
constexpr size_t max_reply_bytes = 1024 * 1024;

// 背景執行緒與關閉：on_quit 設 g_quitting、叫醒等待、中止請求，然後 join
std::mutex g_mutex;
std::condition_variable g_wake;
bool g_quitting{};
bool g_request_done{};
std::thread g_thread;
// 不能是全域物件：abort_callback_impl 建構時會向核心要 abort_notify_manager，DLL 載入時核心還沒好，
// 整顆 DLL 會初始化失敗（2026-12-12 實測：fb2k 跳「Failed to load component」）。on_init 才建立，on_quit join 完才拆
std::optional<abort_callback_impl> g_abort;

int64_t now_seconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// 「v2.10」「2.10」→ {2, 10}；格式不對（空的、有數字和點以外的字、點連在一起）傳回空的
std::vector<int> parse_version(std::string_view text)
{
    if (!text.empty() && (text.front() == 'v' || text.front() == 'V'))
        text.remove_prefix(1);

    std::vector<int> parts;
    for (;;) {
        if (text.empty() || text.front() < '0' || text.front() > '9')
            return {};
        int value{};
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{})
            return {};
        parts.push_back(value);
        text.remove_prefix(end - text.data());
        if (text.empty())
            return parts;
        if (text.front() != '.')
            return {};
        text.remove_prefix(1);
    }
}

// 逐段比（缺的段當 0，所以 2.1 和 2.1.0 一樣）；left 比 right 新傳回 true
bool is_newer(const std::vector<int>& left, const std::vector<int>& right)
{
    const auto count = std::max(left.size(), right.size());
    for (size_t i = 0; i < count; ++i) {
        const auto a = i < left.size() ? left[i] : 0;
        const auto b = i < right.size() ? right[i] : 0;
        if (a != b)
            return a > b;
    }
    return false;
}

const std::vector<int>& own_version()
{
    static const auto version = parse_version(
        pfc::stringcvt::string_utf8_from_wide(nocturne_text::nocturne_version).get_ptr());
    return version;
}

// JSON 裡第一個 "key": "值"；值裡有跳脫字元就當作找不到（標籤不會有）。只為一個欄位，不引入 JSON 函式庫（跟朋友版 app_update.cpp 一樣）
std::optional<std::string> find_json_string(std::string_view json, std::string_view key)
{
    const auto quoted_key = fmt::format("\"{}\"", key);
    auto pos = json.find(quoted_key);
    if (pos == std::string_view::npos)
        return {};
    pos += quoted_key.size();

    const auto skip_space = [&] {
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n'))
            ++pos;
    };
    skip_space();
    if (pos >= json.size() || json[pos] != ':')
        return {};
    ++pos;
    skip_space();
    if (pos >= json.size() || json[pos] != '"')
        return {};
    ++pos;

    const auto close = json.find('"', pos);
    if (close == std::string_view::npos)
        return {};
    const auto value = json.substr(pos, close - pos);
    if (value.find('\\') != std::string_view::npos)
        return {};
    return std::string(value);
}

std::string read_config_string(const char* key)
{
    return fb2k::configStore::get()->getConfigString(key, "")->c_str();
}

std::wstring display_version(const std::string& tag)
{
    std::wstring wide = pfc::stringcvt::string_wide_from_utf8(tag.c_str()).get_ptr();
    if (!wide.empty() && (wide.front() == L'v' || wide.front() == L'V'))
        wide.erase(0, 1);
    return wide;
}

std::optional<NewVersion> newer_version_from_tag(const std::string& tag)
{
    const auto version = parse_version(tag);
    if (version.empty() || !is_newer(version, own_version()))
        return {};

    return NewVersion{display_version(tag), release_page_prefix + std::wstring(pfc::stringcvt::string_wide_from_utf8(tag.c_str()).get_ptr())};
}

// 背景執行緒：送請求、讀回應、取標籤。失敗傳回空的，error 寫原因（Console 用）
std::optional<std::string> fetch_latest_tag(std::string& error)
{
    try {
        const auto request = http_client::get()->create_request("GET");
        // GitHub API 一定要 User-Agent；用通用名稱，不帶任何使用者資訊
        request->add_header("User-Agent", "Nocturne-update-check");
        request->add_header("Accept", "application/vnd.github+json");
        const auto reply = request->run(api_url, *g_abort);

        pfc::string8 body;
        reply->read_string_raw(body, *g_abort, max_reply_bytes);

        auto tag = find_json_string(std::string_view(body.c_str(), body.get_length()), "tag_name");
        if (!tag || parse_version(*tag).empty()) {
            error = "no usable tag_name in the reply";
            return {};
        }
        return tag;
    } catch (const exception_aborted&) {
        error = "request aborted";
    } catch (const std::exception& ex) {
        error = ex.what();
    }
    return {};
}

void run_check()
{
    {
        std::unique_lock lock(g_mutex);
        if (g_wake.wait_for(lock, start_delay, [] { return g_quitting; }))
            return;
    }

    // 逾時看門狗：請求超過 request_timeout 還沒回來就中止；fb2k 關閉時 on_quit 自己會中止
    std::thread watchdog([] {
        std::unique_lock lock(g_mutex);
        if (!g_wake.wait_for(lock, request_timeout, [] { return g_quitting || g_request_done; }))
            g_abort->abort();
    });

    std::string error;
    const auto tag = fetch_latest_tag(error);

    {
        std::scoped_lock lock(g_mutex);
        g_request_done = true;
    }
    g_wake.notify_all();
    watchdog.join();

    {
        std::scoped_lock lock(g_mutex);
        if (g_quitting)
            return;
    }

    if (!tag) {
        console::print(fmt::format("Nocturne – update check failed, will retry next start: {}", error).c_str());
        return;
    }

    // 寫設定、重畫都回主執行緒做；這時 fb2k 已經在關（on_quit 跑過）就不寫
    fb2k::inMainThread([latest_tag = *tag] {
        {
            std::scoped_lock lock(g_mutex);
            if (g_quitting)
                return;
        }
        const auto store = fb2k::configStore::get();
        store->setConfigString(latest_tag_key, latest_tag.c_str());
        store->setConfigInt(last_success_key, now_seconds());

        const auto newer = newer_version_from_tag(latest_tag);
        console::print(fmt::format("Nocturne – update check: latest release is {} ({}).", latest_tag,
            newer ? "newer than this version" : "not newer than this version")
                .c_str());

        panels::menu_button::refresh_dividers();
    });
}

class UpdateCheckInitQuit : public initquit {
public:
    void on_init() override
    {
        try {
            if (!is_check_enabled()) {
                console::print("Nocturne – update check is turned off.");
                return;
            }

#ifndef NOCTURNE_UPDATE_CHECK_TEST
            const auto last = fb2k::configStore::get()->getConfigInt(last_success_key, 0);
            const auto now = now_seconds();
            // 時鐘被往回調（last 在未來）時照樣查
            if (last > 0 && last <= now && now - last < check_interval_seconds) {
                console::print("Nocturne – update check skipped, already checked within 24 hours.");
                return;
            }
#endif
            g_abort.emplace();
            g_thread = std::thread(run_check);
        } catch (const std::exception& ex) {
            // 查不了只是沒有提醒，不能影響啟動
            console::print(fmt::format("Nocturne – could not start the update check: {}", ex.what()).c_str());
        }
    }

    void on_quit() override
    {
        {
            std::scoped_lock lock(g_mutex);
            g_quitting = true;
        }
        g_wake.notify_all();
        if (g_thread.joinable()) {
            g_abort->abort();
            g_thread.join();
        }
        g_abort.reset();
    }
};

initquit_factory_t<UpdateCheckInitQuit> update_check_initquit;

} // namespace

bool is_available()
{
    return true;
}

std::optional<NewVersion> get_newer_version()
{
    return newer_version_from_tag(read_config_string(latest_tag_key));
}

std::optional<NewVersion> get_unseen_version()
{
    const auto latest = read_config_string(latest_tag_key);
    if (latest.empty() || latest == read_config_string(seen_tag_key))
        return {};
    return newer_version_from_tag(latest);
}

void open_release_page(HWND wnd)
{
    const auto latest = read_config_string(latest_tag_key);
    const auto newer = newer_version_from_tag(latest);
    if (!newer)
        return;

    fb2k::configStore::get()->setConfigString(seen_tag_key, latest.c_str());
    panels::menu_button::refresh_dividers();
    helpers::open_web_page(wnd, newer->url.c_str());
}

bool is_check_enabled()
{
    return fb2k::configStore::get()->getConfigInt(enabled_key, 1) != 0;
}

void set_check_enabled(bool enabled)
{
    fb2k::configStore::get()->setConfigInt(enabled_key, enabled ? 1 : 0);
}

#else

bool is_available()
{
    return false;
}

std::optional<NewVersion> get_newer_version()
{
    return {};
}

std::optional<NewVersion> get_unseen_version()
{
    return {};
}

void open_release_page(HWND) {}

bool is_check_enabled()
{
    return false;
}

void set_check_enabled(bool) {}

#endif

} // namespace cui::update_check
