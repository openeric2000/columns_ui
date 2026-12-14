#include "pch.h"

#include <atomic>

#include "orphan_playback.h"
#include "ng_playlist/ng_playlist.h"

// 自編版新增（2026-11-14）：換資料夾後，正在播的那首播完要接它原本的下一首。
//
// Album list 換資料夾會把「目前選取資料夾」清空重建，正在播的那首因此脫離清單（「孤立」：核心不再知道它是第幾項）。
// 「播放跟隨游標」開著時，核心播完會接焦點那一列：切回原資料夾沒點任何歌＝跳回第一首；
// 單擊正在播的那首＝同一首再播一次（使用者回報）。SDK 沒有「把正在播的歌重新掛回清單某一項」的 API。
//
// 做法：清單重建、單擊時都不動，等孤立中的那首剩最後幾秒（核心決定下一首之前），在播放中那份清單找到它，
// 把焦點移到它的下一列，核心就照跟隨游標接下一首。
// - 清單重建後使用者刻意把焦點放到別首（跟隨游標本來的用法：「下一首播這個」）就尊重它；點的是正在播那首不算
// - 歌尾已經處理過，使用者又點回正在播那首：再處理一次
// - 只在依序與重複清單兩種播放順序、而且跟隨游標開著時處理
// 副作用：最後幾秒焦點框與標頭封面（跟著焦點）會先換成下一首。
// 2026-12-08 把副作用藏起來（使用者嫌不直覺）：記下「代移」的那一列，到換歌之前清單不畫它的焦點框，
// 標頭讀 %cui_focus_stand_in% 照正在播的那首顯示（orphan_playback.h）。接歌的做法不變。
// 2026-11-14 在 219 比較過五種做法：重建時就移焦點（單擊正在播那首還是會重播）、單擊時移焦點（一點封面就跳成下一首的）、
// 重新開始播放再跳回原時間（每次切回都會斷一下、重觸發換曲事件）、塞進佇列（會跟佇列清單功能互相干擾），這個副作用最小
//
// 2026-12-14 補手動下一首（下一首鈕、/next、播放列的 esl://Next）：歌尾那段只管播完自己接，孤立中手動按下一首，
// 核心一樣播焦點那列（按了「回到正在播放」焦點在正在播那首＝重播；樹點回原資料夾＝跳到第一首）。
// 改成按下一首那一刻代移：核心換歌時先送「停止（要換別首）」再送「開始播放（下一首）」，這兩個時候核心都已經查不到正在播哪首
// （219 實測），所以平常就記著正在播那首、是不是孤立中（PlayingCache），停止那一刻照記著的算出它的下一列；
// 開始播放時指令是下一首、焦點不是使用者刻意選的，就把焦點代移到下一列（跟歌尾同一套，焦點框和標頭照正在播那首）。
// 平常焦點留在正在播那首，沒有副作用。計畫書：靜態頁面疊準與回到正在播放後下一首計畫書 Step 5

