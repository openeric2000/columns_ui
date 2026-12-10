#include "pch.h"

#include <shlwapi.h>
#include <timeapi.h>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "next_track_toast.h"
#if __has_include("nocturne_build_info.h")
#include "nocturne_build_info.h"
#endif
#include "font_utils.h"
#include "menu_items.h"
#include "nocturne_segment.h"
#include "nocturne_surface.h"
#include "nocturne_text.h"
#include "nocturne_timing.h"
#include "now_playing_early_switch.h"
#include "splitter.h"

#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "winmm.lib")

namespace cui::next_track_toast {

fbh::ConfigBool enabled(GUID{0x6f1d7a40, 0x2c19, 0x4b8e, {0x9a, 0x35, 0x0d, 0xc4, 0x71, 0xe8, 0x52, 0x1b}}, true);
fbh::ConfigUint32 seconds(
    GUID{0x3a92e6b1, 0x8d47, 0x4f60, {0xb1, 0x2e, 0x5c, 0x07, 0x9f, 0xa3, 0x68, 0xd4}}, default_seconds);
fbh::ConfigBool show_seconds_in_ring(
    GUID{0xc84b0f27, 0x5e13, 0x49aa, {0x8f, 0x61, 0xd2, 0x3b, 0x90, 0x17, 0xea, 0x45}}, true);
fbh::ConfigBool show_cover(GUID{0x15e7d9c3, 0xa046, 0x4d12, {0xbb, 0x78, 0x31, 0xf4, 0x6a, 0x8c, 0x02, 0xe9}}, true);
fbh::ConfigBool show_source_tag(
    GUID{0x9d03b6e8, 0x7f2a, 0x4c55, {0xa4, 0x19, 0x68, 0xe0, 0x2d, 0xb7, 0x53, 0xfc}}, true);
fbh::ConfigUint32 position(
    GUID{0x5d2f8c17, 0x4a63, 0x4e9b, {0xb0, 0xd1, 0x86, 0xc3, 0xe7, 0xa2, 0xf5, 0x94}}, position_bottom_right);
// （原本的 size_index 設定 2026-11-12 拿掉，改成 auto_size_percent；GUID 6f1c2f68-295e-48fd-a640-95d521333370 不要再拿來用）

namespace {

// 卡片大小（百分比）跟著展開頁高度（DIP）走：高 880 DIP（169 的展開頁）是 100%，
// 夾在原本設定頁最小與最大的 85%～140% 之間，取到 5% 一格，拖視窗邊緣時才不會每一格都重建卡片
constexpr double auto_size_reference_dip = 880;
constexpr int auto_size_min_percent = 85;
constexpr int auto_size_max_percent = 140;

int auto_size_percent(double stage_height_dip)
{
    const auto raw = stage_height_dip / auto_size_reference_dip * 100.0;
    const auto stepped = static_cast<int>(std::lround(raw / 5.0)) * 5;
    return std::clamp(stepped, auto_size_min_percent, auto_size_max_percent);
}

using panels::splitter::FlatSplitterPanel;
using Clock = std::chrono::steady_clock;

constexpr wchar_t toast_class_name[] = L"columns_ui_next_track_toast";
constexpr wchar_t timer_class_name[] = L"columns_ui_next_track_toast_timer";
constexpr UINT_PTR timer_id = 1;
// 「動畫中」的代號：實際改由 FrameClock 跟著螢幕刷新驅動（每秒約 frame_target_fps 格），閒置時才用 interval_idle_ms 的 WM_TIMER
constexpr UINT interval_active_ms = 16;
constexpr UINT interval_idle_ms = 150;
// 倒數圈、淡入淡出每秒幾格（2026-11-30）：原本 16 ms 的 WM_TIMER 就算要求 1 ms 計時精度，錄影量到只有每秒約 40 次、間隔不平均。
// 改跟 VU 一樣用 FrameClock，240 Hz 螢幕每 2 次刷新一格
constexpr double frame_target_fps = 120.0;

double frame_clock_every()
{
    DWM_TIMING_INFO info{};
    info.cbSize = sizeof(info);
    if (FAILED(DwmGetCompositionTimingInfo(nullptr, &info)) || info.rateRefresh.uiDenominator == 0)
        return 1.0;
    const auto refresh = static_cast<double>(info.rateRefresh.uiNumerator) / info.rateRefresh.uiDenominator;
    return std::max(1.0, refresh / frame_target_fps);
}
// 淡入拉長到 0.8 秒、淡出 0.5 秒，原本 0.3 秒太突然（2026-11-02）
constexpr double fade_in_seconds = 0.8;
constexpr double fade_out_seconds = 0.5;
// 單次動畫最多推進這麼多秒：主執行緒卡住（例如換曲）時，淡入淡出順著時間拖長，不會一次跳一大截（原本 0.1 秒）
constexpr double max_step_seconds = 0.04;
// 換曲後這段時間不顯示提示，避免換曲瞬間播放位置還沒更新而誤判
constexpr auto suppress_after_new_track = std::chrono::milliseconds(1500);
// 提示淡入時從上方多少 DIP 滑下來
constexpr double slide_dip = 6;
constexpr auto next_refresh_interval = std::chrono::seconds(1);

std::atomic<bool> g_alive{false};

// ===== 診斷（2026-11-02，暫時的，找到原因後整段拿掉）=====
// 使用者回報：歌播到剩 10 秒、提示要出現時，播放列右下的播放時間停住一兩秒，提示晚了 3～4 秒才出現（剩 7、6 秒），很難重現。
// 提示靠主執行緒的計時器驅動（閒置時每 150 ms 一次），晚這麼久代表主執行緒當時被卡住，但不知道是誰卡的。
// 這裡只在「卡住」時寫檔，平常不寫：
// - 計時器與上一次相隔太久，或 tick 裡某一段做太久：記下是哪一段、當時剩幾秒、下一首與目前這首放在哪種磁碟
// - 提示第一次出現時記下當時剩幾秒（正常是 10，晚了就看得出來）
// - 另開一條監看執行緒：主執行緒超過 hang_sample_ms 沒進計時器，就暫停它一瞬間、複製堆疊、馬上讓它繼續，
//   事後把堆疊裡落在程式碼區的位址換成「模組名稱＋位移」，看是哪個元件卡住（掃堆疊猜的，不是精確的呼叫堆疊）
// 檔案：<profile>\nocturne_toast_diag.log，超過 512 KB 就從頭寫
namespace diag {

constexpr int64_t gap_log_ms = 400;
constexpr double section_log_ms = 30;
constexpr int64_t hang_sample_ms = 700;
constexpr int64_t hang_resample_ms = 1500;
constexpr int hang_samples_per_stall = 3;
constexpr int hang_samples_per_session = 30;
constexpr size_t stack_copy_bytes = 64 * 1024;
constexpr int max_stack_lines = 40;
constexpr LONGLONG log_max_bytes = 512 * 1024;

// 主執行緒最近一次進 tick 的時間（steady 時鐘，毫秒），監看執行緒用它判斷主執行緒是不是卡住
std::atomic<int64_t> last_tick_ms{0};
// 寫進紀錄的背景資訊：最近一次算出的剩餘毫秒（-1＝不在倒數）、下一首與目前這首放在哪
// （磁碟代號；N＝網路路徑；?＝其他；-＝不知道）
std::atomic<int> remaining_ms{-1};
std::atomic<char> next_where{'-'};
std::atomic<char> current_where{'-'};
std::mutex log_mutex;
HANDLE ui_thread{};
HANDLE stop_event{};
std::thread watchdog;

int64_t now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

char where_of(const metadb_handle_ptr& handle)
{
    if (handle.is_empty())
        return '-';

    const char* path = handle->get_path();
    if (std::strncmp(path, "file://\\\\", 9) == 0)
        return 'N';
    if (std::strncmp(path, "file://", 7) == 0 && path[7] && path[8] == ':')
        return static_cast<char>(std::toupper(static_cast<unsigned char>(path[7])));
    return '?';
}

std::string state_text()
{
    char buffer[96];
    std::snprintf(buffer, sizeof(buffer), "remaining=%d ms next=%c current=%c", remaining_ms.load(), next_where.load(),
        current_where.load());
    return buffer;
}

std::wstring log_path()
{
    static const auto path = [] {
        const pfc::string8 native = ::filesystem::g_get_native_path(core_api::get_profile_path());
        return std::wstring(pfc::stringcvt::string_wide_from_utf8(native.c_str()).get_ptr())
            + L"\\nocturne_toast_diag.log";
    }();
    return path;
}

void write_line(const std::string& text)
{
    SYSTEMTIME time{};
    GetLocalTime(&time);
    char head[32];
    std::snprintf(head, sizeof(head), "%02d:%02d:%02d.%03d  ", time.wHour, time.wMinute, time.wSecond,
        time.wMilliseconds);

    std::string line = head;
    for (const auto character : text) {
        if (character == '\n')
            line += '\r';
        line += character;
    }
    line += "\r\n";

    std::lock_guard lock(log_mutex);
    const auto path = log_path();
    wil::unique_hfile file(CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    LARGE_INTEGER size{};
    if (file && GetFileSizeEx(file.get(), &size) && size.QuadPart > log_max_bytes) {
        file.reset();
        file.reset(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr));
    }
    if (!file)
        return;

    DWORD written{};
    WriteFile(file.get(), line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
}

void note(const char* format, ...)
{
    char buffer[512];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    write_line(buffer);
}

// 計時一段程式，超過 section_log_ms 才寫紀錄
class Section {
public:
    explicit Section(const char* name) : m_name(name), m_start(Clock::now()) {}
    Section(const Section&) = delete;
    Section& operator=(const Section&) = delete;

    ~Section()
    {
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - m_start).count();
        if (ms >= section_log_ms)
            note("SLOW %s %.0f ms  %s", m_name, ms, state_text().c_str());
    }

private:
    const char* m_name;
    Clock::time_point m_start;
};

// 每次進 tick 呼叫：記下時間給監看執行緒，與上一次相隔太久就寫紀錄
void on_tick()
{
    const auto now = now_ms();
    const auto previous = last_tick_ms.exchange(now);
    if (previous && now - previous > gap_log_ms)
        note("TICK GAP %lld ms  %s", static_cast<long long>(now - previous), state_text().c_str());
}

// 位址若落在某個模組的程式碼區，傳回「模組名稱+位移」，否則傳回空字串
std::string module_offset(uintptr_t address)
{
    if (address < 0x10000 || address > 0x00007FFFFFFEFFFFull)
        return {};

    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) || info.State != MEM_COMMIT
        || info.Type != MEM_IMAGE)
        return {};

    constexpr DWORD executable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(info.Protect & executable))
        return {};

    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(static_cast<HMODULE>(info.AllocationBase), path, MAX_PATH))
        return {};

    const pfc::stringcvt::string_utf8_from_wide name(PathFindFileNameW(path));
    char buffer[MAX_PATH * 2];
    std::snprintf(buffer, sizeof(buffer), "%s+0x%llx", name.get_ptr(),
        static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(info.AllocationBase)));
    return buffer;
}

// 暫停主執行緒一瞬間，只做不會用到鎖的事（讀暫存器、複製堆疊），馬上讓它繼續；傳回複製到的位元組數
size_t capture_stack(CONTEXT& thread_context, BYTE* buffer, size_t size)
{
    if (SuspendThread(ui_thread) == static_cast<DWORD>(-1))
        return 0;

    thread_context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    SIZE_T copied = 0;
    MEMORY_BASIC_INFORMATION info{};
    // 一次讀太多超過堆疊邊界會整段失敗（獨立測試：64 KB 讀到 0 位元組），所以只讀到這段記憶體區域的結尾
    if (GetThreadContext(ui_thread, &thread_context)
        && VirtualQuery(reinterpret_cast<const void*>(thread_context.Rsp), &info, sizeof(info))) {
        const auto region_end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        const auto available = region_end > thread_context.Rsp ? region_end - thread_context.Rsp : 0;
        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(thread_context.Rsp), buffer,
            std::min<size_t>(size, available), &copied);
    }

    ResumeThread(ui_thread);
    return copied;
}

