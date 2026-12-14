#include "pch.h"

#include <atomic>
#include <charconv>
#include <cmath>
#include <mutex>
#include <unordered_map>

#include "listening_log.h"
#include "nocturne_list_plays.h"

// 自編版新增（2026-12-14）：作用中清單的「共播放 N 次」分批算。
// 計畫書：Nocturne 工作區 docs\計畫書\播放器與介面\標頭共播放改由DLL分批算計畫書.md
//
// 原本標頭網頁（webview\default\index.html 的 revalidatePlays、refreshShownPlays）要更新資訊列最後的「共播放 N 次」時，
// 向 fb2k 取整份清單每一首的「次數|第一次播放|歌長」自己加總；5 萬首的清單那一次主執行緒卡 207 ms
// （219 實測，01. 日文歌）。現在改成這裡算好，標頭只讀 %cui_list_plays% 一個欄位：
// - 每一批最多算 slice_ms 毫秒，下一批用計時器排。WM_TIMER 排在輸入和重畫後面，畫面有事要做時先做畫面。
//   （背景計算、不是動畫，所以用計時器，不走 FrameClock）
// - 只記作用中清單這一份。清單內容、作用中清單、次數表任何一樣變了就算過期；過期只做記號，
//   有人來讀欄位才重算，所以通知再頻繁也不花時間
// - 加總規則跟標頭的 sumPlays 一模一樣（每首取同一段標題格式、同樣的切法），兩邊數字才對得上：
//   「第一次播放同一秒＋歌長（整數秒）一樣」算同一首，取次數最多的；沒有第一次播放時間的直接相加；0 次不算

namespace cui::list_plays {

namespace {

// 跟標頭的 PLAYS_SCRIPT 同一段
constexpr auto plays_script = "$if2(%cui_play_count%,0)|[%first_played%]|%length_seconds%";

// 清單這邊每變一次加一：哪一份是作用中、清單的增刪換、一次超過 few_modified_max 首的曲目資訊變動。任何執行緒都可能讀
std::atomic<uint64_t> content_gen{1};

// 一次只改這麼多首以內的曲目資訊變動不算「內容變了」，跟標頭的 VIEW_STALE_MAX 同一個數（2026-12-14）。
// 原本每次都算過期：主環境播原生 DSD 時每秒有 1 首被通知修改（時間文字的通知，已改成只叫 ESLyric，見
// now_playing_lyric_early.h 的 notify_track_edited），5 萬首要算 1 秒以上，永遠在算完前被作廢。
// 播歌過門檻記次數、別的元件改一兩首，照樣會送少數幾首的修改，所以這條規則留著。播放次數另外看次數表的世代，不靠這個。
// 代價：只改幾首標籤時，算好的那份裡那幾首是改之前的值，等下次清單或曲庫大一點的變動才補正；
// 標頭對這種修改本來就不整份重算
constexpr size_t few_modified_max = 4;

struct Result {
    bool valid{};
    uint64_t plays{};
    size_t count{};
    size_t playlist{};
    uint64_t content{};
    uint64_t counts{};
};
std::mutex result_mutex;
Result result;   // 受 result_mutex 保護

// 已經排了一個「開始算」到主執行緒、還沒輪到
std::atomic<bool> start_queued{};

// 以下只在主執行緒碰
struct Job {
    bool running{};
    metadb_handle_list items;
    size_t next{};
    size_t playlist{};
    uint64_t content{};
    uint64_t counts{};
    // 沒有第一次播放時間的，直接相加
    uint64_t loose{};
    // 「第一次播放|歌長」→ 這一組裡最多的次數
    std::unordered_map<std::string, uint64_t> best;
    UINT_PTR timer{};
    titleformat_object::ptr script;
};

Job& job()
{
    static Job instance;
    return instance;
}

void stop_timer(Job& j)
{
    if (j.timer) {
        KillTimer(nullptr, j.timer);
        j.timer = 0;
    }
}

void clear_job(Job& j)
{
    j.running = false;
    j.items.remove_all();
    j.best.clear();
    j.loose = 0;
    j.next = 0;
}

// 標頭那邊是 parseInt(次數, 10) || 0：前面的空白略過，讀到不是數字為止
uint64_t leading_uint(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    uint64_t value{};
    std::from_chars(text.data(), text.data() + text.size(), value);
    return value;
}

// 標頭那邊是 Math.round(+歌長 || 0)：整段不是數字就當 0
long long rounded(std::string_view text)
{
    while (!text.empty() && text.front() == ' ')
        text.remove_prefix(1);
    while (!text.empty() && text.back() == ' ')
        text.remove_suffix(1);
    double value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(value))
        return 0;
    return static_cast<long long>(std::floor(value + 0.5));
}

// 一首的「次數|第一次播放|歌長」記進去（切法同標頭的 sumPlays）
void add_line(Job& j, std::string_view line)
{
    const auto first_bar = line.find('|');
    const auto plays = leading_uint(line.substr(0, first_bar));
    if (!plays)
        return;
    auto rest = first_bar == std::string_view::npos ? std::string_view{} : line.substr(first_bar + 1);
    const auto second_bar = rest.find('|');
    const auto first_played = rest.substr(0, second_bar);
    if (first_played.empty()) {
        j.loose += plays;
        return;
    }
    auto length = second_bar == std::string_view::npos ? std::string_view{} : rest.substr(second_bar + 1);
    length = length.substr(0, length.find('|'));

    std::string key(first_played);
    key += '|';
    key += std::to_string(rounded(length));
    auto& most = j.best[key];
    if (plays > most)
        most = plays;
}

void run_slice();

void CALLBACK on_timer(HWND, UINT, UINT_PTR, DWORD)
{
    run_slice();
}

// 開始算（或發現過期了重新開始）。已經在算同一個狀態、或結果還沒過期，就什麼都不做
void start()
{
    start_queued = false;
    if (core_api::is_shutting_down())
        return;

    auto& j = job();
    const auto content = content_gen.load();
    const auto counts = listening_log::counts_change_generation();
    if (j.running && j.content == content && j.counts == counts)
        return;
    {
        std::scoped_lock lock(result_mutex);
        if (result.valid && result.content == content && result.counts == counts)
            return;
    }
    // 次數表還沒載入完：%cui_play_count% 給的是 foo_playcount 的舊值，不算；載入完世代會變，標頭到時再來問
    if (!listening_log::counts_ready()) {
        clear_job(j);
        stop_timer(j);
        return;
    }

    clear_job(j);
    const auto api = playlist_manager::get();
    const auto active = api->get_active_playlist();
    if (active != pfc_infinite)
        api->playlist_get_all_items(active, j.items);
    j.playlist = active;
    j.content = content;
    j.counts = counts;
    j.running = true;
    if (!j.script.is_valid())
        titleformat_compiler::get()->compile_safe(j.script, plays_script);
    if (!j.timer)
        j.timer = SetTimer(nullptr, 0, USER_TIMER_MINIMUM, on_timer);
}

void run_slice()
{
    auto& j = job();
    if (!j.running || core_api::is_shutting_down()) {
        clear_job(j);
        stop_timer(j);
        return;
    }
    // 算到一半清單或次數變了：這一輪作廢，照新的狀態重來
    if (j.content != content_gen.load() || j.counts != listening_log::counts_change_generation()) {
        j.running = false;
        start();
        return;
    }

    LARGE_INTEGER frequency{};
    LARGE_INTEGER begin{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&begin);
    const auto budget = static_cast<LONGLONG>(slice_ms * static_cast<double>(frequency.QuadPart) / 1000.0);

    pfc::string8 text;
    const auto count = j.items.get_count();
    while (j.next < count) {
        j.items[j.next]->format_title(nullptr, text, j.script, nullptr);
        add_line(j, std::string_view(text.c_str(), text.get_length()));
        ++j.next;
        if ((j.next & 31) == 0) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (now.QuadPart - begin.QuadPart >= budget)
                return;
        }
    }