namespace cui::orphan_playback {

namespace {

// 剩幾秒時動手。核心在解碼讀到檔尾時就決定下一首（無縫播放），輸出緩衝 1 秒，所以留 5 秒
constexpr double boundary_seconds = 5.0;

enum class OrderKind { sequential, repeat_playlist, other };

// 跟 next_track_toast.cpp 的 get_order_kind 同一套認法；隨機、單曲循環本來就不是「下一列」
OrderKind get_order_kind()
{
    const auto api = playlist_manager::get();
    const auto index = api->playback_order_get_active();
    const std::string_view name = api->playback_order_get_name(index);

    if (name.find("Repeat (playlist)") != std::string_view::npos)
        return OrderKind::repeat_playlist;
    if (name == "Default")
        return OrderKind::sequential;
    if (name.find("Repeat") != std::string_view::npos || name.find("Random") != std::string_view::npos
        || name.find("Shuffle") != std::string_view::npos)
        return OrderKind::other;

    switch (index) {
    case 0:
        return OrderKind::sequential;
    case 1:
        return OrderKind::repeat_playlist;
    default:
        return OrderKind::other;
    }
}

// 正在播放、但核心記的那一項已經不在任何清單裡
bool is_orphaned(metadb_handle_ptr& now_playing)
{
    const auto playback = play_control::get();
    if (!playback->is_playing() || !playback->get_now_playing(now_playing))
        return false;
    size_t playlist{};
    size_t item{};
    return !playlist_manager::get()->get_playing_item_location(&playlist, &item);
}

// 孤立中那首在播放中那份清單的哪一列、下一列是哪列
struct NextRow {
    size_t playlist{};
    size_t item{};
    size_t next{};
};

// 照跟隨游標接下一首要代移到哪一列；跟隨游標沒開、隨機／單曲循環、找不到那首、依序播到最後一首時傳回空的
std::optional<NextRow> find_next_row(const metadb_handle_ptr& now_playing)
{
    if (!config_object::g_get_data_bool_simple(standard_config_objects::bool_playback_follows_cursor, false))
        return {};

    const auto order = get_order_kind();
    if (order == OrderKind::other)
        return {};

    const auto api = playlist_manager::get();
    const auto playlist = api->get_playing_playlist();
    if (playlist == pfc_infinite)
        return {};

    pfc::list_t<metadb_handle_ptr> items;
    api->playlist_get_all_items(playlist, items);
    const auto item = items.find_item(now_playing);
    if (item == pfc_infinite)
        return {};

    const auto count = items.get_count();
    size_t next = item + 1;
    if (next >= count) {
        if (order != OrderKind::repeat_playlist)
            return {};
        next = 0;
    }
    return NextRow{playlist, item, next};
}

struct State {
    // 清單重建後使用者有沒有刻意把焦點放到別首
    bool focus_choice{};
    // 這一首的歌尾已經處理過
    bool boundary_done{};
    // 自己在移焦點（焦點回呼不要當成使用者的選擇）
    bool adjusting_focus{};
    // 播放中那份清單剛加了歌、重建還沒整理完（這段期間核心動的焦點不算）
    bool rebuild_pending{};
    // 換歌前「停止（要換別首）」那一刻記下的：孤立中那首、焦點不是使用者選的時候要代移到哪一列（2026-12-14）
    std::optional<NextRow> pending_next;
};

State& state()
{
    static State instance;
    return instance;
}

// 最近一次確認的正在播那首、它是不是孤立中（2026-12-14 219 實測：核心送「停止（要換別首）」時 get_now_playing 已經查不到，
// 「開始播放」時也還查不到，所以平常就先記著：換歌、每秒的播放時間、清單重建整理完都更新一次）
struct PlayingCache {
    metadb_handle_ptr track;
    bool orphaned{};
};

PlayingCache& playing_cache()
{
    static PlayingCache instance;
    return instance;
}

void refresh_playing_cache()
{
    metadb_handle_ptr now_playing;
    const auto playback = play_control::get();
    if (!playback->is_playing() || !playback->get_now_playing(now_playing))
        return;
    auto& cache = playing_cache();
    cache.track = now_playing;
    size_t playlist{};
    size_t item{};
    cache.orphaned = !playlist_manager::get()->get_playing_item_location(&playlist, &item);
}

// 代移中的清單、代移的那列、正在播那首在清單裡的位置（沒有代移時都是 none，＝pfc_infinite 轉成 size_t）。
// 清單畫列、標頭欄位都只讀；標題格式可能在別的執行緒算，用 atomic 免得讀到一半
constexpr size_t none = SIZE_MAX;
std::atomic<size_t> stand_in_playlist{none};
std::atomic<size_t> stand_in_item{none};
std::atomic<size_t> stand_in_playing{none};

// 不再代移（換歌、使用者自己動焦點、清單重建、停止）：清單重畫，那列的焦點框照常畫出來
void clear_stand_in()
{
    if (stand_in_item.exchange(none) == none)
        return;
    stand_in_playlist = none;
    stand_in_playing = none;
    panels::playlist_view::PlaylistView::s_redraw_all();
}

// 把焦點代移到下一列（歌尾、手動下一首共用）。先記下代移，再移焦點：移焦點時清單重畫那兩列，
// 畫的時候就已經知道新的那列不畫焦點框
void stand_in(const NextRow& row)
{
    auto& st = state();
    stand_in_playlist = row.playlist;
    stand_in_playing = row.item;
    stand_in_item = row.next;
    st.adjusting_focus = true;
    playlist_manager::get()->playlist_set_focus_item(row.playlist, row.next);
    st.adjusting_focus = false;
}

void check_boundary(double position)
{
    auto& st = state();
    if (st.boundary_done)
        return;

    metadb_handle_ptr now_playing;
    if (!is_orphaned(now_playing))
        return;

    const double length = now_playing->get_length();
    if (length <= 0 || length - position > boundary_seconds)
        return;

    st.boundary_done = true;
    if (st.focus_choice)
        return;

    if (const auto row = find_next_row(now_playing))
        stand_in(*row);
}

// 孤立中、焦點不是使用者刻意選的：手動下一首要代移到哪一列（照記著的正在播那首算，見 PlayingCache）
std::optional<NextRow> manual_next_row()
{
    const auto& cache = playing_cache();
    if (state().focus_choice || !cache.track.is_valid() || !cache.orphaned)
        return {};
    return find_next_row(cache.track);
}

// 記下使用者在播放中那份清單把焦點放到哪
void on_focus_moved(size_t playlist, size_t item)
{
    auto& st = state();
    const auto api = playlist_manager::get();
    // 使用者自己動了焦點（含點正在播那首）：焦點框照常跟著他
    clear_stand_in();
    if (playlist != api->get_playing_playlist())
        return;

    metadb_handle_ptr now_playing;
    if (!is_orphaned(now_playing))
        return;

    metadb_handle_ptr handle;
    if (!api->playlist_get_item_handle(handle, playlist, item))
        return;

    // 點的是正在播那首：不是「下一首要播這個」的意思
    st.focus_choice = handle != now_playing;
    if (st.boundary_done && !st.focus_choice) {
        st.boundary_done = false;
        check_boundary(play_control::get()->playback_get_position());
    }
}

class PlaylistCallback : public playlist_callback_impl_base {
public:
    PlaylistCallback() : playlist_callback_impl_base(flag_on_items_added | flag_on_item_focus_change) {}