void report_stack(const CONTEXT& thread_context, const BYTE* stack, size_t size, int64_t stalled_ms, int sample)
{
    std::string text = "HANG stalled=" + std::to_string(stalled_ms) + " ms sample=" + std::to_string(sample) + "  "
        + state_text() + "\n  rip=" + module_offset(thread_context.Rip);

    std::string previous;
    int lines = 0;
    for (size_t offset = 0; offset + sizeof(uintptr_t) <= size && lines < max_stack_lines; offset += sizeof(uintptr_t)) {
        uintptr_t value{};
        std::memcpy(&value, stack + offset, sizeof(value));
        auto where = module_offset(value);
        if (where.empty() || where == previous)
            continue;

        char prefix[24];
        std::snprintf(prefix, sizeof(prefix), "\n  +0x%zx ", offset);
        text += prefix + where;
        previous = std::move(where);
        ++lines;
    }

    write_line(text);
}

void watchdog_main()
{
    std::vector<BYTE> stack(stack_copy_bytes);
    int64_t tracked_tick = 0;
    int64_t next_sample_at = hang_sample_ms;
    int samples_in_stall = 0;
    int samples = 0;

    while (WaitForSingleObject(stop_event, 100) == WAIT_TIMEOUT) {
        const auto last = last_tick_ms.load();
        if (last == 0)
            continue;

        // 主執行緒又進過 tick＝上一次卡住結束了，重新計
        if (last != tracked_tick) {
            tracked_tick = last;
            next_sample_at = hang_sample_ms;
            samples_in_stall = 0;
        }

        const auto stalled = now_ms() - last;
        if (stalled < next_sample_at || samples_in_stall >= hang_samples_per_stall || samples >= hang_samples_per_session)
            continue;

        CONTEXT thread_context{};
        const auto copied = capture_stack(thread_context, stack.data(), stack.size());
        ++samples;
        ++samples_in_stall;
        next_sample_at += hang_resample_ms;

        if (copied > 0)
            report_stack(thread_context, stack.data(), copied, stalled, samples);
    }
}

// 在主執行緒呼叫
void start()
{
    if (watchdog.joinable())
        return;

    ui_thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, GetCurrentThreadId());
    stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ui_thread || !stop_event) {
        if (ui_thread)
            CloseHandle(std::exchange(ui_thread, nullptr));
        if (stop_event)
            CloseHandle(std::exchange(stop_event, nullptr));
        return;
    }

    note("DIAG START");
    watchdog = std::thread(watchdog_main);
}

void stop()
{
    if (!watchdog.joinable())
        return;

    SetEvent(stop_event);
    watchdog.join();
    CloseHandle(std::exchange(ui_thread, nullptr));
    CloseHandle(std::exchange(stop_event, nullptr));
}

} // namespace diag

// 版面（DIP，乘上主視窗的縮放比例才是實際像素）
// 2026-11-02 219（125%）版：實際約 620×120，預設放右下；離左右邊 60（右邊對齊播放列「0.00 dB」文字的右緣）、離上緣 115、離下緣 50；169 之後再調
struct Layout {
    int width, height, margin_side, margin_top, margin_bottom;
    int pad_left, pad_right, gap, radius;
    int ring, cover, cover_radius, tag_pad_x, tag_pad_y;
    float stroke, font_caption, font_tag, font_title, font_sub, font_number, line_gap;

    explicit Layout(double scale)
    {
        const auto px = [scale](double dip) { return static_cast<int>(std::lround(dip * scale)); };
        const auto fpx = [scale](double dip) { return static_cast<float>(dip * scale); };
        width = px(496);
        height = px(96);
        margin_side = px(48);
        margin_top = px(92);
        margin_bottom = px(40);
        pad_left = px(21);
        pad_right = px(24);
        gap = px(16);
        radius = px(nocturne_surface::card_radius_dip); // 統一圓角（原本 16）
        ring = px(46);
        cover = px(67);
        cover_radius = px(8);
        tag_pad_x = px(7);
        tag_pad_y = px(3);
        stroke = std::max(2.f, fpx(2.6));
        font_caption = fpx(15);
        font_tag = fpx(13);
        font_title = fpx(24);
        font_sub = fpx(16);
        font_number = fpx(19);
        line_gap = fpx(2);
    }
};

// 每行字的行框高度（字級的倍數）
constexpr float line_box_ratio = 1.25f;
// 字的視覺中心在基線上方多少（字級的倍數），用來把字放在行框正中央
constexpr float ink_center_above_baseline = 0.38f;

struct NextTrack {
    metadb_handle_ptr handle;
    bool from_queue{};
};

enum class OrderKind { sequential, repeat_playlist, repeat_track, random };

OrderKind get_order_kind(const service_ptr_t<playlist_manager>& playlists)
{
    const auto index = playlists->playback_order_get_active();
    const std::string_view name = playlists->playback_order_get_name(index);

    if (name.find("Repeat (track)") != std::string_view::npos)
        return OrderKind::repeat_track;
    if (name.find("Repeat (playlist)") != std::string_view::npos)
        return OrderKind::repeat_playlist;
    if (name.find("Random") != std::string_view::npos || name.find("Shuffle") != std::string_view::npos)
        return OrderKind::random;
    if (name == "Default")
        return OrderKind::sequential;

    // 名稱不認得（外掛加的順序，或名稱不是英文）：照核心內建順序的編號
    switch (index) {
    case 0:
        return OrderKind::sequential;
    case 1:
        return OrderKind::repeat_playlist;
    case 2:
        return OrderKind::repeat_track;
    default:
        return OrderKind::random;
    }
}

// 每份清單上次播到哪一列（清單索引 → 那一列與那首歌）。核心自己有記但沒有 API 可讀，所以換歌時自己記；
// 清單新增、刪除、重排時索引會錯位，整個清掉。只在主執行緒讀寫（清單與播放回呼、計時器）
struct LastPlayed {
    size_t item{};
    metadb_handle_ptr handle;
};
std::unordered_map<size_t, LastPlayed> g_last_played;

// 那份清單上次播到的是現在的第幾列（清單內容變過就用那首歌找）；沒記錄或找不到傳回 pfc_infinite
size_t last_played_item(const service_ptr_t<playlist_manager>& playlists, size_t playlist)
{
    const auto found = g_last_played.find(playlist);
    if (found == g_last_played.end())
        return pfc_infinite;

    metadb_handle_ptr handle;
    if (playlists->playlist_get_item_handle(handle, playlist, found->second.item) && handle == found->second.handle)
        return found->second.item;

    pfc::list_t<metadb_handle_ptr> items;
    playlists->playlist_get_all_items(playlist, items);
    return items.find_item(found->second.handle);
}

// 播放跟隨游標、而且目前顯示的清單不是播放中那份時，核心播完看的是目前顯示那份清單的游標。
// 2026-12-08 使用者錄了三支影片，再用開發版的自我測試（Help/NocturneSelfTestNextTrack）逐項證實：
// - 游標停在那份清單上次播到的那首：接它的下一列（切過去沒點、反白是上次播的那首）
// - 游標停在別首：接游標那首（不管是播放中點的，還是更早就停在那裡）
// - 沒有游標：接上次播到那首的下一列；這次開啟還沒播過的清單接第一列
// 重開 fb2k 後核心也不記得上次播到哪（2026-12-08 自我測試 NocturneSelfTestRestartPrep／Check 實測）：
// 游標停在上一次開啟時播的那首 → 接游標那首；沒有游標 → 接第一列，跟這裡沒記錄時的算法一致
std::optional<NextTrack> resolve_in_active_playlist(
    const service_ptr_t<playlist_manager>& playlists, size_t playlist, OrderKind order)
{
    const auto count = playlists->playlist_get_item_count(playlist);
    auto focus = playlists->playlist_get_focus_item(playlist);
    if (focus >= count)
        focus = pfc_infinite;
    const auto last = last_played_item(playlists, playlist);

    size_t next = 0;
    if (focus != pfc_infinite && focus != last) {
        next = focus;
    } else {
        const auto base = focus != pfc_infinite ? focus : last;
        next = base == pfc_infinite ? 0 : base + 1;
        if (next >= count) {
            if (order != OrderKind::repeat_playlist || count == 0)
                return {};
            next = 0;
        }
    }

    metadb_handle_ptr handle;
    if (!playlists->playlist_get_item_handle(handle, playlist, next))
        return {};

    return NextTrack{std::move(handle), false};
}

// 決定下一首（行為邊界 B，見 docs 預覽頁）；沒有下一首或猜不準（隨機、單曲循環）傳回空
// now_playing 為空表示沒在播放，只認佇列
std::optional<NextTrack> resolve_next(const metadb_handle_ptr& now_playing)
{
    const auto playlists = playlist_manager::get();

    if (playlists->queue_get_count() > 0) {
        pfc::list_t<t_playback_queue_item> queue;
        playlists->queue_get_contents(queue);
        if (queue.get_count() > 0 && queue[0].m_handle.is_valid())
            return NextTrack{queue[0].m_handle, true};
    }

    if (!now_playing.is_valid())
        return {};

    const auto order = get_order_kind(playlists);
    if (order == OrderKind::random || order == OrderKind::repeat_track)
        return {};

    const bool follows_cursor
        = config_object::g_get_data_bool_simple(standard_config_objects::bool_playback_follows_cursor, false);

    // 播放中切到別份清單：照那份清單的游標算（見 resolve_in_active_playlist）
    if (follows_cursor) {
        const auto active = playlists->get_active_playlist();
        if (active != pfc_infinite && active != playlists->get_playing_playlist())
            return resolve_in_active_playlist(playlists, active, order);
    }

    size_t playlist = pfc_infinite;
    size_t index = pfc_infinite;

    if (!playlists->get_playing_item_location(&playlist, &index)) {
        // 核心記的「正在播的那一項」已經不在清單裡（例如 Album list 換過資料夾）：在播放中那份清單用檔案找同一首，
        // 找不到 index 就留著 pfc_infinite（下面跟隨游標還是要看）
        playlist = playlists->get_playing_playlist();
        if (playlist == pfc_infinite)
            return {};

        pfc::list_t<metadb_handle_ptr> items;
        playlists->playlist_get_all_items(playlist, items);
        index = items.find_item(now_playing);
    }

    // 播放跟隨游標：游標（反白）停在別的項目時，下一首就是它（2026-11-03 錄影證實：Album list 換了資料夾、
    // 正在播的那首已不在清單裡，核心播完仍接新清單反白的那首，所以這裡不能要求找得到正在播的那首）
    if (follows_cursor) {
        const auto focus = playlists->playlist_get_focus_item(playlist);
        if (focus != pfc_infinite && focus != index) {
            metadb_handle_ptr handle;
            if (playlists->playlist_get_item_handle(handle, playlist, focus))
                return NextTrack{std::move(handle), false};
        }
    }

    const auto count = playlists->playlist_get_item_count(playlist);

    // 找不到正在播的那首、又沒有可跟隨的反白（Album list 換了資料夾但沒點任何歌）：
    // 2026-11-05 使用者確認核心會接新清單的第一首（預設與重複清單順序）
    size_t next = index == pfc_infinite ? 0 : index + 1;

    if (next >= count) {
        if (index == pfc_infinite || order != OrderKind::repeat_playlist || count == 0)
            return {};
        next = 0;
    }

    metadb_handle_ptr handle;
    if (!playlists->playlist_get_item_handle(handle, playlist, next))
        return {};

    return NextTrack{std::move(handle), false};
}

