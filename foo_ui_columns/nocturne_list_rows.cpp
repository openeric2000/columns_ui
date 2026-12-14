#include "pch.h"

#include <atomic>
#include <mutex>
#include <vector>

#include "listening_log.h"
#include "nocturne_list_plays.h"
#include "nocturne_list_rows.h"

// 自編版新增（2026-12-14）：標頭網頁「整份重算」要的每一首欄位，分批算好、切成小段交出去。
// 計畫書：Nocturne 工作區 docs\計畫書\播放器與介面\標頭整份重算改由DLL分批準備計畫書.md
//
// 標頭記著大資料夾的標題和資訊列，曲庫加減過歌、標籤改過之後，停 2 秒會在背景整份重算：原本向 fb2k 一次取整份清單
// 每一首的 7 個欄位（list.format），01. 日文歌 5 萬首那一下主執行緒卡 461～485 ms（219 實測）。
// 卡的是 fb2k 一口氣算 5 萬首 × 7 個欄位；字傳進網頁幾乎不佔主執行緒（40 萬字一段只卡 3 ms，219 實測）。
// 所以改成這裡分批算（做法同 nocturne_list_plays.cpp：每批最多 slice_ms 毫秒，下一批用計時器排，畫面有事先做畫面），
// 標題和資訊列的規則照舊留在標頭，這裡只負責交出跟 list.format 一模一樣的每一列。
// - 只記作用中清單一份。清單或次數表變了就算過期；算到一半變了就停，等下次有人讀再從頭算
// - 標題格式欄位不能帶參數，標頭沒辦法指定要第幾段，所以每讀一次給下一段、輪著給，每段自己帶段號；
//   同一次讀取欄位被算了不只一次、漏掉某一段，下一輪輪到時一樣拿得到
// - 5 萬首約十幾 MB，最後一次被讀之後 30 秒沒人讀就放掉