    void on_items_added(size_t playlist, size_t, metadb_handle_list_cref, const bit_array&) override
    {
        auto& st = state();
        if (playlist != playlist_manager::get()->get_playing_playlist() || st.rebuild_pending)
            return;

        // Album list 是先清空再加入、核心接著動焦點，都在同一段裡；等整段做完才把焦點的狀態歸零
        clear_stand_in();
        st.rebuild_pending = true;
        fb2k::inMainThread([] {
            auto& st = state();
            st.rebuild_pending = false;
            st.focus_choice = false;
            st.boundary_done = false;
            // 重建完正在播那首多半變成孤立中：馬上記下，不用等下一次播放時間（換完資料夾馬上按下一首也接得到）
            refresh_playing_cache();
        });
    }

    void on_item_focus_change(size_t playlist, size_t, size_t to) override
    {
        const auto& st = state();
        if (st.adjusting_focus || st.rebuild_pending || to == pfc_infinite)
            return;
        fb2k::inMainThread([playlist, to] { on_focus_moved(playlist, to); });
    }
};

class PlayCallback : public play_callback_impl_base {
public:
    PlayCallback()
        : play_callback_impl_base(flag_on_playback_starting | flag_on_playback_new_track | flag_on_playback_time
              | flag_on_playback_seek | flag_on_playback_stop)
    {
    }

    void on_playback_starting(play_control::t_track_command command, bool) override
    {
        // 手動下一首：用停止那一刻算好的；核心沒先送停止就現在算
        auto& st = state();
        auto row = std::exchange(st.pending_next, std::nullopt);
        if (command != play_control::track_command_next)
            return;
        if (!row)
            row = manual_next_row();
        // 2026-12-14 219 實測：核心在這之後才照焦點選下一首，這時移焦點就接得到（/next、播放列下一首鈕都是）
        if (row)
            stand_in(*row);
    }
    void on_playback_new_track(metadb_handle_ptr) override
    {
        state().boundary_done = false;
        state().pending_next.reset();
        clear_stand_in();
        refresh_playing_cache();
    }
    void on_playback_stop(play_control::t_stop_reason reason) override
    {
        // 換歌時核心也會先送一次「停止」（starting_another）：那時還沒換，不清；真的換了由 on_playback_new_track 清。
        // 這時核心已經查不到正在播哪首，照記著的算出要代移到哪一列，等「開始播放」看是不是下一首
        if (reason == play_control::stop_reason_starting_another) {
            state().pending_next = manual_next_row();
            return;
        }
        state().pending_next.reset();
        playing_cache() = {};
        clear_stand_in();
    }
    void on_playback_time(double time) override
    {
        refresh_playing_cache();
        check_boundary(time);
    }
    void on_playback_seek(double time) override { check_boundary(time); }
};

std::unique_ptr<PlaylistCallback> g_playlist_callback;
std::unique_ptr<PlayCallback> g_play_callback;

class OrphanPlaybackInitQuit : public initquit {
public:
    void on_init() override
    {
        g_playlist_callback = std::make_unique<PlaylistCallback>();
        g_play_callback = std::make_unique<PlayCallback>();
    }
    void on_quit() override
    {
        g_playlist_callback.reset();
        g_play_callback.reset();
        playing_cache() = {};
        state().pending_next.reset();
    }
};

initquit_factory_t<OrphanPlaybackInitQuit> orphan_playback_initquit;

} // namespace

bool is_stand_in_focus(size_t playlist, size_t item)
{
    return item != none && item == stand_in_item.load() && playlist == stand_in_playlist.load();
}

std::optional<std::string> stand_in_text()
{
    const auto item = stand_in_item.load();
    if (item == none)
        return {};
    return fmt::format("{}|{}|{}", stand_in_playlist.load(), item, stand_in_playing.load());
}

} // namespace cui::orphan_playback