std::wstring format_track_text(const metadb_handle_ptr& handle, const char* script)
{
    diag::Section section("format_title");
    service_ptr_t<titleformat_object> object;
    titleformat_compiler::get()->compile_safe(object, script);

    pfc::string8 text;
    handle->format_title(nullptr, text, object, nullptr);
    return pfc::stringcvt::string_wide_from_utf8(text.c_str()).get_ptr();
}

// 提示畫面上要顯示的文字與開關（內容變了才重畫靜態的那一層）
struct Content {
    bool show_number{};
    bool show_cover{};
    bool show_tag{};
    std::wstring caption;
    std::wstring tag;
    std::wstring title;
    std::wstring artist;
};

Gdiplus::Color rgba(BYTE a, BYTE r, BYTE g, BYTE b)
{
    return Gdiplus::Color(a, r, g, b);
}

using nocturne_surface::add_rounded;
// 主題字型（Columns UI 的 Common (labels)，找不到就用系統無襯線）與樣式統一用 nocturne_surface.h 那份（2026-12-01 抽共用）
using nocturne_surface::regular_style;
using nocturne_surface::theme_family;

// 暖機 GDI+ 的字型表：進程裡第一次依名稱建立字型家族時，GDI+ 要列舉整台電腦的字型、建內部字型表，
// 實測 219 要 1.4 秒、169 要 3 秒左右（跟裝了多少字型有關），之後都有快取。不先做的話，第一次顯示提示就在
// 主執行緒上做這一步，整個介面（進度條、播放時間）停住，提示也晚出現（待辦第 10 項）。
// 啟動時放到背景執行緒做。這裡自己握一份 GDI+ 的啟動計數直到結束：主視窗那份還沒啟動時，暖機用的那份一關，
// 剛建好的字型表會跟著被丟掉
namespace font_warm_up {

ULONG_PTR token{};
bool started{};
std::thread worker;
// 做完（或根本沒跑成：取不到字型名稱、GDI+ 啟動失敗）就是 true，等它的人（輸出裝置顯示）不會永遠等下去（2026-11-05）
std::atomic<bool> done{false};
// 等暖機的人留下的 callback，只在主執行緒碰
std::vector<std::function<void()>> callbacks;

// 在暖機的背景執行緒上呼叫：旗標立起來，再回主執行緒把等著的 callback 一起叫醒
void finish()
{
    done = true;
    fb2k::inMainThread([] {
        auto pending = std::move(callbacks);
        callbacks.clear();
        for (auto& callback : pending)
            callback();
    });
}

void start()
{
    // 字型名稱在主執行緒讀，跟畫提示時用的是同一個字型（Common (labels)）
    std::wstring face_name;
    try {
        face_name = fonts::get_log_font_with_fallback(fonts::labels_font_id).lfFaceName;
    } catch (...) {
        finish();   // 沒跑成也算做完，而且要叫醒已經登記等著的人，不然它們會永遠藏著
        return;
    }

    const Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) {
        finish();
        return;
    }
    started = true;

    worker = std::thread([face_name = std::move(face_name)] {
        {
            const Gdiplus::FontFamily family(face_name.c_str());
            if (family.GetLastStatus() == Gdiplus::Ok) {
                // 順便建一個字型，把字型的度量資料也載進來
                const Gdiplus::Font font(&family, 16.f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                (void)font;
            }
        }
        finish();
    });
}

void stop()
{
    if (worker.joinable())
        worker.join();

    if (started) {
        Gdiplus::GdiplusShutdown(token);
        started = false;
    }
}

} // namespace font_warm_up

// 卡片底的不透明度（0～255）。原本 242（約 95%，幾乎實心）；展開頁封面虛化背景預設開啟後背景會依封面變藍、綠、粉紅，
// 實心深灰卡片和背景色不搭，所以透出底色（2026-11-08 使用者要求）。第一次調到 205（80%）在深色底上肉眼幾乎看不出差別，
// 使用者回報「似乎沒動」，所以再降到 150（約 59%）。再透明的話，卡片後面若剛好是亮的文字或圖（播放清單、封面）會透出殘影、壓到卡片上的字
constexpr BYTE card_alpha = 150;

// 靜態那一層：卡片底、封面、文字（換歌或換設定才重畫）
void draw_static_layer(Gdiplus::Bitmap& bitmap, const Layout& layout, const Content& content, Gdiplus::Bitmap* cover)
{
    Gdiplus::Graphics g(&bitmap);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
    g.Clear(Gdiplus::Color(0, 0, 0, 0));
    g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);

    const auto width = static_cast<float>(layout.width);
    const auto height = static_cast<float>(layout.height);

    // 底色、細邊跟其他浮動元件統一（nocturne_surface.h），不透明度維持 card_alpha（半透明，透出展開頁背景色）
    Gdiplus::GraphicsPath card;
    add_rounded(card, Gdiplus::RectF(0.5f, 0.5f, width - 1, height - 1), static_cast<float>(layout.radius));
    Gdiplus::SolidBrush background(nocturne_surface::fill_colour(card_alpha));
    g.FillPath(&background, &card);
    Gdiplus::Pen border(nocturne_surface::edge_colour(), 1.f);
    g.DrawPath(&border, &card);

    auto x = static_cast<float>(layout.pad_left + layout.ring + layout.gap);

    if (content.show_cover) {
        const Gdiplus::RectF box(x, (height - layout.cover) / 2.f, static_cast<float>(layout.cover),
            static_cast<float>(layout.cover));
        Gdiplus::GraphicsPath cover_path;
        add_rounded(cover_path, box, static_cast<float>(layout.cover_radius));

        if (cover) {
            g.SetClip(&cover_path);
            g.DrawImage(cover, box);
            g.ResetClip();
        } else {
            Gdiplus::SolidBrush placeholder(rgba(255, 43, 43, 43));
            g.FillPath(&placeholder, &cover_path);

            // 沒封面：畫跟專輯標頭（index.html 的 .cover svg）同款的雙圓圖示
            // 外圓半徑 9、內圓半徑 2.5、線寬 1.5（都是 24 格的座標），圖示寬度佔方塊的 34%
            const auto unit = box.Width * 0.34f / 24.f;
            const auto centre_x = box.X + box.Width / 2.f;
            const auto centre_y = box.Y + box.Height / 2.f;
            Gdiplus::Pen icon_pen(rgba(255, 150, 150, 150), 1.5f * unit);
            g.DrawEllipse(&icon_pen, centre_x - 9.f * unit, centre_y - 9.f * unit, 18.f * unit, 18.f * unit);
            g.DrawEllipse(&icon_pen, centre_x - 2.5f * unit, centre_y - 2.5f * unit, 5.f * unit, 5.f * unit);
        }
        x += static_cast<float>(layout.cover + layout.gap);
    }

    const auto text_width = width - layout.pad_right - x;
    if (text_width <= 0)
        return;

    const auto family = theme_family();
    const auto style = regular_style(*family);
    const Gdiplus::Font caption_font(family.get(), layout.font_caption, style, Gdiplus::UnitPixel);
    const Gdiplus::Font tag_font(family.get(), layout.font_tag, style, Gdiplus::UnitPixel);
    const Gdiplus::Font title_font(family.get(), layout.font_title, style, Gdiplus::UnitPixel);
    const Gdiplus::Font sub_font(family.get(), layout.font_sub, style, Gdiplus::UnitPixel);

    // 每行用固定行框，不用字型自己的行高：主題字型（DFHanziPen）行高是字級的 1.5 倍，三行加起來會塞滿卡片、文字貼上緣
    const auto caption_box = layout.font_caption * line_box_ratio;
    const auto title_box = layout.font_title * line_box_ratio;
    const auto sub_box = layout.font_sub * line_box_ratio;
    const auto block_height = caption_box + title_box + sub_box + layout.line_gap * 2;
    auto y = (height - block_height) / 2.f;

    // GDI+ 畫字的 y 是字高頂端，基線在其下方 ascent 處；這裡換算成讓字的視覺中心落在行框正中央的 y
    const auto em_height = static_cast<float>(family->GetEmHeight(style));
    const auto text_top = [&](float box_top, float box_height, float font_size) {
        const auto ascent = font_size * family->GetCellAscent(style) / em_height;
        return box_top + box_height / 2.f + font_size * ink_center_above_baseline - ascent;
    };
    const auto cell_height = [&](float font_size) {
        return font_size * (family->GetCellAscent(style) + family->GetCellDescent(style)) / em_height;
    };

    Gdiplus::StringFormat caption_format(Gdiplus::StringFormat::GenericTypographic());
    caption_format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
    Gdiplus::StringFormat line_format;
    line_format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    line_format.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);

    const Gdiplus::SolidBrush muted(rgba(255, 170, 170, 170));
    const Gdiplus::SolidBrush bright(rgba(255, 241, 241, 241));

    // 第一行：「下一首」＋來源標籤
    g.DrawString(content.caption.c_str(), -1, &caption_font,
        Gdiplus::PointF(x, text_top(y, caption_box, layout.font_caption)), &caption_format, &muted);

    if (content.show_tag && !content.tag.empty()) {
        Gdiplus::RectF caption_bounds;
        g.MeasureString(
            content.caption.c_str(), -1, &caption_font, Gdiplus::PointF(0, 0), &caption_format, &caption_bounds);

        Gdiplus::RectF tag_bounds;
        g.MeasureString(content.tag.c_str(), -1, &tag_font, Gdiplus::PointF(0, 0), &caption_format, &tag_bounds);

        const auto pill_height = layout.font_tag + layout.tag_pad_y * 2;
        const auto pill_x = x + caption_bounds.Width + layout.gap * 0.6f;
        const auto pill_y = y + (caption_box - pill_height) / 2.f;
        Gdiplus::GraphicsPath pill;
        add_rounded(pill,
            Gdiplus::RectF(pill_x, pill_y, tag_bounds.Width + layout.tag_pad_x * 2, pill_height), pill_height / 2.f);
        Gdiplus::Pen pill_border(rgba(56, 255, 255, 255), 1.f);
        g.DrawPath(&pill_border, &pill);

        const Gdiplus::SolidBrush tag_brush(rgba(255, 207, 207, 207));
        g.DrawString(content.tag.c_str(), -1, &tag_font,
            Gdiplus::PointF(pill_x + layout.tag_pad_x, text_top(pill_y, pill_height, layout.font_tag)),
            &caption_format, &tag_brush);
    }
    y += caption_box + layout.line_gap;

    // 第二行：歌名；第三行：歌手
    g.DrawString(content.title.c_str(), -1, &title_font,
        Gdiplus::RectF(x, text_top(y, title_box, layout.font_title), text_width, cell_height(layout.font_title)),
        &line_format, &bright);
    y += title_box + layout.line_gap;

    g.DrawString(content.artist.c_str(), -1, &sub_font,
        Gdiplus::RectF(x, text_top(y, sub_box, layout.font_sub), text_width, cell_height(layout.font_sub)),
        &line_format, &muted);
}

// 倒數圈每格都要用的 GDI+ 物件（2026-11-30）：原本每格重建字型家族、字型、StringFormat、畫筆，倒數改成每秒 120 格後存起來。
// 卡片收掉時（destroy_window）一起清掉：不能留到程式結束才由靜態物件解構，那時 GDI+ 可能已經關了
struct RingCache {
    std::unique_ptr<Gdiplus::Pen> track;
    std::unique_ptr<Gdiplus::Pen> arc;
    float stroke{};
    std::unique_ptr<Gdiplus::FontFamily> family;
    Gdiplus::FontStyle style{Gdiplus::FontStyleRegular};
    std::unique_ptr<Gdiplus::Font> font;
    float font_size{};
    std::unique_ptr<Gdiplus::StringFormat> format;