    uint64_t plays = j.loose;
    for (const auto& [key, most] : j.best)
        plays += most;
    {
        std::scoped_lock lock(result_mutex);
        result = Result{true, plays, count, j.playlist, j.content, j.counts};
    }
    clear_job(j);
    stop_timer(j);
}

class PlaylistCallback : public playlist_callback_impl_base {
public:
    PlaylistCallback()
        : playlist_callback_impl_base(flag_on_items_added | flag_on_items_removed | flag_on_items_modified
              | flag_on_items_replaced | flag_on_playlist_activate | flag_on_playlist_created
              | flag_on_playlists_reorder | flag_on_playlists_removed)
    {
    }

    void on_items_added(size_t, size_t, metadb_handle_list_cref, const bit_array&) override { ++content_gen; }
    void on_items_removed(size_t, const bit_array&, size_t, size_t) override { ++content_gen; }
    void on_items_modified(size_t playlist, const bit_array& mask) override
    {
        // 數到超過門檻就停，不用整份清單掃完
        const auto total = playlist_manager::get()->playlist_get_item_count(playlist);
        if (mask.calc_count(true, 0, total, few_modified_max + 1) > few_modified_max)
            ++content_gen;
    }
    void on_items_replaced(size_t, const bit_array&, const pfc::list_base_const_t<t_on_items_replaced_entry>&) override
    {
        ++content_gen;
    }
    void on_playlist_activate(size_t, size_t) override { ++content_gen; }
    void on_playlist_created(size_t, const char*, size_t) override { ++content_gen; }
    void on_playlists_reorder(const size_t*, size_t) override { ++content_gen; }
    void on_playlists_removed(const bit_array&, size_t, size_t) override { ++content_gen; }
};

std::unique_ptr<PlaylistCallback> g_playlist_callback;

class ListPlaysInitQuit : public initquit {
public:
    void on_init() override { g_playlist_callback = std::make_unique<PlaylistCallback>(); }
    void on_quit() override
    {
        g_playlist_callback.reset();
        auto& j = job();
        clear_job(j);
        stop_timer(j);
        j.script.release();
    }
};

initquit_factory_t<ListPlaysInitQuit> list_plays_initquit;

} // namespace

uint64_t content_generation()
{
    return content_gen.load();
}

std::string field_text()
{
    const auto content = content_gen.load();
    const auto counts = listening_log::counts_change_generation();
    {
        std::scoped_lock lock(result_mutex);
        if (result.valid && result.content == content && result.counts == counts)
            return std::to_string(result.plays) + "|" + std::to_string(result.count) + "|"
                + std::to_string(result.playlist);
    }
    if (!start_queued.exchange(true))
        fb2k::inMainThread([] { start(); });
    return "wait";
}

} // namespace cui::list_plays
