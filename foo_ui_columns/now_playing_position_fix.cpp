#include "pch.h"

#if __has_include("nocturne_build_info.h")
#include "nocturne_build_info.h"
#endif

#include "now_playing_position_fix.h"

#if defined(NOCTURNE_BUILD_DEV)
#include "config_vars.h"
#endif

// 說明見 now_playing_position_fix.h

namespace cui::position_fix {

namespace {

// playback_get_position 在 vtable 的位置：service_base 3 個（service_release、service_add_ref、service_query），
// 加上 playback_control 宣告在它前面的 16 個（get_now_playing … playback_can_seek），見 SDK playback_control.h。
// vtable 的排法是 SDK 定的介面，核心和每個元件都照這個排，不會因為版本不同而變
constexpr size_t get_position_slot = 19;
// 校正後的位置跟 fb2k 原本的差超過這麼多就照傳原本的（自然換歌後差約 1.04 秒、跳轉後停住約 1.1～1.6 秒；同定錨時鐘的 jump_s）
constexpr double guard_s = 2.5;

double seconds_now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct State {
    bool active{};
    bool paused{};
    // 沒暫停時：位置 = 現在（steady_clock 秒）+ offset
    double offset{};
    double paused_position{};
    double length{};
};
std::mutex g_state_mutex;
State g_state;

#if defined(NOCTURNE_BUILD_DEV)
advconfig_checkbox_factory dev_position_fix("Nocturne 開發版：原生 DSD 會晚的那首，歌詞等其他元件讀到的播放位置也照時鐘校正",
    {0x5c8e2a17, 0x3b64, 0x4f0d, {0x8e, 0x91, 0x27, 0xc4, 0x6d, 0x03, 0xa9, 0x5b}}, cui::config::advconfig_branch_columns_ui_id,
    104, true);

// 開發版：profile 裡有 nocturne_position_test_offset 這個檔（內容是秒數）時，播放中一律多加這麼多秒，
// 用來確認 ESLyric 是不是照 playback_get_position 捲歌詞（Null Output 也看得出來，不用出聲）
double g_test_offset{};

double read_test_offset()
{
    const pfc::string8 native = ::filesystem::g_get_native_path(core_api::get_profile_path());
    const auto path = mmh::to_utf16(native.c_str()) + L"\\nocturne_position_test_offset";
    FILE* file{};
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || !file)
        return 0;
    double value{};
    if (fscanf_s(file, "%lf", &value) != 1)
        value = 0;
    fclose(file);
    return value;
}
#endif

bool enabled()
{
#if defined(NOCTURNE_BUILD_DEV)
    return dev_position_fix.get();
#else
    return true;
#endif
}

#if defined(_M_X64)
// x64 的成員函式：this 放在第一個參數（rcx），double 從 xmm0 傳回，跟一般函式一樣
using GetPositionFn = double (*)(playback_control*);

// 換掉的 vtable 與原本的函式（v2、v3、v4 拿到的物件 vtable 如果不同，各換各的）
struct Patched {
    void** vtable{};
    GetPositionFn original{};
};
std::array<Patched, 4> g_patched{};
size_t g_patched_count{};

GetPositionFn original_of(playback_control* self)
{
    const auto vtable = *reinterpret_cast<void***>(self);
    for (size_t i = 0; i < g_patched_count; ++i)
        if (g_patched[i].vtable == vtable)
            return g_patched[i].original;
    return nullptr;
}

double hooked_get_position(playback_control* self)
{
    const auto original_fn = original_of(self);
    // 找不到（不該發生）：直接讀 vtable 會呼叫到自己，只能傳 0
    if (!original_fn)
        return 0;
    const auto original = original_fn(self);

#if defined(NOCTURNE_BUILD_DEV)
    if (g_test_offset != 0)
        return self->is_playing() && !self->is_paused() ? original + g_test_offset : original;
#endif

    State state;
    {
        std::scoped_lock lock(g_state_mutex);
        state = g_state;
    }
    if (!state.active)
        return original;
    const auto value
        = state.paused ? state.paused_position : std::clamp(seconds_now() + state.offset, 0.0, state.length);
    return std::abs(value - original) > guard_s ? original : value;
}

bool patch(void** vtable)
{
    for (size_t i = 0; i < g_patched_count; ++i)
        if (g_patched[i].vtable == vtable)
            return true;
    if (g_patched_count == g_patched.size())
        return false;

    auto& slot = vtable[get_position_slot];
    DWORD old_protect{};
    if (!VirtualProtect(&slot, sizeof(void*), PAGE_READWRITE, &old_protect))
        return false;
    // 先記下原本的，之後才換：別的執行緒在換的那一刻呼叫到新的，也找得到原本的
    g_patched[g_patched_count] = {vtable, reinterpret_cast<GetPositionFn>(slot)};
    ++g_patched_count;
    InterlockedExchangePointer(&slot, reinterpret_cast<void*>(&hooked_get_position));
    VirtualProtect(&slot, sizeof(void*), old_protect, &old_protect);
    return true;
}

void unpatch_all()
{
    for (size_t i = 0; i < g_patched_count; ++i) {
        auto& slot = g_patched[i].vtable[get_position_slot];
        DWORD old_protect{};
        if (!VirtualProtect(&slot, sizeof(void*), PAGE_READWRITE, &old_protect))
            continue;
        InterlockedExchangePointer(&slot, reinterpret_cast<void*>(g_patched[i].original));
        VirtualProtect(&slot, sizeof(void*), old_protect, &old_protect);
    }
    // 不歸零 g_patched_count：關閉途中別的執行緒剛拿到 hooked_get_position 的，還找得到原本的
}

template <class Service>
void patch_service(size_t& patched, size_t& failed)
{
    typename Service::ptr api;
    if (!Service::tryGet(api) || !api.is_valid())
        return;
    playback_control* base = api.get_ptr();
    (patch(*reinterpret_cast<void***>(base)) ? patched : failed)++;
}

void install()
{
    size_t patched{};
    size_t failed{};
    patch_service<playback_control>(patched, failed);
    patch_service<playback_control_v2>(patched, failed);
    patch_service<playback_control_v3>(patched, failed);
    patch_service<playback_control_v4>(patched, failed);
#if defined(NOCTURNE_BUILD_DEV)
    g_test_offset = read_test_offset();
    console::print(fmt::format("[nocturne position] playback_get_position hooked: vtables={} failed={} test_offset={}",
        g_patched_count, failed, g_test_offset)
                       .c_str());
#else
    (void)patched;
    (void)failed;
#endif
}
#else
void install() {}
void unpatch_all() {}
#endif

class PositionFixInitQuit : public initquit {
public:
    void on_init() override { install(); }
    void on_quit() override
    {
        clear();
        unpatch_all();
    }
};

initquit_factory_t<PositionFixInitQuit> g_position_fix_initquit;

} // namespace

double original_position()
{
    const auto api = playback_control::get();
#if defined(_M_X64)
    if (const auto original_fn = original_of(api.get_ptr()))
        return original_fn(api.get_ptr());
#endif
    return api->playback_get_position();
}

void publish(double position, double length)
{
    if (!enabled()) {
        clear();
        return;
    }
    const auto offset = position - seconds_now();
    std::scoped_lock lock(g_state_mutex);
    g_state = {true, false, offset, 0, std::max(length, 0.0)};
}

void publish_paused(double position)
{
    if (!enabled()) {
        clear();
        return;
    }
    std::scoped_lock lock(g_state_mutex);
    g_state.active = true;
    g_state.paused = true;
    g_state.paused_position = position;
}

void clear()
{
    std::scoped_lock lock(g_state_mutex);
    g_state = {};
}

} // namespace cui::position_fix