    void reset() { *this = RingCache{}; }
};

// 動態那一層：倒數圈（每格重畫）。skip_glyph＝滑鼠停在卡片上：圈裡的數字換成「⏭」，告訴人點下去是跳到下一首（2026-11-12）
void draw_ring(Gdiplus::Bitmap& bitmap, RingCache& cache, const Layout& layout, const Content& content, double ratio,
    int number, bool skip_glyph)
{
    Gdiplus::Graphics g(&bitmap);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);

    const auto center_x = layout.pad_left + layout.ring / 2.f;
    const auto center_y = layout.height / 2.f;
    const auto radius = (layout.ring - layout.stroke) / 2.f;
    const Gdiplus::RectF rect(center_x - radius, center_y - radius, radius * 2, radius * 2);

    if (!cache.track || cache.stroke != layout.stroke) {
        cache.track = std::make_unique<Gdiplus::Pen>(rgba(255, 61, 61, 61), layout.stroke);
        cache.arc = std::make_unique<Gdiplus::Pen>(rgba(255, 229, 38, 43), layout.stroke); // 主題紅 #e5262b
        cache.arc->SetStartCap(Gdiplus::LineCapRound);
        cache.arc->SetEndCap(Gdiplus::LineCapRound);
        cache.stroke = layout.stroke;
    }

    g.DrawEllipse(cache.track.get(), rect);

    // 從 12 點鐘方向順時針畫剩餘的弧，剩餘變少時弧的末端往逆時針退
    if (ratio >= 0.9995)
        g.DrawEllipse(cache.arc.get(), rect);
    else if (ratio > 0.0005)
        g.DrawArc(cache.arc.get(), rect, -90.f, static_cast<float>(360.0 * ratio));

    if (skip_glyph) {
        // ⏭：兩個三角形＋一條直線，整組置中，大小跟著圈走（圈內沒開秒數也照樣畫）
        const auto h = layout.ring * 0.30f;
        const auto w = h * 0.62f;
        const auto gap = h * 0.04f;
        const auto bar = std::max(1.5f, h * 0.14f);
        const auto x0 = center_x - (w * 2 + gap + bar) / 2.f;
        const Gdiplus::SolidBrush glyph(rgba(255, 241, 241, 241));
        const Gdiplus::PointF first[3]{{x0, center_y - h / 2}, {x0, center_y + h / 2}, {x0 + w, center_y}};
        const Gdiplus::PointF second[3]{
            {x0 + w, center_y - h / 2}, {x0 + w, center_y + h / 2}, {x0 + w * 2, center_y}};
        g.FillPolygon(&glyph, first, 3);
        g.FillPolygon(&glyph, second, 3);
        g.FillRectangle(&glyph, Gdiplus::RectF(x0 + w * 2 + gap, center_y - h / 2, bar, h));
        return;
    }

    if (content.show_number) {
        if (!cache.family) {
            cache.family = theme_family();
            cache.style = regular_style(*cache.family);
        }
        if (!cache.font || cache.font_size != layout.font_number) {
            cache.font = std::make_unique<Gdiplus::Font>(
                cache.family.get(), layout.font_number, cache.style, Gdiplus::UnitPixel);
            cache.font_size = layout.font_number;
        }
        if (!cache.format) {
            cache.format = std::make_unique<Gdiplus::StringFormat>();
            cache.format->SetAlignment(Gdiplus::StringAlignmentCenter);
            cache.format->SetLineAlignment(Gdiplus::StringAlignmentCenter);
        }
        const Gdiplus::SolidBrush brush(rgba(255, 241, 241, 241));
        const auto text = std::to_wstring(std::max(number, 0));
        g.DrawString(text.c_str(), -1, cache.font.get(), rect, cache.format.get(), &brush);
    }
}

// 32 位元預乘 alpha 的 DIB，給 UpdateLayeredWindow 用；Gdiplus::Bitmap 直接畫在它的記憶體上
class Surface {
public:
    bool ensure(int width, int height)
    {
        if (m_buffer.valid() && width == m_buffer.width() && height == m_buffer.height())
            return true;

        reset();

        // DIB 與記憶體 DC 用 nocturne_layered.h 那份（2026-12-01 抽共用）
        if (!m_buffer.ensure(width, height))
            return false;

        m_canvas = std::make_unique<Gdiplus::Bitmap>(width, height, width * 4, PixelFormat32bppPARGB, m_buffer.bytes());
        m_static_pixels.assign(static_cast<size_t>(width) * height, 0);
        m_static = std::make_unique<Gdiplus::Bitmap>(
            width, height, width * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(m_static_pixels.data()));
        return true;
    }

    void reset()
    {
        m_canvas.reset();
        m_static.reset();
        m_static_pixels.clear();
        m_buffer.reset();
    }

    // 靜態層畫好之後，每格先把它複製到要送出的畫面上
    void copy_static_to_canvas()
    {
        if (m_buffer.valid() && !m_static_pixels.empty())
            memcpy(m_buffer.bytes(), m_static_pixels.data(), m_static_pixels.size() * sizeof(uint32_t));
    }

    HDC dc() const { return m_buffer.dc(); }
    Gdiplus::Bitmap& canvas() { return *m_canvas; }
    Gdiplus::Bitmap& static_layer() { return *m_static; }
    bool is_valid() const { return m_canvas && m_static; }

    ~Surface() { reset(); }

private:
    nocturne_layered::Buffer m_buffer;
    std::vector<uint32_t> m_static_pixels;
    std::unique_ptr<Gdiplus::Bitmap> m_canvas;
    std::unique_ptr<Gdiplus::Bitmap> m_static;
};

// 卡片可以點（2026-11-07）：點下去等於按「下一首」。
// 實作在 Controller 之後（要讀它的狀態）；視窗訊息這邊只轉過去
bool toast_hit_test(LPARAM screen_point);
void toast_set_hover(HWND wnd, bool inside);
void toast_activate();

LRESULT CALLBACK toast_wndproc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    static bool pressed = false;

    switch (msg) {
    case WM_NCHITTEST:
        // 還在淡入初期（幾乎看不見）、圓角外面都不接，點到的是底下的展開頁
        return toast_hit_test(lp) ? HTCLIENT : HTTRANSPARENT;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursor(nullptr, IDC_HAND));
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE:
        toast_set_hover(wnd, true);
        return 0;
    case WM_MOUSELEAVE:
        toast_set_hover(wnd, false);
        return 0;
    case WM_LBUTTONDOWN:
        pressed = true;
        SetCapture(wnd);
        return 0;
    case WM_LBUTTONUP: {
        const auto was_pressed = pressed;
        pressed = false;
        if (GetCapture() == wnd)
            ReleaseCapture();

        // 按下與放開都要在卡片上才算點擊（按下後拖出去再放開不算）
        RECT client{};
        GetClientRect(wnd, &client);
        const POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (was_pressed && PtInRect(&client, point))
            toast_activate();
        return 0;
    }
    case WM_CAPTURECHANGED:
        pressed = false;
        break;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return TRUE;
    }
    return DefWindowProc(wnd, msg, wp, lp);
}

// 餘弦緩動：起步與收尾都很緩，比原本的 smoothstep 柔
double ease(double progress)
{
    constexpr double pi = 3.14159265358979323846;
    progress = std::clamp(progress, 0.0, 1.0);
    return 0.5 - 0.5 * std::cos(progress * pi);
}