namespace cui::list_rows {

namespace {

// 一段最多多大（UTF-8 位元組）。219 實測中日文 40 萬字一段來回 21 ms、主執行緒最長 3 ms；512 KB 約 17 萬字、約 10 ms
constexpr size_t segment_bytes = 512 * 1024;
// 最後一次被讀之後多久沒人讀就放掉
constexpr ULONGLONG release_after_ms = 30000;
// 格式版本：欄位的內容或標頭要的欄位改了，兩邊一起加，對不上的組合標頭會退回原本的取法
constexpr auto format_version = "r1";
// 列與列之間、開頭那行與第一列之間的分隔：␝（U+241D）
constexpr auto row_separator = "\xE2\x90\x9D";
// 跟標頭 buildView 的 list.format 同一段（欄位之間是 ␞，U+241E）：專輯、歌手、路徑、年份、專輯歌手、類型、
// 播放次數（同標頭的 PLAYS_SCRIPT）
constexpr auto rows_script = "%album%\xE2\x90\x9E%artist%\xE2\x90\x9E%path%\xE2\x90\x9E$left(%date%,4)\xE2\x90\x9E"
                             "%album artist%\xE2\x90\x9E%genre%\xE2\x90\x9E"
                             "$if2(%cui_play_count%,0)|[%first_played%]|%length_seconds%";

// 算好的結果（受 ready_mutex 保護；欄位可能在別的執行緒被讀）
struct Ready {
    bool valid{};
    uint64_t content{};
    uint64_t counts{};
    size_t count{};
    size_t playlist{};
    std::vector<std::string> segments;
    // 下次讀給第幾段
    size_t cursor{};
};
std::mutex ready_mutex;
Ready ready;

// 已經排了一個「開始算」到主執行緒、還沒輪到
std::atomic<bool> start_queued{};
// 最後一次有人讀欄位（GetTickCount64）
std::atomic<ULONGLONG> last_read{};

// 以下只在主執行緒碰
struct Job {
    bool running{};
    metadb_handle_list items;
    size_t next{};
    size_t playlist{};
    uint64_t content{};
    uint64_t counts{};
    std::vector<std::string> segments;
    std::string current;
    UINT_PTR timer{};
    titleformat_object::ptr script;
};

Job& job()
{
    static Job instance;
    return instance;
}

UINT_PTR release_timer{};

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
    j.segments = {};
    j.current = {};
    j.next = 0;
}

void release_ready()
{
    Ready empty;
    std::scoped_lock lock(ready_mutex);
    std::swap(ready, empty);
    // empty 離開這裡時放掉舊的那份（鎖已經解開才放，不擋讀欄位的執行緒太久）
}

void CALLBACK on_release(HWND, UINT, UINT_PTR, DWORD)
{
    KillTimer(nullptr, release_timer);
    release_timer = 0;
    const auto idle = GetTickCount64() - last_read.load();
    if (idle < release_after_ms) {
        release_timer = SetTimer(nullptr, 0, static_cast<UINT>(release_after_ms - idle) + 100, on_release);
        return;
    }
    release_ready();
}

void arm_release()
{
    if (!release_timer)
        release_timer = SetTimer(nullptr, 0, static_cast<UINT>(release_after_ms), on_release);
}

void run_slice();

void CALLBACK on_timer(HWND, UINT, UINT_PTR, DWORD)
{
    run_slice();
}

// 開始算。已經在算同一個狀態、或結果還沒過期，就什麼都不做
void start()
{
    start_queued = false;
    if (core_api::is_shutting_down())
        return;

    auto& j = job();
    const auto content = list_plays::content_generation();
    const auto counts = listening_log::counts_change_generation();
    if (j.running && j.content == content && j.counts == counts)
        return;
    {
        std::scoped_lock lock(ready_mutex);
        if (ready.valid && ready.content == content && ready.counts == counts)
            return;
    }
    clear_job(j);
    // 次數表還沒載入完：%cui_play_count% 給的是 foo_playcount 的舊值，不算；標頭本來就等 %cui_counts_ready%
    if (!listening_log::counts_ready()) {
        stop_timer(j);
        return;
    }
    // 舊的那份已經過期，先放掉，不跟新算的同時佔記憶體
    release_ready();

    const auto api = playlist_manager::get();
    const auto active = api->get_active_playlist();
    if (active != pfc_infinite)
        api->playlist_get_all_items(active, j.items);
    j.playlist = active;
    j.content = content;
    j.counts = counts;
    j.current.reserve(segment_bytes + 4096);
    j.running = true;
    if (!j.script.is_valid())
        titleformat_compiler::get()->compile_safe(j.script, rows_script);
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
    // 算到一半清單或次數變了：這一輪作廢。不自己重來（曲庫正在大量改標籤時會一直重來），等下次有人讀
    if (j.content != list_plays::content_generation() || j.counts != listening_log::counts_change_generation()) {
        clear_job(j);
        stop_timer(j);
        return;
    }

    LARGE_INTEGER frequency{};
    LARGE_INTEGER begin{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&begin);
    const auto budget = static_cast<LONGLONG>(list_plays::slice_ms * static_cast<double>(frequency.QuadPart) / 1000.0);

    pfc::string8 text;
    const auto count = j.items.get_count();
    while (j.next < count) {
        j.items[j.next]->format_title(nullptr, text, j.script, nullptr);
        if (!j.current.empty())
            j.current += row_separator;
        j.current.append(text.c_str(), text.get_length());
        ++j.next;
        if (j.current.size() >= segment_bytes) {
            j.segments.push_back(std::move(j.current));
            j.current = {};
            j.current.reserve(segment_bytes + 4096);
        }
        if ((j.next & 15) == 0) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (now.QuadPart - begin.QuadPart >= budget)
                return;
        }
    }

    // 最後一段（空清單也給一段空的，標頭才知道算完了）
    if (!j.current.empty() || j.segments.empty())
        j.segments.push_back(std::move(j.current));
    {
        std::scoped_lock lock(ready_mutex);
        ready = Ready{true, j.content, j.counts, count, j.playlist, std::move(j.segments), 0};
    }
    last_read = GetTickCount64();
    arm_release();
    clear_job(j);
    stop_timer(j);
}

class ListRowsInitQuit : public initquit {
public:
    void on_quit() override
    {
        auto& j = job();
        clear_job(j);
        stop_timer(j);
        j.script.release();
        if (release_timer) {
            KillTimer(nullptr, release_timer);
            release_timer = 0;
        }
        release_ready();
    }
};

initquit_factory_t<ListRowsInitQuit> list_rows_initquit;

} // namespace

std::string field_text()
{
    const auto content = list_plays::content_generation();
    const auto counts = listening_log::counts_change_generation();
    last_read = GetTickCount64();
    {
        std::scoped_lock lock(ready_mutex);
        if (ready.valid && ready.content == content && ready.counts == counts && !ready.segments.empty()) {
            const auto index = ready.cursor;
            ready.cursor = (index + 1) % ready.segments.size();
            const auto& segment = ready.segments[index];
            std::string text = format_version;
            text += "|" + std::to_string(ready.content) + "." + std::to_string(ready.counts);
            text += "|" + std::to_string(index) + "|" + std::to_string(ready.segments.size());
            text += "|" + std::to_string(ready.count) + "|" + std::to_string(ready.playlist);
            text.reserve(text.size() + 3 + segment.size());
            text += row_separator;
            text += segment;
            return text;
        }
    }
    if (!start_queued.exchange(true))
        fb2k::inMainThread([] { start(); });
    return "wait";
}

} // namespace cui::list_rows
