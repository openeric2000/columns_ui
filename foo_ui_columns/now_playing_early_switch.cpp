#include "pch.h"

#if __has_include("nocturne_build_info.h")
#include "nocturne_build_info.h"
#endif

#include "now_playing_early_switch.h"

#include "config_vars.h"
#include "cover_line.h"
#include "menu_items.h"
#include "next_track_toast.h"
#include "now_playing_dsd_source.h"
#include "now_playing_early_cover.h"
#include "now_playing_lyric_early.h"
#include "now_playing_position_fix.h"
#include "now_playing_style_transition.h"

// 說明見 now_playing_early_switch.h

namespace cui::early_switch {

namespace {

// 時鐘離舊歌結尾還有這麼多秒時，先猜好下一首、讀好封面
constexpr double prepare_s = 3.0;
// 猜下一首要讀播放清單，準備期間每隔這麼久才重猜一次
constexpr double predict_interval_s = 0.25;
// 提早超過這麼久還沒收到 fb2k 的通知就放棄、畫面退回舊歌（保險，正常約 1.1 秒就會收到）
constexpr double wait_limit_s = 3.0;
// 同一個換歌通知，各模組在自己的回呼裡各問一次；這麼短時間內同一首再問就是同一個通知
constexpr ULONGLONG same_notification_ms = 200;

double seconds_now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

#if defined(NOCTURNE_BUILD_DEV)
advconfig_checkbox_factory dev_early_switch("Nocturne 開發版：原生 DSD 換歌時畫面提早換（不等 fb2k 的換歌通知）",
    {0x3f9a6c21, 0x84d7, 0x4e5b, {0x9c, 0x12, 0x6a, 0xe0, 0x5b, 0x37, 0xd4, 0x8f}}, cui::config::advconfig_branch_columns_ui_id,
    103, true);

void log(const std::string& text)
{
    console::print(("[nocturne early] " + text).c_str());
}
#else
void log(const std::string&) {}
#endif

bool enabled()
{
#if defined(NOCTURNE_BUILD_DEV)
    return dev_early_switch.get();
#else
    return true;
#endif
}

std::string label_of(const metadb_handle_ptr& track)
{
    if (!track.is_valid())
        return "-";
    pfc::string8 text;
    static titleformat_object::ptr script;
    if (!script)
        titleformat_compiler::get()->compile_safe(script, "[%tracknumber%. ]%title%");
    track->format_title(nullptr, text, script, nullptr);
    return text.c_str();
}

// 欄位可能在別的執行緒算，提早期間的狀態拿鎖讀
std::mutex g_mutex;
bool g_active{};
// 提早期間：fb2k 還在播的那首（舊歌）、提早顯示的那首（新歌）
metadb_handle_ptr g_from;
metadb_handle_ptr g_shown;

// 以下只在主執行緒用
double g_start{};
double g_shown_length{};
// 準備：替哪一首猜的下一首、什麼時候猜的
metadb_handle_ptr g_prepared_for;
metadb_handle_ptr g_prepared_next;
double g_prepared_at{};
// 放棄過（等太久）的那首：同一首不再提早，等 fb2k 通知或停止、跳轉
metadb_handle_ptr g_gave_up;
// 最近一次換歌通知的結果（見 on_new_track）
metadb_handle_ptr g_notified_track;
ULONGLONG g_notified_tick{};
std::optional<Handoff> g_notified_result;

void set_state(bool active, metadb_handle_ptr from, metadb_handle_ptr shown)
{
    std::scoped_lock lock(g_mutex);
    g_active = active;
    g_from = std::move(from);
    g_shown = std::move(shown);
}

// 文字（ESLyric 重算 %cui_early%）、封面下方那一排的「下一首」跟著換
void notify_text()
{
    main_menu::refresh_layout_fields();
    cover_line::on_early_switch_changed();
}

void enter(const metadb_handle_ptr& from, const metadb_handle_ptr& next, double start)
{
    g_start = start;
    g_shown_length = next->get_length();
    set_state(true, from, next);
    log(fmt::format("enter late={:.3f} s from={} next={}", seconds_now() - start, label_of(from), label_of(next)));

    // 封面蓋層先上（放在換歌轉場的蓋層底下），轉場才把整頁一起淡進來
    early_cover::show(next);
    style_transition::on_early_switch();
    next_track_toast::on_early_switch();
    notify_text();
    // ESLyric 的歌詞也換成下一首（now_playing_lyric_early.h）
    lyric_early::on_enter(from, next, start);
}

// 退回 fb2k 的狀態（停止、跳轉、暫停、等太久）。switch_back＝ESLyric 要換回舊歌（停止、重新開始播時 fb2k 自己會通知）
void cancel(const char* reason, bool switch_back = true)
{
    if (!g_active)
        return;
    log(fmt::format("cancel ({}) after {:.3f} s", reason, seconds_now() - g_start));
    set_state(false, {}, {});
    lyric_early::on_cancel(switch_back);
    early_cover::hide();
    notify_text();
}

class Callback : public play_callback_static {
public:
    unsigned get_flags() override
    {
        return flag_on_playback_starting | flag_on_playback_new_track | flag_on_playback_stop | flag_on_playback_seek
            | flag_on_playback_pause;
    }
    void on_playback_starting(play_control::t_track_command, bool) override
    {
        g_gave_up.release();
        cancel("starting", false);
    }
    void on_playback_new_track(metadb_handle_ptr track) override { on_new_track(track); }
    void on_playback_stop(play_control::t_stop_reason reason) override
    {
        g_gave_up.release();
        if (reason != play_control::stop_reason_starting_another)
            cancel("stop", false);
    }
    void on_playback_seek(double) override
    {
        g_gave_up.release();
        cancel("seek");
    }
    void on_playback_pause(bool) override { cancel("pause"); }
    void on_playback_edited(metadb_handle_ptr) override {}
    void on_playback_dynamic_info(const file_info&) override {}
    void on_playback_dynamic_info_track(const file_info&) override {}
    void on_playback_time(double) override {}
    void on_volume_change(float) override {}
};
play_callback_static_factory_t<Callback> g_callback;

// ---- 給 main.xml 的欄位 ----
// %cui_early%：提早期間、而且問的是 fb2k 正在播的那首（ESLyric 排的那首）時為 1，其他時候不存在
// %cui_early_<名稱>%：同上的時候，是提早顯示那首的 %<名稱>%（字與真假都照那首）；其他時候不存在。
// 只列 main.xml 用到、跟歌有關的欄位；%cui_next_title% 這類本來就看「下一首」的不列（封面下方那一排自己會換）
constexpr const char* g_field_names[]{"title", "artist", "album", "date", "genre", "discnumber", "totaldiscs",
    "tracknumber", "totaltracks", "samplerate", "codec", "bitrate", "__bitspersample", "arranger", "lyricist", "composer",
    "added", "filesize_natural", "length", "cui_play_count", "cui_listened_seconds", "cui_last_played_ago", "cui_play_rank",
    "cui_quality_tier", "cui_last_played", "cui_repeat_streak"};
constexpr size_t g_field_count = std::size(g_field_names);

class FieldProvider : public metadb_display_field_provider {
public:
    t_uint32 get_field_count() override { return static_cast<t_uint32>(g_field_count + 1); }
    void get_field_name(t_uint32 index, pfc::string_base& out) override
    {
        if (index == 0)
            out = "cui_early";
        else
            out = (std::string("cui_early_") + g_field_names[index - 1]).c_str();
    }
    bool process_field(t_uint32 index, metadb_handle* handle, titleformat_text_out* out) override
    {
        metadb_handle_ptr shown;
        {
            std::scoped_lock lock(g_mutex);
            if (!g_active || !handle || handle != g_from.get_ptr())
                return false;
            shown = g_shown;
        }
        if (index == 0) {
            out->write(titleformat_inputtypes::meta, "1");
            return true;
        }
        if (index > g_field_count || !shown.is_valid())
            return false;

        static std::once_flag compiled;
        static std::array<titleformat_object::ptr, g_field_count> text_scripts;
        static std::array<titleformat_object::ptr, g_field_count> truth_scripts;
        std::call_once(compiled, [] {
            for (size_t i = 0; i < g_field_count; ++i) {
                const std::string field = std::string("%") + g_field_names[i] + "%";
                titleformat_compiler::get()->compile_safe(text_scripts[i], ("[" + field + "]").c_str());
                titleformat_compiler::get()->compile_safe(truth_scripts[i], ("$if(" + field + ",1,)").c_str());
            }
        });
        pfc::string8 text;
        pfc::string8 truth;
        shown->format_title(nullptr, text, text_scripts[index - 1], nullptr);
        shown->format_title(nullptr, truth, truth_scripts[index - 1], nullptr);
        out->write(titleformat_inputtypes::meta, text.c_str());
        return !truth.is_empty();
    }
};
service_factory_single_t<FieldProvider> g_field_provider;

} // namespace

void poll()
{
    const auto api = playback_control::get();
    if (g_active) {
        if (!enabled() || !api->is_playing() || api->is_paused()) {
            cancel("not playing");
            return;
        }
        if (seconds_now() - g_start > wait_limit_s) {
            metadb_handle_ptr playing;
            api->get_now_playing(playing);
            g_gave_up = playing;
            cancel("no new track notification");
            return;
        }
        early_cover::follow();
        return;
    }

    if (!enabled() || !api->is_playing() || api->is_paused())
        return;
    // 時鐘沒在用（不是會晚的那種）就不用往下看
    const auto clock = dsd_source::stalled_track_position();
    if (!clock)
        return;
    metadb_handle_ptr playing;
    if (!api->get_now_playing(playing) || !playing.is_valid() || playing == g_gave_up)
        return;
    const auto length = api->playback_get_length();
    if (length <= 0)
        return;
    const auto remaining = length - *clock;
    if (remaining > prepare_s)
        return;

    // 快播完了：猜下一首、先讀封面（猜的結果可能隨使用者動清單而變，隔一下重猜）
    const auto now = seconds_now();
    if (g_prepared_for != playing || now - g_prepared_at > predict_interval_s) {
        const auto next = next_track_toast::predict_next_track(playing);
        if (next != g_prepared_next || g_prepared_for != playing) {
            if (next.is_valid())
                early_cover::prefetch(next);
            log(fmt::format("prepare remaining={:.3f} next={}", remaining, label_of(next)));
        }
        g_prepared_for = playing;
        g_prepared_next = next;
        g_prepared_at = now;
    }

    if (remaining > 0 || api->get_stop_after_current() || !g_prepared_next.is_valid())
        return;
    // 時鐘走到結尾的那一刻就是聲音換歌的那一刻（這一格可能晚了幾毫秒，補回去）
    enter(playing, g_prepared_next, now + remaining);
}

bool active()
{
    std::scoped_lock lock(g_mutex);
    return g_active;
}

bool get_shown_track(metadb_handle_ptr& out)
{
    {
        std::scoped_lock lock(g_mutex);
        if (g_active) {
            out = g_shown;
            return true;
        }
    }
    return playback_control::get()->get_now_playing(out);
}

std::optional<double> elapsed()
{
    if (!g_active)
        return {};
    return std::max(0.0, seconds_now() - g_start);
}

std::optional<double> shown_length()
{
    if (!g_active || g_shown_length <= 0)
        return {};
    return g_shown_length;
}

std::optional<Handoff> on_new_track(const metadb_handle_ptr& track)
{
    const auto tick = GetTickCount64();
    if (track == g_notified_track && tick - g_notified_tick < same_notification_ms)
        return g_notified_result;

    g_notified_track = track;
    g_notified_tick = tick;
    g_notified_result.reset();
    g_gave_up.release();
    g_prepared_for.release();
    g_prepared_next.release();

    if (!g_active)
        return {};

    metadb_handle_ptr shown;
    {
        std::scoped_lock lock(g_mutex);
        shown = g_shown;
    }
    const Handoff handoff{track == shown, std::max(0.0, seconds_now() - g_start)};
    log(fmt::format("new track after {:.3f} s matched={} track={} reported={:.3f}", handoff.elapsed,
        handoff.matched ? 1 : 0, label_of(track), position_fix::original_position()));
    set_state(false, {}, {});
    lyric_early::on_handoff();
    early_cover::on_new_track(handoff.matched);
    cover_line::on_early_switch_changed();
    g_notified_result = handoff;
    return handoff;
}

} // namespace cui::early_switch