// 把卡片放到主視窗正上方：比主視窗自己擁有的其他浮動視窗（變暗頁、動畫截圖）高，但比蓋在主視窗前面的別的程式低。
// 使用者回報 LINE 蓋在 fb2k 前面時卡片會浮在 LINE 上面，所以顯示後明確指定層級，不靠系統預設的位置
void place_above_owner(HWND wnd, HWND owner)
{
    // 從主視窗往上找第一個不是主視窗自己擁有的視窗
    auto above = GetWindow(owner, GW_HWNDPREV);

    while (above && GetWindow(above, GW_OWNER) == owner)
        above = GetWindow(above, GW_HWNDPREV);

    auto insert_after = HWND_TOP;

    if (above) {
        const auto is_topmost = [](HWND window) { return (GetWindowLongPtr(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; };

        // 上面那個是「永遠在最上面」的視窗、主視窗不是：排在它後面會讓卡片也變成最上層，改排在一般視窗的最上面
        insert_after = is_topmost(above) && !is_topmost(owner) ? HWND_NOTOPMOST : above;
    }

    SetWindowPos(wnd, insert_after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

class Controller {
public:
    void start();
    void stop();
    void tick();
    // FrameClock 送來一格：跑一次 tick，再讓它送下一格
    void on_frame();
    void invalidate_next() { m_next_valid = false; }
    void on_new_track();
    void on_cover_loaded(uint64_t generation, std::shared_ptr<Gdiplus::Bitmap> cover);
    // 卡片可以點（見 toast_wndproc）
    bool hit_test(const POINT& screen_point) const;
    void set_hover(HWND wnd, bool inside);
    void activate();

private:
    struct Want {
        RECT stage{};
        HWND owner{};
        double remaining{};
        double ratio{};
        // 歌曲最後 fade_out_seconds 秒：提示邊淡出邊把倒數圈與數字走到 0（2026-11-05），不再凍結在「1」
        bool fading{};
        NextTrack next;
    };

    std::optional<Want> evaluate();
    void update_next(const metadb_handle_ptr& now_playing);
    bool ensure_window(HWND owner, const Layout& layout);
    void destroy_window();
    void rebuild_content(const Want& want, const Layout& layout);
    void start_cover_load(const metadb_handle_ptr& track, int size_px);
    void render_and_present(const Want& want, const Layout& layout, double scale);
    void set_interval(UINT ms);

    HWND m_timer_wnd{};
    HWND m_wnd{};
    HWND m_owner{};
    // 滑鼠停在卡片上（畫面微亮）；圓角半徑（像素，點擊判斷用，每次畫時更新）
    bool m_hover{};
    int m_corner_radius{};
    // 閒置時掛在 m_timer_wnd 上的 150 ms 計時器；動畫期間停掉，改由 m_clock 跟著螢幕刷新送訊息給 m_timer_wnd
    nocturne_timing::WindowTimer m_timer;
    nocturne_segment::FrameClock m_clock;
    RingCache m_ring_cache;
    double m_alpha{};
    Clock::time_point m_last_tick{Clock::now()};
    // 換曲後到這個時間點之前不顯示
    Clock::time_point m_suppress_until{};
    // 這一輪 evaluate() 是因為展開頁已經不在（收合、動畫中、截圖視窗還蓋著）而沒有東西要顯示；
    // 這種情況提示要直接收掉，不能淡出（見 tick）
    bool m_stage_unavailable{};
    // 倒數圈用的播放位置要保持連續：吸收暫停→繼續時 fb2k 回報的小誤差（跟進度條共用同一套）
    nocturne_timing::PositionSmoother m_smoother;

    std::optional<NextTrack> m_next;
    metadb_handle_ptr m_next_for;
    Clock::time_point m_next_time{};
    bool m_next_valid{};

    Surface m_surface;
    Content m_content;
    bool m_content_valid{};
    // 封面讀到了、或畫面重建了：靜態層要重畫
    bool m_static_dirty{true};
    // 內容的來源：下一首、模式、設定與縮放；任何一項變了就重畫靜態層
    metadb_handle_ptr m_content_track;
    uint32_t m_content_key{};
    int m_content_scale_key{};
    std::shared_ptr<Gdiplus::Bitmap> m_cover;
    uint64_t m_cover_generation{};
    std::optional<Want> m_last_want;
};

Controller& controller()
{
    static Controller instance;
    return instance;
}

// 淡入到這個程度以上才接受點擊（剛冒出來幾乎看不見時，點到的是底下的東西）
constexpr double clickable_alpha = 0.5;

bool Controller::hit_test(const POINT& screen_point) const
{
    if (!m_wnd || m_alpha < clickable_alpha)
        return false;

    RECT rect{};
    if (!GetWindowRect(m_wnd, &rect))
        return false;

    const auto x = static_cast<int>(screen_point.x - rect.left);
    const auto y = static_cast<int>(screen_point.y - rect.top);
    const auto width = static_cast<int>(rect.right - rect.left);
    const auto height = static_cast<int>(rect.bottom - rect.top);

    if (x < 0 || y < 0 || x >= width || y >= height)
        return false;

    // 四個圓角外面不算（圓角外的像素本來就是全透明）
    const auto r = std::min({m_corner_radius, width / 2, height / 2});
    const auto cx = std::max(r, std::min(x, width - 1 - r));
    const auto cy = std::max(r, std::min(y, height - 1 - r));
    const auto dx = x - cx;
    const auto dy = y - cy;
    return dx * dx + dy * dy <= r * r;
}

void Controller::set_hover(HWND wnd, bool inside)
{
    if (inside && !m_hover) {
        // 要自己登記「滑鼠離開」，不然離開時不會收到通知
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, wnd, 0};
        TrackMouseEvent(&track);
    }
    // 「下一首」與「點一下立即播放」在靜態那一層，進出卡片時要重畫
    if (m_hover != inside)
        m_static_dirty = true;
    m_hover = inside;
}

// 點卡片：跳到下一首（走核心的「下一首」，跟按鈕、快速鍵一樣會照佇列與播放順序）
void Controller::activate()
{
    if (!m_content_valid)
        return;

    // 不在自己的視窗訊息裡直接換歌：換歌會馬上收掉這個視窗（on_new_track），改排到下一輪主執行緒訊息再做
    fb2k::inMainThread([] {
        if (!g_alive)
            return;

        try {
            play_control::get()->start(play_control::track_command_next);
        }
        CATCH_LOG()
    });
}

bool toast_hit_test(LPARAM screen_point)
{
    return g_alive && controller().hit_test(POINT{GET_X_LPARAM(screen_point), GET_Y_LPARAM(screen_point)});
}

void toast_set_hover(HWND wnd, bool inside)
{
    if (g_alive)
        controller().set_hover(wnd, inside);
}

void toast_activate()
{
    if (g_alive)
        controller().activate();
}

LRESULT CALLBACK timer_wndproc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TIMER && wp == timer_id && g_alive) {
        try {
            controller().tick();
        }
        CATCH_LOG()
        return 0;
    }
    if (msg == nocturne_segment::FrameClock::message() && g_alive) {
        try {
            controller().on_frame();
        }
        CATCH_LOG()
        return 0;
    }
    return DefWindowProc(wnd, msg, wp, lp);
}

void Controller::start()
{
    static const auto classes_registered = [] {
        WNDCLASSEX timer_class{};
        timer_class.cbSize = sizeof(timer_class);
        timer_class.lpfnWndProc = timer_wndproc;
        timer_class.hInstance = core_api::get_my_instance();
        timer_class.lpszClassName = timer_class_name;

        WNDCLASSEX toast_class{};
        toast_class.cbSize = sizeof(toast_class);
        toast_class.lpfnWndProc = toast_wndproc;
        toast_class.hInstance = core_api::get_my_instance();
        toast_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
        toast_class.lpszClassName = toast_class_name;

        return RegisterClassEx(&timer_class) != 0 && RegisterClassEx(&toast_class) != 0;
    }();

    if (!classes_registered)
        return;

    m_timer_wnd = CreateWindowEx(0, timer_class_name, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
        core_api::get_my_instance(), nullptr);
    m_timer.start(m_timer_wnd, timer_id);
    set_interval(interval_idle_ms);
    diag::start();
}

void Controller::stop()
{
    diag::stop();

    m_clock.stop();
    m_timer.stop();
    if (m_timer_wnd) {
        DestroyWindow(m_timer_wnd);
        m_timer_wnd = nullptr;
    }
    destroy_window();
}

void Controller::set_interval(UINT ms)
{
    if (!m_timer_wnd)
        return;

    // 動畫中：停掉 WM_TIMER，改由 FrameClock 每 frame_clock_every() 次螢幕刷新送一格（已經在跑就不動）
    if (ms == interval_active_ms) {
        if (!m_clock.active()) {
            m_timer.stop();
            m_clock.ensure(m_timer_wnd, frame_clock_every());
        }
        return;
    }

    // 閒置：停掉 FrameClock（最多等它一次螢幕刷新），回到慢速的 WM_TIMER，不調系統計時精度
    if (m_clock.active()) {
        m_clock.stop();
        m_timer.start(m_timer_wnd, timer_id);
    }
    m_timer.set_interval(ms, false);
}

void Controller::on_frame()
{
    tick();
    m_clock.frame_done();
}

// 換曲了：提示講的下一首已經在播，舊的提示不用淡出，直接收掉；錄影量到原本換曲後舊提示還會殘留 0.2～0.3 秒
void Controller::on_new_track()
{
    m_suppress_until = Clock::now() + suppress_after_new_track;
    m_next_valid = false;
    m_smoother.reset();

    if (m_wnd) {
        destroy_window();
        set_interval(interval_idle_ms);
    }
}

void Controller::destroy_window()
{
    if (m_wnd) {
        DestroyWindow(m_wnd);
        m_wnd = nullptr;
    }
    m_owner = nullptr;
    m_hover = false;
    m_surface.reset();
    m_ring_cache.reset();
    m_content_valid = false;
    m_static_dirty = true;
    m_content_key = 0;
    m_content_track.reset();
    m_cover.reset();
    ++m_cover_generation;
    m_alpha = 0;
    m_last_want.reset();
}

void Controller::update_next(const metadb_handle_ptr& now_playing)
{
    const auto now = Clock::now();

    if (m_next_valid && m_next_for == now_playing && now - m_next_time < next_refresh_interval)
        return;

    {
        diag::Section section("resolve_next");
        m_next = resolve_next(now_playing);
    }
    diag::next_where = m_next ? diag::where_of(m_next->handle) : '-';
    m_next_for = now_playing;
    m_next_time = now;
    m_next_valid = true;
}

std::optional<Controller::Want> Controller::evaluate()
{
    diag::remaining_ms = -1;
    m_stage_unavailable = false;

    if (!enabled.get())
        return {};

    if (Clock::now() < m_suppress_until)
        return {};

    // 畫面已經提早換成下一首（2026-12-11）：提示講的那首已經在唱了
    if (early_switch::active())
        return {};

    Want want;
    {
        diag::Section section("stage");
        if (!FlatSplitterPanel::s_get_now_playing_stage(want.stage, want.owner)) {
            m_stage_unavailable = true;
            return {};
        }
    }

    if (IsIconic(want.owner) || !IsWindowVisible(want.owner))
        return {};

    const auto playback = playback_control::get();
    const auto count = static_cast<int>(std::clamp(seconds.get(), min_seconds, max_seconds));
    metadb_handle_ptr now_playing;

    // 停止中不顯示（2026-11-12 起停止一律收起展開頁，不再有「已停止 · 接下來」）
    if (!playback->is_playing()) {
        m_smoother.reset();
        return {};
    }

    {
        std::optional<diag::Section> playback_section(std::in_place, "playback");
        if (!playback->get_now_playing(now_playing)) {
            m_smoother.reset();
            return {};
        }
        diag::current_where = diag::where_of(now_playing);

        const auto length = playback->playback_get_length();
        // 長度未知（串流）或太短（不到 2N 秒）不顯示，免得一開始就出現
        if (length <= 0 || length < 2.0 * count) {
            m_smoother.reset();
            return {};
        }

        // 跟進度條讀同一個位置（2026-11-30）：原本播放中讀 fb2k 回報的位置，ASIO 原生 DSD 定錨的這首比進度條慢約 1 秒，
        // 按暫停的瞬間改讀定錨的暫停位置，倒數圈往前跳一格、按繼續又跳回來。暫停中用按下暫停時記下的位置，倒數圈才不會抖
        const auto paused = playback->is_paused();
        const auto shown = main_menu::get_display_position(paused);

        playback_section.reset();

        // 再把暫停→繼續瞬間位置往前跳的小誤差吸收掉，圈與數字才不會在狂按暫停時一直跳；定錨時鐘本身就連續，不用再平滑
        double current_position{};
        if (shown.anchored) {
            m_smoother.reset();
            current_position = shown.seconds;
        } else {
            current_position = m_smoother.filter(shown.seconds, paused);
        }

        // 最後 fade_out_seconds 秒就開始淡出，讓提示剛好在歌曲結束時消失（原本到歌曲結束才開始淡出，換曲後還會殘留）
        // 淡出期間仍回傳內容（fading），倒數圈與數字照常往 0 走；原本這段傳回空，畫面凍結在「剩 5% 的紅弧＋1」就淡掉
        const auto remaining = length - current_position;
        diag::remaining_ms = static_cast<int>(remaining * 1000);
        if (remaining > count)
            return {};

        want.fading = remaining <= fade_out_seconds;
        want.remaining = std::max(remaining, 0.0);
        want.ratio = want.remaining / count;
    }

    update_next(now_playing);
    if (!m_next)
        return {};

    want.next = *m_next;
    return want;
}

bool Controller::ensure_window(HWND owner, const Layout& layout)
{
    if (m_wnd && m_owner != owner)
        destroy_window();

    if (m_wnd)
        return true;

    // 不再加 WS_EX_TRANSPARENT：卡片要能點（穿不穿透由 WM_NCHITTEST 決定）
    m_wnd = CreateWindowEx(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, toast_class_name,
        L"", WS_POPUP, 0, 0, layout.width, layout.height, owner, nullptr, core_api::get_my_instance(), nullptr);

    if (!m_wnd)
        return false;

    m_owner = owner;
    BOOL disable_transitions = TRUE;
    DwmSetWindowAttribute(m_wnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable_transitions, sizeof(disable_transitions));
    m_alpha = 0;
    return true;
}

void Controller::start_cover_load(const metadb_handle_ptr& track, int size_px)
{
    const auto generation = ++m_cover_generation;
    m_cover.reset();

    std::thread([track, size_px, generation] {
        std::shared_ptr<Gdiplus::Bitmap> result;

        // 從一個封面來源（真正的封面，或 fb2k 的「沒封面佔位圖」）取出正面封面，縮成方形；取不到回空
        const auto load_front = [size_px](const album_art_extractor_instance_v2::ptr& instance,
                                    abort_callback& abort) -> std::shared_ptr<Gdiplus::Bitmap> {
            try {
                album_art_data_ptr data;
                if (!instance->query(album_art_ids::cover_front, data, abort) || !data.is_valid() || data->get_size() == 0)
                    return nullptr;

                wil::com_ptr<IStream> stream;
                stream.attach(SHCreateMemStream(static_cast<const BYTE*>(data->get_ptr()), gsl::narrow<UINT>(data->get_size())));

                if (!stream)
                    return nullptr;

                Gdiplus::Bitmap source(stream.get());
                const auto width = static_cast<int>(source.GetWidth());
                const auto height = static_cast<int>(source.GetHeight());

                if (source.GetLastStatus() != Gdiplus::Ok || width <= 0 || height <= 0)
                    return nullptr;

                auto scaled = std::make_shared<Gdiplus::Bitmap>(size_px, size_px, PixelFormat32bppPARGB);
                Gdiplus::Graphics g(scaled.get());
                g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
                // 取中間的正方形
                const auto side = std::min(width, height);
                g.DrawImage(&source, Gdiplus::Rect(0, 0, size_px, size_px), (width - side) / 2, (height - side) / 2, side,
                    side, Gdiplus::UnitPixel);
                return scaled;
            } catch (...) {
                return nullptr;
            }
        };

        abort_callback_dummy abort;

        try {
            pfc::list_single_ref_t<metadb_handle_ptr> items(track);
            pfc::list_single_ref_t<GUID> ids(album_art_ids::cover_front);
            result = load_front(album_art_manager_v2::get()->open(items, ids, abort), abort);
        } catch (...) {
        }

        // 沒封面：用 fb2k 自己的「Stub image」（Preferences 的 Album art 頁設定，展開頁與標頭沒封面時顯示的同一張），
        // 讓提示卡片跟其他地方一致；沒設就維持畫雙圓圖示
        if (!result) {
            try {
                result = load_front(album_art_manager_v2::get()->open_stub(abort), abort);
            } catch (...) {
            }
        }

        fb2k::inMainThread([result, generation] {
            if (g_alive)
                controller().on_cover_loaded(generation, result);
        });
    }).detach();
}

void Controller::on_cover_loaded(uint64_t generation, std::shared_ptr<Gdiplus::Bitmap> cover)
{
    if (generation != m_cover_generation)
        return;

    m_cover = std::move(cover);
    // 封面讀到了，靜態層要重畫
    m_static_dirty = true;
}

void Controller::rebuild_content(const Want& want, const Layout& layout)
{
    const uint32_t key = (show_seconds_in_ring.get() ? 2u : 0u) | (show_cover.get() ? 4u : 0u)
        | (show_source_tag.get() ? 8u : 0u) | (want.next.from_queue ? 16u : 0u);

    const auto unchanged = m_content_valid && m_content_key == key && m_content_track == want.next.handle
        && m_content_scale_key == layout.width;

    if (unchanged && !m_static_dirty)
        return;

    if (!unchanged) {
        const auto track_changed = m_content_track != want.next.handle;
        const auto cover_wanted = show_cover.get();
        const auto cover_toggled_on = cover_wanted && (m_content_key & 4u) == 0;

        m_content.show_number = show_seconds_in_ring.get();
        m_content.show_cover = cover_wanted;
        m_content.show_tag = show_source_tag.get();
        m_content.tag = want.next.from_queue ? nocturne_text::next_source_queue : nocturne_text::next_source_list;
        m_content.title = format_track_text(want.next.handle, "$if2(%title%,%filename%)");
        m_content.artist = format_track_text(want.next.handle, "[%artist%]");

        if (cover_wanted && (track_changed || cover_toggled_on || m_content_scale_key != layout.width))
            start_cover_load(want.next.handle, layout.cover);
        else if (!cover_wanted)
            m_cover.reset();

        m_content_track = want.next.handle;
        m_content_key = key;
        m_content_scale_key = layout.width;
        m_content_valid = true;
    }

    // 滑鼠停在卡片上時「下一首」換成「點一下立即播放」（2026-11-12 使用者選的 C：配合圈裡的 ⏭）
    m_content.caption = m_hover ? nocturne_text::next_caption_hover : nocturne_text::next_caption;
    m_static_dirty = false;
    diag::Section section("draw_static");
    draw_static_layer(m_surface.static_layer(), layout, m_content, m_cover.get());
}

void Controller::render_and_present(const Want& want, const Layout& layout, double scale)
{
    const auto eased = ease(m_alpha);
    m_surface.copy_static_to_canvas();
    // 數字四捨五入：每個數字各顯示 1 秒，「0」出現在最後半秒（剛好是淡出那段）。原本進位，剩不到 1 秒都顯示「1」，看不到 0
    draw_ring(m_surface.canvas(), m_ring_cache, layout, m_content, want.ratio,
        static_cast<int>(std::lround(want.remaining)), m_hover);

    m_corner_radius = layout.radius;
    if (m_hover) {
        // 滑鼠停在卡片上：整張卡片微亮一層，讓人知道可以點
        Gdiplus::Graphics g(&m_surface.canvas());
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::GraphicsPath card;
        add_rounded(card, Gdiplus::RectF(0.5f, 0.5f, static_cast<float>(layout.width) - 1, static_cast<float>(layout.height) - 1),
            static_cast<float>(layout.radius));
        Gdiplus::SolidBrush wash(rgba(24, 255, 255, 255));
        g.FillPath(&wash, &card);
    }

    // 淡入時從靠近邊緣那一側滑進來：放上面就從上往下，放下面就從下往上
    const auto corner = std::min(position.get(), position_count - 1);
    const auto on_left = corner == position_top_left || corner == position_bottom_left;
    const auto on_bottom = corner == position_bottom_right || corner == position_bottom_left;
    const auto slide = static_cast<int>(std::lround((1 - eased) * slide_dip * scale));

    POINT origin{on_left ? want.stage.left + layout.margin_side : want.stage.right - layout.margin_side - layout.width,
        on_bottom ? want.stage.bottom - layout.margin_bottom - layout.height + slide
                  : want.stage.top + layout.margin_top - slide};
    SIZE size{layout.width, layout.height};
    POINT source{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, static_cast<BYTE>(std::lround(eased * 255)), AC_SRC_ALPHA};

    UpdateLayeredWindow(m_wnd, nullptr, &origin, &size, m_surface.dc(), &source, 0, &blend, ULW_ALPHA);

    if (!IsWindowVisible(m_wnd)) {
        ShowWindow(m_wnd, SW_SHOWNOACTIVATE);
        place_above_owner(m_wnd, m_owner);
    }
}

void Controller::tick()
{
    diag::on_tick();

    const auto now = Clock::now();
    const auto elapsed = std::min(std::chrono::duration<double>(now - m_last_tick).count(), max_step_seconds);
    m_last_tick = now;

    const auto want = evaluate();

    if (want) {
        m_last_want = want;
    } else if (m_wnd && m_stage_unavailable) {
        // 展開頁收合了（按停止退出來、點播放列收合都一樣）：提示跟著頁面走，直接收掉，不淡出。
        // 收合動畫的截圖視窗一出現就蓋住提示，淡到一半的提示在截圖往下滑開後又露出來，看起來像再閃一下（2026-11-03）。
        // 歌曲快結束的淡出不受影響：那時頁面還是展開的，evaluate() 不會是因為頁面不在而沒有東西可顯示
        destroy_window();
        set_interval(interval_idle_ms);
        return;
    } else if (m_wnd && m_last_want
        && (!IsWindow(m_last_want->owner) || IsIconic(m_last_want->owner) || !IsWindowVisible(m_last_want->owner))) {
        // 主視窗縮小或不見了：不淡出，直接收掉
        destroy_window();
        set_interval(interval_idle_ms);
        return;
    }

    // 淡出中（歌曲最後半秒）不能新建視窗：淡掉並收掉之後，同一首歌的 evaluate() 還會回傳 fading，不擋的話會再冒出來一次
    const auto active = want && !want->fading;

    if (!active && !m_wnd) {
        set_interval(interval_idle_ms);
        return;
    }

    if (!m_last_want)
        return;

    // 淡出時沿用最後一次的內容與位置；歌曲最後半秒（fading）的圈與數字用這一格算出的新值
    const auto& shown = want ? *want : *m_last_want;
    const auto dpi = std::max<UINT>(GetDpiForWindow(shown.owner), USER_DEFAULT_SCREEN_DPI);
    // 卡片大小跟著展開頁的高度自動決定（2026-11-12 拿掉設定頁的「大小」）：乘上螢幕縮放，整張卡片一起照比例變
    const auto stage_height_dip
        = static_cast<double>(wil::rect_height(shown.stage)) * USER_DEFAULT_SCREEN_DPI / static_cast<double>(dpi);
    const auto scale = static_cast<double>(dpi) / USER_DEFAULT_SCREEN_DPI * auto_size_percent(stage_height_dip) / 100.0;
    const Layout layout(scale);

    // 第一次出現的這一格要建視窗、畫圖，會花一段時間；這一格先停在全透明，時間從下一格才開始算，
    // 不然淡入的第一格就已經有兩成多亮度（錄影量到 21～27%）
    const auto creating = !m_wnd;

    {
        diag::Section section("ensure_window");
        if (!ensure_window(shown.owner, layout) || !m_surface.ensure(layout.width, layout.height))
            return;
    }

    if (active) {
        {
            diag::Section section("rebuild_content");
            rebuild_content(shown, layout);
        }
        if (!creating)
            m_alpha = std::min(1.0, m_alpha + elapsed / fade_in_seconds);
    } else {
        m_alpha = std::max(0.0, m_alpha - elapsed / fade_out_seconds);

        if (m_alpha <= 0) {
            destroy_window();
            set_interval(interval_idle_ms);
            return;
        }
    }

    if (!m_content_valid)
        return;

    {
        diag::Section section("render");
        render_and_present(shown, layout, scale);
    }
    set_interval(interval_active_ms);

    if (creating) {
        m_last_tick = Clock::now();

        // 倒數提示第一次出現：正常剩餘約等於設定的秒數，晚了就看得出來
        if (want) {
            const auto count = static_cast<int>(std::clamp(seconds.get(), min_seconds, max_seconds));
            diag::note("TOAST SHOWN remaining=%.2f s (countdown %d s, late by %.2f s)  %s", want->remaining, count,
                count - want->remaining, diag::state_text().c_str());
        }
    }
}

// 游標移動、切換清單：馬上重算下一首（不等每秒一次的重算）。清單新增、刪除、重排：清單索引錯位，「上次播到哪」整個清掉
class CursorCallback : public playlist_callback_impl_base {
public:
    CursorCallback()
        : playlist_callback_impl_base(flag_on_item_focus_change | flag_on_playlist_activate | flag_on_playlist_created
              | flag_on_playlists_removed | flag_on_playlists_reorder)
    {
    }

    void on_item_focus_change(size_t, size_t, size_t) override { invalidate(); }
    void on_playlist_activate(size_t, size_t) override { invalidate(); }
    void on_playlist_created(size_t, const char*, size_t) override { forget(); }
    void on_playlists_removed(const bit_array&, size_t, size_t) override { forget(); }
    void on_playlists_reorder(const size_t*, size_t) override { forget(); }

private:
    static void invalidate()
    {
        if (g_alive)
            controller().invalidate_next();
    }
    static void forget()
    {
        g_last_played.clear();
        invalidate();
    }
};

std::unique_ptr<CursorCallback> g_cursor_callback;

class NextTrackToastInitQuit : public initquit {
public:
    void on_init() override
    {
        g_alive = true;
        g_cursor_callback = std::make_unique<CursorCallback>();
        controller().start();
        font_warm_up::start();
    }

    void on_quit() override
    {
        g_alive = false;
        g_cursor_callback.reset();
        font_warm_up::stop();
        controller().stop();
    }
};

initquit_factory_t<NextTrackToastInitQuit> next_track_toast_initquit;

// 佇列有變動：馬上重算下一首
class QueueChangeCallback : public playback_queue_callback {
public:
    void on_changed(t_change_origin origin) override { controller().invalidate_next(); }
};

service_factory_single_t<QueueChangeCallback> queue_change_callback;

// 換曲時馬上收掉提示（見 Controller::on_new_track）
class NewTrackCallback : public play_callback_static {
public:
    unsigned get_flags() override { return flag_on_playback_new_track; }

    void on_playback_new_track(metadb_handle_ptr track) override
    {
        // 記下「這份清單上次播到哪」。換歌回呼當下核心可能還沒更新正在播的位置，排到主執行緒稍後再讀；
        // 讀不到（正在播的那首不在清單裡）就在播放中那份清單用歌找
        fb2k::inMainThread([track] {
            const auto api = playlist_manager::get();
            size_t playlist{};
            size_t item{};
            if (!api->get_playing_item_location(&playlist, &item)) {
                playlist = api->get_playing_playlist();
                if (playlist == pfc_infinite)
                    return;
                pfc::list_t<metadb_handle_ptr> items;
                api->playlist_get_all_items(playlist, items);
                item = items.find_item(track);
                if (item == pfc_infinite)
                    return;
            }
            g_last_played[playlist] = LastPlayed{item, track};
            if (g_alive)
                controller().invalidate_next();
        });
        if (g_alive)
            controller().on_new_track();
    }

    void on_playback_starting(play_control::t_track_command command, bool paused) override {}
    void on_playback_stop(play_control::t_stop_reason reason) override {}
    void on_playback_seek(double time) override {}
    void on_playback_pause(bool state) override {}
    void on_playback_edited(metadb_handle_ptr track) override {}
    void on_playback_dynamic_info(const file_info& info) override {}
    void on_playback_dynamic_info_track(const file_info& info) override {}
    void on_playback_time(double time) override {}
    void on_volume_change(float new_value) override {}
};

play_callback_static_factory_t<NewTrackCallback> new_track_callback;

} // namespace

