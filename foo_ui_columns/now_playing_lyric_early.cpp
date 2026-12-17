#include "pch.h"

#if __has_include("nocturne_build_info.h")
#include "nocturne_build_info.h"
#endif

#include "now_playing_lyric_early.h"

#if defined(NOCTURNE_BUILD_DEV)
#include "config_vars.h"
#endif

// 說明見 now_playing_lyric_early.h

namespace cui::lyric_early {

namespace {

#if defined(NOCTURNE_BUILD_DEV)
advconfig_checkbox_factory dev_lyric_early("Nocturne 開發版：原生 DSD 提早換歌時，ESLyric 的歌詞也提早換成下一首",
    {0x2f7a9c31, 0x8d4e, 0x4b12, {0x9a, 0x6c, 0x51, 0xe3, 0x0b, 0x7d, 0x24, 0xc8}}, cui::config::advconfig_branch_columns_ui_id,
    105, true);

void log(const std::string& text)
{
    console::print(("[nocturne lyric] " + text).c_str());
}
#else
void log(const std::string&) {}
#endif

bool enabled()
{
#if defined(NOCTURNE_BUILD_DEV)
    return dev_lyric_early.get();
#else
    return true;
#endif
}

double seconds_now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ESLyric 的 DLL 在記憶體裡的範圍（install 時算一次；元件不會中途卸載）
uintptr_t g_eslyric_begin{};
uintptr_t g_eslyric_end{};

bool find_eslyric()
{
    const auto module = GetModuleHandleW(L"foo_uie_eslyric.dll");
    if (!module)
        return false;
    const auto base = reinterpret_cast<const uint8_t*>(module);
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    g_eslyric_begin = reinterpret_cast<uintptr_t>(base);
    g_eslyric_end = g_eslyric_begin + nt->OptionalHeader.SizeOfImage;
    return true;
}

bool in_eslyric(const void* address)
{
    const auto value = reinterpret_cast<uintptr_t>(address);
    return value >= g_eslyric_begin && value < g_eslyric_end;
}

// 提早送過歌詞的狀態：任何執行緒讀（位置、正在播放的回答），主執行緒寫。
// g_fed_flag 給每次呼叫先看一眼（get_now_playing 每個元件都很常叫），是 true 才拿鎖
std::atomic<bool> g_fed_flag{};
// 開發版：提早期間 ESLyric 叫了幾次（交還時印出來）
std::atomic<unsigned> g_count_position{};
std::atomic<unsigned> g_count_now_playing{};
std::atomic<unsigned> g_count_format{};
std::mutex g_mutex;
metadb_handle_ptr g_fed_next;
double g_fed_start{};
double g_fed_length{};

// ---- 換掉 ESLyric 靜態 play_callback 的 vtable ----
// ESLyric 用 play_callback_static 收通知（219 Console 實測：1 個、flags 0x1ff），fb2k 自己列舉、直接呼叫，攔不到註冊。
// 改成把它 play_callback 那一半的 vtable 換成 Shim 的：Shim 的方法被呼叫時 this 其實是 ESLyric 的物件，
// 照規則決定要不要呼叫原本的。這個 vtable 只有 ESLyric 那個類別在用，換掉不影響別的元件。
// play_callback 的 vtable 排法是 SDK 定的介面：on_playback_starting … on_volume_change 共 10 個
constexpr size_t slot_starting = 0;
constexpr size_t slot_new_track = 1;
constexpr size_t slot_stop = 2;
constexpr size_t slot_seek = 3;
constexpr size_t slot_pause = 4;
constexpr size_t slot_edited = 5;
constexpr size_t slot_dynamic_info = 6;
constexpr size_t slot_dynamic_info_track = 7;
constexpr size_t slot_time = 8;
constexpr size_t slot_volume = 9;
constexpr size_t slot_count = 10;

struct Patched {
    void** vtable{};
    std::array<void*, slot_count> original{};
};
std::array<Patched, 2> g_patched{};
size_t g_patched_count{};

// ESLyric 的 play_callback 物件，各自記「提早送過哪一首」（只在主執行緒用）
struct Target {
    play_callback* callback{};
    metadb_handle_ptr fed;
};
std::vector<Target> g_targets;

const Patched* patched_of(const play_callback* self)
{
    const auto vtable = *reinterpret_cast<void** const*>(self);
    for (size_t i = 0; i < g_patched_count; ++i)
        if (g_patched[i].vtable == vtable)
            return &g_patched[i];
    return nullptr;
}

Target* target_of(const play_callback* self)
{
    for (auto& target : g_targets)
        if (target.callback == self)
            return &target;
    return nullptr;
}

// play_callback 只有單一繼承：MSVC 的成員函式指標就是 8 位元組的位址，可以直接從 vtable 的格子轉過來
template <class Member>
Member member_from(void* address)
{
    static_assert(sizeof(Member) == sizeof(void*));
    Member out;
    std::memcpy(&out, &address, sizeof(out));
    return out;
}

template <class Member, class... Args>
void call_original(play_callback* self, size_t slot, Args&&... args)
{
    const auto patched = patched_of(self);
    if (!patched)
        return;
    const auto fn = member_from<Member>(patched->original[slot]);
    (self->*fn)(std::forward<Args>(args)...);
}

void original_new_track(play_callback* self, const metadb_handle_ptr& track)
{
    call_original<void (play_callback::*)(metadb_handle_ptr)>(self, slot_new_track, track);
}

bool fed_for(play_callback* self)
{
    const auto target = target_of(self);
    return target && target->fed.is_valid();
}

class Shim : public play_callback {
public:
    void on_playback_starting(play_control::t_track_command command, bool paused) override
    {
        if (const auto target = target_of(this))
            target->fed.release();
        call_original<void (play_callback::*)(play_control::t_track_command, bool)>(
            this, slot_starting, command, paused);
    }
    void on_playback_new_track(metadb_handle_ptr track) override
    {
        if (const auto target = target_of(this)) {
            const auto fed = std::exchange(target->fed, metadb_handle_ptr{});
            // fb2k 晚到的通知，就是提早送過的那首：ESLyric 已經換好了，不重載一次
            if (fed.is_valid() && fed == track) {
                log("late new track notification not forwarded");
                return;
            }
        }
        original_new_track(this, track);
    }
    void on_playback_stop(play_control::t_stop_reason reason) override
    {
        if (reason != play_control::stop_reason_starting_another)
            if (const auto target = target_of(this))
                target->fed.release();
        call_original<void (play_callback::*)(play_control::t_stop_reason)>(this, slot_stop, reason);
    }
    void on_playback_seek(double time) override
    {
        call_original<void (play_callback::*)(double)>(this, slot_seek, time);
    }
    void on_playback_pause(bool state) override
    {
        call_original<void (play_callback::*)(bool)>(this, slot_pause, state);
    }
    void on_playback_edited(metadb_handle_ptr track) override
    {
        call_original<void (play_callback::*)(metadb_handle_ptr)>(this, slot_edited, track);
    }
    void on_playback_dynamic_info(const file_info& info) override
    {
        // 提早期間收到的是舊歌的資訊
        if (!fed_for(this))
            call_original<void (play_callback::*)(const file_info&)>(this, slot_dynamic_info, info);
    }
    void on_playback_dynamic_info_track(const file_info& info) override
    {
        if (!fed_for(this))
            call_original<void (play_callback::*)(const file_info&)>(this, slot_dynamic_info_track, info);
    }
    void on_playback_time(double time) override
    {
        // 提早期間是舊歌的秒數，ESLyric 收到會跳回舊歌的位置
        if (!fed_for(this))
            call_original<void (play_callback::*)(double)>(this, slot_time, time);
    }
    void on_volume_change(float value) override
    {
        call_original<void (play_callback::*)(float)>(this, slot_volume, value);
    }
};
Shim g_shim;

bool patch(play_callback* callback)
{
    const auto vtable = *reinterpret_cast<void***>(callback);
    for (size_t i = 0; i < g_patched_count; ++i)
        if (g_patched[i].vtable == vtable)
            return true;
    if (g_patched_count == g_patched.size())
        return false;
    // vtable 本身也要在 ESLyric 裡（不是的話不碰）
    if (!in_eslyric(vtable))
        return false;

    const auto shim_vtable = *reinterpret_cast<void** const*>(static_cast<play_callback*>(&g_shim));
    DWORD old_protect{};
    if (!VirtualProtect(vtable, sizeof(void*) * slot_count, PAGE_READWRITE, &old_protect))
        return false;
    auto& patched = g_patched[g_patched_count];
    patched.vtable = vtable;
    for (size_t slot = 0; slot < slot_count; ++slot)
        patched.original[slot] = vtable[slot];
    ++g_patched_count;
    for (size_t slot = 0; slot < slot_count; ++slot)
        InterlockedExchangePointer(&vtable[slot], shim_vtable[slot]);
    VirtualProtect(vtable, sizeof(void*) * slot_count, old_protect, &old_protect);
    return true;
}

void unpatch_all()
{
    for (size_t i = 0; i < g_patched_count; ++i) {
        const auto vtable = g_patched[i].vtable;
        DWORD old_protect{};
        if (!VirtualProtect(vtable, sizeof(void*) * slot_count, PAGE_READWRITE, &old_protect))
            continue;
        for (size_t slot = 0; slot < slot_count; ++slot)
            InterlockedExchangePointer(&vtable[slot], g_patched[i].original[slot]);
        VirtualProtect(vtable, sizeof(void*) * slot_count, old_protect, &old_protect);
    }
    // 不歸零 g_patched_count：關閉途中還在跑的 Shim 方法找得到原本的
}

void install()
{
    size_t failed{};
    unsigned flags{};
    if (find_eslyric()) {
        for (auto e = service_enum_t<play_callback_static>(); !e.finished(); ++e) {
            auto ptr = *e;
            // 物件的 vtable 在哪個模組，物件就是哪個元件的
            if (!in_eslyric(*reinterpret_cast<void* const*>(ptr.get_ptr())))
                continue;
            const auto callback = static_cast<play_callback*>(ptr.get_ptr());
            if (patch(callback)) {
                g_targets.push_back({callback, {}});
                flags |= ptr->get_flags();
            } else {
                ++failed;
            }
        }
    }
    log(fmt::format("hooked: eslyric={} callbacks={} vtables={} failed={} flags=0x{:x}", g_eslyric_end ? 1 : 0,
        g_targets.size(), g_patched_count, failed, flags));
}

class LyricEarlyInitQuit : public initquit {
public:
    void on_init() override { install(); }
    void on_quit() override
    {
        {
            std::scoped_lock lock(g_mutex);
            g_fed_flag = false;
            g_fed_next.release();
        }
        unpatch_all();
    }
};

initquit_factory_t<LyricEarlyInitQuit> g_lyric_early_initquit;

bool caller_is_eslyric(void* return_address)
{
    return g_eslyric_end && in_eslyric(return_address);
}

} // namespace

void on_enter(const metadb_handle_ptr& from, const metadb_handle_ptr& next, double start)
{
    (void)from;
    if (!enabled() || g_targets.empty() || !next.is_valid())
        return;
    {
        std::scoped_lock lock(g_mutex);
        g_fed_next = next;
        g_fed_start = start;
        g_fed_length = next->get_length();
        g_fed_flag = true;
    }
    g_count_position = 0;
    g_count_now_playing = 0;
    g_count_format = 0;
    for (auto& target : g_targets) {
        target.fed = next;
        original_new_track(target.callback, next);
    }
    log(fmt::format("fed next track to {} callback(s)", g_targets.size()));
}

void on_cancel(bool switch_back)
{
    {
        std::scoped_lock lock(g_mutex);
        if (!g_fed_flag)
            return;
        g_fed_flag = false;
        g_fed_next.release();
    }
    metadb_handle_ptr from;
    playback_control::get()->get_now_playing(from);
    for (auto& target : g_targets) {
        if (!target.fed.is_valid())
            continue;
        target.fed.release();
        if (switch_back && from.is_valid())
            original_new_track(target.callback, from);
    }
    log(fmt::format("cancel switch_back={}", switch_back ? 1 : 0));
}

void on_handoff()
{
    {
        std::scoped_lock lock(g_mutex);
        if (!g_fed_flag)
            return;
        g_fed_flag = false;
        g_fed_next.release();
    }
    log(fmt::format("handoff; eslyric calls during early: position={} now_playing={} format_title={}",
        g_count_position.load(), g_count_now_playing.load(), g_count_format.load()));
}

bool notify_track_edited()
{
    if (g_targets.empty())
        return false;
    metadb_handle_ptr playing;
    playback_control::get()->get_now_playing(playing);
    bool sent{};
    for (auto& target : g_targets) {
        // 提早期間 ESLyric 那邊正在播的是提早送過去的那首
        const auto track = target.fed.is_valid() ? target.fed : playing;
        if (!track.is_valid())
            continue;
        call_original<void (play_callback::*)(metadb_handle_ptr)>(target.callback, slot_edited, track);
        sent = true;
    }
    return sent;
}

std::optional<double> position_for_caller(void* return_address)
{
    if (!g_fed_flag || !caller_is_eslyric(return_address))
        return {};
    std::scoped_lock lock(g_mutex);
    if (!g_fed_flag)
        return {};
    ++g_count_position;
    const auto position = std::max(0.0, seconds_now() - g_fed_start);
    return g_fed_length > 0 ? std::min(position, g_fed_length) : position;
}

bool format_title_for_caller(void* return_address, titleformat_hook* hook, pfc::string_base& out,
    const service_ptr_t<titleformat_object>& script, titleformat_text_filter* filter)
{
    if (!g_fed_flag || !caller_is_eslyric(return_address))
        return false;
    metadb_handle_ptr next;
    {
        std::scoped_lock lock(g_mutex);
        if (!g_fed_flag || !g_fed_next.is_valid())
            return false;
        next = g_fed_next;
    }
    ++g_count_format;
    // 下一首還沒在播，%playback_time% 這類播放中才有的欄位是空的；提早期間只有約 1 秒
    next->format_title(hook, out, script, filter);
    return true;
}

bool now_playing_for_caller(void* return_address, metadb_handle_ptr& out)
{
    if (!g_fed_flag || !caller_is_eslyric(return_address))
        return false;
    std::scoped_lock lock(g_mutex);
    if (!g_fed_flag || !g_fed_next.is_valid())
        return false;
    ++g_count_now_playing;
    out = g_fed_next;
    return true;
}

} // namespace cui::lyric_early