metadb_handle_ptr predict_next_track(const metadb_handle_ptr& now_playing)
{
    const auto next = resolve_next(now_playing);
    return next ? next->handle : metadb_handle_ptr{};
}

void on_early_switch()
{
    controller().on_new_track();
}

bool gdiplus_fonts_ready()
{
    return font_warm_up::done;
}

void when_gdiplus_fonts_ready(std::function<void()> callback)
{
    if (font_warm_up::done)
        callback();
    else
        font_warm_up::callbacks.push_back(std::move(callback));
}

#ifdef NOCTURNE_BUILD_DEV
// ===== 自我測試（只在開發版，2026-12-08）：下一首預告 vs 核心實際接的歌 =====
// 觸發：主選單 Help/NocturneSelfTestNextTrack（命令列 /command:NocturneSelfTestNextTrack）。
// 拿 <profile>\nocturne-selftest\A、B 兩個資料夾裡的 .wav 建兩份暫時清單，每個情境：
// 從 A 第 1 首開始播 → 照情境切清單／移游標 → 記下預告（predict_next_track）→ 跳到曲末前 2 秒 →
// 換歌時記下核心實際接的那首，兩者相同才算過。結果寫到 <profile>\nocturne_selftest_next.txt（ASCII），
// 跑完刪掉暫時清單、切回原本的清單。只用 API 操作，不動滑鼠；測試腳本 tools\pb_test\next_track_selftest.ps1
namespace {
namespace selftest {

constexpr double tail_seconds = 2.0;
constexpr double timeout_seconds = 10.0;
constexpr char playlist_a_name[] = "~selftest A";
constexpr char playlist_b_name[] = "~selftest B";
constexpr char playlist_c_name[] = "~selftest C";

// 幾秒後在主執行緒做（SDK 的 fb2k::callLater 要 FOOBAR2020，這裡沒開）
void call_later(double seconds, std::function<void()> func)
{
    std::thread([seconds, func = std::move(func)]() mutable {
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
        fb2k::inMainThread(std::move(func));
    }).detach();
}

// 情境：run_scenario 在開始播之前擺好 B 的游標，act 在播放中做；model 是推出來的核心行為（只當參考，判定看預告＝實際）。
// 情境依序跑，B「上次播到哪」接著上一個情境的結果，所以順序不能換。
// 2026-12-08 前兩輪：沒有游標時核心接 B 上次播到那首（B4）的下一首（B5）；游標 B2、上次播到 B5 時接 B2 本身，
// 推翻了「這首播放期間有沒有點過」的說法，改成「游標是不是停在上次播到的那首」
struct Scenario {
    const char* name;
    const char* model;
};

constexpr Scenario scenarios[] = {
    {"stay_in_playing_list", "A2"}, // B 沒播過
    {"click_in_other_list", "B3"}, // 點 B3（B 沒播過）→ 接 B3
    {"switch_without_click", "B4"}, // 游標 B3＝上次播到 B3 → 接 B4
    {"click_then_switch_back", "A2"}, // 點 B3 又切回 A → 照 A
    {"switch_to_list_without_focus", "B5"}, // 沒有游標、上次播到 B4 → 接 B5
    {"switch_focus_not_last_played", "B2"}, // 游標 B2、上次播到 B5 → 接 B2
    {"click_last_played_in_other_list", "B3"}, // 點 B2＝上次播到 B2 → 接 B3（使用者第一次截圖：點 Loop 卻接 Present Day）
};

// 重開 fb2k 之後（2026-12-08）：先跑 NocturneSelfTestRestartPrep（B 播過 B3、游標留在 B3；C 播過 C3、拿掉游標；
// 停在 A），關掉 fb2k 再開，跑 NocturneSelfTestRestartCheck。這時 DLL 還沒記到 B、C 上次播到哪，
// 看預告跟核心實際接的是否一致。C 的歌跟 B 是同一批檔案，所以報告裡 C 的列也寫成 B?
constexpr Scenario restart_scenarios[] = {
    {"restart_focus_on_last_played", "B3|4"}, // 游標 B3＝上一次開啟時播到 B3
    {"restart_no_focus_C", "B1|4"}, // C 沒有游標、上一次開啟時播到 C3
};

struct Run {
    metadb_handle_list a_items;
    metadb_handle_list b_items;
    std::string original_active_name;
    bool restart{};
    size_t scenario{};
    std::string predicted;
    std::string state;
    std::string report;
    int passed{};
    int failed{};
    unsigned generation{};
    bool waiting{};
};

std::unique_ptr<Run> g_run;

size_t scenario_count()
{
    return g_run->restart ? std::size(restart_scenarios) : std::size(scenarios);
}

const Scenario& current_scenario()
{
    return g_run->restart ? restart_scenarios[g_run->scenario] : scenarios[g_run->scenario];
}

// 這個情境要切過去的那份清單（一般情境與重開的第一個是 B，重開的第二個是 C）
const char* target_name()
{
    return g_run->restart && g_run->scenario == 1 ? playlist_c_name : playlist_b_name;
}

std::wstring profile_native()
{
    const pfc::string8 native = ::filesystem::g_get_native_path(core_api::get_profile_path());
    return pfc::stringcvt::string_wide_from_utf8(native.c_str()).get_ptr();
}

void add_line(const std::string& text)
{
    if (g_run)
        g_run->report += text + "\r\n";
}

void write_report(const std::string& text)
{
    const auto path = profile_native() + L"\\nocturne_selftest_next.txt";
    wil::unique_hfile file(
        CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file)
        return;
    DWORD written{};
    WriteFile(file.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

metadb_handle_list load_folder(const std::wstring& folder)
{
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW data{};
    const auto find = FindFirstFileW((folder + L"\\*.wav").c_str(), &data);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            names.emplace_back(data.cFileName);
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    std::sort(names.begin(), names.end());

    metadb_handle_list items;
    for (const auto& name : names) {
        const pfc::stringcvt::string_utf8_from_wide path((folder + L"\\" + name).c_str());
        pfc::string8 location = "file://";
        location << path.get_ptr();
        metadb_handle_ptr handle;
        metadb::get()->handle_create(handle, make_playable_location(location.c_str(), 0));
        items.add_item(handle);
    }
    return items;
}

size_t find_playlist(const char* name)
{
    return playlist_manager::get()->find_playlist(name, pfc_infinite);
}

std::string label_of(const metadb_handle_ptr& handle)
{
    if (!g_run || handle.is_empty())
        return "none";
    if (const auto index = g_run->a_items.find_item(handle); index != pfc_infinite)
        return fmt::format("A{}", index + 1);
    if (const auto index = g_run->b_items.find_item(handle); index != pfc_infinite)
        return fmt::format("B{}", index + 1);
    return "other";
}

void focus_single(size_t playlist, size_t item)
{
    const auto api = playlist_manager::get();
    api->playlist_clear_selection(playlist);
    if (item != pfc_infinite)
        api->playlist_set_selection_single(playlist, item, true);
    api->playlist_set_focus_item(playlist, item);
}

void run_scenario();
void next_scenario();

// 換歌了：記下核心實際接的那首
class SelfTestPlayCallback : public play_callback_impl_base {
public:
    SelfTestPlayCallback() : play_callback_impl_base(flag_on_playback_new_track) {}

    void on_playback_new_track(metadb_handle_ptr track) override
    {
        if (!g_run || !g_run->waiting)
            return;
        g_run->waiting = false;

        const auto& scenario = current_scenario();
        const auto actual = label_of(track);
        const bool pass = actual == g_run->predicted;
        (pass ? g_run->passed : g_run->failed)++;
        add_line(fmt::format("{:<30} predicted={:<5} actual={:<5} model={:<4} {:<4}  {}", scenario.name,
            g_run->predicted, actual, scenario.model, pass ? "PASS" : "FAIL", g_run->state));
        call_later(0.3, next_scenario);
    }
};

std::unique_ptr<SelfTestPlayCallback> g_play_callback;

void finish()
{
    if (!g_run)
        return;

    playback_control::get()->stop();
    const auto api = playlist_manager::get();
    for (const auto* name : {playlist_c_name, playlist_b_name, playlist_a_name}) {
        if (const auto index = find_playlist(name); index != pfc_infinite)
            api->remove_playlist(index);
    }
    if (const auto index = find_playlist(g_run->original_active_name.c_str()); index != pfc_infinite)
        api->set_active_playlist(index);

    add_line(fmt::format("DONE passed={} failed={}", g_run->passed, g_run->failed));
    write_report(g_run->report);
    g_run.reset();
    g_play_callback.reset();
}

void next_scenario()
{
    if (!g_run)
        return;
    ++g_run->scenario;
    playback_control::get()->stop();
    call_later(0.8, run_scenario);
}

void seek_to_tail()
{
    if (!g_run)
        return;

    const auto playback = playback_control::get();
    metadb_handle_ptr now_playing;
    if (!playback->get_now_playing(now_playing)) {
        add_line(fmt::format("{:<30} SETUP FAIL (not playing)", current_scenario().name));
        ++g_run->failed;
        next_scenario();
        return;
    }

    g_run->predicted = label_of(predict_next_track(now_playing));
    {
        // 記錄當下的狀態：目前顯示哪份清單、B（重開的第二個情境是 C）的游標在哪
        const auto api = playlist_manager::get();
        const auto b = find_playlist(target_name());
        const auto focus = b == pfc_infinite ? pfc_infinite : api->playlist_get_focus_item(b);
        const auto last = b == pfc_infinite ? pfc_infinite : last_played_item(api, b);
        g_run->state = fmt::format("active={} focusB={} lastB={}", api->get_active_playlist() == b ? "B" : "A",
            focus == pfc_infinite ? std::string("none") : fmt::format("B{}", focus + 1),
            last == pfc_infinite ? std::string("none") : fmt::format("B{}", last + 1));
    }
    g_run->waiting = true;
    const auto generation = ++g_run->generation;
    playback->playback_seek(std::max(0.0, playback->playback_get_length() - tail_seconds));

    call_later(timeout_seconds, [generation] {
        if (!g_run || !g_run->waiting || g_run->generation != generation)
            return;
        g_run->waiting = false;
        ++g_run->failed;
        add_line(fmt::format("{:<30} predicted={:<5} TIMEOUT (no new track)", current_scenario().name,
            g_run->predicted));
        next_scenario();
    });
}

// 播放中的操作（模擬使用者切分頁、點歌）
void act()
{
    if (!g_run)
        return;

    const auto api = playlist_manager::get();
    const auto a = find_playlist(playlist_a_name);
    const auto b = find_playlist(playlist_b_name);

    metadb_handle_ptr now_playing;
    if (!playback_control::get()->get_now_playing(now_playing) || label_of(now_playing) != "A1") {
        add_line(fmt::format("{:<30} SETUP FAIL (playing {})", current_scenario().name, label_of(now_playing)));
        ++g_run->failed;
        next_scenario();
        return;
    }

    // 重開模式：只切過去，不動游標（游標是上一次開啟時留下的）
    if (g_run->restart) {
        api->set_active_playlist(find_playlist(target_name()));
        call_later(0.6, seek_to_tail);
        return;
    }

    switch (g_run->scenario) {
    case 0:
        break;
    case 1:
        api->set_active_playlist(b);
        focus_single(b, 2);
        break;
    case 6:
        api->set_active_playlist(b);
        focus_single(b, 1);
        break;
    case 2:
    case 4:
    case 5:
        api->set_active_playlist(b);
        break;
    case 3:
        api->set_active_playlist(b);
        focus_single(b, 2);
        api->set_active_playlist(a);
        break;
    default:
        break;
    }

    // 讓清單回呼、預告重算跑完再記
    call_later(0.6, seek_to_tail);
}

void run_scenario()
{
    if (!g_run)
        return;
    if (g_run->scenario >= scenario_count()) {
        finish();
        return;
    }

    const auto api = playlist_manager::get();
    const auto a = find_playlist(playlist_a_name);
    const auto b = find_playlist(playlist_b_name);
    if (a == pfc_infinite || b == pfc_infinite) {
        add_line("ABORT: test playlists are gone");
        finish();
        return;
    }

    if (g_run->restart && find_playlist(playlist_c_name) == pfc_infinite) {
        add_line("ABORT: test playlist C is gone (run NocturneSelfTestRestartPrep first)");
        finish();
        return;
    }

    // 開始播之前：B 的游標先放第 1 首；「沒點就切過去」放第 3 首（更早留下的反白）；「沒有游標」拿掉。
    // 重開模式不動 B、C 的游標
    switch (g_run->restart ? size_t{100} : g_run->scenario) {
    case 100:
        break;
    case 2:
        focus_single(b, 2);
        break;
    case 4:
        focus_single(b, pfc_infinite);
        break;
    case 5:
        focus_single(b, 1);
        break;
    default:
        focus_single(b, 0);
        break;
    }

    api->set_active_playlist(a);
    focus_single(a, 0);
    api->playlist_execute_default_action(a, 0);
    call_later(1.2, act);
}

void start()
{
    if (g_run)
        return;

    const auto api = playlist_manager::get();
    const auto root = profile_native() + L"\\nocturne-selftest";

    g_run = std::make_unique<Run>();
    g_run->a_items = load_folder(root + L"\\A");
    g_run->b_items = load_folder(root + L"\\B");
    add_line(fmt::format("next track self-test  A={} B={} follows_cursor={} order={}", g_run->a_items.get_count(),
        g_run->b_items.get_count(),
        config_object::g_get_data_bool_simple(standard_config_objects::bool_playback_follows_cursor, false) ? 1 : 0,
        api->playback_order_get_name(api->playback_order_get_active())));

    if (g_run->a_items.get_count() < 2 || g_run->b_items.get_count() < 5) {
        add_line("ABORT: need at least 2 wav files in A and 5 in B");
        add_line("DONE passed=0 failed=1");
        write_report(g_run->report);
        g_run.reset();
        return;
    }

    if (const auto active = api->get_active_playlist(); active != pfc_infinite) {
        pfc::string8 name;
        api->playlist_get_name(active, name);
        g_run->original_active_name = name.c_str();
    }

    playback_control::get()->stop();
    for (const auto* name : {playlist_b_name, playlist_a_name}) {
        if (const auto index = find_playlist(name); index != pfc_infinite)
            api->remove_playlist(index);
    }
    const auto a = api->create_playlist(playlist_a_name, pfc_infinite, pfc_infinite);
    api->playlist_add_items(a, g_run->a_items, bit_array_false());
    const auto b = api->create_playlist(playlist_b_name, pfc_infinite, pfc_infinite);
    api->playlist_add_items(b, g_run->b_items, bit_array_false());

    g_play_callback = std::make_unique<SelfTestPlayCallback>();
    call_later(0.5, run_scenario);
}

// 播放中那首在報告裡的代號
std::string now_playing_label()
{
    metadb_handle_ptr now_playing;
    playback_control::get()->get_now_playing(now_playing);
    return label_of(now_playing);
}

// 重開前的準備：建 A、B、C（C 放 B 那批檔案），B 播 B3、游標留在 B3；C 播 C3 後拿掉游標；最後播 A1、停止，
// 切回原本的清單。三份清單留著，關掉 fb2k 再開後跑 check_after_restart
void prep_for_restart()
{
    if (g_run)
        return;

    const auto api = playlist_manager::get();
    const auto root = profile_native() + L"\\nocturne-selftest";
    g_run = std::make_unique<Run>();
    g_run->a_items = load_folder(root + L"\\A");
    g_run->b_items = load_folder(root + L"\\B");
    add_line(fmt::format("restart prep  A={} B={}", g_run->a_items.get_count(), g_run->b_items.get_count()));
    if (g_run->a_items.get_count() < 2 || g_run->b_items.get_count() < 5) {
        add_line("ABORT: need at least 2 wav files in A and 5 in B");
        add_line("PREP FAILED");
        write_report(g_run->report);
        g_run.reset();
        return;
    }
    if (const auto active = api->get_active_playlist(); active != pfc_infinite) {
        pfc::string8 name;
        api->playlist_get_name(active, name);
        g_run->original_active_name = name.c_str();
    }

    playback_control::get()->stop();
    for (const auto* name : {playlist_c_name, playlist_b_name, playlist_a_name}) {
        if (const auto index = find_playlist(name); index != pfc_infinite)
            api->remove_playlist(index);
    }
    for (const auto* name : {playlist_a_name, playlist_b_name, playlist_c_name}) {
        const auto index = api->create_playlist(name, pfc_infinite, pfc_infinite);
        api->playlist_add_items(index, name == playlist_a_name ? g_run->a_items : g_run->b_items, bit_array_false());
    }

    call_later(0.5, [] {
        if (!g_run)
            return;
        const auto api = playlist_manager::get();
        const auto b = find_playlist(playlist_b_name);
        api->set_active_playlist(b);
        focus_single(b, 2);
        api->playlist_execute_default_action(b, 2);
        call_later(1.5, [] {
            if (!g_run)
                return;
            add_line("played in B: " + now_playing_label());
            const auto api = playlist_manager::get();
            const auto c = find_playlist(playlist_c_name);
            api->set_active_playlist(c);
            focus_single(c, 2);
            api->playlist_execute_default_action(c, 2);
            call_later(1.5, [] {
                if (!g_run)
                    return;
                add_line("played in C: " + now_playing_label() + " (rows of C are labelled B?)");
                const auto api = playlist_manager::get();
                focus_single(find_playlist(playlist_c_name), pfc_infinite);
                const auto a = find_playlist(playlist_a_name);
                api->set_active_playlist(a);
                focus_single(a, 0);
                api->playlist_execute_default_action(a, 0);
                call_later(1.5, [] {
                    if (!g_run)
                        return;
                    add_line("played in A: " + now_playing_label());
                    playback_control::get()->stop();
                    const auto api = playlist_manager::get();
                    const auto b = find_playlist(playlist_b_name);
                    const auto c = find_playlist(playlist_c_name);
                    const auto focus_b = api->playlist_get_focus_item(b);
                    const auto focus_c = api->playlist_get_focus_item(c);
                    add_line(fmt::format("focusB={} focusC={}",
                        focus_b == pfc_infinite ? std::string("none") : fmt::format("B{}", focus_b + 1),
                        focus_c == pfc_infinite ? std::string("none") : fmt::format("C{}", focus_c + 1)));
                    if (const auto index = find_playlist(g_run->original_active_name.c_str()); index != pfc_infinite)
                        api->set_active_playlist(index);
                    add_line("PREP DONE - now close and reopen fb2k, then run NocturneSelfTestRestartCheck");
                    write_report(g_run->report);
                    g_run.reset();
                });
            });
        });
    });
}

// 重開後：DLL 還沒記到 B、C 上次播到哪，比對預告與核心實際接的歌（restart_scenarios），跑完刪掉 A、B、C
void check_after_restart()
{
    if (g_run)
        return;

    const auto api = playlist_manager::get();
    const auto root = profile_native() + L"\\nocturne-selftest";
    g_run = std::make_unique<Run>();
    g_run->restart = true;
    g_run->a_items = load_folder(root + L"\\A");
    g_run->b_items = load_folder(root + L"\\B");
    add_line(fmt::format("restart check  A={} B={} follows_cursor={} order={} remembered_lists={}",
        g_run->a_items.get_count(), g_run->b_items.get_count(),
        config_object::g_get_data_bool_simple(standard_config_objects::bool_playback_follows_cursor, false) ? 1 : 0,
        api->playback_order_get_name(api->playback_order_get_active()), g_last_played.size()));
    if (const auto active = api->get_active_playlist(); active != pfc_infinite) {
        pfc::string8 name;
        api->playlist_get_name(active, name);
        g_run->original_active_name = name.c_str();
    }

    g_play_callback = std::make_unique<SelfTestPlayCallback>();
    call_later(0.5, run_scenario);
}

class SelfTestCommand : public mainmenu_commands {
public:
    uint32_t get_command_count() override { return 3; }
    GUID get_command(uint32_t index) override
    {
        switch (index) {
        case 1:
            return GUID{0x3c51d2a7, 0x6e08, 0x4b9f, {0xa4, 0x13, 0x72, 0xd5, 0x0e, 0x9b, 0x31, 0xc6}};
        case 2:
            return GUID{0x9f27b4e1, 0x0d6a, 0x4c35, {0xb8, 0x52, 0x1e, 0x6f, 0xa3, 0x04, 0xd7, 0x98}};
        default:
            return GUID{0x6b0e3f52, 0x91c4, 0x4d7a, {0x8e, 0x26, 0x3f, 0xa1, 0x57, 0xc9, 0x0d, 0x84}};
        }
    }
    void get_name(uint32_t index, pfc::string_base& out) override
    {
        out = index == 1 ? "NocturneSelfTestRestartPrep"
            : index == 2 ? "NocturneSelfTestRestartCheck"
                         : "NocturneSelfTestNextTrack";
    }
    bool get_description(uint32_t, pfc::string_base& out) override
    {
        out = "Development build only: checks the up-next prediction against the track the core actually plays.";
        return true;
    }
    GUID get_parent() override { return mainmenu_groups::help; }
    uint32_t get_sort_priority() override { return sort_priority_last; }
    void execute(uint32_t index, service_ptr_t<service_base>) override
    {
        fb2k::inMainThread([index] {
            if (index == 1)
                prep_for_restart();
            else if (index == 2)
                check_after_restart();
            else
                start();
        });
    }
};

mainmenu_commands_factory_t<SelfTestCommand> self_test_command;

class SelfTestInitQuit : public initquit {
public:
    void on_quit() override
    {
        g_play_callback.reset();
        g_run.reset();
    }
};

initquit_factory_t<SelfTestInitQuit> self_test_initquit;

} // namespace selftest
} // namespace
#endif

} // namespace cui::next_track_toast
